#include "core/engine.hpp"
#include "common/str_utils.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <thread>

namespace opendof::core {
namespace {

using common::to_lower_copy;
using common::trim_copy;

bool starts_with_slot_letter_space(const std::string& s, char letter_low) {
    return s.size() >= 3 && s[0] == letter_low && (s[1] == ' ' || s[1] == '\t') && s[2] != ' ';
}

}  // namespace

std::vector<PluginSlotInfo> EuDOFEngine::list_track_plugins(const TrackKey& track) {
    std::vector<PluginSlotInfo> plugins;
    if (dry_run_) return plugins;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return plugins;
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) return plugins;

    std::vector<wire::SubblockSlot0041> slots;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, slots)) return plugins;

    for (uint32_t idx = 0; idx < std::min<size_t>(10, slots.size()); ++idx) {
        const auto& sl = slots[idx];
        char letter_low = static_cast<char>('a' + idx);
        std::string primary = trim_copy(sl.name);
        std::string matched;
        if (starts_with_slot_letter_space(primary, letter_low)) {
            matched = primary;
        } else if (!(primary.size() == 1 && primary[0] == letter_low)) {
            if (starts_with_slot_letter_space(sl.initial_display, letter_low)) {
                matched = sl.initial_display;
            } else {
                for (const auto& sn : sl.short_names) {
                    if (starts_with_slot_letter_space(sn, letter_low)) {
                        matched = sn;
                        break;
                    }
                }
            }
        }
        if (matched.empty()) continue;

        std::string raw_pname = trim_copy(matched.substr(2));
        bool inactive = (!raw_pname.empty() && raw_pname.front() == '@');
        std::string pname = inactive ? trim_copy(raw_pname.substr(1)) : raw_pname;

        std::string aax_id;
        auto check_aax = [&](const std::string& c) {
            if (aax_id.empty() && !c.empty() && c != matched && c.find('.') != std::string::npos) {
                aax_id = c;
            }
        };
        check_aax(sl.name);
        check_aax(sl.initial_display);
        for (const auto& sn : sl.short_names) check_aax(sn);

        PluginSlotInfo entry;
        entry.slot_index = idx;
        entry.slot_letter = static_cast<char>('A' + idx);
        entry.plugin_name = std::move(pname);
        entry.inactive = inactive;
        entry.aax_fourcc = std::move(aax_id);
        entry.slot_handle_id = sl.handle_id;
        entry.slot_handle_gen = sl.handle_gen;
        plugins.push_back(std::move(entry));
    }
    return plugins;
}

std::vector<PluginParamInfo> EuDOFEngine::get_plugin_parameters(const TrackKey& track, uint32_t slot_index) {
    std::vector<PluginParamInfo> out;
    if (dry_run_ || slot_index > 9) return out;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return out;
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) return out;

    std::vector<wire::SubblockSlot0041> dummy_ins;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, dummy_ins)) return out;

    auto rh_plug = resolve_subblock_live(rh_ins->first, rh_ins->second, slot_index);
    if (!rh_plug.has_value()) return out;

    uint32_t total = std::max<uint32_t>(16u, get_subblock_param_count_live(rh_plug->first, rh_plug->second));
    std::vector<wire::SubblockSlot0041> slots;
    if (!bind_subblock_params_live(rh_plug->first, rh_plug->second, std::min<uint32_t>(total, 320u), slots, nullptr, true)) {
        return out;
    }

    std::vector<uint32_t> expected_ids;
    for (const auto& s : slots) {
        if (!s.name.empty() && s.tsil_id != 0) expected_ids.push_back(s.tsil_id);
    }
    {
        std::unique_lock<std::mutex> lk(tsil_mu_);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(550);
        tsil_cv_.wait_until(lk, std::chrono::steady_clock::now() + std::chrono::milliseconds(180));
        tsil_cv_.wait_until(lk, deadline, [&]() {
            for (uint32_t tid : expected_ids) {
                if (tsil_cache_.count(tid) == 0) return false;
            }
            return true;
        });
        for (const auto& s : slots) {
            if (s.name.empty()) continue;
            PluginParamInfo p;
            p.index = s.index;
            p.name = s.name;
            p.short_names = s.short_names;
            p.handle_id = s.handle_id;
            p.handle_gen = s.handle_gen;
            p.tsil_id = s.tsil_id;
            auto it = (s.tsil_id != 0) ? tsil_cache_.find(s.tsil_id) : tsil_cache_.end();
            if (it == tsil_cache_.end()) it = tsil_cache_.find(s.handle_id);
            if (it != tsil_cache_.end()) {
                p.has_value = true;
                p.display = it->second.display;
                p.short_display = it->second.short_display;
                p.fval = it->second.fval;
                p.raw_int = it->second.raw_int;
            } else if (!s.initial_display.empty()) {
                p.has_value = true;
                p.display = s.initial_display;
            }
            out.push_back(std::move(p));
        }
    }
    return out;
}

