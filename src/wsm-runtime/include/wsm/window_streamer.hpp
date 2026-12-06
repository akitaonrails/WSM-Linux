#pragma once
// WindowStreamer — puts each macOS app window on the Linux/Wayland desktop as its own window.
//
// macOS runs as a hidden KVM + reims-vgpu runtime. Nothing custom is compiled inside it:
//   - Window list: one long-lived SSH session runs a small JXA script in the runtime that
//     reports on-screen app windows (CGWindowListCopyWindowInfo: bounds need no TCC grant).
//   - Pixels: changed screen tiles arrive over QEMU's localhost VNC feed (or QMP screendump
//     into tmpfs right after input) and each window's rectangle is cropped, corner-matted
//     to premultiplied BGRA, and presented in its own Wayland + Vulkan surface.
//   - Input: Wayland pointer/keyboard events on those windows are mapped back to runtime
//     screen coordinates and injected over QMP (input-send-event), so the app receives them
//     as normal HID input. Linux Ctrl is sent as Command by default, so Ctrl+C/V/S work
//     naturally while Super stays free for Hyprland bindings.
#include "wsm/compositor.hpp"
#include "wsm/protocol.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime {

class WindowStreamer {
public:
    WindowStreamer(compositor::RootlessCompositor& compositor, std::string wsm_root);
    ~WindowStreamer();

    void start();
    void stop();

    // Returns true when the event belonged to a streamed window (and was forwarded).
    bool on_mouse_move(const proto::InputMouseMoveEvent& ev);
    bool on_mouse_button(const proto::InputMouseButtonEvent& ev);
    bool on_scroll(const proto::InputScrollEvent& ev);
    bool on_key(const proto::InputKeyEvent& ev);
    void debug_key(const std::string& qcode);
    bool on_window_action(const proto::WindowActionEvent& ev);
    // Empty title-bar area (uniform pixels near the top) drags natively on Wayland via xdg_toplevel_move.
    int hit_caption(uint64_t window_id, int x, int y);

    // Opens an app inside the runtime by bundle identifier (falls back to a path/name).
    bool launch_app(const std::string& bundle_id_or_path, std::string& err);
    // Runs a shell command inside the runtime as the runtime user. Returns exit code.
    int guest_exec(const std::string& command, std::string* out = nullptr, uint32_t timeout_ms = 60000,
                   const std::function<void(const std::string&)>& on_line = {}) const;
    enum class Activity { Interactive, Background };
    // Runs a short command over the persistent shell session. Background commands don't reset idle time.
    int quick(const std::string& command, std::string* out = nullptr, uint32_t timeout_ms = 15000,
              Activity activity = Activity::Interactive);
    // Copies a file into / out of the runtime user's home (remote paths relative to $HOME).
    bool copy_to_guest(const std::string& local, const std::string& remote_rel) const;
    bool copy_from_guest(const std::string& remote, const std::string& local) const;
    // Shared clipboard (text). on_guest_clipboard is called when a Mac app copies text;
    // set_guest_clipboard puts Wayland's clipboard text on the Mac pasteboard.
    void set_on_guest_clipboard(std::function<void(const std::string&)> f) { on_guest_clipboard_ = std::move(f); }
    void set_guest_clipboard(const std::string& text);
    // Host filesystem in macOS at ~/Linux (and ~/Windows symlink); mounted via WebDavServer.
    void set_share(const std::string& url, bool on);
    void mount_share();
    // Reconnects the window watcher now (after the runtime resumes).
    void kick();

    bool watching() const noexcept { return watching_.load(); }
    // Monotonic ms (steady_clock) of the last interactive command, copy or input sent to the runtime.
    int64_t last_activity_ms() const noexcept { return last_activity_ms_.load(); }
    size_t window_count() const;
    std::string debug_json() const;
    bool debug_dump_frame(uint32_t wid, const std::string& path);
    uint64_t frames_presented() const noexcept { return frames_.load(); }

    static constexpr uint64_t kIdBase = 1ull << 40;
    // QEMU's VNC server for the runtime's screen (localhost only): -vnc 127.0.0.1:15
    static constexpr uint16_t kVncPort = 5915;
    bool vnc_live() const noexcept { return vnc_live_.load(); }

