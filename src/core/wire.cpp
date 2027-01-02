#include "core/wire.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>

namespace opendof::core::wire {

void append_u16_be(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_u32_be(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_i32_be(std::vector<uint8_t>& out, int32_t v) {
    append_u32_be(out, static_cast<uint32_t>(v));
}

void append_u16_le(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void append_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void append_f32_le(std::vector<uint8_t>& out, float v) {
    uint32_t u = 0;
    static_assert(sizeof(float) == 4);
    std::memcpy(&u, &v, 4);
    append_u32_le(out, u);
}

uint16_t read_u16_be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t read_u32_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

int32_t read_i32_be(const uint8_t* p) {
    return static_cast<int32_t>(read_u32_be(p));
}

uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

float read_f32_be(const uint8_t* p) {
    uint32_t u = read_u32_be(p);
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}

float read_f32_le(const uint8_t* p) {
    uint32_t u = read_u32_le(p);
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}

namespace {

void append_utf8_codepoint(std::string& out, uint32_t cp) {
    if (cp == 0) return;
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

void append_seq(std::vector<uint8_t>& out, uint32_t count) {
    out.push_back(0x00);
    out.push_back('S');
    out.push_back('E');
    out.push_back('Q');
    append_u32_be(out, count);
}

bool is_seq_at(const std::vector<uint8_t>& data, size_t pos) {
    return pos + 4 <= data.size() &&
           data[pos] == 0x00 && data[pos + 1] == 'S' &&
           data[pos + 2] == 'E' && data[pos + 3] == 'Q';
}

size_t find_bytes(const std::vector<uint8_t>& hay, const uint8_t* needle, size_t nlen, size_t start = 0) {
    if (nlen == 0 || start + nlen > hay.size()) return std::string::npos;
    for (size_t i = start; i + nlen <= hay.size(); ++i) {
        if (std::memcmp(hay.data() + i, needle, nlen) == 0) return i;
    }
    return std::string::npos;
}

bool looks_like_uuid(const std::string& s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else {
            char c = s[i];
            bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) return false;
        }
    }
    return true;
}

}  // namespace

std::vector<uint8_t> pack_ascii(const std::string& s) {
    std::vector<uint8_t> out;
    out.reserve(4 + s.size());
    append_u32_be(out, static_cast<uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
    return out;
}

std::vector<uint8_t> pack_utf16be_ascii(const std::string& utf8) {
    // Decode UTF-8 BMP codepoints cleanly into UTF-16BE.
    std::vector<uint8_t> body;
    size_t i = 0;
    while (i < utf8.size()) {
        uint8_t c = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0;
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(utf8[i + 2]) & 0x3F);
            i += 3;
        } else {
            cp = '?';
            i += 1;
        }
        append_u16_be(body, static_cast<uint16_t>(cp & 0xFFFF));
    }
    std::vector<uint8_t> out;
    out.reserve(4 + body.size());
    append_u32_be(out, static_cast<uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::string decode_utf16be_to_utf8(const uint8_t* data, size_t bytes) {
    std::string out;
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        uint16_t u = read_u16_be(data + i);
        append_utf8_codepoint(out, u);
    }
    return out;
}

std::string decode_utf16le_to_utf8(const uint8_t* data, size_t bytes) {
    std::string out;
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        uint16_t u = read_u16_le(data + i);
        append_utf8_codepoint(out, u);
    }
    return out;
}

std::vector<DofFrame> DofFramer::feed(const uint8_t* data, size_t len, std::string& error_out) {
    error_out.clear();
    if (data && len > 0) {
        buf_.insert(buf_.end(), data, data + len);
    }
    std::vector<DofFrame> frames;
    while (buf_.size() >= 4) {
        uint32_t blen = read_u32_be(buf_.data());
        if (blen < 16 || blen > max_bytes_) {
            buf_.clear();
            error_out = "Invalid EuDOF frame length: " + std::to_string(blen);
            return {};
        }
        if (buf_.size() < 4u + blen) {
            break;
        }
        DofFrame f;
        f.obj = read_u32_be(buf_.data() + 4);
        f.iface = read_u32_be(buf_.data() + 8);
        f.flags = read_u32_be(buf_.data() + 12);
        f.meth = read_u16_be(buf_.data() + 16);
        f.kind = read_u16_be(buf_.data() + 18);
        f.payload.assign(buf_.begin() + 20, buf_.begin() + 4 + blen);
        buf_.erase(buf_.begin(), buf_.begin() + 4 + blen);
        frames.push_back(std::move(f));
    }
    return frames;
}

std::vector<uint8_t> pack_dof(const DofFrame& frame) {
    return pack_dof(frame.obj, frame.iface, frame.flags, frame.meth, frame.kind, frame.payload);
}

std::vector<uint8_t> pack_dof(uint32_t obj, uint32_t iface, uint32_t flags,
                              uint16_t meth, uint16_t kind, const std::vector<uint8_t>& payload) {
    const uint32_t blen = static_cast<uint32_t>(16 + payload.size());
    std::vector<uint8_t> out;
    out.reserve(4 + blen);
    append_u32_be(out, blen);
    append_u32_be(out, obj);
    append_u32_be(out, iface);
    append_u32_be(out, flags);
    append_u16_be(out, meth);
    append_u16_be(out, kind);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> make_handle(uint32_t node_id, uint32_t hid, uint32_t gen, uint32_t flags) {
    std::vector<uint8_t> out;
    out.reserve(16);
    append_u32_be(out, node_id);
    append_u32_be(out, hid);
    append_u32_be(out, gen);
    append_u32_be(out, flags);
    return out;
}

std::optional<std::vector<uint8_t>> build_sync_callback_ack(const DofFrame& inbound) {
    // Rev 5 / R6 exact synchronous callback ACK table:
    if (inbound.iface == IFACE_NODE && inbound.meth == 0x0012) {
        static const uint8_t kReply56[56] = {
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x53, 0x45, 0x51, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x53, 0x45, 0x51, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x53, 0x45, 0x51, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x53, 0x45, 0x51, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00
        };
        std::vector<uint8_t> pay(kReply56, kReply56 + 56);
        return pack_dof(inbound.obj, inbound.iface, inbound.flags, inbound.meth, inbound.kind, pay);
    }
    if (inbound.iface == IFACE_SESSION && inbound.meth == 0x0004) {
        // Rev 5 critical fix: 8B (int32 value=0 + int32 status=0)
        std::vector<uint8_t> pay(8, 0x00);
        return pack_dof(inbound.obj, inbound.iface, inbound.flags, inbound.meth, inbound.kind, pay);
    }
    if (inbound.iface == IFACE_NODE && inbound.meth == 0x0015) {
        // Rev 5 critical fix: 8B (uint32 ready=1 + int32 status=0)
        std::vector<uint8_t> pay = {0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
        return pack_dof(inbound.obj, inbound.iface, inbound.flags, inbound.meth, inbound.kind, pay);
    }
    if (inbound.iface == IFACE_ENGINE &&
        (inbound.meth == 0x0007 || inbound.meth == 0x0045 || inbound.meth == 0x0072 || inbound.meth == 0x0083)) {
        // 4B zero ACK (includes 0x0045 Send rebuild callback for both 196B and 124B payloads)
        std::vector<uint8_t> pay(4, 0x00);
        return pack_dof(inbound.obj, inbound.iface, inbound.flags, inbound.meth, inbound.kind, pay);
    }
    if (inbound.iface == IFACE_ENGINE && inbound.meth == 0x004D) {
        std::vector<uint8_t> pay = {0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
        return pack_dof(inbound.obj, inbound.iface, inbound.flags, inbound.meth, inbound.kind, pay);
    }
    return std::nullopt;
}

std::vector<uint8_t> build_keepalive_0018(uint32_t our_node_id) {
    std::vector<uint8_t> pay;
    append_u32_be(pay, our_node_id);
    return pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x0018, KIND_NODE, pay);
}

std::vector<uint8_t> build_attach_000b(const std::string& svc_name, const std::string& surf_guid,
                                       uint32_t our_node_id, const std::string& surface_class) {
    std::vector<uint8_t> pay;
    auto a1 = pack_ascii(svc_name);
    auto g1 = pack_utf16be_ascii(surf_guid);
    auto sc = pack_ascii(surface_class);
    auto any = pack_ascii("Any");
    pay.insert(pay.end(), a1.begin(), a1.end());
    pay.insert(pay.end(), g1.begin(), g1.end());
    pay.insert(pay.end(), g1.begin(), g1.end());
    append_u32_be(pay, our_node_id);
    pay.insert(pay.end(), sc.begin(), sc.end());
    pay.insert(pay.end(), any.begin(), any.end());
    return pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x000B, KIND_NODE, pay);
}

std::vector<uint8_t> build_control_value_0046(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                              uint32_t our_node_id, uint32_t value,
                                              uint32_t event_type, uint32_t component, uint32_t seq) {
    std::array<uint32_t, 29> w{};
    w[0] = pt_node_id;
    w[1] = pt_hid;
    w[2] = pt_gen;
    w[3] = our_node_id;
    w[4] = component;
    w[6] = event_type;
    w[7] = value;
    w[18] = seq;
    std::vector<uint8_t> pay;
    pay.reserve(116);
    for (uint32_t x : w) append_u32_be(pay, x);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0046, KIND_ENGINE, pay);
}

bool is_control_value_0046_frame(const uint8_t* frame, size_t len) {
    if (!frame || len != 136u) return false;
    if (read_u32_be(frame + 8) != IFACE_ENGINE) return false;
    if (read_u16_be(frame + 16) != 0x0046u) return false;
    const uint32_t w4 = read_u32_be(frame + 20 + 4 * 4);
    const uint32_t w10 = read_u32_be(frame + 20 + 10 * 4);
    const uint32_t w14 = read_u32_be(frame + 20 + 14 * 4);
    const uint32_t w15 = read_u32_be(frame + 20 + 15 * 4);
    return (w4 == 1u || w4 == 2u) && w10 == 0u && w14 == 0u && w15 == 0u;
}

bool patch_control_value_0046_seq(uint8_t* frame, size_t len, uint32_t seq) {
    if (!is_control_value_0046_frame(frame, len)) return false;
    constexpr size_t kSeqOff = 20 + 18 * 4;  // 92
    frame[kSeqOff + 0] = static_cast<uint8_t>((seq >> 24) & 0xFFu);
    frame[kSeqOff + 1] = static_cast<uint8_t>((seq >> 16) & 0xFFu);
    frame[kSeqOff + 2] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
    frame[kSeqOff + 3] = static_cast<uint8_t>(seq & 0xFFu);
    return true;
}

std::vector<uint8_t> build_processor_attr_006f(uint32_t pt_node_id, uint32_t track_hid, uint32_t track_gen,
                                               uint32_t our_node_id, uint32_t local_proc_id,
                                               uint32_t attr_id, uint32_t value, uint32_t local_proc_gen) {
    std::array<uint32_t, 29> w{};
    w[0] = pt_node_id;
    w[1] = track_hid;
    w[2] = track_gen;
    w[3] = our_node_id;
    w[4] = 1;
    w[7] = 3;
    w[10] = our_node_id;
    w[11] = 1;
    w[14] = 1;
    w[15] = attr_id;
    w[16] = value;
    w[17] = local_proc_id;
    w[18] = local_proc_gen;
    std::vector<uint8_t> pay;
    pay.reserve(116);
    for (uint32_t x : w) append_u32_be(pay, x);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x006F, KIND_ENGINE, pay);
}

std::vector<uint8_t> build_assign_surface_0014(uint32_t pt_node_id, uint32_t track_hid, uint32_t track_gen,
                                               uint32_t our_node_id, uint32_t local_proc_id,
                                               uint32_t local_proc_gen, uint32_t fn_p23, uint32_t local_slot,
                                               const std::string& tag_path) {
    std::vector<uint8_t> ncd;
    append_i32_be(ncd, static_cast<int32_t>(local_slot));
    append_i32_be(ncd, 0);
    append_i32_be(ncd, static_cast<int32_t>(local_slot));
    append_i32_be(ncd, 1);
    append_i32_be(ncd, 0);
    append_i32_be(ncd, 0);
    append_i32_be(ncd, 0);
    append_i32_be(ncd, 0);
    auto empty_u16 = pack_utf16be_ascii("");
    ncd.insert(ncd.end(), empty_u16.begin(), empty_u16.end());
    append_seq(ncd, 0);
    append_seq(ncd, 0);
    ncd.push_back(0);
    ncd.push_back(0);
    ncd.push_back(0);

    std::vector<uint8_t> pay;
    append_u32_be(pay, our_node_id);
    append_seq(pay, 1);
    auto pstr = pack_utf16be_ascii(tag_path);
    pay.insert(pay.end(), pstr.begin(), pstr.end());
    append_i32_be(pay, static_cast<int32_t>(our_node_id));
    append_u32_be(pay, pt_node_id);
    append_u32_be(pay, track_hid);
    append_u32_be(pay, track_gen);
    append_u32_be(pay, 0);
    append_u32_be(pay, our_node_id);
    append_u32_be(pay, local_proc_id);
    append_u32_be(pay, local_proc_gen);
    append_u32_be(pay, 0);
    append_seq(pay, 1);
    append_i32_be(pay, static_cast<int32_t>(fn_p23));
    pay.insert(pay.end(), ncd.begin(), ncd.end());
    append_seq(pay, 0);
    append_u32_be(pay, 0);
    return pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x0014, KIND_NODE, pay);
}

