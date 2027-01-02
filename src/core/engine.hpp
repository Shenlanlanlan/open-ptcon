#pragma once

#include "core/meter_engine.hpp"
#include "core/metrics.hpp"
#include "core/ordered_send_queue.hpp"
#include "core/slot_allocator.hpp"
#include "core/topology_subscription.hpp"
#include "core/types.hpp"
#include "core/wire.hpp"
#include "platform/platform.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace opendof::core {

struct HostFeedbackEvent {
    enum class Kind {
        HostStateChanged,
        TracksUpdated,
        FaderChanged,
        SwitchChanged,
        MeterChanged,
        TransportChanged,
        DawFocusChanged,
        DawLeftmostBankChanged,
        AttentionChanged,
        TrackColorChanged,
        PanParamChanged
    } kind{Kind::HostStateChanged};

    HostState host_state{HostState::WaitingProTools};
    TrackKey track;
    uint32_t track_index{0};
    float value_norm{0.0f};
    uint32_t raw_int{0};
    uint32_t max_val{0};
    std::string display_text;
    std::string switch_name;
    bool bool_value{false};
    MeterAvailability meter_avail{MeterAvailability::Unavailable};
    float meter_db{-144.0f};
    uint32_t meter_func{63};
    int64_t event_mono_ms{0};
};

enum class CoexistenceMode {
    Auto,            // Automatically yield 0x71 Bank-Link writes whenever EuControl.app is detected
    Standalone,      // Full bidirectional Bank-Link PT (0x71 write + 0x7F follow)
    CoexistPassive,  // Always yield 0x71 Bank-Link writes to Avid S1/EuControl; keep 0x7F focus follow & controls live
    CoexistLinkS1    // Experimental bidirectional S1 Link: follow 0x71/0x4D/0x7F from PT/S1 AND allow writing 0x71 back
};

inline std::string coexistence_mode_name(CoexistenceMode m) {
    switch (m) {
        case CoexistenceMode::Auto: return "auto";
        case CoexistenceMode::Standalone: return "standalone";
        case CoexistenceMode::CoexistPassive: return "coexist_passive";
        case CoexistenceMode::CoexistLinkS1: return "coexist_link_s1";
    }
    return "auto";
}

inline CoexistenceMode parse_coexistence_mode(const std::string& s) {
    if (s == "standalone" || s == "Standalone") return CoexistenceMode::Standalone;
    if (s == "coexist_passive" || s == "passive" || s == "coexist") return CoexistenceMode::CoexistPassive;
    if (s == "coexist_link_s1" || s == "link_s1" || s == "CoexistLinkS1") return CoexistenceMode::CoexistLinkS1;
    return CoexistenceMode::Auto;
}

struct CoexistenceStatus {
    CoexistenceMode mode{CoexistenceMode::Auto};
    bool protools_running{false};
    bool eucontrol_running{false};
    bool mc_client_running{false};
    bool bank_link_write_suppressed{false};
    uint32_t our_node_id{0};
    std::string our_mdns_service;
    int32_t daw_leftmost_track_idx{-1};
    std::string daw_leftmost_track_name;
    std::string daw_leftmost_raw_pid;
    int32_t daw_attention_track_idx{-1};
    std::string daw_attention_track_name;
    int32_t daw_focus_track_idx{-1};
    std::string daw_focus_track_name;
    std::vector<std::string> recent_node_callbacks;
};

struct LiveFaderReadback {
    bool ok{false};
    uint16_t index{0};
    float db{-144.0f};
    std::string label;
};

// Abstract core engine interface consumed by surface-bridge (decoupled & IPC-ready).
class ICoreEngine {
public:
    using FeedbackCb = std::function<void(const HostFeedbackEvent&)>;
    virtual ~ICoreEngine() = default;

    virtual void set_feedback_callback(FeedbackCb cb) = 0;
    virtual HostState host_state() const = 0;
    virtual IdentitySnapshot identity() const = 0;
    virtual std::vector<TrackSnapshot> tracks() const = 0;
    virtual std::string session_name() const = 0;