PluginActionResult EuDOFEngine::set_plugin_param_delta(const TrackKey& track, uint32_t slot_index,
                                                       const std::string& param_name_or_idx, int32_t delta) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto params = get_plugin_parameters(track, slot_index);
    if (params.empty()) {
        res.status = "no_parameters";
        return res;
    }

    const PluginParamInfo* hit = nullptr;
    std::string q = to_lower_copy(trim_copy(param_name_or_idx));
    // Support numeric index (e.g. "0") or exact / unambiguous substring parameter name
    bool all_digits = !q.empty() && std::all_of(q.begin(), q.end(), [](unsigned char c) { return std::isdigit(c); });
    if (all_digits) {
        uint32_t want_idx = static_cast<uint32_t>(std::stoul(q));
        for (const auto& p : params) {
            if (p.index == want_idx) { hit = &p; break; }
        }
    }
    if (!hit) {
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == q) { hit = &p; break; }
        }
    }
    if (!hit && !q.empty()) {
        std::vector<const PluginParamInfo*> matches;
        for (const auto& p : params) {
            if (to_lower_copy(p.name).find(q) != std::string::npos) matches.push_back(&p);
        }
        if (matches.size() == 1) {
            hit = matches.front();
        } else if (matches.size() > 1) {
            res.status = "ambiguous_parameter";
            return res;
        }
    }
    if (!hit) {
        res.status = "parameter_not_found";
        return res;
    }

    res.plugin_name = hit->name;
    res.before_display = hit->display;
    auto after = nudge_knob_live(hit->handle_id, hit->handle_gen, delta, hit->tsil_id);
    if (after.has_value()) {
        res.after_display = !after->display.empty() ? after->display : std::to_string(after->raw_int);
        res.ok = true;
        res.status = (res.after_display != res.before_display) ? "protocol_readback" : "unchanged";
    } else {
        res.ok = true;
        res.status = "request_sent";
    }
    return res;
}

PluginActionResult EuDOFEngine::toggle_plugin_bypass(const TrackKey& track, uint32_t slot_index) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto plugins = list_track_plugins(track);
    const PluginSlotInfo* vp = nullptr;
    for (const auto& p : plugins) {
        if (p.slot_index == slot_index) { vp = &p; break; }
    }
    if (!vp) {
        res.status = "slot_empty";
        return res;
    }
    res.plugin_name = vp->plugin_name;

    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) {
        res.status = "slot_pool_exhausted";
        return res;
    }
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);

    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, 7u, 0u, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    if (!r2f.has_value()) {
        guard.mark_unsafe();
        res.status = "bind_failed";
        return res;
    }

    int64_t t0 = platform_->monotonic_ms();
    std::string err;
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen,
                      our_node_id_, 1u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen,
                      our_node_id_, 0u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    std::optional<bool> bypassed;
    std::ostringstream cb_dbg;
    {
        std::lock_guard<std::mutex> lk(raw_cb_mu_);
        for (const auto& ev : recent_cb_events_) {
            if (ev.slot == *sl && ev.mono_ms >= t0) {
                cb_dbg << "(p=" << ev.prim << ",v=" << ev.val << ",dt=" << (ev.mono_ms - t0) << ") ";
                // prim==8 echoes our button press/release (1->0); prim==9 is Pro Tools' real insert-active LED (0=bypassed, 1=active)!
                if (ev.prim == 9) bypassed = (ev.val == 0);
            }
        }
    }
    res.detail = cb_dbg.str();
    std::string uerr;
    if (!wire_send_tcp(wire::build_unbind_control_0088(
                           pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, *sl), uerr)) {
        guard.mark_unsafe();
    }

    res.ok = true;
    res.bypassed_protocol = bypassed;
    res.status = bypassed.has_value() ? "protocol_readback" : "request_sent";
    return res;
}

