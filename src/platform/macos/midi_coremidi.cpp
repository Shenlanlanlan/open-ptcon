#include "platform/midi_port.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace opendof::platform {
namespace {

std::string cf_string_to_utf8(CFStringRef s) {
    if (!s) return "";
    CFIndex len = CFStringGetLength(s);
    CFIndex max_sz = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<size_t>(max_sz), '\0');
    if (CFStringGetCString(s, out.data(), max_sz, kCFStringEncodingUTF8)) {
        out.resize(std::strlen(out.c_str()));
        return out;
    }
    return "";
}

std::string endpoint_name(MIDIEndpointRef ep) {
    if (!ep) return "";
    CFStringRef name = nullptr;
    if (MIDIObjectGetStringProperty(ep, kMIDIPropertyDisplayName, &name) == noErr && name) {
        std::string r = cf_string_to_utf8(name);
        CFRelease(name);
        if (!r.empty()) return r;
    }
    if (MIDIObjectGetStringProperty(ep, kMIDIPropertyName, &name) == noErr && name) {
        std::string r = cf_string_to_utf8(name);
        CFRelease(name);
        return r;
    }
    return "";
}

class CoreMidiBackend final : public IMidiBackend {
public:
    ~CoreMidiBackend() override { stop(); }

    bool start(MidiBytesCb on_rx, TopologyChangedCb on_topology_changed) override {
        if (started_.exchange(true)) return true;
        {
            std::lock_guard<std::mutex> lk(mu_);
            on_rx_ = std::move(on_rx);
            on_topology_changed_ = std::move(on_topology_changed);
        }
        OSStatus st = MIDIClientCreate(CFSTR("open-ptcon"), &CoreMidiBackend::notify_proc, this, &client_);
        if (st != noErr) {
            started_.store(false);
            return false;
        }
        st = MIDIInputPortCreate(client_, CFSTR("open-ptcon-in"), &CoreMidiBackend::read_proc, this, &in_port_);
        if (st != noErr) {
            MIDIClientDispose(client_);
            client_ = 0;
            started_.store(false);
            return false;
        }
        st = MIDIOutputPortCreate(client_, CFSTR("open-ptcon-out"), &out_port_);
        if (st != noErr) {
            MIDIPortDispose(in_port_);
            MIDIClientDispose(client_);
            in_port_ = 0;
            client_ = 0;
            started_.store(false);
            return false;
        }
        return true;
    }