std::vector<uint8_t> build_bind_control_002f(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                             uint32_t our_node_id, uint32_t ntype, uint32_t p23, uint32_t slot) {
    std::vector<uint8_t> pay;
    auto pt_h = make_handle(pt_node_id, pt_hid, pt_gen, 0);
    auto our_h = make_handle(our_node_id, slot, 1, 0);
    auto our_h2 = make_handle(our_node_id, slot, 1, slot & 0xFF);
    char lbl_buf[16];
    std::snprintf(lbl_buf, sizeof(lbl_buf), "%02u", slot % 100);
    auto lbl = pack_utf16be_ascii(lbl_buf);
    pay.insert(pay.end(), pt_h.begin(), pt_h.end());
    pay.insert(pay.end(), our_h.begin(), our_h.end());
    pay.insert(pay.end(), lbl.begin(), lbl.end());
    pay.insert(pay.end(), our_h2.begin(), our_h2.end());
    append_u32_be(pay, 0xFFFFFFFFu);
    append_u32_be(pay, ntype);
    append_u32_be(pay, p23);
    append_u32_be(pay, 0xFFFFFFFFu);
    append_u32_be(pay, 0xFFFFFFFFu);
    const char* flags5 = "01000";
    pay.insert(pay.end(), flags5, flags5 + 5);
    pay.insert(pay.end(), 101, 0x00);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x002F, KIND_ENGINE, pay);
}