PluginActionResult EuDOFEngine::set_plugin_window(const TrackKey& track, uint32_t slot_index, bool open) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto plugins = list_track_plugins(track);
    const PluginSlotInfo* vp = nullptr;
    for (const auto& p : plugins) {
        if (p.slot_index == slot_index) { vp = &p; break; }
    }
    if (!vp) {
        res.status = "slot_empty";
        return res;
    }
    res.plugin_name = vp->plugin_name;

    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) {
        res.status = "slot_pool_exhausted";
        return res;
    }
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);

    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, 7u, 0u, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    if (r2f.has_value()) {
        std::string err;
        wire_send_tcp(wire::build_surface_attr_0046(
                          pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen,
                          our_node_id_, *sl, 80u, open ? 1u : 0u), err);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::string uerr;
        if (!wire_send_tcp(wire::build_unbind_control_0088(
                               pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, *sl), uerr)) {
            guard.mark_unsafe();
        }
        res.ok = true;
        res.status = "request_sent";
    } else {
        guard.mark_unsafe();
        res.status = "bind_failed";
    }
    return res;
}

PluginCatalogInfo EuDOFEngine::list_plugin_catalog(const TrackKey& track, uint32_t slot_index,
                                                   const std::string& category_filter, bool multi_mono) {
    PluginCatalogInfo info;
    if (dry_run_ || slot_index > 9) return info;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return info;
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) return info;

    std::vector<wire::SubblockSlot0041> dummy_ins;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, dummy_ins)) return info;

    auto rh_assign = resolve_subblock_live(rh_ins->first, rh_ins->second, 10u + slot_index, 12, 120);
    if (!rh_assign.has_value()) return info;

    std::vector<wire::SubblockSlot0041> top_items;
    if (!bind_subblock_params_live(rh_assign->first, rh_assign->second, 16u, top_items)) return info;
    for (const auto& t : top_items) {
        if (!t.name.empty()) info.top_items.push_back(t.name);
    }

    const std::string want_branch = multi_mono ? "multi-mono plugin" : "multichannel plugin";
    int branch_idx = -1;
    for (size_t i = 0; i < top_items.size(); ++i) {
        if (to_lower_copy(top_items[i].name) == want_branch) { branch_idx = static_cast<int>(i); break; }
    }
    if (branch_idx < 0) {
        for (size_t i = 0; i < top_items.size(); ++i) {
            if (to_lower_copy(top_items[i].name) == "plugin") { branch_idx = static_cast<int>(i); break; }
        }
    }
    if (branch_idx < 0) return info;
    info.branch = top_items[static_cast<size_t>(branch_idx)].name;

    auto rh_plug = resolve_subblock_live(rh_assign->first, rh_assign->second, static_cast<uint32_t>(branch_idx));
    if (!rh_plug.has_value()) return info;

    uint32_t cat_cnt = std::max<uint32_t>(48u, get_subblock_param_count_live(rh_plug->first, rh_plug->second));
    std::vector<wire::SubblockSlot0041> cats;
    if (!bind_subblock_params_live(rh_plug->first, rh_plug->second, std::min<uint32_t>(cat_cnt, 160u), cats)) return info;
    for (const auto& c : cats) {
        if (!c.name.empty()) info.categories.push_back(c.name);
    }

    if (!category_filter.empty()) {
        std::string low = to_lower_copy(category_filter);
        int ci = -1;
        for (size_t i = 0; i < cats.size(); ++i) {
            std::string cl = to_lower_copy(cats[i].name);
            if (cl == low || cl.find(low) != std::string::npos) { ci = static_cast<int>(i); break; }
        }
        if (ci >= 0) {
            auto rh_cat = resolve_subblock_live(rh_plug->first, rh_plug->second, static_cast<uint32_t>(ci));
            if (rh_cat.has_value()) {
                uint32_t pcnt = std::max<uint32_t>(32u, get_subblock_param_count_live(rh_cat->first, rh_cat->second));
                std::vector<wire::SubblockSlot0041> plugs;
                if (bind_subblock_params_live(rh_cat->first, rh_cat->second, std::min<uint32_t>(pcnt, 200u), plugs)) {
                    info.matched_category = cats[static_cast<size_t>(ci)].name;
                    for (const auto& p : plugs) {
                        if (!p.name.empty()) info.plugins.push_back(p.name);
                    }
                }
            }
        }
    }
    return info;
}

