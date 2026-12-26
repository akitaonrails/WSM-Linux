#pragma once
#include "wsm/protocol.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace wsm::compositor {

// Flag OR'd into InputKeyEvent::vk_code when carrying a Linux evdev KEY_* scancode.
constexpr uint32_t kLinuxEvdevKeyMask = 0x10000u;

// Hit-test return codes matching original WSM's hit_caption contract.
constexpr int kHitClient    = 0;
constexpr int kHitCaption   = 2;
constexpr int kHitMinButton = 8;
constexpr int kHitMaxButton = 9;

struct WindowSummary {
    uint64_t window_id = 0;
    uint32_t pid = 0;
    std::string title;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool visible = false;
    bool focused = false;
    uint64_t frames_presented = 0;
};

struct InputCallbacks {
    std::function<void(const proto::InputKeyEvent&)> on_key;
    std::function<void(const proto::InputMouseMoveEvent&)> on_mouse_move;
    std::function<void(const proto::InputMouseButtonEvent&)> on_mouse_button;
    std::function<void(const proto::InputScrollEvent&)> on_scroll;
    std::function<void(const proto::WindowActionEvent&)> on_window_action;
    std::function<int(uint64_t window_id, int x, int y)> hit_caption;
};

// Translates a Linux evdev scancode (with kLinuxEvdevKeyMask) or legacy VK code to macOS CGKeyCode.
uint32_t vk_to_mac_keycode(uint32_t vk_or_evdev) noexcept;

// Translates a raw Linux evdev scancode (<linux/input-event-codes.h>) to a QEMU QKeyCode.
// When swap_ctrl_cmd is true (default), Left/Right Ctrl map to macOS Command (meta_l/meta_r)
// and Super/Meta maps to Control, avoiding conflicts with Hyprland Super keybindings.
std::string evdev_to_qcode(uint32_t evdev_key, bool swap_ctrl_cmd = true);

// Tracks focused window and currently held Linux evdev keys so modifiers stay in sync
// and held keys are cleanly released on focus loss, window destruction or seat changes.
struct KeyboardState {
    uint64_t focused_wid = 0;
    std::vector<uint32_t> pressed_keys;

    uint32_t modifiers_mask() const noexcept;
    std::optional<proto::InputKeyEvent> handle_key(uint32_t evdev_key, uint32_t state);
    std::vector<proto::InputKeyEvent> release_all(bool clear_focus = true);
};

class RootlessCompositor {
public:
    RootlessCompositor();
    ~RootlessCompositor();

    RootlessCompositor(const RootlessCompositor&) = delete;
    RootlessCompositor& operator=(const RootlessCompositor&) = delete;

    // Initializes Wayland client + Vulkan swapchain presenter on the discrete GPU
    // and starts the Wayland event-pump thread.
    bool start(InputCallbacks callbacks, std::string& err);
    void stop();

    bool is_running() const noexcept;
    std::string gpu_adapter_name() const;

    // Guest -> Host window lifecycle & frame submission
    bool create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title);
    bool destroy_window(uint64_t window_id);

    // Supports full-frame or partial dirty-rect upload + Wayland surface buffer damage
    bool present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                            uint32_t stride, const uint8_t* bgra_pixels,
                            uint32_t dirty_x = 0, uint32_t dirty_y = 0,
                            uint32_t dirty_w = 0, uint32_t dirty_h = 0);

    struct PerfMetrics {
        uint64_t frames = 0;
        double avg_us = 0.0;
        double p50_us = 0.0;
        double p99_us = 0.0;
        double fps = 0.0;
    };
    PerfMetrics benchmark_present(uint32_t width, uint32_t height, uint32_t frame_count, bool dirty_rect_only);

    std::vector<WindowSummary> list_windows() const;

    // Sets Wayland xdg_toplevel app_id (matching .desktop StartupWMClass) and xdg_toplevel_icon_v1 PNG icon.
    bool set_window_identity(uint64_t window_id, const std::string& app_id,
                             const std::string& icon_path);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::compositor