std::vector<uint8_t> build_unbind_control_0088(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                               uint32_t our_node_id, uint32_t local_slot) {
    std::vector<uint8_t> pay = make_handle(pt_node_id, pt_hid, pt_gen, 0);
    auto own_h = make_handle(our_node_id, local_slot, 1, 0);
    pay.insert(pay.end(), own_h.begin(), own_h.end());
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0088, KIND_ENGINE, pay);
}

std::vector<uint8_t> build_node_int_attr_0013(uint32_t attr_id, uint32_t value) {
    std::vector<uint8_t> pay;
    append_u32_be(pay, 0x0A);
    append_u32_be(pay, 0x0A);
    append_u32_be(pay, 1);
    append_u32_be(pay, 0);
    append_u32_be(pay, 0);
    append_seq(pay, 2);
    append_u32_be(pay, 0);
    append_u32_be(pay, 0);
    append_seq(pay, 2);
    append_u32_be(pay, attr_id);
    append_u32_be(pay, value);
    append_seq(pay, 0);
    append_seq(pay, 0);
    return pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x0013, KIND_NODE, pay);
}

std::vector<uint8_t> build_node_str_attr_0013(uint32_t attr_id, const std::string& value) {
    std::vector<uint8_t> pay;
    append_u32_be(pay, 0x0A);
    append_u32_be(pay, 0x0A);
    append_u32_be(pay, 1);
    append_u32_be(pay, 0);
    append_u32_be(pay, 1);
    append_seq(pay, 2);
    auto e = pack_utf16be_ascii("");
    auto v = pack_utf16be_ascii(value);
    pay.insert(pay.end(), e.begin(), e.end());
    pay.insert(pay.end(), v.begin(), v.end());
    append_seq(pay, 2);
    append_u32_be(pay, attr_id);
    append_u32_be(pay, 0);
    append_seq(pay, 0);
    append_seq(pay, 0);
    return pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x0013, KIND_NODE, pay);
}

std::vector<uint8_t> build_get_node_str_attr_0001(uint32_t attr_id) {
    std::vector<uint8_t> pay;
    append_u32_be(pay, attr_id);
    return pack_dof(OBJ_ATTR, IFACE_ATTR, 0, 0x0001, KIND_ATTR, pay);
}

std::vector<uint8_t> build_get_proc_str_attr_0018(uint32_t pt_node_id, uint32_t hid, uint32_t gen, uint32_t attr_id) {
    std::vector<uint8_t> pay = make_handle(pt_node_id, hid, gen, 0);
    append_u32_be(pay, attr_id);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0018, KIND_ENGINE, pay);
}

std::string parse_utf16be_len_prefixed_reply(const std::vector<uint8_t>& rep) {
    if (rep.size() < 4) return "";
    uint32_t slen = read_u32_be(rep.data());
    if (4u + slen > rep.size()) return "";
    return decode_utf16be_to_utf8(rep.data() + 4, slen);
}

std::vector<uint8_t> build_meter_sub_0087(uint32_t our_node_id,
                                          const std::vector<std::pair<uint32_t, uint32_t>>& remove_pairs,
                                          const std::vector<std::pair<uint32_t, uint32_t>>& add_pairs) {
    std::vector<uint8_t> pay;
    append_u32_be(pay, our_node_id);
    append_seq(pay, static_cast<uint32_t>(remove_pairs.size()));
    for (const auto& [mid, mgen] : remove_pairs) {
        append_u32_be(pay, mid);
        append_u32_be(pay, mgen);
    }
    append_seq(pay, static_cast<uint32_t>(add_pairs.size()));
    for (const auto& [mid, mgen] : add_pairs) {
        append_u32_be(pay, mid);
        append_u32_be(pay, mgen);
    }
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0087, KIND_ENGINE, pay);
}

std::vector<uint8_t> build_connect_0001() {
    std::vector<uint8_t> pay;
    append_u32_be(pay, 0);
    return pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x0001, KIND_NODE, pay);
}

std::vector<uint8_t> build_root_handles_0002() {
    return pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x0002, KIND_NODE, {});
}

std::vector<uint8_t> build_get_session_info_000a() {
    std::vector<uint8_t> pay;
    append_seq(pay, 0);
    append_u32_be(pay, 1);
    return pack_dof(OBJ_SESSION, IFACE_SESSION, 0, 0x000A, KIND_SESSION, pay);
}

std::vector<uint8_t> build_get_prop_bag_0021(uint32_t pt_node_id, uint32_t hid, uint32_t gen) {
    std::vector<uint8_t> pay = make_handle(pt_node_id, hid, gen, 0);
    append_seq(pay, 0);
    append_u32_be(pay, 1);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0021, KIND_ENGINE, pay);
}

std::vector<uint8_t> build_get_children_0067(uint32_t pt_node_id, uint32_t hid, uint32_t gen) {
    std::vector<uint8_t> pay = make_handle(pt_node_id, hid, gen, 0);
    append_seq(pay, 0);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0067, KIND_ENGINE, pay);
}

std::vector<uint8_t> build_get_leaves_002a(uint32_t pt_node_id, uint32_t hid, uint32_t gen) {
    std::vector<uint8_t> pay = make_handle(pt_node_id, hid, gen, 0);
    append_seq(pay, 0);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x002A, KIND_ENGINE, pay);
}

std::vector<LeafEntry002A> parse_002a_leaves(const std::vector<uint8_t>& pay) {
    std::vector<LeafEntry002A> out;
    if (pay.size() < 8 || !is_seq_at(pay, 0)) return out;
    uint32_t cnt = read_u32_be(pay.data() + 4);
    size_t pos = 8;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (pos + 4 > pay.size()) break;
        uint32_t slen = read_u32_be(pay.data() + pos);
        pos += 4;
        if (pos + slen + 40 > pay.size()) break;
        LeafEntry002A e;
        e.name = decode_utf16be_to_utf8(pay.data() + pos, slen);
        pos += slen;
        e.handle_id = read_u32_be(pay.data() + pos + 4);
        e.handle_gen = read_u32_be(pay.data() + pos + 8);
        e.node_type = read_u32_be(pay.data() + pos + 20);
        pos += 40;
        if (pos + 8 <= pay.size() && is_seq_at(pay, pos)) {
            uint32_t blen = read_u32_be(pay.data() + pos + 4);
            pos += 8 + blen;
        }
        out.push_back(std::move(e));
    }
    return out;
}

