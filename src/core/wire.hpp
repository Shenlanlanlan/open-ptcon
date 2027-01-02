#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace opendof::core::wire {

// Verified EuDOF Object / Interface / Kind constants (Phase 1 Rev 5).
constexpr uint32_t OBJ_ENGINE = 0x00000010;
constexpr uint32_t IFACE_ENGINE = 0xC4BD3600;
constexpr uint16_t KIND_ENGINE = 3;

constexpr uint32_t OBJ_NODE = 0x000002CD;
constexpr uint32_t IFACE_NODE = 0x967A2F2C;
constexpr uint16_t KIND_NODE = 2;

constexpr uint32_t OBJ_SESSION = 0x000004C2;
constexpr uint32_t IFACE_SESSION = 0x2C390D58;
constexpr uint16_t KIND_SESSION = 1;
constexpr uint32_t OBJ_ATTR = OBJ_SESSION;
constexpr uint32_t IFACE_ATTR = IFACE_SESSION;
constexpr uint16_t KIND_ATTR = KIND_SESSION;

// Verified Pro Tools attribute IDs
constexpr uint32_t ATTR_NODE_ATTENTION_TRACK = 0x4D;
constexpr uint32_t ATTR_NODE_METER_API_SURFACE = 0x5E;
constexpr uint32_t ATTR_NODE_METER_API_PROC = 0x5F;
constexpr uint32_t ATTR_NODE_METER_ADDR = 0x62;
constexpr uint32_t ATTR_NODE_LEFTMOST_BANK = 0x71;
constexpr uint32_t ATTR_NODE_DAW_CLICK_FOCUS = 0x7F;
constexpr uint32_t ATTR_PROC_CLICK_FOCUS_AREA = 0x80;
constexpr uint32_t ATTR_PROC_PID = 4;

// Verified strip role indices (0x0067) & p23 function IDs
constexpr uint32_t PT_ROLE_FADER = 0;
constexpr uint32_t PT_ROLE_SOLO = 7;
constexpr uint32_t PT_ROLE_SELECT = 8;
constexpr uint32_t PT_ROLE_RECORD_LED = 9;
constexpr uint32_t PT_ROLE_RECORD_ARM = 10;
constexpr uint32_t PT_ROLE_INPUT_MONITOR = 15;
constexpr uint32_t PT_ROLE_AUTO_MODE = 19;

constexpr uint32_t P23_TRACK_NAME = 1;
constexpr uint32_t P23_VOLUME_FADER = 6;
constexpr uint32_t P23_INPUT_MONITOR = 7;
constexpr uint32_t P23_SOLO = 9;
constexpr uint32_t P23_SELECT = 10;
constexpr uint32_t P23_FUNCTION_ROUTER = 21;
constexpr uint32_t P23_METER_MAIN = 63;
constexpr uint32_t P23_METER_GR = 73;
constexpr uint32_t P23_RECORD_ARM = 100;
constexpr uint32_t P23_METER_PEC_DIRECT = 111;

constexpr uint32_t MAX_DOF_FRAME_BYTES = 16u * 1024u * 1024u;

constexpr std::array<uint32_t, 32> METER_BUCKET_SIZES = {
    4,  8,  13, 17, 21, 25, 29, 33, 37, 42, 46, 50, 54, 58, 62, 66,
    70, 74, 78, 82, 86, 90, 94, 98, 102, 106, 110, 114, 118, 122, 126, 130
};

struct DofFrame {
    uint32_t obj{0};
    uint32_t iface{0};
    uint32_t flags{0};
    uint16_t meth{0};
    uint16_t kind{0};
    std::vector<uint8_t> payload;
};

// Streaming frame parser safe across arbitrary TCP chunk boundaries & timeouts.
class DofFramer {
public:
    explicit DofFramer(uint32_t max_bytes = MAX_DOF_FRAME_BYTES) : max_bytes_(max_bytes) {}

    // Returns decoded frames; sets error_out non-empty on invalid frame length (clearing buffer).
    std::vector<DofFrame> feed(const uint8_t* data, size_t len, std::string& error_out);
    bool has_trailing_bytes() const { return !buf_.empty(); }
    void clear() { buf_.clear(); }

private:
    uint32_t max_bytes_;
    std::vector<uint8_t> buf_;
};

