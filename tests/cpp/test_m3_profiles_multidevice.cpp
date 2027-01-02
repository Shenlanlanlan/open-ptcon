#include "bridge/surface_bridge.hpp"
#include "core/engine.hpp"
#include "platform/platform.hpp"
#include "profiles/mini_json.hpp"
#include "profiles/profile_registry.hpp"
#include "test_harness.hpp"

#include <cmath>
#include <filesystem>

using namespace opendof;

int main() {
    // 1. Mini JSON parser correctness & error handling
    {
        auto ok = profiles::parse_json(R"({"a":1,"b":[true,false,null,"hi\n\"ok\""],"c":{"nested":3.5}})");
        EXPECT_TRUE(ok.ok);
        EXPECT_EQ(ok.value.get_int("a"), 1);
        EXPECT_TRUE(ok.value.get("b")->is_array());
        EXPECT_EQ(ok.value.get("b")->as_array()->size(), 4u);
        EXPECT_EQ((*ok.value.get("b")->as_array())[3].as_string(), "hi\n\"ok\"");
        EXPECT_NEAR(ok.value.get("c")->get_double("nested"), 3.5, 1e-6);

        auto bad = profiles::parse_json(R"({"a": [1, 2,})");
        EXPECT_TRUE(!bad.ok);
    }

    // 2. ProfileRegistry loads built-in & shipped profiles and translates TouchOSC + DIY profiles bidirectionally
    {
        std::filesystem::path repo_profiles = std::filesystem::path(OPENDOF_SOURCE_DIR) / "profiles";
        profiles::ProfileRegistry reg(repo_profiles);
        EXPECT_TRUE(reg.has_profile("default_osc"));
        EXPECT_TRUE(reg.has_profile("touchosc_simple"));
        EXPECT_TRUE(reg.has_profile("diy_atmos_joystick"));

        // Inbound TouchOSC: /1/fader3 0.75 -> BankSlot 2, Fader 0.75
        adapters::OscMessage m1{"/1/fader3", {0.75f}};
        auto a1 = reg.translate_inbound("touchosc_simple", m1, "osc:phone");
        EXPECT_TRUE(a1.has_value());
        EXPECT_TRUE(a1->target_mode == bridge::TargetMode::BankSlot);
        EXPECT_EQ(a1->bank_slot_index, 2u);
        EXPECT_TRUE(a1->param == bridge::ControlParam::Fader);
        EXPECT_NEAR(a1->axes[0].value, 0.75, 1e-4);

        // Inbound TouchOSC Pan (0..1 -> -1..+1): 0.25 -> -0.5
        adapters::OscMessage m2{"/1/rotary2", {0.25f}};
        auto a2 = reg.translate_inbound("touchosc_simple", m2, "osc:phone");
        EXPECT_TRUE(a2.has_value());
        EXPECT_EQ(a2->bank_slot_index, 1u);
        EXPECT_TRUE(a2->param == bridge::ControlParam::Pan);
        EXPECT_NEAR(a2->axes[0].value, -0.5, 1e-4);

        // Inbound TouchOSC GlobalCommand: /1/undo 1 -> Edit/Undo
        adapters::OscMessage m3{"/1/undo", {1.0f}};
        auto a3 = reg.translate_inbound("touchosc_simple", m3, "osc:phone");
        EXPECT_TRUE(a3.has_value());
        EXPECT_TRUE(a3->param == bridge::ControlParam::GlobalCommand);
        EXPECT_EQ(a3->text_val, "Edit/Undo");

        // Outbound TouchOSC Pan + StripName (-0.5 -> 0.25 on /1/rotary2, "Lead Vox" on /1/label2)
        bridge::BridgeAction out_pan;
        out_pan.source = bridge::ActionSource::HostFeedback;
        out_pan.target_mode = bridge::TargetMode::BankSlot;
        out_pan.bank_slot_index = 1;
        out_pan.param = bridge::ControlParam::Pan;
        out_pan.axes.push_back({"v", -0.5f, true});
        out_pan.text_val = "Lead Vox";
        auto oms = reg.translate_outbound("touchosc_simple", out_pan);
        EXPECT_EQ(oms.size(), 2u);
        EXPECT_EQ(oms[0].address, "/1/rotary2");
        EXPECT_NEAR(std::get<float>(oms[0].args[0]), 0.25, 1e-4);
        EXPECT_EQ(oms[1].address, "/1/label2");
        EXPECT_EQ(std::get<std::string>(oms[1].args[0]), "Lead Vox");

        // Inbound DIY Atmos 3D Joystick
        adapters::OscMessage joy{"/diy/joy/xyz", {0.5f, -0.25f, 0.8f}};
        auto ajoy = reg.translate_inbound("diy_atmos_joystick", joy, "osc:esp32");
        EXPECT_TRUE(ajoy.has_value());
        EXPECT_TRUE(ajoy->target_mode == bridge::TargetMode::SelectedTrack);
        EXPECT_TRUE(ajoy->param == bridge::ControlParam::Pan3D);
        EXPECT_NEAR(ajoy->axes[0].value, 0.5, 1e-4);
        EXPECT_NEAR(ajoy->axes[1].value, -0.25, 1e-4);
        EXPECT_NEAR(ajoy->axes[2].value, 0.8, 1e-4);
    }

    // 3. Hot plugin-style JSON import, path-traversal rejection, custom invert/scale, & delete
    {
        auto tmp_dir = std::filesystem::temp_directory_path() / "opendof_test_profiles_m3";
        std::filesystem::remove_all(tmp_dir);
        profiles::ProfileRegistry reg(tmp_dir);

        // Security: reject path traversal ID & wrong api_version
        auto bad_id = reg.import_profile_json(R"({"api_version":1,"id":"../evil","name":"Bad","routes":[{"osc":"/a","action":"Mute"}]})");
        EXPECT_TRUE(!bad_id.ok);
        auto bad_ver = reg.import_profile_json(R"({"api_version":99,"id":"good_id","name":"BadVer","routes":[{"osc":"/a","action":"Mute"}]})");
        EXPECT_TRUE(!bad_ver.ok);

        // Valid single-file DIY profile with 0-based {n0}, 0..100 scale, and invert=true
        auto good = reg.import_profile_json(R"({
            "api_version": 1,
            "id": "custom_diy_box",
            "name": "Custom DIY Box",
            "routes": [
                {"osc": "/ch{n0}/vol", "action": "Fader", "dir": "both", "scale_min": 0, "scale_max": 100, "invert": true}
            ]
        })", true);
        EXPECT_TRUE(good.ok);
        EXPECT_EQ(good.profile_id, "custom_diy_box");
        EXPECT_TRUE(std::filesystem::exists(tmp_dir / "custom_diy_box" / "manifest.json"));
        EXPECT_TRUE(std::filesystem::exists(tmp_dir / "custom_diy_box" / "mapping.json"));

        adapters::OscMessage m{"/ch2/vol", {25.0f}};  // 25/100 inverted -> 0.75 on slot 2
        auto act = reg.translate_inbound("custom_diy_box", m, "osc:diy");
        EXPECT_TRUE(act.has_value());
        EXPECT_EQ(act->bank_slot_index, 2u);
        EXPECT_NEAR(act->axes[0].value, 0.75, 1e-4);

        std::string derr;
        EXPECT_TRUE(!reg.delete_profile("default_osc", &derr));  // Built-in protected!
        EXPECT_TRUE(reg.delete_profile("custom_diy_box", &derr));
        EXPECT_TRUE(!reg.has_profile("custom_diy_box"));
        std::filesystem::remove_all(tmp_dir);
    }

    // 4. Multi-device cooperation modes: Independent, LinkedBank (连体并机), Mirror (镜像同页), FollowSelected
    {
        core::EuDOFEngine eng(platform::create_default_platform(), true);
        eng.start();
        bridge::SurfaceBridge sb(eng);

        bridge::DeviceViewConfig a_cfg;
        a_cfg.device_id = "unit_left";
        a_cfg.bank_size = 4;
        a_cfg.follow_mode = bridge::DeviceFollowMode::LinkedBank;
        a_cfg.bank_group = "desk";
        a_cfg.group_order = 0;

        bridge::DeviceViewConfig b_cfg;
        b_cfg.device_id = "unit_right";
        b_cfg.bank_size = 4;
        b_cfg.follow_mode = bridge::DeviceFollowMode::LinkedBank;
        b_cfg.bank_group = "desk";
        b_cfg.group_order = 1;

        sb.register_device(a_cfg, [](const bridge::BridgeAction&) {});
        sb.register_device(b_cfg, [](const bridge::BridgeAction&) {});

        // LinkedBank auto-packs: unit_left = 0..3, unit_right = 4..7!
        EXPECT_EQ(sb.get_device_view("unit_left").bank_offset, 0u);
        EXPECT_EQ(sb.get_device_view("unit_right").bank_offset, 4u);

        // Press BankNext on unit_right -> combined 8-wide console shifts to 8..11 & 12..15!
        bridge::BridgeAction next_act;
        next_act.device_id = "unit_right";
        next_act.source = bridge::ActionSource::DeviceInput;
        next_act.param = bridge::ControlParam::BankNext;
        EXPECT_TRUE(sb.handle_device_action(next_act));
        EXPECT_EQ(sb.get_device_view("unit_left").bank_offset, 8u);
        EXPECT_EQ(sb.get_device_view("unit_right").bank_offset, 12u);

        // Press BankPrev on unit_left -> shifts both back to 0..3 & 4..7!
        bridge::BridgeAction prev_act;
        prev_act.device_id = "unit_left";
        prev_act.source = bridge::ActionSource::DeviceInput;
        prev_act.param = bridge::ControlParam::BankPrev;
        EXPECT_TRUE(sb.handle_device_action(prev_act));
        EXPECT_EQ(sb.get_device_view("unit_left").bank_offset, 0u);
        EXPECT_EQ(sb.get_device_view("unit_right").bank_offset, 4u);

        // Nudge +1 on LinkedBank group -> shifts whole linked pair by +1 (1..4 & 5..8)!
        bridge::BridgeAction nudge_r;
        nudge_r.device_id = "unit_right";
        nudge_r.source = bridge::ActionSource::DeviceInput;
        nudge_r.param = bridge::ControlParam::NudgeNext;
        EXPECT_TRUE(sb.handle_device_action(nudge_r));
        EXPECT_EQ(sb.get_device_view("unit_left").bank_offset, 1u);
        EXPECT_EQ(sb.get_device_view("unit_right").bank_offset, 5u);

        bridge::BridgeAction nudge_l;
        nudge_l.device_id = "unit_left";
        nudge_l.source = bridge::ActionSource::DeviceInput;
        nudge_l.param = bridge::ControlParam::NudgePrev;
        EXPECT_TRUE(sb.handle_device_action(nudge_l));
        EXPECT_EQ(sb.get_device_view("unit_left").bank_offset, 0u);
        EXPECT_EQ(sb.get_device_view("unit_right").bank_offset, 4u);

        // Switch both to Mirror mode -> both share identical offset!
        bridge::DeviceConfigPatch p_mir;
        p_mir.follow_mode = bridge::DeviceFollowMode::Mirror;
        p_mir.bank_group = "stage";
        EXPECT_TRUE(sb.update_device_config("unit_left", p_mir));
        EXPECT_TRUE(sb.update_device_config("unit_right", p_mir));
        EXPECT_EQ(sb.get_device_view("unit_left").bank_offset, 0u);
        EXPECT_EQ(sb.get_device_view("unit_right").bank_offset, 0u);

        bridge::BridgeAction mir_next;
        mir_next.device_id = "unit_left";
        mir_next.source = bridge::ActionSource::DeviceInput;
        mir_next.param = bridge::ControlParam::BankNext;
        EXPECT_TRUE(sb.handle_device_action(mir_next));
        EXPECT_EQ(sb.get_device_view("unit_left").bank_offset, 4u);
        EXPECT_EQ(sb.get_device_view("unit_right").bank_offset, 4u);

        // FollowSelected mode: device C follows selected track #10 (index 9 -> offset 8 for bank_size=4)
        bridge::DeviceViewConfig c_cfg;
        c_cfg.device_id = "focus_strip";
        c_cfg.bank_size = 4;
        c_cfg.follow_mode = bridge::DeviceFollowMode::FollowSelected;
        sb.register_device(c_cfg, [](const bridge::BridgeAction&) {});
        EXPECT_EQ(sb.get_device_view("focus_strip").bank_offset, 0u);

        auto tracks = eng.tracks();
        EXPECT_TRUE(tracks.size() >= 12);
        bridge::BridgeAction sel10;
        sel10.device_id = "unit_left";
        sel10.source = bridge::ActionSource::DeviceInput;
        sel10.target_mode = bridge::TargetMode::LockedTrack;
        sel10.locked_track = tracks[9].key;
        sel10.param = bridge::ControlParam::Select;
        sel10.bool_val = true;
        EXPECT_TRUE(sb.handle_device_action(sel10));
        EXPECT_EQ(sb.get_device_view("focus_strip").bank_offset, 8u);

        EXPECT_EQ(sb.list_devices().size(), 3u);

        // Persistent saved config across disconnect/reconnect of a named console (e.g. web:mixer-1)
        bridge::DeviceConfigPatch persist_patch;
        persist_patch.profile_id = "touchosc_simple";
        persist_patch.follow_mode = bridge::DeviceFollowMode::Mirror;
        persist_patch.bank_group = "studio_a";
        persist_patch.bank_offset = 8;
        EXPECT_TRUE(sb.update_device_config("focus_strip", persist_patch));
        sb.unregister_device("focus_strip");
        sb.register_device(c_cfg, [](const bridge::BridgeAction&) {});
        auto restored = sb.get_device_view("focus_strip");
        EXPECT_EQ(restored.profile_id, "touchosc_simple");
        EXPECT_TRUE(restored.follow_mode == bridge::DeviceFollowMode::Mirror);
        EXPECT_EQ(restored.bank_group, "studio_a");
        EXPECT_EQ(restored.bank_offset, 8u);

        // LinkS1 mode: when PT/S1 leftmost bank moves to index 2, a console with s1_track_offset=+8 auto-moves to 10!
        bridge::DeviceConfigPatch s1_patch;
        s1_patch.follow_mode = bridge::DeviceFollowMode::LinkS1;
        s1_patch.s1_track_offset = 8;
        EXPECT_TRUE(sb.update_device_config("focus_strip", s1_patch));
        core::HostFeedbackEvent s1_ev;
        s1_ev.kind = core::HostFeedbackEvent::Kind::DawLeftmostBankChanged;
        s1_ev.track = tracks[2].key;
        s1_ev.track_index = 2;
        s1_ev.display_text = tracks[2].name;
        sb.on_host_feedback(s1_ev);
        EXPECT_EQ(sb.get_device_view("focus_strip").bank_offset, 10u);

        // 5. M4 Coexistence mode switching (Auto / Standalone / CoexistPassive / CoexistLinkS1)
        EXPECT_TRUE(eng.coexistence_status().mode == core::CoexistenceMode::Auto);
        eng.set_coexistence_mode(core::CoexistenceMode::CoexistPassive);
        EXPECT_TRUE(eng.coexistence_status().mode == core::CoexistenceMode::CoexistPassive);
        EXPECT_TRUE(eng.coexistence_status().bank_link_write_suppressed);
        eng.set_coexistence_mode(core::CoexistenceMode::Standalone);
        EXPECT_TRUE(eng.coexistence_status().mode == core::CoexistenceMode::Standalone);
        EXPECT_TRUE(!eng.coexistence_status().bank_link_write_suppressed);
        eng.stop();
    }

    return opendof::test::report_and_exit("test_m3_profiles_multidevice");
}