    std::string latency_json() const {
        return "{\"dump_ms\":" + std::to_string(diag_dump_ms_.load()) +
               ",\"input_to_frame_ms\":" + std::to_string(diag_lat_ms_.load()) +
               ",\"cycle_ms\":" + std::to_string(diag_cycle_ms_.load()) + "}";
    }

private:
    struct GuestWin {
        uint32_t wid = 0;
        uint32_t pid = 0;
        int layer = 0;
        int x = 0, y = 0, w = 0, h = 0;     // runtime screen points
        std::string owner, bundle;
        uint64_t last_hash = 0;
        int64_t changed_ms = 0;             // last geometry change in the runtime
        int z = 0;                          // stacking order in the runtime (higher = in front)
        int min_x = 49, min_y = 26;         // macOS minimize ("yellow") button centre, client px
        int zoom_x = 72, zoom_y = 26;       // zoom ("green") button centre
        bool created = false;
        int missing = 0;
        int covered_rects = -1;
    };

    void watch_loop();
    void capture_loop();
    void vnc_loop();
    void input_loop();
    void apply_window_list(const std::string& line);
    void sync_host_window(GuestWin& g);
    bool lookup(uint64_t host_id, GuestWin& out) const;
    void queue_events(const std::string& events_json);
    void queue_abs(int gx, int gy);
    std::vector<std::string> ssh_args(const std::string& remote_cmd) const;
    int scp(const std::string& from, const std::string& to, uint32_t timeout_ms) const;

    void post_setup_cleanup();
    void prewarm_apps();
    void remember_recent(const std::string& bundle_id);

    compositor::RootlessCompositor& compositor_;
    std::string root_;
    std::string ppm_path_;

    std::atomic<bool> running_{false};
    std::atomic<bool> watching_{false};
    std::atomic<uint64_t> frames_{0};
    std::atomic<int64_t> last_input_ms_{0};
    std::atomic<int64_t> diag_dump_ms_{0}, diag_lat_ms_{0}, diag_cycle_ms_{0};
    std::atomic<bool> diag_wait_{false};
    mutable std::atomic<int64_t> last_activity_ms_{0};

    mutable std::mutex mu_;
    std::map<uint32_t, GuestWin> wins_;
    std::map<uint32_t, std::pair<int, int>> pid_offset_;  // host = runtime + offset
    std::map<uint32_t, int64_t> pid_empty_since_;
    std::atomic<bool> kick_watch_{false};
    std::atomic<int64_t> stack_changed_ms_{0};
    std::string stack_sig_;
    std::string trim_report_;

    std::mutex recent_mu_;
    std::string hidden_bundle_;
    int64_t hidden_until_ms_ = 0;
    std::function<void(const std::string&)> on_guest_clipboard_;

    std::mutex share_mu_;
    std::string share_url_;
    bool share_on_ = false;

    std::mutex clip_mu_;
    std::string last_clip_;

    std::mutex sh_mu_;
    int sh_pid_ = -1;
    int sh_in_fd_ = -1;
    int sh_out_fd_ = -1;

    std::atomic<int64_t> last_raise_ms_{0};
    std::atomic<uint32_t> last_raise_pid_{0};
    std::atomic<int64_t> last_resize_ms_{0};
    int screen_w_ = 1920, screen_h_ = 1080;

    struct Frame { int w = 0, h = 0; std::vector<uint8_t> px; };
    std::mutex frame_mu_;
    std::map<uint32_t, Frame> frames_by_win_;

    std::atomic<bool> vnc_live_{false};
    std::atomic<int> vnc_sock_{-1};
    std::mutex fb_mu_;
    std::mutex vnc_write_mu_;
    std::vector<uint8_t> fb_;
    int fb_w_ = 0, fb_h_ = 0;
    int dirty_x0_ = 0x7fffffff, dirty_y0_ = 0x7fffffff, dirty_x1_ = 0, dirty_y1_ = 0;
    std::thread vnc_thread_;

    std::mutex cap_mu_;
    std::condition_variable cap_cv_;
    std::atomic<bool> cap_kick_{false};

    std::mutex in_mu_;
    std::condition_variable in_cv_;
    std::deque<std::string> in_q_;

    std::atomic<int> watch_pid_{-1};
    std::thread watch_thread_, capture_thread_, input_thread_;
};

} // namespace wsm::runtime
