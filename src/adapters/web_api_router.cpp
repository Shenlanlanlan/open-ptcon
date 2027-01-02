#include "adapters/web_ws_adapter.hpp"
#include "common/str_utils.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace opendof::adapters {
namespace {

using common::json_escape;

int parse_slot_idx(const std::string& s) {
    if (s.size() == 1) {
        if (s[0] >= 'a' && s[0] <= 'j') return s[0] - 'a';
        if (s[0] >= 'A' && s[0] <= 'J') return s[0] - 'A';
    }
    try { return std::stoi(s); } catch (...) { return -1; }
}

std::string read_html_file(const std::filesystem::path& p, const std::string& fallback) {
    std::ifstream ifs(p);
    if (!ifs) return fallback;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

}  // namespace

WebWsAdapter::HttpResponse WebWsAdapter::handle_midi_api(
    const std::string& method,
    const std::string& sub,
    const std::map<std::string, std::string>& qparams,
    const std::string& req_body) {
    HttpResponse res;
    if (!midi_mcu_) {
        res.status = "503 Service Unavailable";
        res.body = "{\"ok\":false,\"error\":\"midi_mcu adapter unavailable\"}";
        return res;
    }

    if (sub == "ports") {
        auto os_ports = midi_mcu_->list_os_ports();
        auto attached = midi_mcu_->list_attached_units();
        std::map<std::string, McuAttachedPortInfo> att_map;
        for (const auto& u : attached) att_map[u.port_name] = u;

        std::ostringstream js;
        js << "{\"ok\":true,\"os_port_count\":" << os_ports.size()
           << ",\"attached_count\":" << attached.size()
           << ",\"ports\":[";
        for (size_t i = 0; i < os_ports.size(); ++i) {
            if (i) js << ",";
            const auto& p = os_ports[i];
            auto it = att_map.find(p.name);
            bool is_att = (it != att_map.end());
            js << "{\"name\":\"" << json_escape(p.name) << "\""
               << ",\"is_input\":" << (p.is_input ? "true" : "false")
               << ",\"is_output\":" << (p.is_output ? "true" : "false")
               << ",\"is_virtual\":" << (p.is_virtual ? "true" : "false")
               << ",\"attached\":" << (is_att ? "true" : "false");
            if (is_att) {
                js << ",\"device_id\":\"" << json_escape(it->second.device_id) << "\""
                   << ",\"profile_id\":\"" << json_escape(it->second.profile_id) << "\""
                   << ",\"group_order\":" << it->second.group_order
                   << ",\"is_extender\":" << (it->second.is_extender ? "true" : "false")
                   << ",\"sysex_dev_id\":" << static_cast<int>(it->second.sysex_dev_id);
            }
            js << "}";
        }
        js << "],\"attached_units\":[";
        for (size_t i = 0; i < attached.size(); ++i) {
            if (i) js << ",";
            const auto& u = attached[i];
            js << "{\"port_name\":\"" << json_escape(u.port_name) << "\""
               << ",\"device_id\":\"" << json_escape(u.device_id) << "\""
               << ",\"profile_id\":\"" << json_escape(u.profile_id) << "\""
               << ",\"group_order\":" << u.group_order
               << ",\"is_extender\":" << (u.is_extender ? "true" : "false")
               << ",\"is_virtual\":" << (u.is_virtual ? "true" : "false")
               << ",\"sysex_dev_id\":" << static_cast<int>(u.sysex_dev_id) << "}";
        }
        js << "]}";
        res.body = js.str();
        return res;
    }

    if (sub == "attach" && method == "POST") {
        auto pr = profiles::parse_json(req_body);
        std::string port_name = qparams.count("port_name") ? qparams.at("port_name") : "";
        std::string profile_id = qparams.count("profile_id") ? qparams.at("profile_id") : "generic_mcu";
        int32_t group_order = 0;
        bool is_extender = false;
        bool create_virtual = false;
        if (pr.ok && pr.value.is_object()) {
            if (const auto* v = pr.value.get("port_name"); v && v->is_string()) port_name = v->as_string();
            if (const auto* v = pr.value.get("profile_id"); v && v->is_string()) profile_id = v->as_string();
            if (const auto* v = pr.value.get("group_order"); v && v->is_number()) group_order = static_cast<int32_t>(v->as_int());
            if (const auto* v = pr.value.get("is_extender"); v && (v->is_bool() || v->is_number())) is_extender = v->as_bool();
            if (const auto* v = pr.value.get("create_virtual"); v && (v->is_bool() || v->is_number())) create_virtual = v->as_bool();
        }
        if (port_name.empty()) {
            res.status = "400 Bad Request";
            res.body = "{\"ok\":false,\"error\":\"missing port_name\"}";
            return res;
        }
        bool ok = midi_mcu_->attach_port(port_name, profile_id, group_order, is_extender, create_virtual);
        if (!ok) res.status = "400 Bad Request";
        res.body = std::string("{\"ok\":") + (ok ? "true" : "false") +
                   ",\"port_name\":\"" + json_escape(port_name) +
                   "\",\"profile_id\":\"" + json_escape(profile_id) + "\"}";
        return res;
    }

    if (sub == "detach") {
        std::string port_name = qparams.count("port_name") ? qparams.at("port_name") : "";
        if (port_name.empty() && !req_body.empty()) {
            auto pr = profiles::parse_json(req_body);
            if (pr.ok && pr.value.is_object()) port_name = pr.value.get_string("port_name");
        }
        bool ok = !port_name.empty() && midi_mcu_->detach_port(port_name);
        if (!ok) res.status = "404 Not Found";
        res.body = std::string("{\"ok\":") + (ok ? "true" : "false") +
                   ",\"port_name\":\"" + json_escape(port_name) + "\"}";
        return res;
    }

    if (sub == "resync") {
        std::string port_name = qparams.count("port_name") ? qparams.at("port_name") : "";
        if (port_name.empty() && !req_body.empty()) {
            auto pr = profiles::parse_json(req_body);
            if (pr.ok && pr.value.is_object()) port_name = pr.value.get_string("port_name");
        }
        bool ok = !port_name.empty() && midi_mcu_->resync_port(port_name);
        if (!ok) res.status = "404 Not Found";
        res.body = std::string("{\"ok\":") + (ok ? "true" : "false") +
                   ",\"port_name\":\"" + json_escape(port_name) + "\"}";
        return res;
    }

    if (sub == "rescan") {
        size_t newly = midi_mcu_->reconcile_os_ports();
        size_t total = midi_mcu_->attached_ports().size();
        res.body = "{\"ok\":true,\"newly_attached\":" + std::to_string(newly) +
                   ",\"attached_count\":" + std::to_string(total) + "}";
        return res;
    }

    res.status = "404 Not Found";
    res.body = "{\"ok\":false,\"error\":\"unknown midi endpoint\"}";
    return res;
}

WebWsAdapter::HttpResponse WebWsAdapter::handle_track_api(
    const std::string& rest,
    const std::map<std::string, std::string>& qparams) {
    HttpResponse res;
    size_t s1 = rest.find('/');
    int tidx = -1;
    std::string sub;
    if (s1 != std::string::npos) {
        try { tidx = std::stoi(rest.substr(0, s1)); } catch (...) {}
        sub = rest.substr(s1 + 1);
    }
    auto trks = engine_.tracks();
    if (tidx < 0 || static_cast<size_t>(tidx) >= trks.size()) {
        res.status = "404 Not Found";
        res.body = "{\"ok\":false,\"status\":\"invalid_track_index\"}";
        return res;
    }

    const auto& ts = trks[static_cast<size_t>(tidx)];
    const auto& tk = ts.key;
    auto qget = [&](const std::string& k, const std::string& def = "") -> std::string {
        auto it = qparams.find(k);
        return (it != qparams.end()) ? it->second : def;
    };

    std::ostringstream js;
    if (sub == "auto_mode") {
        if (qparams.count("set")) {
            auto r = engine_.set_automation_mode(tk, qget("set"));
            js << "{\"ok\":" << (r.ok ? "true" : "false")
               << ",\"status\":\"" << json_escape(r.status) << "\""
               << ",\"readback_index\":" << r.readback_index
               << ",\"readback_label\":\"" << json_escape(r.readback_label) << "\"}";
        } else {
            auto m = engine_.read_automation_mode(tk);
            js << "{\"ok\":" << (m.has_value() ? "true" : "false")
               << ",\"mode\":\"" << json_escape(m.value_or("")) << "\"}";
        }
    } else if (sub == "pan") {
        auto params = engine_.get_pan_params(tk);
        js << "{\"track_index\":" << ts.index
           << ",\"track_name\":\"" << json_escape(ts.name) << "\""
           << ",\"channel_format\":\"" << json_escape(ts.channel_format) << "\""
           << ",\"output_routing\":\"" << json_escape(ts.output_routing) << "\""
           << ",\"color_hex\":\"" << json_escape(ts.color_hex) << "\""
           << ",\"has_panner_2d\":" << (ts.p23_map.count(56u) > 0 ? "true" : "false")
           << ",\"count\":" << params.size() << ",\"params\":[";
        for (size_t i = 0; i < params.size(); ++i) {
            if (i) js << ",";
            js << "{\"index\":" << params[i].index
               << ",\"name\":\"" << json_escape(params[i].name) << "\""
               << ",\"display\":\"" << json_escape(params[i].display) << "\""
               << ",\"raw_int\":" << params[i].raw_int
               << ",\"max_val\":" << params[i].max_val
               << ",\"tsil_id\":" << params[i].tsil_id
               << ",\"vt_guid\":\"" << json_escape(params[i].vt_guid) << "\""
               << ",\"choices\":[";
            for (size_t c = 0; c < params[i].choices.size(); ++c) {
                if (c) js << ",";
                js << "\"" << json_escape(params[i].choices[c]) << "\"";
            }
            js << "]}";
        }
        js << "]}";
    } else if (sub == "pan/set") {
        uint32_t raw_v = 0;
        try { raw_v = static_cast<uint32_t>(std::max(0, std::stoi(qget("val", "0")))); } catch (...) {}
        bool allow_sz = (qget("allow_size_zero") == "1");
        auto r = engine_.set_pan_param_value(tk, qget("name"), raw_v, true, allow_sz);
        js << "{\"ok\":" << (r.ok ? "true" : "false")
           << ",\"status\":\"" << json_escape(r.status) << "\""
           << ",\"detail\":\"" << json_escape(r.detail) << "\""
           << ",\"parameter\":\"" << json_escape(r.plugin_name) << "\""
           << ",\"before\":\"" << json_escape(r.before_display) << "\""
           << ",\"after\":\"" << json_escape(r.after_display) << "\"}";
    } else if (sub == "pan/xy") {
        int x = 50, y = 100;
        try { x = std::stoi(qget("x", "50")); } catch (...) {}
        try { y = std::stoi(qget("y", "100")); } catch (...) {}
        std::string ch = qget("ch", "auto");
        bool ok = engine_.set_pan_2d_xy(tk, x, y, true, ch);
        js << "{\"ok\":" << (ok ? "true" : "false") << ",\"x\":" << x << ",\"y\":" << y
           << ",\"ch\":\"" << json_escape(ch) << "\"}";
    } else if (sub == "plugins") {
        auto plugs = engine_.list_track_plugins(tk);
        js << "{\"count\":" << plugs.size() << ",\"plugins\":[";
        for (size_t i = 0; i < plugs.size(); ++i) {
            if (i) js << ",";
            js << "{\"slot_index\":" << plugs[i].slot_index
               << ",\"slot_letter\":\"" << plugs[i].slot_letter << "\""
               << ",\"plugin_name\":\"" << json_escape(plugs[i].plugin_name) << "\""
               << ",\"inactive\":" << (plugs[i].inactive ? "true" : "false")
               << ",\"aax_fourcc\":\"" << json_escape(plugs[i].aax_fourcc) << "\"}";
        }
        js << "]}";
    } else if (sub.rfind("plugin/", 0) == 0) {
        std::string prest = sub.substr(7);
        size_t ps = prest.find('/');
        int slot_i = (ps != std::string::npos) ? parse_slot_idx(prest.substr(0, ps)) : -1;
        std::string pact = (ps != std::string::npos) ? prest.substr(ps + 1) : "";
        if (slot_i < 0 || slot_i > 9) {
            js << "{\"ok\":false,\"status\":\"invalid_slot\"}";
        } else if (pact == "params") {
            auto params = engine_.get_plugin_parameters(tk, static_cast<uint32_t>(slot_i));
            js << "{\"count\":" << params.size() << ",\"params\":[";
            for (size_t i = 0; i < params.size(); ++i) {
                if (i) js << ",";
                js << "{\"index\":" << params[i].index
                   << ",\"name\":\"" << json_escape(params[i].name) << "\""
                   << ",\"display\":\"" << json_escape(params[i].display) << "\""
                   << ",\"tsil_id\":" << params[i].tsil_id << "}";
            }
            js << "]}";
        } else if (pact == "param") {
            int delta = 0;
            try { delta = std::stoi(qget("delta", "0")); } catch (...) {}
            auto r = engine_.set_plugin_param_delta(tk, static_cast<uint32_t>(slot_i), qget("name"), delta);
            js << "{\"ok\":" << (r.ok ? "true" : "false")
               << ",\"status\":\"" << json_escape(r.status) << "\""
               << ",\"parameter\":\"" << json_escape(r.plugin_name) << "\""
               << ",\"before\":\"" << json_escape(r.before_display) << "\""
               << ",\"after\":\"" << json_escape(r.after_display) << "\"}";
        } else if (pact == "bypass") {
            auto r = engine_.toggle_plugin_bypass(tk, static_cast<uint32_t>(slot_i));
            js << "{\"ok\":" << (r.ok ? "true" : "false")
               << ",\"status\":\"" << json_escape(r.status) << "\""
               << ",\"plugin_name\":\"" << json_escape(r.plugin_name) << "\""
               << ",\"detail\":\"" << json_escape(r.detail) << "\""
               << ",\"bypassed_protocol\":"
               << (r.bypassed_protocol.has_value() ? (*r.bypassed_protocol ? "true" : "false") : "null") << "}";
        } else if (pact == "window") {
            bool open = (qget("open", "1") != "0");
            auto r = engine_.set_plugin_window(tk, static_cast<uint32_t>(slot_i), open);
            js << "{\"ok\":" << (r.ok ? "true" : "false")
               << ",\"status\":\"" << json_escape(r.status) << "\""
               << ",\"plugin_name\":\"" << json_escape(r.plugin_name) << "\"}";
        } else if (pact == "catalog") {
            bool mm = (qget("multi_mono") == "1");
            auto c = engine_.list_plugin_catalog(tk, static_cast<uint32_t>(slot_i), qget("cat"), mm);
            js << "{\"branch\":\"" << json_escape(c.branch) << "\",\"matched_category\":\""
               << json_escape(c.matched_category) << "\",\"categories\":[";
            for (size_t i = 0; i < c.categories.size(); ++i) {
                if (i) js << ",";
                js << "\"" << json_escape(c.categories[i]) << "\"";
            }
            js << "],\"plugins\":[";
            for (size_t i = 0; i < c.plugins.size(); ++i) {
                if (i) js << ",";
                js << "\"" << json_escape(c.plugins[i]) << "\"";
            }
            js << "]}";
        } else if (pact == "mount") {
            bool mm = (qget("multi_mono") == "1");
            auto r = engine_.mount_plugin(tk, static_cast<uint32_t>(slot_i), qget("name"), qget("cat"), mm);
            js << "{\"ok\":" << (r.ok ? "true" : "false")
               << ",\"status\":\"" << json_escape(r.status) << "\""
               << ",\"plugin_name\":\"" << json_escape(r.plugin_name) << "\""
               << ",\"category\":\"" << json_escape(r.detail) << "\"}";
        } else {
            js << "{\"ok\":false,\"status\":\"unknown_plugin_action\"}";
        }
    } else if (sub == "sends") {
        auto sends = engine_.list_track_sends(tk);
        js << "{\"count\":" << sends.size() << ",\"sends\":[";
        for (size_t i = 0; i < sends.size(); ++i) {
            if (i) js << ",";
            js << "{\"slot_index\":" << sends[i].slot_index
               << ",\"slot_letter\":\"" << sends[i].slot_letter << "\""
               << ",\"destination\":\"" << json_escape(sends[i].destination) << "\""
               << ",\"label\":\"" << json_escape(sends[i].label) << "\"}";
        }
        js << "]}";
    } else if (sub == "io_options") {
        std::string tgt = qget("target", "output");
        int slot_i = qparams.count("slot") ? std::max(0, parse_slot_idx(qget("slot"))) : 0;
        auto opts = engine_.list_io_assign_options(tk, tgt, static_cast<uint32_t>(slot_i));
        js << "{\"physical\":[";
        for (size_t i = 0; i < opts.physical.size(); ++i) {
            if (i) js << ",";
            js << "\"" << json_escape(opts.physical[i]) << "\"";
        }
        js << "],\"buses\":[";
        for (size_t i = 0; i < opts.buses.size(); ++i) {
            if (i) js << ",";
            js << "\"" << json_escape(opts.buses[i]) << "\"";
        }
        js << "]}";
    } else if (sub == "route") {
        std::string tgt = qget("target", "send");
        int slot_i = qparams.count("slot") ? std::max(0, parse_slot_idx(qget("slot"))) : 0;
        int delta = 1;
        if (qparams.count("delta")) { try { delta = std::stoi(qget("delta")); } catch (...) {} }
        auto r = engine_.assign_io_or_send(tk, tgt, qget("cat"), delta, static_cast<uint32_t>(slot_i));
        js << "{\"ok\":" << (r.ok ? "true" : "false")
           << ",\"status\":\"" << json_escape(r.status) << "\""
           << ",\"category\":\"" << json_escape(r.category) << "\""
           << ",\"after_destination\":\""
           << json_escape(r.after_send.has_value() ? r.after_send->destination : "") << "\"}";
    } else if (sub.rfind("send/", 0) == 0) {
        std::string srest = sub.substr(5);
        size_t ss = srest.find('/');
        int slot_i = (ss != std::string::npos) ? parse_slot_idx(srest.substr(0, ss)) : -1;
        std::string sact = (ss != std::string::npos) ? srest.substr(ss + 1) : "";
        if (slot_i >= 0 && slot_i <= 9 && sact == "level") {
            int delta = 0;
            try { delta = std::stoi(qget("delta", "0")); } catch (...) {}
            auto r = engine_.set_send_level_delta(tk, static_cast<uint32_t>(slot_i), delta);
            js << "{\"ok\":" << (r.ok ? "true" : "false")
               << ",\"status\":\"" << json_escape(r.status) << "\""
               << ",\"destination\":\"" << json_escape(r.plugin_name) << "\""
               << ",\"after\":\"" << json_escape(r.after_display) << "\"}";
        } else {
            js << "{\"ok\":false,\"status\":\"invalid_send_action\"}";
        }
    } else {
        res.status = "404 Not Found";
        js << "{\"ok\":false,\"status\":\"unknown_track_endpoint\"}";
    }
    res.body = js.str();
    return res;
}

WebWsAdapter::HttpResponse WebWsAdapter::route_http_request(
    const std::string& method,
    const std::string& path_part,
    const std::map<std::string, std::string>& qparams,
    const std::string& req_body) {
    HttpResponse res;
    auto qget = [&](const std::string& k, const std::string& def = "") -> std::string {
        auto it = qparams.find(k);
        return (it != qparams.end()) ? it->second : def;
    };

    if (path_part == "/api/info") {
        std::ostringstream js;
        js << "{\"service\":\"open-ptcon\",\"api_version\":1,\"headless\":" << (web_dir_.empty() ? "true" : "false")
           << ",\"native_client_ready\":true,\"ws_path\":\"/ws\",\"control_ws_path\":\"/ws?role=control\""
           << ",\"endpoints\":["
           << "\"/api/v1/info\",\"/api/v1/diagnostics\",\"/api/v1/coexistence\",\"/api/v1/tracks\",\"/api/v1/attention\","
           << "\"/api/v1/devices\",\"/api/v1/device/config\",\"/api/v1/profiles\","
           << "\"/api/v1/profiles/import\",\"/api/v1/profiles/reload\",\"/api/v1/profiles/delete\","
           << "\"/api/v1/midi/ports\",\"/api/v1/midi/attach\",\"/api/v1/midi/detach\","
           << "\"/api/v1/midi/resync\",\"/api/v1/midi/rescan\"]}";
        res.body = js.str();
        return res;
    }

    if (path_part.rfind("/api/midi/", 0) == 0) {
        return handle_midi_api(method, path_part.substr(10), qparams, req_body);
    }

    if (path_part == "/api/coexistence") {
        if (method == "POST") {
            auto pr = profiles::parse_json(req_body);
            if (pr.ok && pr.value.is_object()) {
                std::string m = pr.value.get_string("mode");
                if (!m.empty()) engine_.set_coexistence_mode(core::parse_coexistence_mode(m));
            } else if (qparams.count("mode")) {
                engine_.set_coexistence_mode(core::parse_coexistence_mode(qget("mode")));
            }
            auto st = engine_.coexistence_status();
            broadcast_ws_event({"/bridge/coexistence_changed",
                                {core::coexistence_mode_name(st.mode),
                                 static_cast<int32_t>(st.bank_link_write_suppressed ? 1 : 0)}});
        }
        auto st = engine_.coexistence_status();
        std::ostringstream js;
        js << "{\"ok\":true"
           << ",\"mode\":\"" << core::coexistence_mode_name(st.mode) << "\""
           << ",\"protools_running\":" << (st.protools_running ? "true" : "false")
           << ",\"eucontrol_running\":" << (st.eucontrol_running ? "true" : "false")
           << ",\"mc_client_running\":" << (st.mc_client_running ? "true" : "false")
           << ",\"bank_link_write_suppressed\":" << (st.bank_link_write_suppressed ? "true" : "false")
           << ",\"our_node_id\":" << st.our_node_id
           << ",\"our_mdns_service\":\"" << json_escape(st.our_mdns_service) << "\""
           << ",\"daw_leftmost_track_idx\":" << st.daw_leftmost_track_idx
           << ",\"daw_leftmost_track_name\":\"" << json_escape(st.daw_leftmost_track_name) << "\""
           << ",\"daw_leftmost_raw_pid\":\"" << json_escape(st.daw_leftmost_raw_pid) << "\""
           << ",\"daw_attention_track_idx\":" << st.daw_attention_track_idx
           << ",\"daw_attention_track_name\":\"" << json_escape(st.daw_attention_track_name) << "\""
           << ",\"daw_focus_track_idx\":" << st.daw_focus_track_idx
           << ",\"daw_focus_track_name\":\"" << json_escape(st.daw_focus_track_name) << "\""
           << ",\"recent_node_callbacks\":[";
        for (size_t i = 0; i < st.recent_node_callbacks.size(); ++i) {
            if (i) js << ",";
            js << "\"" << json_escape(st.recent_node_callbacks[i]) << "\"";
        }
        js << "]}";
        res.body = js.str();
        return res;
    }

    if (path_part == "/api/diagnostics") {
        res.body = engine_.diagnostics_json();
        return res;
    }

    if (path_part == "/api/attention") {
        if (method == "POST") {
            auto pr = profiles::parse_json(req_body);
            bool ok = false;
            if (pr.ok && pr.value.is_object()) {
                if (pr.value.get_bool("clear", false)) {
                    ok = engine_.clear_attention_track();
                } else if (const auto* idx_v = pr.value.get("track_index"); idx_v && idx_v->is_number()) {
                    int tidx = static_cast<int>(idx_v->as_int());
                    auto trks = engine_.tracks();
                    if (tidx >= 0 && static_cast<size_t>(tidx) < trks.size()) {
                        ok = engine_.set_attention_track(trks[static_cast<size_t>(tidx)].key);
                    }
                }
            }
            if (!ok) res.status = "400 Bad Request";
            auto st = engine_.coexistence_status();
            res.body = std::string("{\"ok\":") + (ok ? "true" : "false") +
                       ",\"track_index\":" + std::to_string(st.daw_attention_track_idx) +
                       ",\"track_name\":\"" + json_escape(st.daw_attention_track_name) + "\"}";
            return res;
        }
        auto st = engine_.coexistence_status();
        res.body = "{\"ok\":true,\"track_index\":" + std::to_string(st.daw_attention_track_idx) +
                   ",\"track_name\":\"" + json_escape(st.daw_attention_track_name) + "\"}";
        return res;
    }

    if (path_part == "/api/tracks") {
        auto trks = engine_.tracks();
        std::ostringstream js;
        js << "{\"count\":" << trks.size() << ",\"tracks\":[";
        for (size_t i = 0; i < trks.size(); ++i) {
            if (i) js << ",";
            const auto& t = trks[i];
            js << "{\"index\":" << t.index
               << ",\"name\":\"" << json_escape(t.name) << "\""
               << ",\"guid\":\"" << json_escape(t.key.guid) << "\""
               << ",\"fader_norm\":" << t.fader_norm
               << ",\"fader_text\":\"" << json_escape(t.fader_text) << "\""
               << ",\"mute\":" << (t.mute ? "true" : "false")
               << ",\"solo\":" << (t.solo ? "true" : "false")
               << ",\"selected\":" << (t.selected ? "true" : "false")
               << ",\"rec_arm\":" << (t.rec_arm ? "true" : "false")
               << ",\"input_monitor\":" << (t.input_monitor ? "true" : "false")
               << ",\"channel_format\":\"" << json_escape(t.channel_format) << "\""
               << ",\"output_routing\":\"" << json_escape(t.output_routing) << "\""
               << ",\"color_hex\":\"" << json_escape(t.color_hex) << "\""
               << ",\"has_panner_2d\":" << (t.p23_map.count(56u) > 0 ? "true" : "false")
               << ",\"automation_mode\":\"" << json_escape(t.automation_mode) << "\"}";
        }
        js << "]}";
        res.body = js.str();
        return res;
    }

    if (path_part == "/api/commands") {
        bool force = (qget("refresh") == "1");
        auto cmds = engine_.list_commands(force);
        std::string low_f = common::to_lower_copy(qget("q"));
        std::ostringstream js;
        js << "{\"total\":" << cmds.size() << ",\"matches\":[";
        size_t emitted = 0;
        for (const auto& c : cmds) {
            if (!low_f.empty() && common::to_lower_copy(c.path).find(low_f) == std::string::npos) continue;
            if (emitted >= 50 && low_f.empty()) break;
            if (emitted++) js << ",";
            js << "{\"path\":\"" << json_escape(c.path) << "\",\"hid\":" << c.handle_id << "}";
        }
        js << "]}";
        res.body = js.str();
        return res;
    }

    if (path_part == "/api/exec") {
        auto r = engine_.execute_command(qget("q"));
        std::ostringstream js;
        js << "{\"ok\":" << (r.ok ? "true" : "false")
           << ",\"status\":\"" << json_escape(r.status) << "\""
           << ",\"command\":\"" << json_escape(r.plugin_name) << "\"}";
        res.body = js.str();
        return res;
    }

    if (path_part.rfind("/api/track/", 0) == 0) {
        return handle_track_api(path_part.substr(11), qparams);
    }

    if (path_part == "/api/profiles") {
        std::ostringstream js;
        if (!profiles_) {
            js << "{\"count\":0,\"profiles\":[]}";
        } else {
            auto profs = profiles_->list_profiles();
            js << "{\"count\":" << profs.size() << ",\"profiles\":[";
            for (size_t i = 0; i < profs.size(); ++i) {
                if (i) js << ",";
                const auto& p = profs[i];
                js << "{\"id\":\"" << json_escape(p.id) << "\""
                   << ",\"name\":\"" << json_escape(p.name) << "\""
                   << ",\"version\":\"" << json_escape(p.version) << "\""
                   << ",\"author\":\"" << json_escape(p.author) << "\""
                   << ",\"description\":\"" << json_escape(p.description) << "\""
                   << ",\"transport\":\"" << json_escape(p.transport) << "\""
                   << ",\"default_bank_size\":" << p.default_bank_size
                   << ",\"default_meter_fps\":" << p.default_meter_fps
                   << ",\"fallback_default_osc\":" << (p.fallback_default_osc ? "true" : "false")
                   << ",\"builtin\":" << (p.builtin ? "true" : "false")
                   << ",\"route_count\":" << p.routes.size()
                   << ",\"routes\":[";
                for (size_t ri = 0; ri < p.routes.size(); ++ri) {
                    if (ri) js << ",";
                    const auto& rt = p.routes[ri];
                    js << "{\"osc\":\"" << json_escape(rt.osc_pattern) << "\""
                       << ",\"action\":\"" << json_escape(rt.action_name) << "\""
                       << ",\"dir\":\"" << json_escape(rt.dir) << "\"";
                    if (!rt.command.empty()) js << ",\"command\":\"" << json_escape(rt.command) << "\"";
                    js << "}";
                }
                js << "]}";
            }
            js << "]}";
        }
        res.body = js.str();
        return res;
    }

    if (path_part == "/api/profiles/import") {
        if (!profiles_) {
            res.status = "503 Service Unavailable";
            res.body = "{\"ok\":false,\"error\":\"profile registry unavailable\"}";
            return res;
        }
        auto r = profiles_->import_profile_json(req_body, true);
        if (!r.ok) res.status = "400 Bad Request";
        else broadcast_ws_event({"/bridge/profiles_changed", {static_cast<int32_t>(profiles_->list_profiles().size())}});
        std::ostringstream js;
        js << "{\"ok\":" << (r.ok ? "true" : "false")
           << ",\"profile_id\":\"" << json_escape(r.profile_id) << "\""
           << ",\"route_count\":" << r.route_count
           << ",\"error\":\"" << json_escape(r.error) << "\"}";
        res.body = js.str();
        return res;
    }

    if (path_part == "/api/profiles/reload") {
        if (!profiles_) {
            res.body = "{\"ok\":false,\"count\":0}";
            return res;
        }
        size_t cnt = profiles_->reload_from_disk();
        broadcast_ws_event({"/bridge/profiles_changed", {static_cast<int32_t>(cnt)}});
        res.body = "{\"ok\":true,\"count\":" + std::to_string(cnt) + "}";
        return res;
    }

    if (path_part == "/api/profiles/delete") {
        std::string pid = qget("id");
        if (pid.empty() && !req_body.empty()) {
            auto pr = profiles::parse_json(req_body);
            if (pr.ok && pr.value.is_object()) pid = pr.value.get_string("id");
        }
        std::string derr;
        bool ok = profiles_ && profiles_->delete_profile(pid, &derr);
        if (ok && profiles_) {
            broadcast_ws_event({"/bridge/profiles_changed", {static_cast<int32_t>(profiles_->list_profiles().size())}});
        } else {
            res.status = "400 Bad Request";
        }
        res.body = std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"error\":\"" + json_escape(derr) + "\"}";
        return res;
    }

    if (path_part == "/api/devices") {
        auto devs = bridge_.list_devices();
        std::ostringstream js;
        js << "{\"count\":" << devs.size() << ",\"devices\":[";
        for (size_t i = 0; i < devs.size(); ++i) {
            if (i) js << ",";
            const auto& d = devs[i];
            js << "{\"device_id\":\"" << json_escape(d.cfg.device_id) << "\""
               << ",\"profile_id\":\"" << json_escape(d.cfg.profile_id) << "\""
               << ",\"transport\":\"" << json_escape(d.cfg.transport) << "\""
               << ",\"bank_size\":" << d.cfg.bank_size
               << ",\"bank_offset\":" << d.cfg.bank_offset
               << ",\"follow_mode\":\"" << bridge::follow_mode_name(d.cfg.follow_mode) << "\""
               << ",\"bank_group\":\"" << json_escape(d.cfg.bank_group) << "\""
               << ",\"group_order\":" << d.cfg.group_order
               << ",\"s1_track_offset\":" << d.cfg.s1_track_offset
               << ",\"bank_link_pt\":" << (d.cfg.bank_link_pt ? "true" : "false")
               << ",\"meter_min_interval_ms\":" << d.cfg.meter_min_interval_ms
               << ",\"dropped_backpressure\":" << d.dropped_backpressure
               << ",\"active_gestures\":" << d.active_gestures << "}";
        }
        js << "]}";
        res.body = js.str();
        return res;
    }

    if (path_part == "/api/device/config") {
        auto pr = profiles::parse_json(req_body);
        if (!pr.ok || !pr.value.is_object()) {
            res.status = "400 Bad Request";
            res.body = "{\"ok\":false,\"error\":\"invalid JSON body\"}";
            return res;
        }
        std::string dev_id = pr.value.get_string("device_id");
        bridge::DeviceConfigPatch patch;
        if (const auto* v = pr.value.get("profile_id"); v && v->is_string()) {
            std::string pid = v->as_string();
            if (profiles_ && !profiles_->has_profile(pid)) {
                res.status = "400 Bad Request";
                res.body = "{\"ok\":false,\"error\":\"unknown profile_id: " + json_escape(pid) + "\"}";
                return res;
            }
            patch.profile_id = pid;
        }
        if (const auto* v = pr.value.get("follow_mode"); v && v->is_string()) {
            patch.follow_mode = bridge::parse_follow_mode(v->as_string());
        }
        if (const auto* v = pr.value.get("bank_group"); v && v->is_string()) {
            patch.bank_group = v->as_string();
        }
        if (const auto* v = pr.value.get("group_order"); v && v->is_number()) {
            patch.group_order = static_cast<int32_t>(v->as_int());
        }
        if (const auto* v = pr.value.get("s1_track_offset"); v && v->is_number()) {
            patch.s1_track_offset = static_cast<int32_t>(v->as_int());
        }
        if (const auto* v = pr.value.get("bank_size"); v && v->is_number()) {
            patch.bank_size = static_cast<uint32_t>(std::clamp<int64_t>(v->as_int(), 1, 64));
        }
        if (const auto* v = pr.value.get("bank_offset"); v && v->is_number()) {
            patch.bank_offset = static_cast<uint32_t>(std::max<int64_t>(0, v->as_int()));
        }
        if (const auto* v = pr.value.get("bank_link_pt"); v && (v->is_bool() || v->is_number())) {
            patch.bank_link_pt = v->as_bool();
        }
        if (const auto* v = pr.value.get("meter_fps"); v && v->is_number()) {
            int64_t fps = std::clamp<int64_t>(v->as_int(), 0, 120);
            patch.meter_min_interval_ms = fps > 0 ? (1000 / fps) : 0;
        }
        bool ok = bridge_.update_device_config(dev_id, patch);
        if (!ok) {
            res.status = "404 Not Found";
            res.body = "{\"ok\":false,\"error\":\"device not found\"}";
            return res;
        }
        auto cfg = bridge_.get_device_view(dev_id);
        std::ostringstream js;
        js << "{\"ok\":true,\"device\":{\"device_id\":\"" << json_escape(cfg.device_id) << "\""
           << ",\"profile_id\":\"" << json_escape(cfg.profile_id) << "\""
           << ",\"bank_size\":" << cfg.bank_size
           << ",\"bank_offset\":" << cfg.bank_offset
           << ",\"follow_mode\":\"" << bridge::follow_mode_name(cfg.follow_mode) << "\""
           << ",\"bank_group\":\"" << json_escape(cfg.bank_group) << "\""
           << ",\"group_order\":" << cfg.group_order
           << ",\"bank_link_pt\":" << (cfg.bank_link_pt ? "true" : "false") << "}}";
        res.body = js.str();
        return res;
    }

    if (web_dir_.empty()) {
        // Pure Headless Control Plane mode (default target for lightweight native Menu Bar / System Tray clients!)
        res.body = "{\"service\":\"open-ptcon\",\"headless\":true,\"native_client_ready\":true,"
                   "\"api_base\":\"/api/v1\",\"ws\":\"/ws?role=control\"}";
        return res;
    }

    res.content_type = "text/html; charset=utf-8";
    if (path_part == "/devices" || path_part == "/devices.html") {
        res.body = read_html_file(web_dir_ / "devices.html", "<h1>devices.html not found</h1>");
    } else if (path_part == "/panner" || path_part == "/panner.html") {
        res.body = read_html_file(web_dir_ / "panner.html", "<h1>panner.html not found</h1>");
    } else {
        res.body = read_html_file(web_dir_ / "index.html",
                                  "<h1>opendof-bridge running</h1><p>web-test/index.html not found.</p>");
    }
    return res;
}

}  // namespace opendof::adapters