PropBag0021 parse_prop_bag_0021(const std::vector<uint8_t>& rep) {
    PropBag0021 bag;
    const uint8_t seq[4] = {0x00, 'S', 'E', 'Q'};
    size_t sidx = find_bytes(rep, seq, 4, 0);
    if (sidx == std::string::npos || sidx + 12 > rep.size()) return bag;
    uint32_t blen = read_u32_be(rep.data() + sidx + 4);
    size_t start = sidx + 8;
    size_t end = std::min(rep.size(), start + blen);
    if (start + 4 > end) return bag;
    uint32_t cnt = read_u32_le(rep.data() + start);
    size_t p = start + 4;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (p + 8 > end) break;
        uint32_t ptype = read_u32_le(rep.data() + p);
        uint32_t pk = read_u32_le(rep.data() + p + 4);
        p += 8;
        if (ptype == 1 || ptype == 5) {
            if (p + 4 > end) break;
            uint32_t nchars = read_u32_le(rep.data() + p);
            p += 4;
            if (p + nchars * 2 > end) break;
            std::string val = decode_utf16le_to_utf8(rep.data() + p, nchars * 2);
            p += nchars * 2;
            if (pk == 0x03) bag.prop_03_guid_or_name = val;
            else if (pk == 0x1E) bag.prop_1e_alt_guid = val;
            else if (pk == 0x2C) bag.prop_2c_track_type = val;
        } else if (ptype == 3 || ptype == 7) {
            if (p + 4 > end) break;
            uint32_t val = read_u32_le(rep.data() + p);
            p += 4;
            if (pk == 0x2D) bag.prop_2d_color_argb = val;
        } else if (ptype == 4) {
            if (p + 4 > end) break;
            p += 4;
        } else {
            break;
        }
    }
    return bag;
}

std::vector<std::pair<uint32_t, uint32_t>> parse_root_handles_0002(const std::vector<uint8_t>& rep) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    const uint8_t seq[4] = {0x00, 'S', 'E', 'Q'};
    size_t sidx = find_bytes(rep, seq, 4, 0);
    if (sidx == std::string::npos || sidx + 8 > rep.size()) return out;
    uint32_t cnt = read_u32_be(rep.data() + sidx + 4);
    size_t p = sidx + 8;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (p + 16 > rep.size()) break;
        uint32_t hid = read_u32_be(rep.data() + p + 4);
        uint32_t gen = read_u32_be(rep.data() + p + 8);
        out.emplace_back(hid, gen);
        p += 16;
    }
    return out;
}

std::vector<std::string> extract_u16be_ascii_strings(const std::vector<uint8_t>& data, size_t min_len, size_t max_count) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i + 1 < data.size() && out.size() < max_count) {
        if (data[i] == 0 && data[i + 1] >= 32 && data[i + 1] < 127) {
            size_t j = i;
            std::string cur;
            while (j + 1 < data.size() && data[j] == 0 && data[j + 1] >= 32 && data[j + 1] < 127) {
                cur.push_back(static_cast<char>(data[j + 1]));
                j += 2;
            }
            if (cur.size() >= min_len) out.push_back(std::move(cur));
            i = j;
        } else {
            ++i;
        }
    }
    return out;
}

std::vector<ChildEntry0067> parse_0067_children(const std::vector<uint8_t>& pay) {
    std::vector<ChildEntry0067> out;
    if (pay.size() < 8 || !is_seq_at(pay, 0)) return out;
    uint32_t cnt = read_u32_be(pay.data() + 4);
    size_t pos = 8;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (pos + 4 > pay.size()) break;
        uint32_t slen = read_u32_be(pay.data() + pos);
        pos += 4;
        if (pos + slen + 40 > pay.size()) break;
        ChildEntry0067 e;
        e.name = decode_utf16be_to_utf8(pay.data() + pos, slen);
        pos += slen;
        e.node_id = read_u32_be(pay.data() + pos);
        e.handle_id = read_u32_be(pay.data() + pos + 4);
        e.handle_gen = read_u32_be(pay.data() + pos + 8);
        e.role = read_u32_be(pay.data() + pos + 12);
        // pos+16..pos+20 is signed i32 unknown
        e.node_type = read_u32_be(pay.data() + pos + 20);
        e.func_p23 = read_u32_be(pay.data() + pos + 24);
        pos += 40;
        out.push_back(std::move(e));
    }
    return out;
}

AssignResult0014 parse_0014_reply(const std::vector<uint8_t>& rep) {
    AssignResult0014 res;
    if (rep.size() < 56) return res;
    size_t p = 12 + 32;
    if (p + 4 > rep.size()) return res;
    p += 4 + read_u32_be(rep.data() + p);
    if (p + 8 <= rep.size() && is_seq_at(rep, p)) {
        p += 8 + read_u32_be(rep.data() + p + 4);
    }
    if (p + 44 <= rep.size() && is_seq_at(rep, p) && read_u32_be(rep.data() + p + 4) >= 1) {
        res.function_id = read_i32_be(rep.data() + p + 8);
        // 8 x int32 at p+12; indices 4 and 5 are meter_id and meter_gen.
        int32_t mid = read_i32_be(rep.data() + p + 12 + 16);
        int32_t mgen = read_i32_be(rep.data() + p + 12 + 20);
        if (mid > 0) {
            res.ok = true;
            res.meter_id = static_cast<uint32_t>(mid);
            res.meter_gen = static_cast<uint32_t>(mgen);
        }
    }
    return res;
}

ValueTable0007 parse_value_table_0007(const std::vector<uint8_t>& pay) {
    ValueTable0007 vt;
    if (pay.size() < 8) return vt;
    uint32_t glen = read_u32_be(pay.data());
    if (4 + glen > pay.size()) return vt;
    vt.guid = decode_utf16be_to_utf8(pay.data() + 4, glen);
    const uint8_t seq[4] = {0x00, 'S', 'E', 'Q'};
    size_t sidx = find_bytes(pay, seq, 4, 4 + glen);
    if (sidx == std::string::npos || sidx + 8 > pay.size()) return vt;
    uint32_t cnt = read_u32_be(pay.data() + sidx + 4);
    size_t p = sidx + 8;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (p + 8 > pay.size()) break;
        ValueTableEntry e;
        e.index = read_u32_be(pay.data() + p);
        e.fval = read_f32_be(pay.data() + p + 4);
        p += 8;
        std::string strs[3];
        for (int s = 0; s < 3; ++s) {
            if (p + 4 > pay.size()) break;
            uint32_t slen = read_u32_be(pay.data() + p);
            p += 4;
            if (p + slen > pay.size()) break;
            strs[s] = decode_utf16be_to_utf8(pay.data() + p, slen);
            p += slen;
        }
        e.long_label = strs[0];
        e.med_label = strs[1];
        e.short_label = strs[2];
        vt.entries.push_back(std::move(e));
    }
    return vt;
}