// Endian helpers
void append_u16_be(std::vector<uint8_t>& out, uint16_t v);
void append_u32_be(std::vector<uint8_t>& out, uint32_t v);
void append_i32_be(std::vector<uint8_t>& out, int32_t v);
void append_u16_le(std::vector<uint8_t>& out, uint16_t v);
void append_u32_le(std::vector<uint8_t>& out, uint32_t v);
void append_f32_le(std::vector<uint8_t>& out, float v);

uint16_t read_u16_be(const uint8_t* p);
uint32_t read_u32_be(const uint8_t* p);
int32_t read_i32_be(const uint8_t* p);
uint16_t read_u16_le(const uint8_t* p);
uint32_t read_u32_le(const uint8_t* p);
float read_f32_be(const uint8_t* p);
float read_f32_le(const uint8_t* p);

std::vector<uint8_t> pack_ascii(const std::string& s);
std::vector<uint8_t> pack_utf16be_ascii(const std::string& utf8);
std::string decode_utf16be_to_utf8(const uint8_t* data, size_t bytes);
std::string decode_utf16le_to_utf8(const uint8_t* data, size_t bytes);

std::vector<uint8_t> pack_dof(const DofFrame& frame);
std::vector<uint8_t> pack_dof(uint32_t obj, uint32_t iface, uint32_t flags,
                              uint16_t meth, uint16_t kind, const std::vector<uint8_t>& payload);
std::vector<uint8_t> make_handle(uint32_t node_id, uint32_t hid, uint32_t gen, uint32_t flags = 0);

// Exact Rev 5 synchronous callback ACK frame builders (zero ambiguity).
std::optional<std::vector<uint8_t>> build_sync_callback_ack(const DofFrame& inbound);

// Wire builders for core EuDOF operations.
std::vector<uint8_t> build_keepalive_0018(uint32_t our_node_id);
std::vector<uint8_t> build_attach_000b(const std::string& svc_name, const std::string& surf_guid,
                                       uint32_t our_node_id, const std::string& surface_class = "Artist");
std::vector<uint8_t> build_control_value_0046(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                              uint32_t our_node_id, uint32_t value,
                                              uint32_t event_type, uint32_t component, uint32_t seq);
// Returns true iff frame is a build_control_value_0046 packet (136 bytes, w4 in {1,2}, w10=w14=w15=0).
bool is_control_value_0046_frame(const uint8_t* frame, size_t len);
// Stamps big-endian w[18] (bytes 92..95) in-place right before TCP send so coalescing/concurrency never gaps seq.
bool patch_control_value_0046_seq(uint8_t* frame, size_t len, uint32_t seq);
std::vector<uint8_t> build_surface_attr_0046(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                             uint32_t our_node_id, uint32_t local_id,
                                             uint32_t attr_id, uint32_t value);
std::vector<uint8_t> build_processor_attr_006f(uint32_t pt_node_id, uint32_t track_hid, uint32_t track_gen,
                                               uint32_t our_node_id, uint32_t local_proc_id,
                                               uint32_t attr_id, uint32_t value, uint32_t local_proc_gen = 1);
std::vector<uint8_t> build_assign_surface_0014(uint32_t pt_node_id, uint32_t track_hid, uint32_t track_gen,
                                               uint32_t our_node_id, uint32_t local_proc_id,
                                               uint32_t local_proc_gen, uint32_t fn_p23, uint32_t local_slot,
                                               const std::string& tag_path);
std::vector<uint8_t> build_bind_control_002f(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                             uint32_t our_node_id, uint32_t ntype, uint32_t p23, uint32_t slot);
std::vector<uint8_t> build_unbind_control_0088(uint32_t pt_node_id, uint32_t pt_hid, uint32_t pt_gen,
                                               uint32_t our_node_id, uint32_t local_slot);