    virtual bool acquire_strip(const TrackKey& track, const std::string& consumer_id) = 0;
    virtual bool release_strip(const TrackKey& track, const std::string& consumer_id) = 0;
    virtual void refresh_strip_values(const TrackKey& track) { (void)track; }
    virtual void notify_bank_leftmost(const TrackKey& leftmost_track, uint32_t bank_width) = 0;

    virtual bool begin_fader_touch(const std::string& device_id, uint64_t gesture_id,
                                   const TrackKey& track, bool capacitive) = 0;
    virtual bool set_fader_norm(const std::string& device_id, uint64_t gesture_id,
                                const TrackKey& track, float norm_0_to_1) = 0;
    virtual bool end_fader_touch(const std::string& device_id, uint64_t gesture_id,
                                 const TrackKey& track) = 0;
    virtual bool set_pan_norm(const std::string& device_id, uint64_t gesture_id,
                              const TrackKey& track, float pan_neg1_to_1) = 0;
    virtual bool set_pan_3d(const std::string& device_id, uint64_t gesture_id,
                            const TrackKey& track, float x, float y, float z) = 0;
    virtual bool set_track_switch(const std::string& device_id, const TrackKey& track,
                                  const std::string& sw_name, bool on, bool is_toggle = false) = 0;
    virtual bool set_transport(const std::string& device_id, const std::string& cmd, bool on) = 0;
    virtual bool set_attention_track(const TrackKey& track) { (void)track; return false; }
    virtual bool clear_attention_track() { return false; }
    virtual void record_device_rx_latency_ms(double ms) { (void)ms; }

    // Advanced EUCON core features (Automation Mode, AAX Plugins, Sends/I/O, Global Commands, Pan Readback).
    virtual std::optional<std::string> read_automation_mode(const TrackKey& track) { (void)track; return std::nullopt; }
    virtual AutoModeResult set_automation_mode(const TrackKey& track, const std::string& mode_name_or_idx) {
        (void)track; (void)mode_name_or_idx; return {};
    }
    virtual std::vector<PluginParamInfo> get_pan_params(const TrackKey& track) { (void)track; return {}; }
    virtual bool set_pan_2d_touch(const TrackKey& track, bool touch_on, const std::string& channel = "auto") {
        (void)track; (void)touch_on; (void)channel; return false;
    }
    virtual bool set_pan_2d_xy(const TrackKey& track, int32_t x_0_100, int32_t y_0_100,
                               bool auto_touch = false, const std::string& channel = "auto") {
        (void)track; (void)x_0_100; (void)y_0_100; (void)auto_touch; (void)channel; return false;
    }
    virtual bool set_pan_param_touch(const TrackKey& track, const std::string& param_name, bool touch_on) {
        (void)track; (void)param_name; (void)touch_on; return false;
    }
    virtual PluginActionResult set_pan_param_value(const TrackKey& track, const std::string& param_name,
                                                   uint32_t raw_val, bool auto_touch = true,
                                                   bool allow_size_zero = false) {
        (void)track; (void)param_name; (void)raw_val; (void)auto_touch; (void)allow_size_zero; return {};
    }
    virtual std::vector<PluginSlotInfo> list_track_plugins(const TrackKey& track) { (void)track; return {}; }
    virtual std::vector<PluginParamInfo> get_plugin_parameters(const TrackKey& track, uint32_t slot_index) {
        (void)track; (void)slot_index; return {};
    }
    virtual PluginActionResult set_plugin_param_delta(const TrackKey& track, uint32_t slot_index,
                                                      const std::string& param_name_or_idx, int32_t delta) {
        (void)track; (void)slot_index; (void)param_name_or_idx; (void)delta; return {};
    }
    virtual PluginActionResult toggle_plugin_bypass(const TrackKey& track, uint32_t slot_index) {
        (void)track; (void)slot_index; return {};
    }
    virtual PluginActionResult set_plugin_window(const TrackKey& track, uint32_t slot_index, bool open) {
        (void)track; (void)slot_index; (void)open; return {};
    }
    virtual PluginCatalogInfo list_plugin_catalog(const TrackKey& track, uint32_t slot_index = 0,
                                                  const std::string& category_filter = "",
                                                  bool multi_mono = false) {
        (void)track; (void)slot_index; (void)category_filter; (void)multi_mono; return {};
    }
    virtual PluginActionResult mount_plugin(const TrackKey& track, uint32_t slot_index,
                                            const std::string& plugin_name,
                                            const std::string& category_hint = "",
                                            bool multi_mono = false) {
        (void)track; (void)slot_index; (void)plugin_name; (void)category_hint; (void)multi_mono; return {};
    }
    virtual std::vector<SendSlotInfo> list_track_sends(const TrackKey& track) { (void)track; return {}; }
    virtual IoAssignOptions list_io_assign_options(const TrackKey& track, const std::string& target,
                                                   uint32_t send_slot_index = 0) {
        (void)track; (void)target; (void)send_slot_index; return {};
    }
    virtual RouteAssignResult assign_io_or_send(const TrackKey& track, const std::string& target,
                                                const std::string& category_kw, int32_t delta,
                                                uint32_t send_slot_index = 0) {
        (void)track; (void)target; (void)category_kw; (void)delta; (void)send_slot_index; return {};
    }
    virtual PluginActionResult set_send_level_delta(const TrackKey& track, uint32_t send_slot_index, int32_t delta) {
        (void)track; (void)send_slot_index; (void)delta; return {};
    }
    virtual std::vector<CommandInfo> list_commands(bool force_refresh = false) { (void)force_refresh; return {}; }
    virtual PluginActionResult execute_command(const std::string& query) { (void)query; return {}; }

