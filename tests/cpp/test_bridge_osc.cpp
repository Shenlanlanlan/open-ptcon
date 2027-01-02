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

        // 5. Core completeness tests: InputMonitor, SetValue vs Toggle switch, AttentionTrack (0x4D),
        //    0x007D live track color callback, 0x008C transport clock -> Play LED, & P1-3 latency metrics!
        {
            bridge::SurfaceBridge sb(engine);
            std::vector<bridge::BridgeAction> dev_rx;
            bridge::DeviceViewConfig cfg;
            cfg.device_id = "dev_core_full";
            cfg.bank_size = 8;
            sb.register_device(cfg, [&](const bridge::BridgeAction& a) { dev_rx.push_back(a); });
            sb.flush_egress();
            dev_rx.clear();

            // 5a. Input Monitor OSC -> Bridge -> Engine -> HostFeedback
            auto im_act = adapters::osc_to_bridge_action({"/strip/1/input_mon", {1}}, "dev_core_full");
            EXPECT_TRUE(im_act.has_value());
            EXPECT_TRUE(sb.handle_device_action(*im_act));
            EXPECT_TRUE(engine.tracks()[0].input_monitor);
            sb.flush_egress();
            bool saw_im_fb = false;
            for (const auto& a : dev_rx) {
                if (a.param == bridge::ControlParam::InputMonitor && a.bool_val) saw_im_fb = true;
            }
            EXPECT_TRUE(saw_im_fb);

            // 5b. Explicit SetValue(mute=false) when already false must NOT invert switch!
            EXPECT_TRUE(!engine.tracks()[0].mute);
            auto m_off = adapters::osc_to_bridge_action({"/strip/1/mute", {0}}, "dev_core_full");
            EXPECT_TRUE(sb.handle_device_action(*m_off));
            EXPECT_TRUE(!engine.tracks()[0].mute);
            auto m_on = adapters::osc_to_bridge_action({"/strip/1/mute", {1}}, "dev_core_full");
            EXPECT_TRUE(sb.handle_device_action(*m_on));
            EXPECT_TRUE(engine.tracks()[0].mute);

            // 5c. AttentionTrack (0x4D) write + TargetMode::AttentionTrack resolution
            auto att_act = adapters::osc_to_bridge_action({"/strip/3/attention", {1}}, "dev_core_full");
            EXPECT_TRUE(att_act.has_value());
            EXPECT_TRUE(sb.handle_device_action(*att_act));
            EXPECT_EQ(engine.coexistence_status().daw_attention_track_idx, 2);

            bridge::BridgeAction att_solo;
            att_solo.device_id = "dev_core_full";
            att_solo.source = bridge::ActionSource::DeviceInput;
            att_solo.op_kind = bridge::ActionOpKind::SetValue;
            att_solo.target_mode = bridge::TargetMode::AttentionTrack;
            att_solo.param = bridge::ControlParam::Solo;
            att_solo.bool_val = true;
            EXPECT_TRUE(sb.handle_device_action(att_solo));
            EXPECT_TRUE(engine.tracks()[2].solo);  // Track #3 (index 2) soloed via AttentionTrack!

            // 5d. Inbound 0x007D live track color callback parser + 0x008C transport clock tick -> Play LED!
            std::vector<uint8_t> cpay(116, 0);
            auto put_be = [&](size_t w, uint32_t v) {
                cpay[w * 4 + 0] = static_cast<uint8_t>((v >> 24) & 0xFF);
                cpay[w * 4 + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
                cpay[w * 4 + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
                cpay[w * 4 + 3] = static_cast<uint8_t>(v & 0xFF);
            };
            put_be(1, 100);
            put_be(15, 0x2D);
            put_be(16, 0xFF112233u);
            put_be(17, engine.tracks()[0].key.handle_id);
            auto parsed_c = core::wire::parse_color_007d(cpay);
            EXPECT_TRUE(parsed_c.has_value());
            EXPECT_EQ(core::wire::argb_to_hex_color(parsed_c->argb), "#112233");

            dev_rx.clear();
            core::wire::DofFrame clk1{core::wire::OBJ_ENGINE, core::wire::IFACE_ENGINE, 0, 0x008C, 3, {0,0,0,0,0,0,0,10}};
            core::wire::DofFrame clk2{core::wire::OBJ_ENGINE, core::wire::IFACE_ENGINE, 0, 0x008C, 3, {0,0,0,0,0,0,0,20}};
            engine.handle_inbound_callback_frame(clk1, [](const std::vector<uint8_t>&) { return true; });
            engine.handle_inbound_callback_frame(clk2, [](const std::vector<uint8_t>&) { return true; });
            sb.flush_egress();
            bool saw_play_on = false;
            for (const auto& a : dev_rx) {
                if (a.param == bridge::ControlParam::TransportPlay && a.bool_val) saw_play_on = true;
            }
            EXPECT_TRUE(saw_play_on);

            // 5e. P1-3 latency metrics present in diagnostics_json()
            std::string dj = engine.diagnostics_json();
            EXPECT_TRUE(dj.find("\"action_to_host_confirm_ms\"") != std::string::npos);
            EXPECT_TRUE(dj.find("\"host_auto_to_device_rx_ms\"") != std::string::npos);
            EXPECT_TRUE(engine.metrics().compute_latency_stats("host_auto_to_device_rx_ms").count >= 1u);

            // 5f. Reconnect auto-reacquire strip & meter regression guard:
            // After HostState drops out of READY and TracksUpdated arrives with identical TrackKeys,
            // SurfaceBridge MUST clear cached current_strip_tracks and re-acquire all visible strips!
            using namespace opendof::core;
            using namespace opendof::bridge;
            struct CountingCoreMock : public ICoreEngine {
                std::vector<TrackSnapshot> trks;
                IdentitySnapshot id;
                HostState st{HostState::Ready};
                size_t acquire_calls{0};
                size_t release_calls{0};
                void set_feedback_callback(FeedbackCb) override {}
                HostState host_state() const override { return st; }
                IdentitySnapshot identity() const override { return id; }
                std::vector<TrackSnapshot> tracks() const override { return trks; }
                std::string session_name() const override { return "Mock"; }
                bool acquire_strip(const TrackKey&, const std::string&) override { acquire_calls++; return true; }
                bool release_strip(const TrackKey&, const std::string&) override { release_calls++; return true; }
                void notify_bank_leftmost(const TrackKey&, uint32_t) override {}
                bool begin_fader_touch(const std::string&, uint64_t, const TrackKey&, bool) override { return true; }
                bool set_fader_norm(const std::string&, uint64_t, const TrackKey&, float) override { return true; }
                bool end_fader_touch(const std::string&, uint64_t, const TrackKey&) override { return true; }
                bool set_pan_norm(const std::string&, uint64_t, const TrackKey&, float) override { return true; }
                bool set_pan_3d(const std::string&, uint64_t, const TrackKey&, float, float, float) override { return true; }
                bool set_track_switch(const std::string&, const TrackKey&, const std::string&, bool, bool) override { return true; }
                bool set_transport(const std::string&, const std::string&, bool) override { return true; }
                void on_device_disconnected(const std::string&) override {}
                void tick_timeouts(int64_t) override {}
                std::string diagnostics_json() const override { return "{}"; }
            } mock_core;
            mock_core.id.conn_epoch = 1;
            for (uint32_t i = 0; i < 8; ++i) {
                TrackSnapshot ts;
                ts.index = i;
                ts.key = {1000u + i, 1u, "{G-" + std::to_string(i) + "}"};
                ts.name = "Trk " + std::to_string(i + 1);
                mock_core.trks.push_back(ts);
            }
            SurfaceBridge b_rec(mock_core);
            DeviceViewConfig vcfg;
            vcfg.device_id = "uf8-rec-test";
            vcfg.bank_size = 8;
            b_rec.register_device(vcfg, [](const BridgeAction&) { return true; });
            EXPECT_EQ(mock_core.acquire_calls, 8u);

            // Simulate disconnect + reconnect to SAME TrackKeys with conn_epoch 1 -> 2!
            HostFeedbackEvent ev_down;
            ev_down.kind = HostFeedbackEvent::Kind::HostStateChanged;
            ev_down.host_state = HostState::SessionLoadingOrReconnecting;
            b_rec.on_host_feedback(ev_down);

            mock_core.id.conn_epoch = 2;
            HostFeedbackEvent ev_up;
            ev_up.kind = HostFeedbackEvent::Kind::TracksUpdated;
            b_rec.on_host_feedback(ev_up);
            EXPECT_EQ(mock_core.acquire_calls, 16u);  // All 8 strips freshly re-acquired!
        }

        engine.stop();
    }

    return opendof::test::report_and_exit("test_bridge_osc");
}
