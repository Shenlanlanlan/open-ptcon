#include "adapters/osc_codec.hpp"
#include "bridge/surface_bridge.hpp"
#include "core/engine.hpp"
#include "platform/platform.hpp"
#include "test_harness.hpp"

#include <vector>

using namespace opendof;

int main() {
    // 1. OSC binary round-trip (float, int, string, 3D pan multi-axis)
    {
        adapters::OscMessage m{"/selected/pan3d/xyz", {0.25f, -0.5f, 0.75f}};
        auto bytes = adapters::encode_osc(m);
        auto dec = adapters::decode_osc(bytes.data(), bytes.size());
        EXPECT_TRUE(dec.has_value());
        EXPECT_EQ(dec->address, "/selected/pan3d/xyz");
        EXPECT_EQ(dec->args.size(), 3u);
        EXPECT_NEAR(std::get<float>(dec->args[0]), 0.25f, 1e-5);
        EXPECT_NEAR(std::get<float>(dec->args[1]), -0.5f, 1e-5);
        EXPECT_NEAR(std::get<float>(dec->args[2]), 0.75f, 1e-5);

        auto act = adapters::osc_to_bridge_action(*dec, "esp32-joy", 77);
        EXPECT_TRUE(act.has_value());
        EXPECT_TRUE(act->param == bridge::ControlParam::Pan3D);
        EXPECT_TRUE(act->target_mode == bridge::TargetMode::SelectedTrack);
        EXPECT_EQ(act->axes.size(), 3u);
    }

    // 2. JSON <-> OSC round-trip used by WebSocket test mixer
    {
        adapters::OscMessage m{"/strip/3/fader", {0.625f}};
        auto j = adapters::osc_to_json(m);
        auto back = adapters::json_to_osc(j);
        EXPECT_TRUE(back.has_value());
        EXPECT_EQ(back->address, "/strip/3/fader");
        EXPECT_NEAR(std::get<float>(back->args[0]), 0.625f, 1e-4);
    }

    // 3. Multi-device SurfaceBridge: phone + web connected simultaneously, anti-echo touch guard,
    //    shared upstream subscription, and non-blocking drop-old-keep-latest backpressure!
    {
        core::EuDOFEngine engine(platform::create_default_platform(), /*dry_run=*/true);
        EXPECT_TRUE(engine.start());
        bridge::SurfaceBridge sb(engine);

        std::vector<bridge::BridgeAction> rx_phone;
        std::vector<bridge::BridgeAction> rx_web;

        sb.register_device({"phone1", 8, 0, 1, bridge::DeviceFollowMode::Independent, "", true},
                           [&](const bridge::BridgeAction& a) { rx_phone.push_back(a); });
        sb.register_device({"web1", 8, 0, 1, bridge::DeviceFollowMode::Independent, "", true},
                           [&](const bridge::BridgeAction& a) { rx_web.push_back(a); });
        sb.flush_egress();
        EXPECT_TRUE(!rx_phone.empty());
        EXPECT_TRUE(!rx_web.empty());
        rx_phone.clear();
        rx_web.clear();

        // Phone holds touch on strip 1 and moves fader 50 times before flushing egress:
        // - phone1 MUST NOT receive echo feedback while holding touch!
        // - web1 receives ONLY the latest fader value (49 old intermediate frames dropped by backpressure)!
        auto t_on = adapters::osc_to_bridge_action({"/strip/1/touch", {int32_t{1}}}, "phone1", 101);
        EXPECT_TRUE(t_on.has_value());
        EXPECT_TRUE(sb.handle_device_action(*t_on));

        for (int i = 1; i <= 50; ++i) {
            float v = static_cast<float>(i) / 50.0f;
            auto f_act = adapters::osc_to_bridge_action({"/strip/1/fader", {v}}, "phone1", 101);
            EXPECT_TRUE(sb.handle_device_action(*f_act));
        }

        sb.flush_egress();
        EXPECT_EQ(rx_phone.size(), 0u);  // Anti-echo touch guard works!
        EXPECT_EQ(rx_web.size(), 1u);    // Coalesced to latest value via drop-old-keep-latest!
        EXPECT_NEAR(rx_web[0].axes[0].value, 1.0f, 1e-4);
        EXPECT_EQ(sb.total_dropped_backpressure(), 49u);

        // Phone releases touch, Web banks to Next (offset 8) -> phone stays at offset 0!
        auto t_off = adapters::osc_to_bridge_action({"/strip/1/touch", {int32_t{0}}}, "phone1", 101);
        EXPECT_TRUE(sb.handle_device_action(*t_off));

        auto bank_next = adapters::osc_to_bridge_action({"/bank/next", {int32_t{1}}}, "web1", 0);
        EXPECT_TRUE(sb.handle_device_action(*bank_next));
        EXPECT_EQ(sb.get_device_view("web1").bank_offset, 8u);
        EXPECT_EQ(sb.get_device_view("phone1").bank_offset, 0u);

        // 3D pan multi-axis gesture accepted on Selected track!
        auto p3d = adapters::osc_to_bridge_action({"/selected/pan3d/xyz", {0.1f, 0.2f, 0.8f}}, "phone1", 202);
        EXPECT_TRUE(p3d.has_value());
        EXPECT_TRUE(sb.handle_device_action(*p3d));
        EXPECT_EQ(engine.metrics().get_counter("pan3d_gestures_accepted"), 1u);

        // Advanced OSC routes: Automation Mode, Global Command, Plugin Bypass/Window/Param, Send Level
        auto am = adapters::osc_to_bridge_action({"/strip/1/auto_mode", {std::string("Touch")}}, "phone1", 0);
        EXPECT_TRUE(am.has_value());
        EXPECT_TRUE(sb.handle_device_action(*am));
        auto trk0 = engine.tracks()[0].key;
        auto am_rb = engine.read_automation_mode(trk0);
        EXPECT_TRUE(am_rb.has_value());
        EXPECT_EQ(*am_rb, "Touch");

        auto cmd = adapters::osc_to_bridge_action({"/cmd/exec", {std::string("Edit/Undo")}}, "phone1", 0);
        EXPECT_TRUE(cmd.has_value());
        EXPECT_TRUE(sb.handle_device_action(*cmd));

        auto pb = adapters::osc_to_bridge_action({"/strip/1/plugin/a/bypass", {int32_t{1}}}, "phone1", 0);
        EXPECT_TRUE(pb.has_value());
        EXPECT_EQ(pb->sub_slot_index, 0u);
        EXPECT_TRUE(sb.handle_device_action(*pb));

        auto pp = adapters::osc_to_bridge_action({"/selected/plugin/b/param", {std::string("Thresh"), int32_t{-4}}}, "phone1", 0);
        EXPECT_TRUE(pp.has_value());
        EXPECT_EQ(pp->sub_slot_index, 1u);
        EXPECT_EQ(pp->int_val, -4);
        EXPECT_TRUE(sb.handle_device_action(*pp));

        auto sl = adapters::osc_to_bridge_action({"/strip/1/send/a/level", {int32_t{5}}}, "phone1", 0);
        EXPECT_TRUE(sl.has_value());
        EXPECT_EQ(sl->sub_slot_index, 0u);
        EXPECT_TRUE(sb.handle_device_action(*sl));

        // Surround / Atmos 7.1.2 Panner: params, XY drag, Size > 0 Divergence guard, and live PanParamNotify!
        auto atmos_trk = engine.tracks()[12].key;  // "Atmos Bed" (7.1.2)
        auto pparams = engine.get_pan_params(atmos_trk);
        EXPECT_TRUE(pparams.size() >= 12u);
        sb.flush_egress();
        rx_web.clear();
        EXPECT_TRUE(engine.set_pan_2d_xy(atmos_trk, 25, 80, true));
        sb.flush_egress();
        EXPECT_TRUE(!rx_web.empty());
        EXPECT_TRUE(rx_web[0].param == bridge::ControlParam::PanParamNotify);

        auto sz_res = engine.set_pan_param_value(atmos_trk, "Size", 40, true, false);
        EXPECT_TRUE(sz_res.ok);
        auto div_blocked = engine.set_pan_param_value(atmos_trk, "Front Divergence", 50, true, false);
        EXPECT_TRUE(!div_blocked.ok);
        EXPECT_EQ(div_blocked.status, "blocked_by_size");
        auto sz_zero = engine.set_pan_param_value(atmos_trk, "Size", 0, true, false);
        EXPECT_TRUE(sz_zero.ok);
        auto div_ok = engine.set_pan_param_value(atmos_trk, "Front Divergence", 50, true, false);
        EXPECT_TRUE(div_ok.ok);

        // Stereo Atmos Object (Track 13): independent Left/Right XY & per-channel Size lock!
        auto st_obj = engine.tracks()[13].key;
        auto st_params = engine.get_pan_params(st_obj);
        EXPECT_EQ(st_params.size(), 30u);
        EXPECT_TRUE(engine.set_pan_2d_xy(st_obj, 20, 75, true, "left"));
        EXPECT_TRUE(engine.set_pan_2d_xy(st_obj, 80, 60, true, "right"));
        EXPECT_TRUE(engine.set_pan_param_value(st_obj, "Left Size", 30, true, false).ok);
        EXPECT_EQ(engine.set_pan_param_value(st_obj, "Left Front Divergence", 40, true, false).status, "blocked_by_size");
        EXPECT_TRUE(engine.set_pan_param_value(st_obj, "Right Front Divergence", 40, true, false).ok);

        engine.stop();
    }

    return opendof::test::report_and_exit("test_bridge_osc");
}