PluginActionResult EuDOFEngine::mount_plugin(const TrackKey& track, uint32_t slot_index,
                                             const std::string& plugin_name,
                                             const std::string& category_hint, bool multi_mono) {
    PluginActionResult res;
    if (slot_index > 9) {
        res.status = "invalid_slot";
        return res;
    }
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        res.plugin_name = plugin_name;
        return res;
    }

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) { res.status = "no_function_router"; return res; }
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) { res.status = "inserts_unavailable"; return res; }

    std::vector<wire::SubblockSlot0041> dummy_ins;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, dummy_ins)) { res.status = "bind_failed"; return res; }

    auto rh_assign = resolve_subblock_live(rh_ins->first, rh_ins->second, 10u + slot_index, 12, 120);
    if (!rh_assign.has_value()) { res.status = "assign_root_timeout"; return res; }

    std::vector<wire::SubblockSlot0041> top_items;
    if (!bind_subblock_params_live(rh_assign->first, rh_assign->second, 16u, top_items) || top_items.empty()) {
        res.status = "assign_bind_failed";
        return res;
    }

    std::string want_low = to_lower_copy(trim_copy(plugin_name));
    if (want_low == "none" || want_low == "no insert" || want_low == "empty" || want_low == "clear") {
        res.ok = confirm_assign_handle_live(track, top_items[0].handle_id, top_items[0].handle_gen);
        res.status = res.ok ? "unmounted" : "confirm_failed";
        return res;
    }

    // Check top-level favorites first
    for (const auto& x : top_items) {
        std::string xl = to_lower_copy(x.name);
        if (xl == "no insert" || xl == "plugin" || xl == "multichannel plugin" || xl == "multi-mono plugin" || xl == "i/o") {
            continue;
        }
        if (xl == want_low || (!want_low.empty() && xl.find(want_low) != std::string::npos)) {
            res.ok = confirm_assign_handle_live(track, x.handle_id, x.handle_gen);
            res.plugin_name = x.name;
            res.status = res.ok ? "mounted_favorite" : "confirm_failed";
            return res;
        }
    }

    const std::string want_branch = multi_mono ? "multi-mono plugin" : "multichannel plugin";
    int branch_idx = -1;
    for (size_t i = 0; i < top_items.size(); ++i) {
        if (to_lower_copy(top_items[i].name) == want_branch) { branch_idx = static_cast<int>(i); break; }
    }
    if (branch_idx < 0) {
        for (size_t i = 0; i < top_items.size(); ++i) {
            if (to_lower_copy(top_items[i].name) == "plugin") { branch_idx = static_cast<int>(i); break; }
        }
    }
    if (branch_idx < 0) { res.status = "plugin_branch_not_found"; return res; }

    auto rh_plug = resolve_subblock_live(rh_assign->first, rh_assign->second, static_cast<uint32_t>(branch_idx));
    if (!rh_plug.has_value()) { res.status = "category_root_failed"; return res; }

    uint32_t cat_cnt = std::max<uint32_t>(48u, get_subblock_param_count_live(rh_plug->first, rh_plug->second));
    std::vector<wire::SubblockSlot0041> cats;
    if (!bind_subblock_params_live(rh_plug->first, rh_plug->second, std::min<uint32_t>(cat_cnt, 160u), cats)) {
        res.status = "category_bind_failed";
        return res;
    }

    std::vector<size_t> order;
    auto push_unique = [&](size_t idx) {
        if (std::find(order.begin(), order.end(), idx) == order.end()) order.push_back(idx);
    };
    if (!category_hint.empty()) {
        std::string cl = to_lower_copy(category_hint);
        for (size_t i = 0; i < cats.size(); ++i) {
            std::string cn = to_lower_copy(cats[i].name);
            if (cn == cl || cn.find(cl) != std::string::npos) push_unique(i);
        }
    }
    for (size_t i = 0; i < cats.size(); ++i) {
        std::string cn = to_lower_copy(cats[i].name);
        if (!cn.empty() && want_low.find(cn) != std::string::npos) push_unique(i);
    }
    for (size_t i = 0; i < std::min<size_t>(18, cats.size()); ++i) push_unique(i);

    std::optional<std::pair<std::string, wire::SubblockSlot0041>> partial_hit;
    for (size_t ci : order) {
        auto rh_cat = resolve_subblock_live(rh_plug->first, rh_plug->second, static_cast<uint32_t>(ci));
        if (!rh_cat.has_value()) continue;
        uint32_t pcnt = std::max<uint32_t>(16u, get_subblock_param_count_live(rh_cat->first, rh_cat->second));
        std::vector<wire::SubblockSlot0041> plugs;
        if (!bind_subblock_params_live(rh_cat->first, rh_cat->second, std::min<uint32_t>(pcnt, 200u), plugs)) continue;
        for (const auto& pl : plugs) {
            std::string pl_low = to_lower_copy(pl.name);
            if (pl_low == want_low) {
                res.ok = confirm_assign_handle_live(track, pl.handle_id, pl.handle_gen);
                res.plugin_name = pl.name;
                res.detail = cats[ci].name;
                res.status = res.ok ? "mounted" : "confirm_failed";
                return res;
            }
            if (!partial_hit.has_value() && !want_low.empty() && pl_low.find(want_low) != std::string::npos) {
                partial_hit = std::make_pair(cats[ci].name, pl);
            }
        }
    }
    if (partial_hit.has_value()) {
        res.ok = confirm_assign_handle_live(track, partial_hit->second.handle_id, partial_hit->second.handle_gen);
        res.plugin_name = partial_hit->second.name;
        res.detail = partial_hit->first;
        res.status = res.ok ? "mounted_partial" : "confirm_failed";
        return res;
    }

    res.status = "plugin_not_found";
    return res;
}

