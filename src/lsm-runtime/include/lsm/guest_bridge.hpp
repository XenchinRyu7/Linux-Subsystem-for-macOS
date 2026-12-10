#pragma once
#include "lsm/protocol.hpp"
#include "lsm/compositor.hpp"
#include "lsm/services.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace lsm::runtime {

// Connects Windows host lsmd.exe to macOS guest lsm-guest-agent over TCP (virtio-net/vsock).
// Dispatches guest WindowUpdated/WindowFrame/Clipboard/Audio frames to host subsystems
// and forwards host input/clipboard events back to the guest.
class GuestBridge {
public:
    GuestBridge(compositor::RootlessCompositor& compositor,
                services::ClipboardBridge& clipboard,
                services::WasapiAudioBridge& audio);
    ~GuestBridge();

    GuestBridge(const GuestBridge&) = delete;
    GuestBridge& operator=(const GuestBridge&) = delete;

    void start(const std::string& host = "127.0.0.1", uint16_t port = 4445);
    void stop();

    bool is_connected() const noexcept { return connected_.load(); }
    // TCP connect alone is not readiness: QEMU hostfwd accepts the
    // connection while macOS is still booting and the agent is not
    // listening yet, so frames sent then are lost. Ready means the
    // agent has actually sent a frame on this connection.
    bool agent_ready() const noexcept { return connected_.load() && session_frames_.load() > 0; }
    // -1 unknown, 0 denied (user must grant in macOS Settings), 1 granted
    int screen_recording() const noexcept { return screen_recording_.load(); }
    int accessibility() const noexcept { return accessibility_.load(); }
    int post_event() const noexcept { return post_event_.load(); }
    std::string agent_version() const { std::lock_guard<std::mutex> lk(version_mutex_); return agent_version_; }
    uint64_t frames_received() const noexcept { return frames_rx_.load(); }
    // Cumulative guest-agent pipeline counters from GuestStats
    // (agent 0.3.22+; 0 with older agents): SCK complete frames
    // (display stream / per-window streams), complete frames
    // coalesced away before processing, frames sent to the host,
    // and dirty-rect diff limiting usage. Rates come from deltas.
    uint64_t guest_stream_complete() const noexcept { return guest_stream_complete_.load(); }
    uint64_t guest_win_complete() const noexcept { return guest_win_complete_.load(); }
    uint64_t guest_coalesced() const noexcept { return guest_coalesced_.load(); }
    uint64_t guest_frames_sent() const noexcept { return guest_frames_sent_.load(); }
    uint64_t guest_dirty_rect_seen() const noexcept { return guest_dirty_rect_seen_.load(); }
    uint64_t guest_dirty_rect_full() const noexcept { return guest_dirty_rect_full_.load(); }
    uint64_t guest_dirty_rect_used() const noexcept { return guest_dirty_rect_used_.load(); }
    uint64_t guest_dirty_rect_rows() const noexcept { return guest_dirty_rect_rows_.load(); }
    uint64_t guest_dirty_rect_frame_rows() const noexcept { return guest_dirty_rect_frame_rows_.load(); }
    uint64_t events_sent() const noexcept { return events_tx_.load(); }

    bool send_frame(proto::Channel ch, proto::MsgType type, const void* payload, uint32_t size);
    void set_on_window_bundle(std::function<void(const std::string&)> cb) {
        std::lock_guard<std::mutex> lk(bundle_cb_mutex_);
        on_window_bundle_ = std::move(cb);
    }

private:
    void io_loop();

    compositor::RootlessCompositor& compositor_;
    services::ClipboardBridge& clipboard_;
    services::WasapiAudioBridge& audio_;

    std::string host_ = "127.0.0.1";
    uint16_t port_ = 4445;
    std::atomic<bool> running_{false};
    std::atomic<int> screen_recording_{-1};
    std::atomic<int> accessibility_{-1};
    std::atomic<int> post_event_{-1};
    std::atomic<bool> connected_{false};
    std::atomic<uint64_t> frames_rx_{0};
    std::atomic<uint64_t> session_frames_{0};
    std::atomic<uint64_t> guest_stream_complete_{0};
    std::atomic<uint64_t> guest_win_complete_{0};
    std::atomic<uint64_t> guest_coalesced_{0};
    std::atomic<uint64_t> guest_frames_sent_{0};
    std::atomic<uint64_t> guest_dirty_rect_seen_{0};
    std::atomic<uint64_t> guest_dirty_rect_full_{0};
    std::atomic<uint64_t> guest_dirty_rect_used_{0};
    std::atomic<uint64_t> guest_dirty_rect_rows_{0};
    std::atomic<uint64_t> guest_dirty_rect_frame_rows_{0};
    std::atomic<uint64_t> events_tx_{0};
    std::atomic<uint32_t> seq_{1};

    mutable std::mutex version_mutex_;
    std::string agent_version_;
    std::mutex bundle_cb_mutex_;
    std::function<void(const std::string&)> on_window_bundle_;
    std::mutex send_mutex_;
    uintptr_t sock_ = static_cast<uintptr_t>(~0ULL);
    std::thread thread_;
};

} // namespace lsm::runtime
