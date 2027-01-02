#include "adapters/mcu_codec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace opendof::adapters::mcu {

float pitch_bend_to_norm(uint8_t lsb, uint8_t msb) {
    const uint16_t u14 = static_cast<uint16_t>(((msb & 0x7Fu) << 7) | (lsb & 0x7Fu));
    return std::clamp(static_cast<float>(u14) / 16383.0f, 0.0f, 1.0f);
}

std::pair<uint8_t, uint8_t> norm_to_pitch_bend(float norm_0_1) {
    const float clamped = std::clamp(norm_0_1, 0.0f, 1.0f);
    const uint16_t u14 = static_cast<uint16_t>(std::lround(clamped * 16383.0f));
    return {static_cast<uint8_t>(u14 & 0x7Fu), static_cast<uint8_t>((u14 >> 7) & 0x7Fu)};
}

int32_t decode_vpot_delta(uint8_t cc_val) {
    const int32_t steps = static_cast<int32_t>(cc_val & 0x3Fu);
    if (steps == 0) return 0;
    return (cc_val & 0x40u) ? -steps : steps;
}

uint8_t encode_vpot_led_ring(float norm_0_1, VPotRingMode mode, bool center_dot) {
    const float c = std::clamp(norm_0_1, 0.0f, 1.0f);
    const uint8_t max_pos = (mode == VPotRingMode::Spread) ? 6u : 11u;
    const uint8_t pos = static_cast<uint8_t>(1u + std::lround(c * static_cast<float>(max_pos - 1u)));
    uint8_t out = static_cast<uint8_t>(mode) | (pos & 0x0Fu);
    if (center_dot) out |= 0x40u;
    return out;
}

uint8_t encode_meter_aftertouch(uint8_t ch_0_7, float norm_0_1, bool clip) {
    const uint8_t ch = static_cast<uint8_t>(ch_0_7 & 0x07u);
    if (clip) return static_cast<uint8_t>((ch << 4) | 0x0Eu);
    if (norm_0_1 < 0.0f) return static_cast<uint8_t>(ch << 4);
    const uint8_t seg = static_cast<uint8_t>(std::lround(std::clamp(norm_0_1, 0.0f, 1.0f) * 12.0f));
    return static_cast<uint8_t>((ch << 4) | std::min<uint8_t>(seg, 12u));
}

std::vector<uint8_t> build_meter_mode_sysex(uint8_t dev_id, uint8_t ch_0_7, uint8_t mode_mask) {
    return {0xF0, 0x00, 0x00, 0x66, dev_id, 0x20, static_cast<uint8_t>(ch_0_7 & 0x07u), static_cast<uint8_t>(mode_mask & 0x07u), 0xF7};
}

std::vector<uint8_t> build_global_meter_mode_sysex(uint8_t dev_id, bool vertical) {
    return {0xF0, 0x00, 0x00, 0x66, dev_id, 0x21, static_cast<uint8_t>(vertical ? 0x01u : 0x00u), 0xF7};
}

std::string format_mcu_cell_7(const std::string& text, const std::string& fallback) {
    std::string clean;
    clean.reserve(7);
    for (unsigned char c : text) {
        if (c >= 0x20 && c <= 0x7E) {
            clean.push_back(static_cast<char>(c));
            if (clean.size() == 7) break;
        }
    }
    // Trim leading/trailing spaces to test emptiness
    auto not_space = [](char c) { return c != ' '; };
    if (std::find_if(clean.begin(), clean.end(), not_space) == clean.end() && !fallback.empty()) {
        clean.clear();
        for (unsigned char c : fallback) {
            if (c >= 0x20 && c <= 0x7E) {
                clean.push_back(static_cast<char>(c));
                if (clean.size() == 7) break;
            }
        }
    }
    while (clean.size() < 7) clean.push_back(' ');
    return clean;
}

std::vector<uint8_t> build_lcd_row_sysex(uint8_t dev_id, uint8_t row_0_or_1, const std::array<std::string, 8>& cells) {
    std::vector<uint8_t> out;
    out.reserve(64);
    out.push_back(0xF0);
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x66);
    out.push_back(dev_id);
    out.push_back(0x12);
    out.push_back(row_0_or_1 == 0 ? 0x00u : 0x38u);  // Full 56-byte row write
    for (size_t i = 0; i < 8; ++i) {
        std::string c7 = format_mcu_cell_7(cells[i]);
        for (char ch : c7) out.push_back(static_cast<uint8_t>(ch));
    }
    out.push_back(0xF7);
    return out;
}