    virtual void on_device_disconnected(const std::string& device_id) = 0;
    virtual void tick_timeouts(int64_t non_capacitive_touch_timeout_ms) = 0;
    virtual std::string diagnostics_json() const = 0;
    virtual CoexistenceStatus coexistence_status() const { return {}; }
    virtual void set_coexistence_mode(CoexistenceMode mode) { (void)mode; }
};

// Production C++20 EuDOFEngine (real local Pro Tools EuDOF/EUBM transport + dry-run mode).
class EuDOFEngine final : public ICoreEngine {
public:
    EuDOFEngine(std::unique_ptr<platform::IPlatform> platform, bool dry_run = false);
    ~EuDOFEngine() override;

    bool start(bool async_connect = false);
    void stop();

    // Live Pro Tools helpers (also usable directly by live verification harnesses).
    bool refresh_tracks_live();
    LiveFaderReadback read_fader_live_002f(const TrackKey& track);

    // Handle an inbound Pro Tools callback frame (wired to live callback socket AND callable offline).
    void handle_inbound_callback_frame(const wire::DofFrame& frame,
                                       const std::function<bool(const std::vector<uint8_t>&)>& ack_writer);

    SlotAllocator& slot_allocator() { return allocator_; }
    MetricsCollector& metrics() { return metrics_; }
    TopologyAndSubscriptionManager& topology() { return topology_; }
    MeterEngine& meter_engine() { return meter_engine_; }
    OrderedSendQueue& send_queue() { return send_queue_; }

    // ICoreEngine implementation
    void set_feedback_callback(FeedbackCb cb) override;
    HostState host_state() const override;
    IdentitySnapshot identity() const override;
    std::vector<TrackSnapshot> tracks() const override;
    std::string session_name() const override;

    bool acquire_strip(const TrackKey& track, const std::string& consumer_id) override;
    bool release_strip(const TrackKey& track, const std::string& consumer_id) override;
    void refresh_strip_values(const TrackKey& track) override;
    void notify_bank_leftmost(const TrackKey& leftmost_track, uint32_t bank_width) override;

