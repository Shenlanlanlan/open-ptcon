#include "adapters/mcu_codec.hpp"
#include "adapters/midi_mcu_adapter.hpp"
#include "bridge/surface_bridge.hpp"
#include "core/engine.hpp"
#include "platform/midi_port.hpp"
#include "platform/platform.hpp"
#include "profiles/profile_registry.hpp"
#include "test_harness.hpp"

#include <cmath>
#include <filesystem>
#include <map>
#include <mutex>
#include <vector>

using namespace opendof;

namespace {

struct SentMidiPacket {
    std::string port;
    std::vector<uint8_t> bytes;
};

class MockMidiBackend final : public platform::IMidiBackend {
public:
    void add_mock_os_port(const std::string& name) {
        std::lock_guard<std::mutex> lk(mu_);
        os_ports_.push_back({name, true, true, false});
    }

    void remove_mock_os_port(const std::string& name) {
        std::lock_guard<std::mutex> lk(mu_);
        os_ports_.erase(
            std::remove_if(os_ports_.begin(), os_ports_.end(),
                           [&](const platform::MidiPortInfo& p) { return p.name == name; }),
            os_ports_.end());
    }

    void fire_topology_changed() {
        TopologyChangedCb cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = on_topo_;
        }
        if (cb) cb();
    }

    bool start(MidiBytesCb on_rx, TopologyChangedCb on_topology_changed) override {
        std::lock_guard<std::mutex> lk(mu_);
        on_rx_ = std::move(on_rx);
        on_topo_ = std::move(on_topology_changed);
        return true;
    }
    void stop() override {}

    std::vector<platform::MidiPortInfo> list_ports() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return os_ports_;
    }

    bool open_port_pair(const std::string& port_name) override {
        std::lock_guard<std::mutex> lk(mu_);
        opened_.insert(port_name);
        return true;
    }

    void close_port_pair(const std::string& port_name) override {
        std::lock_guard<std::mutex> lk(mu_);
        opened_.erase(port_name);
    }

    bool create_virtual_port(const std::string& port_name) override {
        std::lock_guard<std::mutex> lk(mu_);
        opened_.insert(port_name);
        os_ports_.push_back({port_name, true, true, true});
        return true;
    }

    bool send_bytes(const std::string& port_name, const uint8_t* data, size_t len) override {
        std::lock_guard<std::mutex> lk(mu_);
        sent_.push_back({port_name, std::vector<uint8_t>(data, data + len)});
        return true;
    }

    void inject_rx(const std::string& port_name, const std::vector<uint8_t>& bytes) {
        MidiBytesCb cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = on_rx_;
        }
        if (cb) cb(port_name, bytes.data(), bytes.size());
    }

    std::vector<SentMidiPacket> take_sent() {
        std::lock_guard<std::mutex> lk(mu_);
        auto out = std::move(sent_);
        sent_.clear();
        return out;
    }

private:
    mutable std::mutex mu_;
    std::vector<platform::MidiPortInfo> os_ports_;
    std::set<std::string> opened_;
    MidiBytesCb on_rx_;
    TopologyChangedCb on_topo_;
    std::vector<SentMidiPacket> sent_;
};

}  // namespace