uint8_t hex_color_to_mcu8(const std::string& hex) {
    std::string h = hex;
    if (!h.empty() && h[0] == '#') h.erase(h.begin());
    if (h.size() != 6) return 0x07u;  // default white
    char* endp = nullptr;
    unsigned long rgb = std::strtoul(h.c_str(), &endp, 16);
    if (!endp || *endp != '\0') return 0x07u;
    int r = static_cast<int>((rgb >> 16) & 0xFF);
    int g = static_cast<int>((rgb >> 8) & 0xFF);
    int b = static_cast<int>(rgb & 0xFF);
    if (r < 40 && g < 40 && b < 40) return 0x00u;  // Black/Off
    static constexpr int kPalette[8][3] = {
        {0, 0, 0}, {230, 50, 50}, {50, 220, 80}, {235, 210, 40},
        {50, 110, 235}, {210, 60, 210}, {40, 210, 225}, {235, 235, 235}
    };
    uint8_t best = 7;
    int best_d = 1e9;
    for (uint8_t i = 1; i < 8; ++i) {
        int dr = r - kPalette[i][0], dg = g - kPalette[i][1], db = b - kPalette[i][2];
        int d = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best = i; }
    }
    return best;
}

std::vector<uint8_t> build_color_sysex_72(uint8_t dev_id, const std::array<uint8_t, 8>& colors) {
    std::vector<uint8_t> out = {0xF0, 0x00, 0x00, 0x66, dev_id, 0x72};
    for (uint8_t c : colors) out.push_back(static_cast<uint8_t>(c & 0x07u));
    out.push_back(0xF7);
    return out;
}

std::optional<std::vector<uint8_t>> maybe_build_challenge_reply(const uint8_t* sysex, size_t len) {
    // Host Connection Query: F0 00 00 66 <id> 01 <s0..s6> <l1 l2 l3 l4> F7 (18 bytes)
    if (!sysex || len != 18) return std::nullopt;
    if (sysex[0] != 0xF0 || sysex[1] != 0x00 || sysex[2] != 0x00 || sysex[3] != 0x66 ||
        sysex[5] != 0x01 || sysex[17] != 0xF7) {
        return std::nullopt;
    }
    const uint8_t l1 = sysex[13], l2 = sysex[14], l3 = sysex[15], l4 = sysex[16];
    const uint8_t r1 = static_cast<uint8_t>(0x7Fu & (l1 + (l2 ^ 0x0Au) - l4));
    const uint8_t r2 = static_cast<uint8_t>(0x7Fu & ((l3 >> 4) ^ (l1 + l4)));
    const uint8_t r3 = static_cast<uint8_t>(0x7Fu & ((l4 - (l3 << 2)) ^ (l1 | l2)));
    const uint8_t r4 = static_cast<uint8_t>(0x7Fu & (l2 - l3 + (0xF0u ^ (l4 << 4))));

    std::vector<uint8_t> rep = {0xF0, 0x00, 0x00, 0x66, sysex[4], 0x02};
    rep.insert(rep.end(), sysex + 6, sysex + 13);
    rep.push_back(r1);
    rep.push_back(r2);
    rep.push_back(r3);
    rep.push_back(r4);
    rep.push_back(0xF7);
    return rep;
}

std::vector<uint8_t> build_all_leds_off_sysex(uint8_t dev_id) {
    return {0xF0, 0x00, 0x00, 0x66, dev_id, 0x62, 0xF7};
}

void MidiStreamParser::reset() {
    in_sysex_ = false;
    sysex_buf_.clear();
    running_status_ = 0;
    data_pos_ = 0;
}

std::vector<MidiPacketMsg> MidiStreamParser::feed(const uint8_t* data, size_t len) {
    std::vector<MidiPacketMsg> out;
    if (!data || len == 0) return out;
    for (size_t i = 0; i < len; ++i) {
        const uint8_t b = data[i];
        if (b >= 0xF8) continue;  // Ignore realtime clock/active sensing
        if (b == 0xF0) {
            in_sysex_ = true;
            sysex_buf_.clear();
            sysex_buf_.push_back(0xF0);
            continue;
        }
        if (b == 0xF7) {
            if (in_sysex_) {
                sysex_buf_.push_back(0xF7);
                MidiPacketMsg m;
                m.is_sysex = true;
                m.sysex = std::move(sysex_buf_);
                out.push_back(std::move(m));
                in_sysex_ = false;
                sysex_buf_.clear();
            }
            continue;
        }
        if (in_sysex_) {
            if (b & 0x80u) {
                // Unexpected status interrupts SysEx
                in_sysex_ = false;
                sysex_buf_.clear();
            } else {
                if (sysex_buf_.size() < 512) sysex_buf_.push_back(b);
                continue;
            }
        }
        if (b & 0x80u) {
            running_status_ = b;
            data_pos_ = 0;
            continue;
        }
        if (running_status_ < 0x80u || running_status_ >= 0xF0u) continue;
        const uint8_t hi = running_status_ & 0xF0u;
        const uint8_t need = (hi == 0xC0u || hi == 0xD0u) ? 1u : 2u;
        data_buf_[data_pos_++] = b;
        if (data_pos_ >= need) {
            MidiPacketMsg m;
            m.status = running_status_;
            m.d1 = data_buf_[0];
            m.d2 = (need == 2u) ? data_buf_[1] : 0u;
            out.push_back(std::move(m));
            data_pos_ = 0;
        }
    }
    return out;
}

}  // namespace opendof::adapters::mcu