std::vector<TsilUpdate> parse_tsil_0000(const std::vector<uint8_t>& pay) {
    std::vector<TsilUpdate> out;
    const uint8_t marker[8] = {'l', 'e', 'a', 'n', 'h', 'e', 'a', 'n'};
    size_t li = find_bytes(pay, marker, 8, 0);
    if (li == std::string::npos || li + 20 > pay.size()) return out;
    const uint8_t* tail = pay.data() + li + 8;
    const size_t n = pay.size() - (li + 8);
    if (n < 12) return out;
    uint32_t count = std::min<uint32_t>(read_u32_le(tail + 8), 128);
    size_t p = 12;
    for (uint32_t i = 0; i < count; ++i) {
        if (p + 20 > n) break;
        uint32_t param_id = read_u32_le(tail + p);
        uint32_t flag = read_u32_le(tail + p + 4);
        uint32_t val_u32 = read_u32_le(tail + p + 8);
        uint32_t extra2 = read_u32_le(tail + p + 16);
        if (val_u32 == 0x0BADF00Du && p + 28 <= n) {
            TsilUpdate u;
            u.param_id = param_id;
            u.flag = flag;
            u.kind = TsilUpdate::Kind::Float;
            u.fval = read_f32_le(tail + p + 20);
            out.push_back(std::move(u));
            p += 28;
        } else if (extra2 >= 1 && extra2 <= 6) {
            size_t q = p + 20;
            std::vector<std::string> disp;
            bool ok = true;
            for (uint32_t s = 0; s < extra2; ++s) {
                if (q + 4 > n) { ok = false; break; }
                uint32_t nchars = read_u32_le(tail + q);
                q += 4;
                if (nchars > 256 || q + nchars * 2 > n) { ok = false; break; }
                disp.push_back(decode_utf16le_to_utf8(tail + q, nchars * 2));
                q += nchars * 2;
            }
            if (ok) {
                TsilUpdate u;
                u.param_id = param_id;
                u.flag = flag;
                u.kind = TsilUpdate::Kind::ValueWithText;
                u.raw_int = val_u32;
                if (!disp.empty()) u.display = disp.front();
                if (disp.size() > 1) u.short_display = disp.back();
                out.push_back(std::move(u));
                p = q;
            } else {
                TsilUpdate u;
                u.param_id = param_id;
                u.flag = flag;
                u.kind = TsilUpdate::Kind::Int;
                u.raw_int = val_u32;
                out.push_back(std::move(u));
                p += 20;
            }
        } else {
            TsilUpdate u;
            u.param_id = param_id;
            u.flag = flag;
            u.kind = TsilUpdate::Kind::Int;
            u.raw_int = val_u32;
            out.push_back(std::move(u));
            p += 20;
        }
    }
    return out;
}

MeterFormatInfo decode_meter_format(uint32_t fmt) {
    MeterFormatInfo info;
    info.legs = (fmt >> 27) & 0x1Fu;
    if ((fmt >> 16) & 1u) info.legs *= 2;
    auto popcnt = [](uint32_t x) {
        uint32_t c = 0;
        while (x) { c += (x & 1u); x >>= 1; }
        return c;
    };
    info.leg_params = popcnt(fmt & 0xFFu);
    info.meter_params = popcnt((fmt >> 12) & 0x0Fu);
    info.total_params = info.meter_params + info.leg_params * info.legs;
    if (info.total_params > 0) {
        for (size_t b = 0; b < METER_BUCKET_SIZES.size(); ++b) {
            if (info.total_params <= METER_BUCKET_SIZES[b]) {
                info.bucket = static_cast<int32_t>(b);
                break;
            }
        }
    }
    return info;
}

MeterDelta008D parse_meter_map_008d(const std::vector<uint8_t>& pay) {
    MeterDelta008D out;
    if (pay.size() < 16 || !is_seq_at(pay, 0)) return out;
    uint32_t rem_cnt = read_u32_be(pay.data() + 4);
    size_t off = 8;
    for (uint32_t i = 0; i < rem_cnt; ++i) {
        if (off + 8 > pay.size()) return {};
        out.removed.emplace_back(read_u32_be(pay.data() + off), read_u32_be(pay.data() + off + 4));
        off += 8;
    }
    if (off + 8 > pay.size() || !is_seq_at(pay, off)) return out;
    uint32_t add_cnt = read_u32_be(pay.data() + off + 4);
    off += 8;
    for (uint32_t i = 0; i < add_cnt; ++i) {
        if (off + 24 > pay.size()) break;
        uint32_t mid = read_u32_be(pay.data() + off);
        uint32_t mgen = read_u32_be(pay.data() + off + 4);
        uint32_t vis_raw = read_u32_be(pay.data() + off + 8);
        uint32_t fmt_raw = read_u32_be(pay.data() + off + 12);
        if (!is_seq_at(pay, off + 16)) break;
        uint32_t seq_l = read_u32_be(pay.data() + off + 20);
        if (off + 24 + seq_l > pay.size()) break;
        if (vis_raw == 0xFFFFFFFFu || mid == 0 || mid == 0xFFFFFFFFu || fmt_raw == 0xFFFFFFFFu) {
            out.rejected_invalid.push_back({mid, mgen, vis_raw, fmt_raw});
            off += 24 + seq_l;
            continue;
        }
        auto finfo = decode_meter_format(fmt_raw);
        MeterDesc008D d;
        d.meter_id = mid;
        d.meter_gen = mgen;
        d.vis_raw = vis_raw;
        d.slot_index = static_cast<uint16_t>(vis_raw & 0xFFFFu);
        d.format_raw = fmt_raw;
        d.bucket = finfo.bucket;
        d.legs = finfo.legs;
        d.leg_params = finfo.leg_params;
        d.meter_params = finfo.meter_params;
        out.added.push_back(d);
        off += 24 + seq_l;
    }
    return out;
}

std::optional<EubmPacket> parse_eubm_packet(const uint8_t* data, size_t len,
                                            std::optional<uint32_t> expected_node_id) {
    if (!data || len < 24) return std::nullopt;
    if (data[0] != 'E' || data[1] != 'U' || data[2] != 'B' || data[3] != 'M') return std::nullopt;
    uint8_t ver = data[4];
    uint8_t bucket = data[5];
    if (ver != 1) return std::nullopt;
    if (bucket >= METER_BUCKET_SIZES.size()) return std::nullopt;
    uint32_t node_id = read_u32_le(data + 8);
    if (expected_node_id.has_value() && node_id != *expected_node_id) return std::nullopt;
    uint16_t first_slot = read_u16_le(data + 12);
    uint16_t last_slot = read_u16_le(data + 14);
    uint32_t seq = read_u32_le(data + 16);
    uint32_t frame = read_u32_le(data + 20);

    EubmPacket pkt;
    pkt.version = ver;
    pkt.bucket = bucket;
    pkt.node_id = node_id;
    pkt.first_slot = first_slot;
    pkt.last_slot = last_slot;
    pkt.seq = seq;
    pkt.frame = frame;

    if (last_slot < first_slot) return pkt;
    const size_t n = static_cast<size_t>(last_slot - first_slot) + 1;
    const size_t body_len = len - 24;
    if (body_len < n || (body_len - n) % n != 0) return std::nullopt;
    const size_t slot_size = (body_len - n) / n;
    if (slot_size == 0 || (slot_size % 4) != 0) return std::nullopt;
    const size_t n_floats = slot_size / 4;
    const uint8_t* body = data + 24;
    pkt.slots.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        EubmSlotData sd;
        sd.slot_index = static_cast<uint16_t>(first_slot + i);
        sd.flag = body[n * slot_size + i];
        sd.updated = (sd.flag != 0);
        sd.floats.reserve(n_floats);
        for (size_t k = 0; k < n_floats; ++k) {
            sd.floats.push_back(read_f32_le(body + i * slot_size + k * 4));
        }
        pkt.slots.push_back(std::move(sd));
    }
    return pkt;
}