std::vector<uint8_t> build_node_int_attr_0013(uint32_t attr_id, uint32_t value);
std::vector<uint8_t> build_node_str_attr_0013(uint32_t attr_id, const std::string& value);
std::vector<uint8_t> build_get_node_str_attr_0001(uint32_t attr_id);
std::vector<uint8_t> build_get_proc_str_attr_0018(uint32_t pt_node_id, uint32_t hid, uint32_t gen, uint32_t attr_id);
std::string parse_utf16be_len_prefixed_reply(const std::vector<uint8_t>& rep);
std::vector<uint8_t> build_meter_sub_0087(uint32_t our_node_id,
                                          const std::vector<std::pair<uint32_t, uint32_t>>& remove_pairs,
                                          const std::vector<std::pair<uint32_t, uint32_t>>& add_pairs);
std::vector<uint8_t> build_connect_0001();
std::vector<uint8_t> build_root_handles_0002();
std::vector<uint8_t> build_get_session_info_000a();
std::vector<uint8_t> build_get_prop_bag_0021(uint32_t pt_node_id, uint32_t hid, uint32_t gen);
std::vector<uint8_t> build_get_children_0067(uint32_t pt_node_id, uint32_t hid, uint32_t gen);
std::vector<uint8_t> build_get_leaves_002a(uint32_t pt_node_id, uint32_t hid, uint32_t gen);

struct LeafEntry002A {
    std::string name;
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
    uint32_t node_type{0};
};
std::vector<LeafEntry002A> parse_002a_leaves(const std::vector<uint8_t>& pay);

struct PropBag0021 {
    std::string prop_03_guid_or_name;
    std::string prop_1e_alt_guid;
    std::string prop_2c_track_type;
    uint32_t prop_2d_color_argb{0};
};
PropBag0021 parse_prop_bag_0021(const std::vector<uint8_t>& rep);
std::vector<std::pair<uint32_t, uint32_t>> parse_root_handles_0002(const std::vector<uint8_t>& rep);
std::vector<std::string> extract_u16be_ascii_strings(const std::vector<uint8_t>& data, size_t min_len = 2, size_t max_count = 20);

// Decoders for Pro Tools replies & callbacks.
struct ChildEntry0067 {
    std::string name;
    uint32_t node_id{0};
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
    uint32_t role{0};
    uint32_t node_type{0};
    uint32_t func_p23{0};
};
std::vector<ChildEntry0067> parse_0067_children(const std::vector<uint8_t>& pay);

struct AssignResult0014 {
    bool ok{false};
    int32_t function_id{0};
    uint32_t meter_id{0};
    uint32_t meter_gen{0};
};
AssignResult0014 parse_0014_reply(const std::vector<uint8_t>& rep);

struct ValueTableEntry {
    uint32_t index{0};
    float fval{0.0f};
    std::string long_label;
    std::string med_label;
    std::string short_label;
};
struct ValueTable0007 {
    std::string guid;
    std::vector<ValueTableEntry> entries;
};
ValueTable0007 parse_value_table_0007(const std::vector<uint8_t>& pay);

struct TsilUpdate {
    uint32_t param_id{0};
    uint32_t flag{0};
    enum class Kind { Int, Float, ValueWithText } kind{Kind::Int};
    uint32_t raw_int{0};
    float fval{0.0f};
    std::string display;
    std::string short_display;
};
std::vector<TsilUpdate> parse_tsil_0000(const std::vector<uint8_t>& pay);

struct MeterFormatInfo {
    uint32_t legs{0};
    uint32_t leg_params{0};
    uint32_t meter_params{0};
    uint32_t total_params{0};
    int32_t bucket{-1};
};
MeterFormatInfo decode_meter_format(uint32_t fmt);

struct MeterDesc008D {
    uint32_t meter_id{0};
    uint32_t meter_gen{0};
    uint32_t vis_raw{0};
    uint16_t slot_index{0};
    uint32_t format_raw{0};
    int32_t bucket{-1};
    uint32_t legs{0};
    uint32_t leg_params{0};
    uint32_t meter_params{0};
};
struct MeterInvalid008D {
    uint32_t meter_id{0};
    uint32_t meter_gen{0};
    uint32_t vis_raw{0};
    uint32_t format_raw{0};
};
struct MeterDelta008D {
    std::vector<std::pair<uint32_t, uint32_t>> removed;
    std::vector<MeterDesc008D> added;
    std::vector<MeterInvalid008D> rejected_invalid;
};
MeterDelta008D parse_meter_map_008d(const std::vector<uint8_t>& pay);