int main() {
    using namespace adapters::mcu;

    // 1. Lossless 14-bit Pitch Bend <-> Pro Tools 10-bit (0..1023) fader round-trip across ALL 1,024 steps!
    {
        for (int idx = 0; idx <= 1023; ++idx) {
            float norm = static_cast<float>(idx) / 1023.0f;
            auto [lsb, msb] = norm_to_pitch_bend(norm);
            float rt_norm = pitch_bend_to_norm(lsb, msb);
            int rt_idx = static_cast<int>(std::lround(rt_norm * 1023.0f));
            EXPECT_EQ(rt_idx, idx);
        }
        // Check 0.0 dB unity point (767/1023 ~= 0.7498 -> ~12283/16383)
        auto [lsb0, msb0] = norm_to_pitch_bend(767.0f / 1023.0f);
        EXPECT_NEAR(pitch_bend_to_norm(lsb0, msb0), 767.0f / 1023.0f, 1e-4);
    }

    // 2. V-Pot delta, LED ring, UTF-8 ASCII LCD sanitizer, full 56-byte row SysEx, 0x72 color, & 0x01->0x02 handshake
    {
        EXPECT_EQ(decode_vpot_delta(0x01), 1);
        EXPECT_EQ(decode_vpot_delta(0x05), 5);
        EXPECT_EQ(decode_vpot_delta(0x41), -1);
        EXPECT_EQ(decode_vpot_delta(0x44), -4);

        EXPECT_EQ(encode_vpot_led_ring(0.5f, VPotRingMode::BoostCut, true), static_cast<uint8_t>(0x40 | 0x10 | 6));
        EXPECT_EQ(format_mcu_cell_7("人声主唱", "T1"), "T1     ");
        EXPECT_EQ(format_mcu_cell_7("Lead Vocal", "T4"), "Lead Vo");

        std::array<std::string, 8> cells = {"Kick", "Snare", "Bass", "Vox", "BGV L", "BGV R", "Piano", "Synth"};
        auto syx = build_lcd_row_sysex(SYSEX_DEV_MCU, 0, cells);
        EXPECT_EQ(syx.size(), 64u);
        EXPECT_EQ(syx[0], 0xF0u);
        EXPECT_EQ(syx[4], SYSEX_DEV_MCU);
        EXPECT_EQ(syx[5], 0x12u);
        EXPECT_EQ(syx[6], 0x00u);
        EXPECT_EQ(syx[63], 0xF7u);

        EXPECT_EQ(hex_color_to_mcu8("#e05252"), 1u);  // Red
        EXPECT_EQ(hex_color_to_mcu8("#3ddc84"), 2u);  // Green
        EXPECT_EQ(hex_color_to_mcu8("#38bdf8"), 6u);  // Cyan

        // Logic Control 0x01 challenge -> 0x02 reply
        std::vector<uint8_t> chal = {
            0xF0, 0x00, 0x00, 0x66, 0x14, 0x01,
            'A', 'B', 'C', 'D', 'E', 'F', 'G',
            0x12, 0x34, 0x56, 0x20, 0xF7
        };
        auto rep = maybe_build_challenge_reply(chal.data(), chal.size());
        EXPECT_TRUE(rep.has_value());
        EXPECT_EQ(rep->size(), 18u);
        EXPECT_EQ((*rep)[5], 0x02u);

        // Incremental MIDI stream parser (running status + chunked SysEx)
        MidiStreamParser p;
        auto m1 = p.feed(chal.data(), 8);
        EXPECT_EQ(m1.size(), 0u);
        auto m2 = p.feed(chal.data() + 8, chal.size() - 8);
        EXPECT_EQ(m2.size(), 1u);
        EXPECT_TRUE(m2[0].is_sysex);
        EXPECT_EQ(m2[0].sysex.size(), 18u);
    }

    // 3. End-to-End SSL UF8 auto-discovery (Layer 1 only: Ports 1..2, skipping Layer 2 Ports 5..6!),
    //    LinkedBank 2-unit cascading, bidirectional Fader/Touch/Mute/Nudge/Bank/LCD/Meters/SoftKeys!
    {
        std::filesystem::path repo_profiles = std::filesystem::path(OPENDOF_SOURCE_DIR) / "profiles";
        profiles::ProfileRegistry reg(repo_profiles);
        EXPECT_TRUE(reg.has_profile("ssl_uf8_mcu"));
        EXPECT_TRUE(reg.has_profile("xtouch_mcu"));
        EXPECT_TRUE(reg.has_profile("generic_mcu"));

        core::EuDOFEngine eng(platform::create_default_platform(), true);
        eng.start();
        bridge::SurfaceBridge sb(eng);

        auto mock_ptr = std::make_unique<MockMidiBackend>();
        auto* mock = mock_ptr.get();
        mock->add_mock_os_port("SSL V-MIDI Port 1");
        mock->add_mock_os_port("SSL V-MIDI Port 2");
        mock->add_mock_os_port("SSL V-MIDI Port 5");  // Layer 2 — must NOT auto-attach!
        mock->add_mock_os_port("SSL V-MIDI Port 6");  // Layer 2 — must NOT auto-attach!

        adapters::MidiMcuAdapter adapter(sb, reg, std::move(mock_ptr));
        EXPECT_TRUE(adapter.start(true));

        auto attached = adapter.attached_ports();
        EXPECT_EQ(attached.size(), 2u);
        EXPECT_EQ(sb.get_device_view("mcu:SSL V-MIDI Port 1").bank_offset, 0u);
        EXPECT_EQ(sb.get_device_view("mcu:SSL V-MIDI Port 2").bank_offset, 8u);

        sb.flush_egress();
        auto init_pkts = mock->take_sent();
        bool saw_lcd_main_14 = false;
        bool saw_lcd_ext_15 = false;
        bool saw_color_72 = false;
        for (const auto& pkt : init_pkts) {
            if (pkt.bytes.size() == 64 && pkt.bytes[0] == 0xF0 && pkt.bytes[5] == 0x12 && pkt.bytes[6] == 0x00) {
                std::string row(pkt.bytes.begin() + 7, pkt.bytes.begin() + 63);
                if (pkt.port == "SSL V-MIDI Port 1" && pkt.bytes[4] == SYSEX_DEV_MCU && row.find("Kick") != std::string::npos) {
                    saw_lcd_main_14 = true;
                }
                if (pkt.port == "SSL V-MIDI Port 2" && pkt.bytes[4] == SYSEX_DEV_MCU_XT && row.find("FX Verb") != std::string::npos) {
                    saw_lcd_ext_15 = true;
                }
            }
            if (pkt.bytes.size() == 15 && pkt.bytes[0] == 0xF0 && pkt.bytes[5] == 0x72) {
                saw_color_72 = true;
            }
        }
        EXPECT_TRUE(saw_lcd_main_14);
        EXPECT_TRUE(saw_lcd_ext_15);
        EXPECT_TRUE(!saw_color_72);  // SSL UF8 must NOT receive 0x72 color SysEx!

        // Touch Strip 1 + move 14-bit fader to 75% (0x3000 -> lsb=0x00, msb=0x60)
        mock->inject_rx("SSL V-MIDI Port 1", {0x90, NOTE_TOUCH_BASE, 0x7F});
        mock->inject_rx("SSL V-MIDI Port 1", {0xE0, 0x00, 0x60});
        adapter.flush_inbound_queue();
        EXPECT_NEAR(eng.tracks()[0].fader_norm, 12288.0 / 16383.0, 0.01);

        // Press Channel Nudge Right (0x31) while still touching -> MUST force-release touch AND shift both UF8s by +1!
        mock->inject_rx("SSL V-MIDI Port 1", {0x90, NOTE_CHAN_RIGHT, 0x7F});
        adapter.flush_inbound_queue();
        EXPECT_EQ(sb.get_device_view("mcu:SSL V-MIDI Port 1").bank_offset, 1u);
        EXPECT_EQ(sb.get_device_view("mcu:SSL V-MIDI Port 2").bank_offset, 9u);

        // Toggle Mute on Strip 1 (now Track #2 "Snare"!) via 0x90 0x10 0x7F
        bool before_mute = eng.tracks()[1].mute;
        mock->inject_rx("SSL V-MIDI Port 1", {0x90, NOTE_MUTE_BASE, 0x7F});
        adapter.flush_inbound_queue();
        EXPECT_EQ(eng.tracks()[1].mute, !before_mute);
        sb.flush_egress();
        auto after_mute = mock->take_sent();
        bool saw_mute_led = false;
        for (const auto& pkt : after_mute) {
            if (pkt.port == "SSL V-MIDI Port 1" && pkt.bytes.size() == 3 &&
                pkt.bytes[0] == 0x90 && pkt.bytes[1] == NOTE_MUTE_BASE &&
                pkt.bytes[2] == static_cast<uint8_t>(!before_mute ? 0x7F : 0x00)) {
                saw_mute_led = true;
            }
        }
        EXPECT_TRUE(saw_mute_led);

        // Attach Behringer X-Touch -> MUST emit 0x72 8-color SysEx!
        mock->add_mock_os_port("X-Touch");
        EXPECT_TRUE(adapter.attach_port("X-Touch", "xtouch_mcu", 0, false, false));
        sb.flush_egress();
        auto xt_pkts = mock->take_sent();
        bool saw_xt_color = false;
        for (const auto& pkt : xt_pkts) {
            if (pkt.port == "X-Touch" && pkt.bytes.size() == 15 && pkt.bytes[0] == 0xF0 && pkt.bytes[5] == 0x72) {
                saw_xt_color = true;
            }
        }
        EXPECT_TRUE(saw_xt_color);

        // 4. Passive Logic Control 0x01 challenge -> 0x02 reply + immediate full LCD/meter resync!
        std::vector<uint8_t> chal = {
            0xF0, 0x00, 0x00, 0x66, 0x14, 0x01,
            'U', 'F', '8', '0', '0', '0', '1',
            0x12, 0x34, 0x56, 0x20, 0xF7
        };
        mock->inject_rx("SSL V-MIDI Port 1", chal);
        adapter.flush_inbound_queue();
        sb.flush_egress();
        auto hs_pkts = mock->take_sent();
        bool saw_hs_02 = false;
        bool saw_hs_lcd = false;
        for (const auto& pkt : hs_pkts) {
            if (pkt.port == "SSL V-MIDI Port 1" && pkt.bytes.size() == 18 && pkt.bytes[5] == 0x02) saw_hs_02 = true;
            if (pkt.port == "SSL V-MIDI Port 1" && pkt.bytes.size() == 64 && pkt.bytes[5] == 0x12 && pkt.bytes[6] == 0x00) saw_hs_lcd = true;
        }
        EXPECT_TRUE(saw_hs_02);
        EXPECT_TRUE(saw_hs_lcd);

        // 5. Flip mode bidirectional symmetry (Fader <-> Pan, V-Pot <-> Fader)
        mock->inject_rx("SSL V-MIDI Port 1", {0x90, NOTE_FLIP, 0x7F});  // Flip ON
        adapter.flush_inbound_queue();
        sb.flush_egress();
        mock->take_sent();
        // Move fader ch 0 to full right -> should pan Track #2 (bank_offset=1) to +1.0!
        mock->inject_rx("SSL V-MIDI Port 1", {0xE0, 0x7F, 0x7F});
        adapter.flush_inbound_queue();
        EXPECT_NEAR(eng.tracks()[1].pan_norm, 1.0f, 0.02);
        // Turn V-Pot ch 0 CW by +5 -> should raise Track #2 fader!
        float f_before = eng.tracks()[1].fader_norm;
        mock->inject_rx("SSL V-MIDI Port 1", {0xB0, CC_VPOT_DELTA_BASE, 0x05});
        adapter.flush_inbound_queue();
        EXPECT_TRUE(eng.tracks()[1].fader_norm > f_before);
        mock->inject_rx("SSL V-MIDI Port 1", {0x90, NOTE_FLIP, 0x7F});  // Flip OFF
        adapter.flush_inbound_queue();
        sb.flush_egress();
        mock->take_sent();

        // 6. Hot-plug USB disconnect & reconnect reconciliation (reconcile_os_ports)
        mock->inject_rx("SSL V-MIDI Port 2", {0x90, NOTE_TOUCH_BASE, 0x7F});  // Hold fader touch on Port 2
        adapter.flush_inbound_queue();
        mock->remove_mock_os_port("SSL V-MIDI Port 2");
        mock->fire_topology_changed();
        EXPECT_EQ(adapter.attached_ports().size(), 2u);  // Port 1 + X-Touch remain; Port 2 detached!
        // Re-plug Port 2 -> auto-discovers and re-attaches!
        mock->add_mock_os_port("SSL V-MIDI Port 2");
        mock->fire_topology_changed();
        EXPECT_EQ(adapter.attached_ports().size(), 3u);
        auto units = adapter.list_attached_units();
        EXPECT_EQ(units.size(), 3u);

        // 7. Partial last bank page: empty slots must turn V-Pot ring OFF (0x00) & clear meter clip (0x0F)!
        // Dry-run has 16 tracks; bank_offset=14 leaves slots 2..7 empty.
        bridge::DeviceConfigPatch patch;
        patch.follow_mode = bridge::DeviceFollowMode::Independent;
        patch.bank_offset = 14;
        EXPECT_TRUE(sb.update_device_config("mcu:X-Touch", patch));
        sb.flush_egress();
        auto empty_pkts = mock->take_sent();
        bool saw_vpot_off_slot7 = false;
        bool saw_meter_clip_clear_slot7 = false;
        for (const auto& pkt : empty_pkts) {
            if (pkt.port == "X-Touch" && pkt.bytes.size() == 3 &&
                pkt.bytes[0] == 0xB0 && pkt.bytes[1] == static_cast<uint8_t>(CC_VPOT_RING_BASE + 7) &&
                pkt.bytes[2] == 0x00) {
                saw_vpot_off_slot7 = true;
            }
            if (pkt.port == "X-Touch" && pkt.bytes.size() == 2 &&
                pkt.bytes[0] == 0xD0 && pkt.bytes[1] == static_cast<uint8_t>((7u << 4) | 0x0Fu)) {
                saw_meter_clip_clear_slot7 = true;
            }
        }
        EXPECT_TRUE(saw_vpot_off_slot7);
        EXPECT_TRUE(saw_meter_clip_clear_slot7);

        adapter.stop();
        eng.stop();
    }

    return opendof::test::report_and_exit("test_mcu_adapter");
}
