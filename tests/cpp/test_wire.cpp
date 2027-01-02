#include "core/wire.hpp"
#include "test_harness.hpp"

#include <limits>
#include <vector>

using namespace opendof::core::wire;

int main() {
    // 1. DofFramer arbitrary chunk boundary reassembly & invalid-length rejection
    {
        std::vector<uint8_t> pay = {1, 2, 3, 4, 5};
        auto raw = pack_dof(OBJ_NODE, IFACE_NODE, 0, 0x0015, KIND_NODE, pay);
        DofFramer framer;
        std::string err;
        std::vector<DofFrame> got;
        for (size_t i = 0; i < raw.size(); i += 3) {
            size_t n = std::min<size_t>(3, raw.size() - i);
            auto f = framer.feed(raw.data() + i, n, err);
            EXPECT_TRUE(err.empty());
            got.insert(got.end(), f.begin(), f.end());
        }
        EXPECT_EQ(got.size(), 1u);
        EXPECT_EQ(got[0].iface, IFACE_NODE);
        EXPECT_EQ(got[0].meth, 0x0015);
        EXPECT_EQ(got[0].payload.size(), 5u);
        EXPECT_TRUE(!framer.has_trailing_bytes());

        // Reject invalid length < 16
        std::vector<uint8_t> bad = {0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0};
        auto bad_f = framer.feed(bad.data(), bad.size(), err);
        EXPECT_TRUE(!err.empty());
        EXPECT_EQ(bad_f.size(), 0u);
    }

    // 2. Rev 5 exact synchronous callback ACKs (0x0004 = 8B zero, 0x0015 = 8B (1,0), 0x0045 = 4B zero, 0x0012 = 56B, 0x004D = 8B)
    {
        auto check_ack = [](uint32_t iface, uint16_t meth, size_t expected_pay_len,
                            const std::vector<uint8_t>& prefix) {
            DofFrame in{OBJ_NODE, iface, 0x11, meth, KIND_NODE, std::vector<uint8_t>(124, 0xAA)};
            auto raw = build_sync_callback_ack(in);
            EXPECT_TRUE(raw.has_value());
            DofFramer fr;
            std::string err;
            auto frames = fr.feed(raw->data(), raw->size(), err);
            EXPECT_TRUE(err.empty());
            EXPECT_EQ(frames.size(), 1u);
            EXPECT_EQ(frames[0].payload.size(), expected_pay_len);
            for (size_t i = 0; i < prefix.size(); ++i) {
                EXPECT_EQ(frames[0].payload[i], prefix[i]);
            }
        };
        check_ack(IFACE_SESSION, 0x0004, 8, {0, 0, 0, 0, 0, 0, 0, 0});
        check_ack(IFACE_NODE, 0x0015, 8, {0, 0, 0, 1, 0, 0, 0, 0});
        check_ack(IFACE_ENGINE, 0x0045, 4, {0, 0, 0, 0});
        check_ack(IFACE_ENGINE, 0x0007, 4, {0, 0, 0, 0});
        check_ack(IFACE_ENGINE, 0x004D, 8, {0, 0, 0, 1, 0, 0, 0, 0});
        check_ack(IFACE_NODE, 0x0012, 56, {0, 0, 0, 0});
    }

    // 3. Strict EUBM 24B packet validation (ver=255 rejected, NaN rejected, valid -30.0 dBFS decoded)
    {
        auto build_eubm = [](uint8_t ver, uint8_t bucket, uint32_t nid, uint16_t s0, uint32_t seq, uint32_t frame, float val, uint8_t flag) {
            std::vector<uint8_t> pkt = {'E', 'U', 'B', 'M', ver, bucket, 0, 0};
            append_u32_le(pkt, nid);
            append_u16_le(pkt, s0);
            append_u16_le(pkt, s0);
            append_u32_le(pkt, seq);
            append_u32_le(pkt, frame);
            append_f32_le(pkt, val);
            pkt.push_back(flag);
            return pkt;
        };

        auto bad_ver = build_eubm(255, 0, 42, 0, 1, 1, -30.0f, 1);
        EXPECT_TRUE(!parse_eubm_packet(bad_ver.data(), bad_ver.size()).has_value());

        auto ok_pkt_bytes = build_eubm(1, 0, 42, 3, 10, 100, -30.0f, 1);
        auto parsed = parse_eubm_packet(ok_pkt_bytes.data(), ok_pkt_bytes.size(), 42);
        EXPECT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->slots.size(), 1u);
        // Mono 1-leg 1-param MeterFormat: legs=1 (bit 27), leg_params=1 (bit 0)
        uint32_t mono_fmt = (1u << 27) | 1u;
        auto dec = decode_eubm_slot_reading(parsed->slots[0], mono_fmt);
        EXPECT_TRUE(dec.status == DecodedMeterReading::Status::Ok);
        EXPECT_NEAR(dec.primary_legs_db[0], -30.0f, 1e-4);

        auto nan_bytes = build_eubm(1, 0, 42, 3, 11, 101, std::numeric_limits<float>::quiet_NaN(), 1);
        auto nan_parsed = parse_eubm_packet(nan_bytes.data(), nan_bytes.size(), 42);
        EXPECT_TRUE(nan_parsed.has_value());
        auto nan_dec = decode_eubm_slot_reading(nan_parsed->slots[0], mono_fmt);
        EXPECT_TRUE(nan_dec.status == DecodedMeterReading::Status::InvalidNonFinite);
    }

    // 4. 0x008D invalid 0xFFFFFFFF rejection
    {
        std::vector<uint8_t> pay;
        // 0 removed
        pay.insert(pay.end(), {0x00, 'S', 'E', 'Q', 0, 0, 0, 0});
        // 1 added (invalid vis_raw = 0xFFFFFFFF)
        pay.insert(pay.end(), {0x00, 'S', 'E', 'Q', 0, 0, 0, 1});
        append_u32_be(pay, 500);
        append_u32_be(pay, 1);
        append_u32_be(pay, 0xFFFFFFFFu);
        append_u32_be(pay, (1u << 27) | 1u);
        pay.insert(pay.end(), {0x00, 'S', 'E', 'Q', 0, 0, 0, 1, 0x01});
        auto d = parse_meter_map_008d(pay);
        EXPECT_EQ(d.added.size(), 0u);
        EXPECT_EQ(d.rejected_invalid.size(), 1u);
    }

    // 5. Automation enum 0x002F decode, 0x002B param count, Attr 80 builder, TSIL value_with_text, inline choice lists
    {
        const std::string guid = "12345678-1234-4123-8123-1234567890AB";
        std::vector<uint8_t> rep(32, 0);
        append_u16_le(rep, 2);   // tag
        append_u16_le(rep, 3);   // enum index = 3 ("Touch")
        append_u32_le(rep, 999); // ctrl_id
        append_u32_le(rep, 36);  // nchars
        for (char c : guid) { rep.push_back(static_cast<uint8_t>(c)); rep.push_back(0); }
        auto idx = decode_enum_002f_reply(rep, guid, 11);
        EXPECT_TRUE(idx.has_value());
        EXPECT_EQ(*idx, 3u);
        EXPECT_TRUE(!decode_enum_002f_reply(rep, guid, 2).has_value());  // out of range rejected

        auto attr80 = build_surface_attr_0046(10, 20, 1, 30, 500, 80, 1);
        EXPECT_EQ(attr80.size(), 4u + 16u + 116u);

        std::vector<uint8_t> r2b;
        for (const char* num : {"1001", "1002", "1003", "notnum"}) {
            for (const char* p = num; *p; ++p) { r2b.push_back(0); r2b.push_back(static_cast<uint8_t>(*p)); }
            r2b.push_back(0); r2b.push_back(0);
        }
        EXPECT_EQ(parse_002b_param_count(r2b), 3u);

        // TSIL value_with_text ("-6.0 dB")
        std::vector<uint8_t> tsil = {'l','e','a','n','h','e','a','n', 0,0,0,0, 0,0,0,0};
        append_u32_le(tsil, 1);       // count = 1
        append_u32_le(tsil, 7777);    // param_id
        append_u32_le(tsil, 0);       // flag
        append_u32_le(tsil, 42);      // raw_int
        append_u32_le(tsil, 0);       // extra1
        append_u32_le(tsil, 2);       // extra2 = 2 strings
        const std::string s1 = "-6.0 dB", s2 = "-6.0";
        append_u32_le(tsil, static_cast<uint32_t>(s1.size()));
        for (char c : s1) { tsil.push_back(static_cast<uint8_t>(c)); tsil.push_back(0); }
        append_u32_le(tsil, static_cast<uint32_t>(s2.size()));
        for (char c : s2) { tsil.push_back(static_cast<uint8_t>(c)); tsil.push_back(0); }
        auto tu = parse_tsil_0000(tsil);
        EXPECT_EQ(tu.size(), 1u);
        EXPECT_EQ(tu[0].param_id, 7777u);
        EXPECT_EQ(tu[0].display, "-6.0 dB");
        EXPECT_EQ(tu[0].short_display, "-6.0");

        // Inline choice list (3 items)
        std::vector<uint8_t> raw41 = {0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0xFF, 0xFF};
        raw41.insert(raw41.end(), 9, 0x00);
        for (const char* item : {"Bus 1-2", "Bus 3-4", "Reverb"}) {
            for (int s = 0; s < 3; ++s) {
                std::string st(item);
                append_u16_be(raw41, static_cast<uint16_t>(st.size()));
                append_u16_be(raw41, 0);
                for (char c : st) { raw41.push_back(0); raw41.push_back(static_cast<uint8_t>(c)); }
            }
            raw41.insert(raw41.end(), 4, 0x00);
        }
        auto lists = parse_inline_choice_lists(raw41);
        EXPECT_EQ(lists.size(), 1u);
        EXPECT_EQ(lists[0].size(), 3u);
        EXPECT_EQ(lists[0][0], "Bus 1-2");
        EXPECT_EQ(lists[0][2], "Reverb");
    }

    // 9. Strictly monotonic 0x0046 sequence stamping helper (must patch ONLY build_control_value_0046!)
    {
        auto cv = build_control_value_0046(0x11223344u, 100u, 1u, 0x77AA1234u, 512u, 0u, 1u, 0u);
        EXPECT_EQ(cv.size(), 136u);
        EXPECT_TRUE(is_control_value_0046_frame(cv.data(), cv.size()));
        EXPECT_TRUE(patch_control_value_0046_seq(cv.data(), cv.size(), 180849u));
        EXPECT_EQ(read_u32_be(cv.data() + 92), 180849u);

        auto cv_rel = build_control_value_0046(0x11223344u, 100u, 1u, 0x77AA1234u, 1u, 0u, 2u, 0u);
        EXPECT_TRUE(patch_control_value_0046_seq(cv_rel.data(), cv_rel.size(), 42u));
        EXPECT_EQ(read_u32_be(cv_rel.data() + 92), 42u);

        // Must NOT touch build_surface_attr_0046, build_activate_subblock_0046, or keepalive 0x0018!
        auto sa = build_surface_attr_0046(0x11223344u, 100u, 1u, 0x77AA1234u, 10u, 0x0Bu, 1u);
        EXPECT_TRUE(!is_control_value_0046_frame(sa.data(), sa.size()));
        EXPECT_TRUE(!patch_control_value_0046_seq(sa.data(), sa.size(), 999u));
        EXPECT_EQ(read_u32_be(sa.data() + 92), 1u);

        auto sb = build_activate_subblock_0046(0x11223344u, 100u, 1u, 0x77AA1234u, 200u, 7u);
        EXPECT_TRUE(!is_control_value_0046_frame(sb.data(), sb.size()));
        EXPECT_TRUE(!patch_control_value_0046_seq(sb.data(), sb.size(), 999u));
        EXPECT_EQ(read_u32_be(sb.data() + 92), 1u);

        auto ka = build_keepalive_0018(0x77AA1234u);
        EXPECT_TRUE(!is_control_value_0046_frame(ka.data(), ka.size()));
    }

    return opendof::test::report_and_exit("test_wire");
}