std::vector<SendSlotInfo> EuDOFEngine::list_track_sends(const TrackKey& track) {
    std::vector<SendSlotInfo> sends;
    if (dry_run_) return sends;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return sends;
    auto rh_sends = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 4u);
    if (!rh_sends.has_value()) return sends;

    std::vector<wire::SubblockSlot0041> slots;
    if (!bind_subblock_params_live(rh_sends->first, rh_sends->second, 10u, slots)) return sends;

    for (uint32_t idx = 0; idx < std::min<size_t>(10, slots.size()); ++idx) {
        const auto& sl = slots[idx];
        std::vector<std::string> cands;
        cands.push_back(sl.name);
        cands.push_back(sl.initial_display);
        for (const auto& sn : sl.short_names) cands.push_back(sn);

        std::string dest;
        for (const auto& raw_c : cands) {
            std::string cs = trim_copy(raw_c);
            if (cs.size() <= 1) continue;
            std::string low = to_lower_copy(cs);
            if (low.rfind("aux send", 0) == 0) continue;
            if (cs.size() >= 2 && cs.substr(cs.size() - 2) == "dB") continue;
            if (cs.size() >= 3 && cs[0] >= 'a' && cs[0] <= 'j' && cs[1] == ' ' && cs[2] != ' ') {
                dest = trim_copy(cs.substr(2));
            } else {
                dest = cs;
            }
            break;
        }
        if (!dest.empty()) {
            SendSlotInfo info;
            info.slot_index = idx;
            info.slot_letter = static_cast<char>('A' + idx);
            info.label = sl.name;
            info.destination = std::move(dest);
            info.level_handle_id = sl.handle_id;
            info.level_handle_gen = sl.handle_gen;
            info.tsil_id = sl.tsil_id;
            sends.push_back(std::move(info));
        }
    }
    return sends;
}