    void stop() override {
        if (!started_.exchange(false)) return;
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [_, pair] : open_pairs_) {
            if (pair.src_ep && in_port_) MIDIPortDisconnectSource(in_port_, pair.src_ep);
            if (pair.virt_dest) MIDIEndpointDispose(pair.virt_dest);
            if (pair.virt_src) MIDIEndpointDispose(pair.virt_src);
        }
        open_pairs_.clear();
        name_storage_.clear();
        virt_dest_ctxs_.clear();
        if (in_port_) { MIDIPortDispose(in_port_); in_port_ = 0; }
        if (out_port_) { MIDIPortDispose(out_port_); out_port_ = 0; }
        if (client_) { MIDIClientDispose(client_); client_ = 0; }
    }

    std::vector<MidiPortInfo> list_ports() const override {
        std::map<std::string, MidiPortInfo> by_name;
        const ItemCount n_src = MIDIGetNumberOfSources();
        for (ItemCount i = 0; i < n_src; ++i) {
            std::string nm = endpoint_name(MIDIGetSource(i));
            if (nm.empty()) continue;
            auto& info = by_name[nm];
            info.name = nm;
            info.is_input = true;
        }
        const ItemCount n_dst = MIDIGetNumberOfDestinations();
        for (ItemCount i = 0; i < n_dst; ++i) {
            std::string nm = endpoint_name(MIDIGetDestination(i));
            if (nm.empty()) continue;
            auto& info = by_name[nm];
            info.name = nm;
            info.is_output = true;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& [nm, pair] : open_pairs_) {
                if (pair.is_virtual) {
                    auto& info = by_name[nm];
                    info.name = nm;
                    info.is_input = true;
                    info.is_output = true;
                    info.is_virtual = true;
                }
            }
        }
        std::vector<MidiPortInfo> out;
        out.reserve(by_name.size());
        for (auto& [_, v] : by_name) out.push_back(std::move(v));
        return out;
    }

    bool open_port_pair(const std::string& port_name) override {
        if (!started_.load()) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (open_pairs_.count(port_name) > 0) return true;

        MIDIEndpointRef src_ep = 0;
        MIDIEndpointRef dst_ep = 0;
        const ItemCount n_src = MIDIGetNumberOfSources();
        for (ItemCount i = 0; i < n_src; ++i) {
            MIDIEndpointRef ep = MIDIGetSource(i);
            if (endpoint_name(ep) == port_name) { src_ep = ep; break; }
        }
        const ItemCount n_dst = MIDIGetNumberOfDestinations();
        for (ItemCount i = 0; i < n_dst; ++i) {
            MIDIEndpointRef ep = MIDIGetDestination(i);
            if (endpoint_name(ep) == port_name) { dst_ep = ep; break; }
        }
        if (!src_ep && !dst_ep) return false;

        auto name_ptr = std::make_unique<std::string>(port_name);
        if (src_ep) {
            OSStatus st = MIDIPortConnectSource(in_port_, src_ep, name_ptr.get());
            if (st != noErr) return false;
        }
        PortPair pair;
        pair.src_ep = src_ep;
        pair.dst_ep = dst_ep;
        pair.is_virtual = false;
        open_pairs_[port_name] = pair;
        name_storage_[port_name] = std::move(name_ptr);
        return true;
    }

    void close_port_pair(const std::string& port_name) override {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = open_pairs_.find(port_name);
        if (it == open_pairs_.end()) return;
        if (it->second.src_ep && in_port_) MIDIPortDisconnectSource(in_port_, it->second.src_ep);
        if (it->second.virt_dest) MIDIEndpointDispose(it->second.virt_dest);
        if (it->second.virt_src) MIDIEndpointDispose(it->second.virt_src);
        open_pairs_.erase(it);
        name_storage_.erase(port_name);
        virt_dest_ctxs_.erase(port_name);
    }

    bool create_virtual_port(const std::string& port_name) override {
        if (!started_.load()) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (open_pairs_.count(port_name) > 0) return true;

        CFStringRef cf_name = CFStringCreateWithCString(kCFAllocatorDefault, port_name.c_str(), kCFStringEncodingUTF8);
        if (!cf_name) return false;

        auto vctx = std::make_unique<VirtualDestCtx>(VirtualDestCtx{this, port_name});
        MIDIEndpointRef vdest = 0;
        MIDIEndpointRef vsrc = 0;
        OSStatus st1 = MIDIDestinationCreate(client_, cf_name, &CoreMidiBackend::virt_read_proc, vctx.get(), &vdest);
        OSStatus st2 = MIDISourceCreate(client_, cf_name, &vsrc);
        CFRelease(cf_name);
        if (st1 != noErr || st2 != noErr) {
            if (vdest) MIDIEndpointDispose(vdest);
            if (vsrc) MIDIEndpointDispose(vsrc);
            return false;
        }
        PortPair pair;
        pair.virt_dest = vdest;
        pair.virt_src = vsrc;
        pair.is_virtual = true;
        open_pairs_[port_name] = pair;
        virt_dest_ctxs_[port_name] = std::move(vctx);
        return true;
    }

    bool send_bytes(const std::string& port_name, const uint8_t* data, size_t len) override {
        if (!started_.load() || !data || len == 0 || len > 512) return false;
        MIDIEndpointRef dst_ep = 0;
        MIDIEndpointRef vsrc = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = open_pairs_.find(port_name);
            if (it == open_pairs_.end()) return false;
            dst_ep = it->second.dst_ep;
            vsrc = it->second.virt_src;
        }

        // Stack-allocated MIDIPacketList (large enough for 512-byte SysEx + header)
        alignas(8) uint8_t pkt_buf[768];
        auto* pkt_list = reinterpret_cast<MIDIPacketList*>(pkt_buf);
        MIDIPacket* pkt = MIDIPacketListInit(pkt_list);
        pkt = MIDIPacketListAdd(pkt_list, sizeof(pkt_buf), pkt, 0, static_cast<ByteCount>(len), data);
        if (!pkt) return false;

        if (vsrc) {
            return MIDIReceived(vsrc, pkt_list) == noErr;
        }
        if (dst_ep && out_port_) {
            return MIDISend(out_port_, dst_ep, pkt_list) == noErr;
        }
        return false;
    }