    bool begin_fader_touch(const std::string& device_id, uint64_t gesture_id,
                           const TrackKey& track, bool capacitive) override;
    bool set_fader_norm(const std::string& device_id, uint64_t gesture_id,
                        const TrackKey& track, float norm_0_to_1) override;
    bool end_fader_touch(const std::string& device_id, uint64_t gesture_id,
                         const TrackKey& track) override;
    bool set_pan_norm(const std::string& device_id, uint64_t gesture_id,
                      const TrackKey& track, float pan_neg1_to_1) override;
    bool set_pan_3d(const std::string& device_id, uint64_t gesture_id,
                    const TrackKey& track, float x, float y, float z) override;
    bool set_track_switch(const std::string& device_id, const TrackKey& track,
                          const std::string& sw_name, bool on, bool is_toggle = false) override;
    bool set_transport(const std::string& device_id, const std::string& cmd, bool on) override;
    bool set_attention_track(const TrackKey& track) override;
    bool clear_attention_track() override;
    void record_device_rx_latency_ms(double ms) override;

    std::optional<std::string> read_automation_mode(const TrackKey& track) override;
    AutoModeResult set_automation_mode(const TrackKey& track, const std::string& mode_name_or_idx) override;
    std::vector<PluginParamInfo> get_pan_params(const TrackKey& track) override;
    bool set_pan_2d_touch(const TrackKey& track, bool touch_on, const std::string& channel = "auto") override;
    bool set_pan_2d_xy(const TrackKey& track, int32_t x_0_100, int32_t y_0_100,
                       bool auto_touch = false, const std::string& channel = "auto") override;
    bool set_pan_param_touch(const TrackKey& track, const std::string& param_name, bool touch_on) override;
    PluginActionResult set_pan_param_value(const TrackKey& track, const std::string& param_name,
                                           uint32_t raw_val, bool auto_touch = true,
                                           bool allow_size_zero = false) override;
    std::vector<PluginSlotInfo> list_track_plugins(const TrackKey& track) override;
    std::vector<PluginParamInfo> get_plugin_parameters(const TrackKey& track, uint32_t slot_index) override;
    PluginActionResult set_plugin_param_delta(const TrackKey& track, uint32_t slot_index,
                                              const std::string& param_name_or_idx, int32_t delta) override;
    PluginActionResult toggle_plugin_bypass(const TrackKey& track, uint32_t slot_index) override;
    PluginActionResult set_plugin_window(const TrackKey& track, uint32_t slot_index, bool open) override;
    PluginCatalogInfo list_plugin_catalog(const TrackKey& track, uint32_t slot_index = 0,
                                          const std::string& category_filter = "",
                                          bool multi_mono = false) override;
    PluginActionResult mount_plugin(const TrackKey& track, uint32_t slot_index,
                                    const std::string& plugin_name,
                                    const std::string& category_hint = "",
                                    bool multi_mono = false) override;
    std::vector<SendSlotInfo> list_track_sends(const TrackKey& track) override;
    IoAssignOptions list_io_assign_options(const TrackKey& track, const std::string& target,
                                           uint32_t send_slot_index = 0) override;
    RouteAssignResult assign_io_or_send(const TrackKey& track, const std::string& target,
                                        const std::string& category_kw, int32_t delta,
                                        uint32_t send_slot_index = 0) override;
    PluginActionResult set_send_level_delta(const TrackKey& track, uint32_t send_slot_index, int32_t delta) override;
    std::vector<CommandInfo> list_commands(bool force_refresh = false) override;
    PluginActionResult execute_command(const std::string& query) override;