IoAssignOptions EuDOFEngine::list_io_assign_options(const TrackKey& track, const std::string& target,
                                                    uint32_t send_slot_index) {
    IoAssignOptions opts;
    if (dry_run_) return opts;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return opts;

    uint32_t mode = 7u;
    uint32_t sub_slot = 0u;
    uint32_t first_bind = 4u;
    if (target == "input") { mode = 1u; sub_slot = 0u; first_bind = 4u; }
    else if (target == "output") { mode = 7u; sub_slot = 0u; first_bind = 4u; }
    else if (target == "send") { mode = 4u; sub_slot = 10u + send_slot_index; first_bind = 20u; }
    else return opts;

    auto rh_m = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, mode);
    if (!rh_m.has_value()) return opts;
    std::vector<wire::SubblockSlot0041> dummy;
    if (!bind_subblock_params_live(rh_m->first, rh_m->second, first_bind, dummy)) return opts;

    auto rh_a = resolve_subblock_live(rh_m->first, rh_m->second, sub_slot);
    if (!rh_a.has_value()) return opts;

    std::vector<wire::SubblockSlot0041> cats;
    std::vector<uint8_t> raw;
    if (!bind_subblock_params_live(rh_a->first, rh_a->second, 4u, cats, &raw)) return opts;

    auto lists = wire::parse_inline_choice_lists(raw);
    if (lists.size() >= 1) opts.physical = std::move(lists[0]);
    if (lists.size() >= 2) opts.buses = std::move(lists[1]);
    return opts;
}