DecodedMeterReading decode_eubm_slot_reading(const EubmSlotData& slot, uint32_t fmt_raw) {
    DecodedMeterReading out;
    out.updated = slot.updated;
    const auto finfo = decode_meter_format(fmt_raw);
    const size_t needed = static_cast<size_t>(finfo.legs) * finfo.leg_params + finfo.meter_params;
    if (needed == 0 || slot.floats.size() < needed) {
        out.status = DecodedMeterReading::Status::Truncated;
        return out;
    }
    for (size_t i = 0; i < needed; ++i) {
        if (!std::isfinite(slot.floats[i])) {
            out.status = DecodedMeterReading::Status::InvalidNonFinite;
            return out;
        }
    }
    bool all_sentinel = (finfo.legs > 0);
    bool all_silence = (finfo.legs > 0);
    for (uint32_t lg = 0; lg < finfo.legs; ++lg) {
        if (finfo.leg_params > 0) {
            float v = slot.floats[lg * finfo.leg_params];
            out.primary_legs_db.push_back(v);
            if (v > -999.0f) all_sentinel = false;
            if (v > -143.9f) all_silence = false;
        }
    }
    if (all_sentinel) {
        out.status = DecodedMeterReading::Status::SentinelUninitialized;
    } else if (!slot.updated) {
        out.status = DecodedMeterReading::Status::Stale;
    } else if (all_silence) {
        out.status = DecodedMeterReading::Status::SilenceFloor;
    } else {
        out.status = DecodedMeterReading::Status::Ok;
    }
    return out;
}

std::optional<FaderRead002F> decode_fader_002f_reply(const std::vector<uint8_t>& rep, const std::string& vol_guid) {
    if (vol_guid.size() != 36 || rep.size() < 84) return std::nullopt;
    std::vector<uint8_t> needle;
    needle.reserve(72);
    for (char c : vol_guid) {
        needle.push_back(static_cast<uint8_t>(c));
        needle.push_back(0x00);
    }
    size_t pos = find_bytes(rep, needle.data(), needle.size(), 0);
    if (pos == std::string::npos || pos < 12) return std::nullopt;
    uint16_t tag = read_u16_le(rep.data() + pos - 12);
    uint16_t idx = read_u16_le(rep.data() + pos - 10);
    uint32_t ctrl_id = read_u32_le(rep.data() + pos - 8);
    uint32_t nchars = read_u32_le(rep.data() + pos - 4);
    if (tag != 2 || nchars != 36 || idx > 1023 || ctrl_id == 0) return std::nullopt;
    return FaderRead002F{idx, ctrl_id};
}

std::optional<uint16_t> decode_enum_002f_reply(const std::vector<uint8_t>& rep, const std::string& table_guid,
                                               uint16_t max_index) {
    if (table_guid.size() != 36 || rep.size() < 84) return std::nullopt;
    std::vector<uint8_t> needle;
    needle.reserve(72);
    for (char c : table_guid) {
        needle.push_back(static_cast<uint8_t>(c));
        needle.push_back(0x00);
    }
    size_t pos = find_bytes(rep, needle.data(), needle.size(), 0);
    if (pos == std::string::npos || pos < 12) return std::nullopt;
    uint16_t idx = read_u16_le(rep.data() + pos - 10);
    uint32_t ctrl_id = read_u32_le(rep.data() + pos - 8);
    uint32_t nchars = read_u32_le(rep.data() + pos - 4);
    if (nchars != 36 || ctrl_id == 0 || idx > max_index) return std::nullopt;
    return idx;
}

std::vector<uint8_t> build_surface_attr_0046(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                             uint32_t our_node_id, uint32_t local_id,
                                             uint32_t attr_id, uint32_t value) {
    std::array<uint32_t, 29> w{};
    w[0] = pt_node_id;
    w[1] = pt_hid;
    w[2] = pt_gen;
    w[3] = our_node_id;
    w[4] = 3;
    w[7] = 4;
    w[10] = our_node_id;
    w[11] = 1;
    w[14] = 1;
    w[15] = attr_id;
    w[16] = value;
    w[17] = local_id;
    w[18] = 1;
    std::vector<uint8_t> pay;
    pay.reserve(116);
    for (uint32_t x : w) append_u32_be(pay, x);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0046, KIND_ENGINE, pay);
}

std::optional<bool> decode_transport_lamp_002f_reply(const std::vector<uint8_t>& rep, uint32_t handle_id) {
    if (rep.size() < 92 || handle_id == 0) return std::nullopt;
    const uint8_t seq[4] = {0x00, 'S', 'E', 'Q'};
    std::set<bool> candidates;
    size_t start = 0;
    while (true) {
        size_t p = find_bytes(rep, seq, 4, start);
        if (p == std::string::npos) break;
        start = p + 4;
        if (p + 92 > rep.size()) continue;
        uint32_t sz = read_u32_be(rep.data() + p + 4);
        if (sz < 84 || p + 8 + sz > rep.size()) continue;
        uint16_t tag = read_u16_le(rep.data() + p + 8);
        uint16_t val = read_u16_le(rep.data() + p + 10);
        uint32_t owner = read_u32_le(rep.data() + p + 12);
        uint32_t chars = read_u32_le(rep.data() + p + 16);
        if (tag != 2 || owner != handle_id || chars != 36 || val > 1) continue;
        std::string g = decode_utf16le_to_utf8(rep.data() + p + 20, 72);
        if (!looks_like_uuid(g)) continue;
        candidates.insert(val != 0);
    }
    if (candidates.size() != 1) return std::nullopt;
    return *candidates.begin();
}

std::optional<bool> decode_strip_led_002f_reply(const std::vector<uint8_t>& rep) {
    if (rep.size() < 92) return std::nullopt;
    const uint8_t seq[4] = {0x00, 'S', 'E', 'Q'};
    std::set<bool> candidates;
    size_t start = 0;
    while (true) {
        size_t p = find_bytes(rep, seq, 4, start);
        if (p == std::string::npos) break;
        start = p + 4;
        if (p + 92 > rep.size()) continue;
        uint32_t sz = read_u32_be(rep.data() + p + 4);
        if (sz < 84 || p + 8 + sz > rep.size()) continue;
        uint16_t tag = read_u16_le(rep.data() + p + 8);
        uint16_t val = read_u16_le(rep.data() + p + 10);
        uint32_t chars = read_u32_le(rep.data() + p + 16);
        if (tag != 2 || chars != 36 || val > 1) continue;
        std::string g = decode_utf16le_to_utf8(rep.data() + p + 20, 72);
        if (!looks_like_uuid(g)) continue;
        candidates.insert(val != 0);
    }
    if (candidates.size() != 1) return std::nullopt;
    return *candidates.begin();
}