    void on_device_disconnected(const std::string& device_id) override;
    void tick_timeouts(int64_t non_capacitive_touch_timeout_ms) override;
    std::string diagnostics_json() const override;
    CoexistenceStatus coexistence_status() const override;
    void set_coexistence_mode(CoexistenceMode mode) override;

private:
    void init_dry_run_tracks();
    void emit_feedback(const HostFeedbackEvent& ev);
    void set_host_state(HostState s);
    bool wire_send_tcp(const std::vector<uint8_t>& frame, std::string& err_out);
    std::optional<wire::DofFrame> rpc_call(const std::vector<uint8_t>& req_frame,
                                           uint32_t expect_iface, uint16_t expect_meth,
                                           int timeout_ms = 5000, bool taint_on_timeout = true);
    bool connect_and_attach_live();
    void teardown_live_connection();
    void supervisor_loop();
    void resolve_transport_commands_live(const std::vector<std::pair<uint32_t, uint32_t>>& cmd_roots);
    void callback_server_loop(int listen_fd, uint64_t epoch);
    void keepalive_loop(uint64_t epoch);
    void udp_meter_loop(int udp_fd, uint64_t epoch);
    std::optional<ControlHandle> resolve_track_control(const TrackKey& track, uint32_t p23,
                                                       std::optional<uint32_t> pt_role = std::nullopt) const;
    std::optional<bool> read_strip_led_live_002f(const TrackKey& track, uint32_t pt_role);
    std::optional<bool> read_transport_lamp_live_002f(const std::string& cmd);
    void sync_transport_lamps_live();
    struct CachedPanAxes {
        std::optional<ControlHandle> pan_primary;
        std::optional<ControlHandle> front_rear;
        std::optional<ControlHandle> height_z;
        bool resolved{false};
    };
    CachedPanAxes resolve_pan_axes_live(const TrackKey& track);
    std::optional<std::pair<uint32_t, uint32_t>> resolve_subblock_live(uint32_t parent_hid, uint32_t parent_gen,
                                                                       uint32_t mode_or_slot, int retries = 10,
                                                                       int retry_delay_ms = 100);
    uint32_t get_subblock_param_count_live(uint32_t blk_hid, uint32_t blk_gen);
    bool bind_subblock_params_live(uint32_t blk_hid, uint32_t blk_gen, uint32_t num_slots,
                                   std::vector<wire::SubblockSlot0041>& slots_out,
                                   std::vector<uint8_t>* raw_out = nullptr,
                                   bool activate = false);
    std::optional<wire::TsilUpdate> nudge_knob_live(uint32_t param_hid, uint32_t param_gen,
                                                    int32_t delta, uint32_t tsil_id = 0);
    bool confirm_assign_handle_live(const TrackKey& track, uint32_t hid, uint32_t gen);
    std::string label_for_fader_index(uint16_t idx) const;
    std::string format_fader_db(float norm) const;
    void enqueue_touch_releases(const std::vector<TouchReleaseDecision>& releases);

    // Lock acquisition order (strictly acyclic):
    //   rpc_mu_ -> tcp_send_mu_ -> state_mu_ -> tables_mu_ -> pan_watch_mu_ -> tsil_mu_ -> raw_cb_mu_ -> cmd_mu_ -> live_meter_mu_ -> peer_cache_mu_
    // Never invoke external callbacks (feedback_cb_) while holding any internal mutex.

    std::unique_ptr<platform::IPlatform> platform_;
    bool dry_run_{false};
    std::string client_id_;
    uint32_t our_node_id_{0x77AA1234};
    uint32_t pt_node_id_{0};
    uint16_t pt_port_{0};
    std::atomic<uint32_t> wire_seq_{1};
    std::atomic<uint32_t> subblock_seq_{1};

    SlotAllocator allocator_;
    MetricsCollector metrics_;
    TopologyAndSubscriptionManager topology_;
    MeterEngine meter_engine_;
    OrderedSendQueue send_queue_;

    mutable std::mutex state_mu_;
    HostState host_state_{HostState::WaitingProTools};
    std::string session_name_;
    std::vector<TrackSnapshot> dry_tracks_;
    std::map<std::string, bool> transport_state_;
    FeedbackCb feedback_cb_;

    // Value table cache populated by Pro Tools 0x0007 callbacks
    mutable std::mutex tables_mu_;
    std::string vol_table_guid_;
    std::vector<wire::ValueTableEntry> vol_table_;
    std::string auto_table_guid_;
    std::vector<wire::ValueTableEntry> auto_table_;
    std::map<std::string, std::vector<wire::ValueTableEntry>> all_tables_;