RouteAssignResult EuDOFEngine::assign_io_or_send(const TrackKey& track, const std::string& target,
                                                 const std::string& category_kw, int32_t delta,
                                                 uint32_t send_slot_index) {
    RouteAssignResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    uint32_t mode = 4u;
    if (target == "input") mode = 1u;
    else if (target == "output") mode = 7u;
    else if (target == "send") mode = 4u;
    else { res.status = "invalid_target"; return res; }
    uint32_t sub_slot = (target == "send") ? (10u + send_slot_index) : 0u;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) { res.status = "no_function_router"; return res; }

    auto rh_m = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, mode);
    if (!rh_m.has_value()) { res.status = "routing_subblock_unavailable"; return res; }
    std::vector<wire::SubblockSlot0041> dummy;
    if (!bind_subblock_params_live(rh_m->first, rh_m->second, 20u, dummy)) { res.status = "bind_failed"; return res; }

    auto rh_a = resolve_subblock_live(rh_m->first, rh_m->second, sub_slot);
    if (!rh_a.has_value()) { res.status = "assign_subblock_unavailable"; return res; }

    std::vector<wire::SubblockSlot0041> cats;
    if (!bind_subblock_params_live(rh_a->first, rh_a->second, 8u, cats, nullptr, /*activate=*/true)) {
        res.status = "assign_bind_failed";
        return res;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    std::string kw = to_lower_copy(trim_copy(category_kw));
    const wire::SubblockSlot0041* cat = nullptr;
    for (const auto& c : cats) {
        if (!c.name.empty() && to_lower_copy(c.name).find(kw) != std::string::npos) {
            cat = &c;
            break;
        }
    }
    if (!cat) {
        res.status = "category_not_found";
        return res;
    }
    res.category = cat->name;

    // P0-3: Validate token right before mutating routing delta + confirm! NEVER blindly retry!
    auto tok = topology_.issue_token(track, cat->handle_id, cat->handle_gen, 0, /*require_exact_topology_rev=*/true);
    if (!topology_.validate_token(tok).valid) {
        res.status = "stale_token";
        return res;
    }

    std::string err;
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, cat->handle_id, cat->handle_gen,
                      our_node_id_, static_cast<uint32_t>(delta), 0u, 2u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, cat->handle_id, cat->handle_gen,
                      our_node_id_, 1u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, cat->handle_id, cat->handle_gen,
                      our_node_id_, 0u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(350));

    if (target == "send") {
        auto sends_after = list_track_sends(track);
        for (const auto& s : sends_after) {
            if (s.slot_index == send_slot_index) {
                res.ok = true;
                res.status = "protocol_readback";
                res.after_send = s;
                return res;
            }
        }
        res.ok = !rpc_tainted_.load();
        res.status = rpc_tainted_.load() ? "unknown_after_timeout" : "request_sent";
        return res;
    }

    res.ok = !rpc_tainted_.load();
    res.status = rpc_tainted_.load() ? "unknown_after_timeout" : "request_sent";
    return res;
}

PluginActionResult EuDOFEngine::set_send_level_delta(const TrackKey& track, uint32_t send_slot_index, int32_t delta) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto sends = list_track_sends(track);
    const SendSlotInfo* hit = nullptr;
    for (const auto& s : sends) {
        if (s.slot_index == send_slot_index) { hit = &s; break; }
    }
    if (!hit) {
        res.status = "send_slot_empty";
        return res;
    }
    res.plugin_name = hit->destination;
    auto after = nudge_knob_live(hit->level_handle_id, hit->level_handle_gen, delta, hit->tsil_id);
    if (after.has_value()) {
        res.after_display = !after->display.empty() ? after->display : std::to_string(after->raw_int);
        res.ok = true;
        res.status = "protocol_readback";
    } else {
        res.ok = true;
        res.status = "request_sent";
    }
    return res;
}