std::vector<uint8_t> build_resolve_subblock_0057(uint32_t pt_node_id, uint32_t parent_hid, uint32_t parent_gen,
                                                 uint32_t mode_or_slot) {
    std::vector<uint8_t> pay = make_handle(pt_node_id, parent_hid, parent_gen, 0);
    append_u32_be(pay, mode_or_slot);
    append_u32_be(pay, 0);
    append_u32_be(pay, 0);
    for (int i = 0; i < 3; ++i) append_seq(pay, 0);
    append_u32_be(pay, 0);
    append_u32_be(pay, 0);
    for (int i = 0; i < 3; ++i) append_seq(pay, 0);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0057, KIND_ENGINE, pay);
}

SubblockResolve0057 parse_resolve_subblock_0057(const std::vector<uint8_t>& rep) {
    SubblockResolve0057 out;
    if (rep.size() >= 20 && rep[0] == '1') {
        uint32_t hid = read_u32_be(rep.data() + 5);
        uint32_t gen = read_u32_be(rep.data() + 9);
        if (hid != 0) {
            out.ok = true;
            out.handle_id = hid;
            out.handle_gen = gen;
            return out;
        }
    }
    if (!rep.empty() && rep.back() == 0x42) {
        out.e_pending = true;
    }
    return out;
}

std::vector<uint8_t> build_get_subblock_param_count_002b(uint32_t pt_node_id, uint32_t blk_hid, uint32_t blk_gen) {
    std::vector<uint8_t> pay = make_handle(pt_node_id, blk_hid, blk_gen, 0);
    append_seq(pay, 0);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x002B, KIND_ENGINE, pay);
}

uint32_t parse_002b_param_count(const std::vector<uint8_t>& rep) {
    auto strs = extract_u16be_ascii_strings(rep, 2, 512);
    uint32_t count = 0;
    for (const auto& s : strs) {
        bool all_digits = !s.empty();
        for (char c : s) {
            if (c < '0' || c > '9') { all_digits = false; break; }
        }
        if (all_digits) ++count;
    }
    return count;
}

std::vector<uint8_t> build_bind_subblock_0041(uint32_t pt_node_id, uint32_t blk_hid, uint32_t blk_gen,
                                              uint32_t our_node_id, uint32_t num_slots, uint32_t slot_base) {
    const std::string base_path = "2ED111B9-B4E6-41C1-8D87-984079537185/6849/10909";
    std::vector<uint8_t> pay;
    append_u32_be(pay, pt_node_id);
    append_u32_be(pay, blk_hid);
    append_u32_be(pay, blk_gen);
    append_u32_be(pay, our_node_id);
    auto our_h = make_handle(our_node_id, slot_base, 1, 8);
    pay.insert(pay.end(), our_h.begin(), our_h.end());
    auto bp = pack_utf16be_ascii(base_path);
    pay.insert(pay.end(), bp.begin(), bp.end());
    append_seq(pay, num_slots);
    for (uint32_t i = 0; i < num_slots; ++i) {
        auto sp = pack_utf16be_ascii(base_path + "/" + std::to_string(10910 + i));
        pay.insert(pay.end(), sp.begin(), sp.end());
        append_u32_be(pay, 0);
        append_u32_be(pay, 0);
        append_u32_be(pay, 7);
        append_u32_be(pay, 0);
        append_u32_be(pay, 0xFFFFFFFFu);
        append_u32_be(pay, 0);
        append_u32_be(pay, our_node_id);
        append_u32_be(pay, slot_base + 1 + i);
        append_u32_be(pay, 1);
        pay.insert(pay.end(), {'0', '0', '0', '0'});
    }
    pay.insert(pay.end(), 20, 0x00);
    append_seq(pay, 0);
    append_seq(pay, 0);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0041, KIND_ENGINE, pay);
}

std::vector<uint8_t> build_activate_subblock_0046(uint32_t pt_node_id, uint32_t blk_hid, uint32_t blk_gen,
                                                  uint32_t our_node_id, uint32_t slot_base, uint32_t seq) {
    std::array<uint32_t, 29> w{};
    w[0] = pt_node_id;
    w[1] = blk_hid;
    w[2] = blk_gen;
    w[3] = our_node_id;
    w[4] = 3;
    w[7] = 4;
    w[9] = 0x2B00u + (seq & 0xFFu);
    w[10] = our_node_id;
    w[11] = 1;
    w[14] = 1;
    w[15] = 0x0C;
    w[16] = 1;
    w[17] = slot_base;
    w[18] = 1;
    std::vector<uint8_t> pay;
    pay.reserve(116);
    for (uint32_t x : w) append_u32_be(pay, x);
    return pack_dof(OBJ_ENGINE, IFACE_ENGINE, 0, 0x0046, KIND_ENGINE, pay);
}