private:
    struct PortPair {
        MIDIEndpointRef src_ep{0};
        MIDIEndpointRef dst_ep{0};
        MIDIEndpointRef virt_dest{0};
        MIDIEndpointRef virt_src{0};
        bool is_virtual{false};
    };

    static void notify_proc(const MIDINotification* msg, void* refCon) {
        auto* self = static_cast<CoreMidiBackend*>(refCon);
        if (!self || !msg) return;
        if (msg->messageID == kMIDIMsgSetupChanged ||
            msg->messageID == kMIDIMsgObjectAdded ||
            msg->messageID == kMIDIMsgObjectRemoved) {
            TopologyChangedCb cb;
            {
                std::lock_guard<std::mutex> lk(self->mu_);
                cb = self->on_topology_changed_;
            }
            if (cb) cb();
        }
    }

    static void read_proc(const MIDIPacketList* pktlist, void* readProcRefCon, void* srcConnRefCon) {
        auto* self = static_cast<CoreMidiBackend*>(readProcRefCon);
        auto* port_name = static_cast<std::string*>(srcConnRefCon);
        if (!self || !pktlist || !port_name) return;
        self->dispatch_packets(*port_name, pktlist);
    }

    struct VirtualDestCtx {
        CoreMidiBackend* self{nullptr};
        std::string port_name;
    };

    static void virt_read_proc(const MIDIPacketList* pktlist, void* readProcRefCon, void* /*srcConnRefCon*/) {
        auto* ctx = static_cast<VirtualDestCtx*>(readProcRefCon);
        if (!ctx || !ctx->self || !pktlist || ctx->port_name.empty()) return;
        ctx->self->dispatch_packets(ctx->port_name, pktlist);
    }

    void dispatch_packets(const std::string& port_name, const MIDIPacketList* pktlist) {
        MidiBytesCb cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = on_rx_;
        }
        if (!cb) return;
        const MIDIPacket* pkt = &pktlist->packet[0];
        for (UInt32 i = 0; i < pktlist->numPackets; ++i) {
            if (pkt->length > 0) {
                cb(port_name, pkt->data, pkt->length);
            }
            pkt = MIDIPacketNext(pkt);
        }
    }

    std::atomic<bool> started_{false};
    MIDIClientRef client_{0};
    MIDIPortRef in_port_{0};
    MIDIPortRef out_port_{0};
    mutable std::mutex mu_;
    MidiBytesCb on_rx_;
    TopologyChangedCb on_topology_changed_;
    std::map<std::string, PortPair> open_pairs_;
    std::map<std::string, std::unique_ptr<std::string>> name_storage_;
    std::map<std::string, std::unique_ptr<VirtualDestCtx>> virt_dest_ctxs_;
};

}  // namespace

std::unique_ptr<IMidiBackend> create_default_midi_backend() {
    return std::make_unique<CoreMidiBackend>();
}

}  // namespace opendof::platform