std::vector<CommandInfo> EuDOFEngine::list_commands(bool force_refresh) {
    if (dry_run_) {
        return {
            {"Transport/Playback/Play", 9001, 1, 1},
            {"Transport/Playback/Stop", 9002, 1, 1},
            {"Transport/Record/Record", 9003, 1, 1},
            {"Edit/Undo", 9004, 1, 1}
        };
    }

    std::vector<std::pair<uint32_t, uint32_t>> roots;
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        if (all_cmds_loaded_ && !force_refresh) return all_cmds_;
        roots = cmd_roots_;
    }

    if (roots.empty()) {
        auto r02 = rpc_call(wire::build_root_handles_0002(), wire::IFACE_NODE, 0x0002);
        if (r02.has_value()) {
            for (const auto& [hid, gen] : wire::parse_root_handles_0002(r02->payload)) {
                auto r21 = rpc_call(wire::build_get_prop_bag_0021(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0021);
                if (!r21.has_value()) continue;
                auto bag = wire::parse_prop_bag_0021(r21->payload);
                bool is_track = !bag.prop_2c_track_type.empty() ||
                                (!bag.prop_03_guid_or_name.empty() && bag.prop_03_guid_or_name.front() == '{');
                if (!is_track) roots.emplace_back(hid, gen);
            }
        }
    }

    std::vector<CommandInfo> cmds;
    std::set<uint32_t> visited;
    std::function<void(uint32_t, uint32_t, const std::string&, int)> walk;
    walk = [&](uint32_t hid, uint32_t gen, const std::string& prefix, int depth) {
        if (depth > 5 || visited.count(hid) > 0) return;
        visited.insert(hid);
        auto r67 = rpc_call(wire::build_get_children_0067(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0067);
        if (r67.has_value()) {
            auto children = wire::parse_0067_children(r67->payload);
            if (!children.empty()) {
                for (const auto& ch : children) {
                    std::string full = prefix + "/" + ch.name;
                    if (ch.node_type == 0x0E) {
                        walk(ch.handle_id, ch.handle_gen, full, depth + 1);
                    } else {
                        cmds.push_back({full, ch.handle_id, ch.handle_gen, ch.node_type});
                    }
                }
                return;
            }
        }
        auto r2a = rpc_call(wire::build_get_leaves_002a(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x002A);
        if (r2a.has_value()) {
            for (const auto& lf : wire::parse_002a_leaves(r2a->payload)) {
                std::string full = prefix + "/" + lf.name;
                if (lf.node_type == 0x0E) {
                    walk(lf.handle_id, lf.handle_gen, full, depth + 1);
                } else {
                    cmds.push_back({full, lf.handle_id, lf.handle_gen, lf.node_type});
                }
            }
        }
    };

    for (const auto& [hid, gen] : roots) {
        auto r21 = rpc_call(wire::build_get_prop_bag_0021(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0021);
        if (!r21.has_value()) continue;
        auto bag = wire::parse_prop_bag_0021(r21->payload);
        std::string rname = trim_copy(bag.prop_03_guid_or_name);
        if (rname.empty()) rname = "Root";
        walk(hid, gen, rname, 0);
    }

    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        if (!roots.empty()) cmd_roots_ = roots;
        all_cmds_ = cmds;
        all_cmds_loaded_ = !cmds.empty();
    }
    return cmds;
}

PluginActionResult EuDOFEngine::execute_command(const std::string& query) {
    PluginActionResult res;
    std::string low = to_lower_copy(trim_copy(query));
    if (low.empty()) {
        res.status = "empty_query";
        return res;
    }

    auto cmds = list_commands(false);
    std::vector<const CommandInfo*> matches;
    for (const auto& c : cmds) {
        if (to_lower_copy(c.path) == low) matches.push_back(&c);
    }
    if (matches.empty()) {
        std::string suf = "/" + low;
        for (const auto& c : cmds) {
            std::string pl = to_lower_copy(c.path);
            if (pl.size() >= suf.size() && pl.compare(pl.size() - suf.size(), suf.size(), suf) == 0) {
                matches.push_back(&c);
            }
        }
    }
    if (matches.empty()) {
        for (const auto& c : cmds) {
            if (to_lower_copy(c.path).find(low) != std::string::npos) matches.push_back(&c);
        }
    }
    if (matches.empty()) {
        res.status = "command_not_found";
        return res;
    }
    if (matches.size() != 1) {
        res.status = "ambiguous_command";
        return res;
    }

    const auto* hit = matches.front();
    res.plugin_name = hit->path;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto tok = topology_.issue_token(TrackKey{}, hit->handle_id, hit->handle_gen);
    QueuedWriteItem press;
    press.kind = QueueItemKind::GenericWrite;
    press.idempotency = WriteIdempotency::NonIdempotent;
    press.token = tok;
    press.enqueued_mono_ms = platform_->monotonic_ms();
    press.hold_after_ms = 30;
    press.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 1u, 0u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(press));

    QueuedWriteItem rel = press;
    rel.hold_after_ms = 0;
    rel.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 0u, 0u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(rel));

    res.ok = true;
    res.status = "executed";
    return res;
}


}  // namespace opendof::core