std::vector<SubblockSlot0041> parse_0041_slots(const std::vector<uint8_t>& rep, uint32_t pt_node_id) {
    std::vector<SubblockSlot0041> out;
    if (rep.size() < 36 || pt_node_id == 0) return out;
    uint8_t pt_b[4];
    pt_b[0] = static_cast<uint8_t>((pt_node_id >> 24) & 0xFF);
    pt_b[1] = static_cast<uint8_t>((pt_node_id >> 16) & 0xFF);
    pt_b[2] = static_cast<uint8_t>((pt_node_id >> 8) & 0xFF);
    pt_b[3] = static_cast<uint8_t>(pt_node_id & 0xFF);

    struct Hit { size_t pos; uint32_t hid; uint32_t gen; };
    std::vector<Hit> hits;
    size_t p = 16;
    while (p + 20 <= rep.size()) {
        size_t idx = find_bytes(rep, pt_b, 4, p);
        if (idx == std::string::npos || idx + 20 > rep.size()) break;
        uint32_t hid = read_u32_be(rep.data() + idx + 4);
        uint32_t gen = read_u32_be(rep.data() + idx + 8);
        uint8_t flag_b = rep[idx + 12];
        if (hid > 0 && hid < 0x10000000u && gen >= 1 && gen <= 100000u && (flag_b == '0' || flag_b == '1')) {
            hits.push_back({idx, hid, gen});
            p = idx + 16;
        } else {
            p = idx + 4;
        }
    }

    auto trim_ws = [](std::string s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\0' || s.front() == '\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '\0' || s.back() == '\t')) s.pop_back();
        return s;
    };

    static const uint8_t kLeMarker[9] = {0x00, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    for (size_t k = 0; k < hits.size(); ++k) {
        size_t beg = hits[k].pos;
        size_t end = (k + 1 < hits.size()) ? hits[k + 1].pos : rep.size();
        std::vector<uint8_t> chunk(rep.begin() + beg, rep.begin() + end);

        SubblockSlot0041 sl;
        sl.index = static_cast<uint32_t>(k);
        sl.handle_id = hits[k].hid;
        sl.handle_gen = hits[k].gen;

        std::vector<std::string> be_names;
        auto strs = extract_u16be_ascii_strings(chunk, 2, 80);
        for (const auto& raw_s : strs) {
            std::string s = trim_ws(raw_s);
            if (s.empty() || s.rfind("2ED111B9", 0) == 0) continue;
            if (s.rfind("ProTools ", 0) == 0) {
                auto slash = s.rfind('/');
                if (slash != std::string::npos && sl.tsil_id == 0) {
                    try { sl.tsil_id = static_cast<uint32_t>(std::stoul(s.substr(slash + 1))); } catch (...) {}
                }
                continue;
            }
            if (looks_like_uuid(s)) {
                if (sl.vt_guid.empty()) sl.vt_guid = s;
                continue;
            }
            if (s == "0000" || s == "0100" || s == "1100" || s == "00" || s == "01") continue;
            if (std::find(be_names.begin(), be_names.end(), s) == be_names.end()) {
                be_names.push_back(std::move(s));
            }
        }

        std::vector<std::string> le_labels;
        size_t q = 0;
        size_t first_marker = std::string::npos;
        while (q + 13 <= chunk.size()) {
            size_t m = find_bytes(chunk, kLeMarker, 9, q);
            if (m == std::string::npos || m + 13 > chunk.size()) break;
            if (first_marker == std::string::npos) first_marker = m;
            uint32_t nch = read_u32_le(chunk.data() + m + 9);
            if (nch > 0 && nch <= 160 && m + 13 + nch * 2 <= chunk.size()) {
                std::string lbl = trim_ws(decode_utf16le_to_utf8(chunk.data() + m + 13, nch * 2));
                if (!lbl.empty() && std::find(le_labels.begin(), le_labels.end(), lbl) == le_labels.end()) {
                    le_labels.push_back(std::move(lbl));
                }
            }
            q = m + 9;
        }

        if (first_marker != std::string::npos && first_marker > 0) {
            std::vector<uint8_t> pre(chunk.begin(), chunk.begin() + first_marker);
            for (const auto& raw_s : extract_u16be_ascii_strings(pre, 2, 20)) {
                std::string s = trim_ws(raw_s);
                if (!s.empty() && s.rfind("ProTools ", 0) != 0 && s.rfind("2ED111B9", 0) != 0 && !looks_like_uuid(s)) {
                    sl.initial_display = s;
                    break;
                }
            }
        }

        if (!le_labels.empty()) {
            sl.name = le_labels.front();
            for (size_t i = 1; i < le_labels.size() && sl.short_names.size() < 6; ++i) {
                if (le_labels[i] != sl.name) sl.short_names.push_back(le_labels[i]);
            }
            for (const auto& bn : be_names) {
                if (sl.short_names.size() >= 6) break;
                if (bn != sl.name && std::find(sl.short_names.begin(), sl.short_names.end(), bn) == sl.short_names.end()) {
                    sl.short_names.push_back(bn);
                }
            }
        } else if (!be_names.empty()) {
            sl.name = be_names.front();
            for (size_t i = 1; i < be_names.size() && sl.short_names.size() < 6; ++i) {
                sl.short_names.push_back(be_names[i]);
            }
        }

        if (sl.initial_display == sl.name) sl.initial_display.clear();
        out.push_back(std::move(sl));
    }
    return out;
}

std::vector<std::vector<std::string>> parse_inline_choice_lists(const std::vector<uint8_t>& raw_0041) {
    std::vector<std::vector<std::string>> lists;
    static const uint8_t kMarker[6] = {0x00, 0x11, 0x00, 0x00, 0x00, 0x00};
    size_t idx = 0;
    const size_t n = raw_0041.size();
    while (idx + 20 <= n) {
        size_t pos = find_bytes(raw_0041, kMarker, 6, idx);
        if (pos == std::string::npos || pos + 20 > n) break;
        uint16_t cnt = read_u16_be(raw_0041.data() + pos + 6);
        if (raw_0041[pos + 8] == 0x00 && raw_0041[pos + 9] == 0xFF && raw_0041[pos + 10] == 0xFF &&
            cnt >= 2 && cnt <= 2000) {
            size_t cur = pos + 20;
            std::vector<std::string> items;
            items.reserve(cnt);
            for (uint16_t i = 0; i < cnt; ++i) {
                std::string first_str;
                for (int s = 0; s < 3; ++s) {
                    if (cur + 4 > n) break;
                    uint16_t nch = read_u16_be(raw_0041.data() + cur);
                    cur += 4;
                    if (cur + static_cast<size_t>(nch) * 2 > n) { cur = n; break; }
                    std::string val = decode_utf16be_to_utf8(raw_0041.data() + cur, static_cast<size_t>(nch) * 2);
                    cur += static_cast<size_t>(nch) * 2;
                    if (s == 0) first_str = std::move(val);
                }
                if (cur + 4 <= n && raw_0041[cur] == 0 && raw_0041[cur + 1] == 0 &&
                    raw_0041[cur + 2] == 0 && raw_0041[cur + 3] == 0) {
                    cur += 4;
                }
                while (!first_str.empty() && first_str.front() == ' ') first_str.erase(first_str.begin());
                while (!first_str.empty() && first_str.back() == ' ') first_str.pop_back();
                items.push_back(std::move(first_str));
            }
            if (items.size() > 2 || (!items.empty() && items[0] != "0" && items[0] != "1")) {
                lists.push_back(std::move(items));
            }
            idx = cur;
        } else {
            idx = pos + 2;
        }
    }
    return lists;
}

std::string decode_first_label_002f(const std::vector<uint8_t>& rep) {
    static const uint8_t marker[9] = {0x00, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    size_t m = find_bytes(rep, marker, 9, 0);
    if (m != std::string::npos && m + 13 <= rep.size()) {
        uint32_t nchars = read_u32_le(rep.data() + m + 9);
        if (nchars > 0 && nchars <= 256 && m + 13 + nchars * 2 <= rep.size()) {
            return decode_utf16le_to_utf8(rep.data() + m + 13, nchars * 2);
        }
    }
    return "";
}

std::optional<Feedback0046> parse_feedback_0046(const std::vector<uint8_t>& pay) {
    if (pay.size() != 116) return std::nullopt;
    Feedback0046 fb;
    fb.slot = read_u32_be(pay.data() + 1 * 4);
    fb.w4 = read_u32_be(pay.data() + 4 * 4);
    fb.prim = read_u32_be(pay.data() + 6 * 4);
    fb.val = read_u32_be(pay.data() + 7 * 4);
    fb.w15 = read_u32_be(pay.data() + 15 * 4);
    fb.w16 = read_u32_be(pay.data() + 16 * 4);
    fb.w17 = read_u32_be(pay.data() + 17 * 4);
    return fb;
}

std::optional<ColorEvent007D> parse_color_007d(const std::vector<uint8_t>& pay) {
    if (pay.size() != 116) return std::nullopt;
    ColorEvent007D ev;
    ev.slot = read_u32_be(pay.data() + 1 * 4);
    ev.attr = read_u32_be(pay.data() + 15 * 4);
    ev.argb = read_u32_be(pay.data() + 16 * 4);
    ev.track_hid = read_u32_be(pay.data() + 17 * 4);
    return ev;
}

std::string argb_to_hex_color(uint32_t argb) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%06x", static_cast<unsigned>(argb & 0xFFFFFFu));
    return buf;
}

}  // namespace opendof::core::wire