struct EubmSlotData {
    uint16_t slot_index{0};
    uint8_t flag{0};
    bool updated{false};
    std::vector<float> floats;
};
struct EubmPacket {
    uint8_t version{0};
    uint8_t bucket{0};
    uint32_t node_id{0};
    uint16_t first_slot{0};
    uint16_t last_slot{0};
    uint32_t seq{0};
    uint32_t frame{0};
    std::vector<EubmSlotData> slots;
};
std::optional<EubmPacket> parse_eubm_packet(const uint8_t* data, size_t len,
                                            std::optional<uint32_t> expected_node_id = std::nullopt);

struct DecodedMeterReading {
    enum class Status { Ok, SilenceFloor, SentinelUninitialized, Stale, InvalidNonFinite, Truncated } status{Status::Truncated};
    bool updated{false};
    std::vector<float> primary_legs_db;
};
DecodedMeterReading decode_eubm_slot_reading(const EubmSlotData& slot, uint32_t fmt_raw);

struct FaderRead002F {
    uint16_t index{0};
    uint32_t control_id{0};
};
std::optional<FaderRead002F> decode_fader_002f_reply(const std::vector<uint8_t>& rep, const std::string& vol_guid);
std::optional<uint16_t> decode_enum_002f_reply(const std::vector<uint8_t>& rep, const std::string& table_guid,
                                               uint16_t max_index);
std::optional<bool> decode_transport_lamp_002f_reply(const std::vector<uint8_t>& rep, uint32_t handle_id);
std::optional<bool> decode_strip_led_002f_reply(const std::vector<uint8_t>& rep);
std::string decode_first_label_002f(const std::vector<uint8_t>& rep);

// Sub-block resolution & parameter binding (Pan / 3D Panner / Inserts / Sends)
std::vector<uint8_t> build_resolve_subblock_0057(uint32_t pt_node_id, uint32_t parent_hid, uint32_t parent_gen,
                                                 uint32_t mode_or_slot);
struct SubblockResolve0057 {
    bool ok{false};
    bool e_pending{false};
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
};
SubblockResolve0057 parse_resolve_subblock_0057(const std::vector<uint8_t>& rep);

std::vector<uint8_t> build_get_subblock_param_count_002b(uint32_t pt_node_id, uint32_t blk_hid, uint32_t blk_gen);
uint32_t parse_002b_param_count(const std::vector<uint8_t>& rep);

std::vector<uint8_t> build_bind_subblock_0041(uint32_t pt_node_id, uint32_t blk_hid, uint32_t blk_gen,
                                              uint32_t our_node_id, uint32_t num_slots, uint32_t slot_base);
std::vector<uint8_t> build_activate_subblock_0046(uint32_t pt_node_id, uint32_t blk_hid, uint32_t blk_gen,
                                                  uint32_t our_node_id, uint32_t slot_base, uint32_t seq);
struct SubblockSlot0041 {
    uint32_t index{0};
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
    uint32_t tsil_id{0};
    std::string name;
    std::vector<std::string> short_names;
    std::string initial_display;
    std::string vt_guid;
};
std::vector<SubblockSlot0041> parse_0041_slots(const std::vector<uint8_t>& rep, uint32_t pt_node_id);
std::vector<std::vector<std::string>> parse_inline_choice_lists(const std::vector<uint8_t>& raw_0041);

struct Feedback0046 {
    uint32_t slot{0};
    uint32_t w4{0};
    uint32_t prim{0};
    uint32_t val{0};
    uint32_t w15{0};
    uint32_t w16{0};
    uint32_t w17{0};
};
std::optional<Feedback0046> parse_feedback_0046(const std::vector<uint8_t>& pay);

struct ColorEvent007D {
    uint32_t slot{0};
    uint32_t attr{0};
    uint32_t argb{0};
    uint32_t track_hid{0};
};
std::optional<ColorEvent007D> parse_color_007d(const std::vector<uint8_t>& pay);
std::string argb_to_hex_color(uint32_t argb);

}  // namespace opendof::core::wire
