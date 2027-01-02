#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace opendof::adapters::mcu {

// Standard Mackie Control Universal (MCU) / Logic Control MIDI constants (verified against Logic Control manual & SSL UF8).
constexpr uint8_t SYSEX_DEV_LOGIC = 0x10;
constexpr uint8_t SYSEX_DEV_LOGIC_XT = 0x11;
constexpr uint8_t SYSEX_DEV_MCU = 0x14;
constexpr uint8_t SYSEX_DEV_MCU_XT = 0x15;

// Strip button note bases (MIDI Ch 1, 0x90)
constexpr uint8_t NOTE_REC_BASE = 0x00;      // 0x00..0x07
constexpr uint8_t NOTE_SOLO_BASE = 0x08;     // 0x08..0x0F
constexpr uint8_t NOTE_MUTE_BASE = 0x10;     // 0x10..0x17
constexpr uint8_t NOTE_SELECT_BASE = 0x18;   // 0x18..0x1F
constexpr uint8_t NOTE_VPOT_PUSH_BASE = 0x20;// 0x20..0x27

// V-Pot Assign mode notes
constexpr uint8_t NOTE_ASSIGN_TRACK = 0x28;
constexpr uint8_t NOTE_ASSIGN_SEND = 0x29;
constexpr uint8_t NOTE_ASSIGN_PAN = 0x2A;
constexpr uint8_t NOTE_ASSIGN_PLUGIN = 0x2B;
constexpr uint8_t NOTE_ASSIGN_EQ = 0x2C;
constexpr uint8_t NOTE_ASSIGN_INST = 0x2D;

// Bank / Channel Nudge / Flip
constexpr uint8_t NOTE_BANK_LEFT = 0x2E;
constexpr uint8_t NOTE_BANK_RIGHT = 0x2F;
constexpr uint8_t NOTE_CHAN_LEFT = 0x30;
constexpr uint8_t NOTE_CHAN_RIGHT = 0x31;
constexpr uint8_t NOTE_FLIP = 0x32;
constexpr uint8_t NOTE_GLOBAL_VIEW = 0x33;

// Soft Keys F1..F8
constexpr uint8_t NOTE_F1 = 0x36;            // 0x36..0x3D

// Automation mode buttons
constexpr uint8_t NOTE_AUTO_READ = 0x4A;
constexpr uint8_t NOTE_AUTO_WRITE = 0x4B;
constexpr uint8_t NOTE_AUTO_TRIM = 0x4C;
constexpr uint8_t NOTE_AUTO_TOUCH = 0x4D;
constexpr uint8_t NOTE_AUTO_LATCH = 0x4E;

// Utilities & Transport
constexpr uint8_t NOTE_SAVE = 0x50;
constexpr uint8_t NOTE_UNDO = 0x51;
constexpr uint8_t NOTE_CYCLE = 0x56;
constexpr uint8_t NOTE_REWIND = 0x5B;
constexpr uint8_t NOTE_FF = 0x5C;
constexpr uint8_t NOTE_STOP = 0x5D;
constexpr uint8_t NOTE_PLAY = 0x5E;
constexpr uint8_t NOTE_RECORD = 0x5F;

// Capacitive Fader Touch
constexpr uint8_t NOTE_TOUCH_BASE = 0x68;    // 0x68..0x6F (Master = 0x70)

// V-Pot CC bases (MIDI Ch 1, 0xB0)
constexpr uint8_t CC_VPOT_DELTA_BASE = 0x10; // 0x10..0x17
constexpr uint8_t CC_VPOT_RING_BASE = 0x30;  // 0x30..0x37
constexpr uint8_t CC_JOG_WHEEL = 0x3C;

enum class VPotRingMode : uint8_t {
    SingleDot = 0x00,
    BoostCut = 0x10,
    WrapFill = 0x20,
    Spread = 0x30
};

// Lossless 14-bit Pitch Bend <-> normalized [0..1] (aligned to Pro Tools 10-bit 0..1023 scale, 0 dB = 767).
float pitch_bend_to_norm(uint8_t lsb, uint8_t msb);
std::pair<uint8_t, uint8_t> norm_to_pitch_bend(float norm_0_1);

// V-Pot relative delta decoding (0x01..0x0F -> +1..+15, 0x41..0x4F -> -1..-15).
int32_t decode_vpot_delta(uint8_t cc_val);
uint8_t encode_vpot_led_ring(float norm_0_1, VPotRingMode mode, bool center_dot = false);

// Channel Pressure (0xD0) metering: level 0..12 (0x0E clip, 0x0F clear clip).
uint8_t encode_meter_aftertouch(uint8_t ch_0_7, float norm_0_1, bool clip = false);
inline uint8_t encode_meter_clear_clip(uint8_t ch_0_7) {
    return static_cast<uint8_t>(((ch_0_7 & 0x07u) << 4) | 0x0Fu);
}
std::vector<uint8_t> build_meter_mode_sysex(uint8_t dev_id, uint8_t ch_0_7, uint8_t mode_mask = 0x07);
std::vector<uint8_t> build_global_meter_mode_sysex(uint8_t dev_id, bool vertical = true);

// 7-char ASCII LCD formatting (sanitizes non-ASCII/CJK safely so UF8/X-Touch/QCon strips never go blank!).
std::string format_mcu_cell_7(const std::string& text, const std::string& fallback = "");

// Full 56-byte row LCD SysEx (0x12) — compatible with SSL UF8, X-Touch, Logic Control, AND Icon QCon block-write quirk!
std::vector<uint8_t> build_lcd_row_sysex(uint8_t dev_id, uint8_t row_0_or_1, const std::array<std::string, 8>& cells);

// X-Touch / CSI 8-color Track Color SysEx (0x72): maps "#rrggbb" to nearest 0..7 MCU color index.
uint8_t hex_color_to_mcu8(const std::string& hex);
std::vector<uint8_t> build_color_sysex_72(uint8_t dev_id, const std::array<uint8_t, 8>& colors);

// Passive Logic Control / MCU Challenge-Response Handshake (0x01 -> 0x02).
std::optional<std::vector<uint8_t>> maybe_build_challenge_reply(const uint8_t* sysex, size_t len);

// Clean reset SysEx frames (faders down / all LEDs off).
std::vector<uint8_t> build_all_leds_off_sysex(uint8_t dev_id);

// Incremental MIDI byte stream parser (handles running status, 2/3-byte channel messages, and arbitrary SysEx frames).
struct MidiPacketMsg {
    bool is_sysex{false};
    uint8_t status{0};
    uint8_t d1{0};
    uint8_t d2{0};
    std::vector<uint8_t> sysex;
};

class MidiStreamParser {
public:
    std::vector<MidiPacketMsg> feed(const uint8_t* data, size_t len);
    void reset();

private:
    bool in_sysex_{false};
    std::vector<uint8_t> sysex_buf_;
    uint8_t running_status_{0};
    uint8_t data_buf_[2]{0, 0};
    uint8_t data_pos_{0};
};

}  // namespace opendof::adapters::mcu