    // Watched panner parameters (for real-time Pro Tools TSIL -> Web Panner sync!)
    struct WatchedPanParam {
        TrackKey track;
        uint32_t track_index{0};
        std::string name;
        uint32_t handle_id{0};
        uint32_t handle_gen{0};
        uint32_t tsil_id{0};
        std::string vt_guid;
        uint32_t max_val{100};
    };
    mutable std::mutex pan_watch_mu_;
    std::map<TrackKey, std::vector<PluginParamInfo>> cached_pan_params_;
    std::map<uint32_t, WatchedPanParam> watched_pan_by_tsil_;
    uint32_t pan_subblock_slot_base_{0};
    uint32_t active_pan_blk_hid_{0};
    uint32_t active_pan_blk_gen_{0};
    // Dry-run simulated surround panner state per track
    std::map<TrackKey, std::vector<PluginParamInfo>> dry_pan_params_;

    // Live TSIL (0x0000) parameter state cache & recent 0x0046 raw callback ring
    mutable std::mutex tsil_mu_;
    std::condition_variable tsil_cv_;
    std::map<uint32_t, wire::TsilUpdate> tsil_cache_;
    struct RawCbEvent {
        uint32_t slot{0};
        uint32_t prim{0};
        uint32_t val{0};
        int64_t mono_ms{0};
    };
    mutable std::mutex raw_cb_mu_;
    std::vector<RawCbEvent> recent_cb_events_;

    // Live transport handles & threads
    std::mutex rpc_mu_;
    std::mutex tcp_send_mu_;
    int tcp_fd_{-1};
    wire::DofFramer rpc_framer_;
    std::vector<wire::DofFrame> rpc_rx_queue_;
    std::atomic<bool> rpc_tainted_{false};

    int cb_listen_fd_{-1};
    std::atomic<int> cb_conn_fd_{-1};
    std::mutex cb_ready_mu_;
    std::condition_variable cb_ready_cv_;
    bool cb_connected_{false};
    std::thread cb_thread_;
    std::unique_ptr<platform::MdnsRegistration> mdns_reg_;
    std::string our_mdns_service_;
    std::atomic<CoexistenceMode> coexistence_mode_{CoexistenceMode::Auto};
    mutable std::mutex peer_cache_mu_;
    mutable int64_t last_peer_probe_ms_{0};
    mutable platform::EuconPeerStatus cached_peers_{};
    platform::EuconPeerStatus probe_peers_cached() const;
    bool should_suppress_bank_link_write() const;

    std::thread keepalive_thread_;
    int udp_fd_{-1};
    uint16_t udp_port_{0};
    std::thread udp_thread_;

    // Track meter_key lookup for fast UDP -> HostFeedbackEvent fan-out
    mutable std::mutex live_meter_mu_;
    std::vector<MeterKey> active_live_meters_;

    // Cached Pro Tools Transport & Full Global Command handles
    mutable std::mutex cmd_mu_;
    std::map<std::string, ControlHandle> transport_cmds_;
    std::vector<std::pair<uint32_t, uint32_t>> cmd_roots_;
    std::vector<CommandInfo> all_cmds_;
    bool all_cmds_loaded_{false};
    std::map<TrackKey, CachedPanAxes> pan_axes_cache_;

    // Async topology refresh & reconnect supervisor
    std::atomic<bool> cb_alive_{false};
    std::atomic<bool> refresh_requested_{false};
    std::atomic<int64_t> last_0015_mono_ms_{0};
    std::atomic<uint64_t> last_transport_tick_val_{0};
    std::atomic<int64_t> last_transport_tick_mono_ms_{0};
    int64_t next_focus_poll_ms_{0};
    // Pending fader write timestamps for P1-3 action_to_host_confirm_ms measurement (protected by state_mu_):
    std::map<TrackKey, int64_t> pending_fader_write_ms_;
    // Protected by state_mu_:
    std::string last_daw_focus_pid_;
    std::string last_daw_leftmost_pid_;
    std::string last_daw_attention_pid_;
    int32_t last_daw_focus_idx_{-1};
    std::string last_daw_focus_name_;
    int32_t last_daw_leftmost_idx_{-1};
    std::string last_daw_leftmost_name_;
    int32_t last_daw_attention_idx_{-1};
    std::string last_daw_attention_name_;
    std::vector<std::string> recent_node_callbacks_;
    std::thread supervisor_thread_;

    std::atomic<bool> running_{false};
    std::atomic<bool> conn_active_{false};
};

}  // namespace opendof::core
