#define VK_USE_PLATFORM_WAYLAND_KHR
#include "wsm/compositor.hpp"
#include "wsm/paths.hpp"

#include <vulkan/vulkan.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <linux/input-event-codes.h>
#include <png.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

namespace wsm::compositor {

namespace {

uint32_t evdev_to_mac_keycode(uint32_t key) noexcept {
    switch (key) {
        case KEY_A: return 0x00; case KEY_S: return 0x01; case KEY_D: return 0x02; case KEY_F: return 0x03;
        case KEY_H: return 0x04; case KEY_G: return 0x05; case KEY_Z: return 0x06; case KEY_X: return 0x07;
        case KEY_C: return 0x08; case KEY_V: return 0x09; case KEY_B: return 0x0B; case KEY_Q: return 0x0C;
        case KEY_W: return 0x0D; case KEY_E: return 0x0E; case KEY_R: return 0x0F; case KEY_Y: return 0x10;
        case KEY_T: return 0x11; case KEY_1: return 0x12; case KEY_2: return 0x13; case KEY_3: return 0x14;
        case KEY_4: return 0x15; case KEY_6: return 0x16; case KEY_5: return 0x17; case KEY_EQUAL: return 0x18;
        case KEY_9: return 0x19; case KEY_7: return 0x1A; case KEY_MINUS: return 0x1B; case KEY_8: return 0x1C;
        case KEY_0: return 0x1D; case KEY_RIGHTBRACE: return 0x1E; case KEY_O: return 0x1F;
        case KEY_U: return 0x20; case KEY_LEFTBRACE: return 0x21; case KEY_I: return 0x22;
        case KEY_P: return 0x23; case KEY_ENTER: return 0x24; case KEY_L: return 0x25;
        case KEY_J: return 0x26; case KEY_APOSTROPHE: return 0x27; case KEY_K: return 0x28;
        case KEY_SEMICOLON: return 0x29; case KEY_BACKSLASH: return 0x2A; case KEY_COMMA: return 0x2B;
        case KEY_SLASH: return 0x2C; case KEY_N: return 0x2D; case KEY_M: return 0x2E;
        case KEY_DOT: return 0x2F; case KEY_TAB: return 0x30; case KEY_SPACE: return 0x31;
        case KEY_GRAVE: return 0x32; case KEY_BACKSPACE: return 0x33; case KEY_ESC: return 0x35;
        case KEY_LEFTMETA: case KEY_RIGHTMETA: return 0x37; // Command
        case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: return 0x38;
        case KEY_CAPSLOCK: return 0x39;
        case KEY_LEFTALT: case KEY_RIGHTALT: return 0x3A;   // Option
        case KEY_LEFTCTRL: case KEY_RIGHTCTRL: return 0x3B; // Control
        case KEY_DELETE: return 0x75;
        case KEY_LEFT: return 0x7B; case KEY_RIGHT: return 0x7C;
        case KEY_DOWN: return 0x7D; case KEY_UP: return 0x7E;
        default: return 0xFF;
    }
}

std::string normalize_app_id(const std::string& raw) {
    if (raw.empty()) return "wsml.app";
    if (raw.rfind("WSM.App.", 0) == 0) return "wsml.app." + raw.substr(8);
    if (raw.rfind("wsml.app.", 0) == 0) return raw;
    return raw;
}

// Loads a PNG file (or PNG embedded inside a Windows .ico) into premultiplied ARGB8888 pixels.
bool load_png_argb(const std::string& path, uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_argb) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    size_t off = data.find(std::string(reinterpret_cast<const char*>(sig), 8));
    if (off == std::string::npos) return false;

    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, data.data() + off, data.size() - off)) {
        return false;
    }
    image.format = PNG_FORMAT_BGRA; // Little-endian BGRA == Wayland ARGB8888
    out_w = image.width;
    out_h = image.height;
    out_argb.resize(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, nullptr, out_argb.data(), 0, nullptr)) {
        png_image_free(&image);
        return false;
    }
    // Premultiply alpha for Wayland icon buffer
    for (size_t i = 0; i + 3 < out_argb.size(); i += 4) {
        uint32_t a = out_argb[i + 3];
        out_argb[i + 0] = static_cast<uint8_t>((out_argb[i + 0] * a + 127) / 255);
        out_argb[i + 1] = static_cast<uint8_t>((out_argb[i + 1] * a + 127) / 255);
        out_argb[i + 2] = static_cast<uint8_t>((out_argb[i + 2] * a + 127) / 255);
    }
    return true;
}

void apply_hyprland_rules_once(bool tiling_mode) {
    if (core::env_str("HYPRLAND_INSTANCE_SIGNATURE").empty()) return;
    if (tiling_mode) return;
    pid_t pid = ::fork();
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        const char* lua =
            "if hl and hl.window_rule then "
            "hl.window_rule({ match = { class = '^wsml\\\\.(app\\\\..*|popup)$' }, "
            "float = true, decorate = false, no_blur = true, no_shadow = true }) "
            "end";
        ::execlp("hyprctl", "hyprctl", "eval", lua, static_cast<char*>(nullptr));
        ::_exit(0);
    } else if (pid > 0) {
        int st = 0;
        ::waitpid(pid, &st, 0);
    }
}

} // namespace

uint32_t vk_to_mac_keycode(uint32_t vk) noexcept {
    if (vk & kLinuxEvdevKeyMask) {
        return evdev_to_mac_keycode(vk & 0xFFFFu);
    }
    // Legacy Win32 VK compatibility (used by core unit tests and protocol clients)
    switch (vk) {
        case 'A': return 0x00; case 'S': return 0x01; case 'D': return 0x02; case 'F': return 0x03;
        case 'H': return 0x04; case 'G': return 0x05; case 'Z': return 0x06; case 'X': return 0x07;
        case 'C': return 0x08; case 'V': return 0x09; case 'B': return 0x0B; case 'Q': return 0x0C;
        case 'W': return 0x0D; case 'E': return 0x0E; case 'R': return 0x0F; case 'Y': return 0x10;
        case 'T': return 0x11; case '1': return 0x12; case '2': return 0x13; case '3': return 0x14;
        case '4': return 0x15; case '6': return 0x16; case '5': return 0x17; case '9': return 0x19;
        case '7': return 0x1A; case '8': return 0x1C; case '0': return 0x1D; case 'O': return 0x1F;
        case 'U': return 0x20; case 'I': return 0x22; case 'P': return 0x23; case 'L': return 0x25;
        case 'J': return 0x26; case 'K': return 0x28; case 'N': return 0x2D; case 'M': return 0x2E;
        case 0x0D /*VK_RETURN*/:   return 0x24;
        case 0x09 /*VK_TAB*/:      return 0x30;
        case 0x20 /*VK_SPACE*/:    return 0x31;
        case 0x08 /*VK_BACK*/:     return 0x33;
        case 0x1B /*VK_ESCAPE*/:   return 0x35;
        case 0x5B /*VK_LWIN*/:     return 0x37;
        case 0x10 /*VK_SHIFT*/:
        case 0xA0 /*VK_LSHIFT*/:   return 0x38;
        case 0x12 /*VK_MENU*/:
        case 0xA4 /*VK_LMENU*/:    return 0x3A;
        case 0x11 /*VK_CONTROL*/:
        case 0xA2 /*VK_LCONTROL*/: return 0x3B;
        case 0x25 /*VK_LEFT*/:     return 0x7B;
        case 0x27 /*VK_RIGHT*/:    return 0x7C;
        case 0x28 /*VK_DOWN*/:     return 0x7D;
        case 0x26 /*VK_UP*/:       return 0x7E;
        case 0x2E /*VK_DELETE*/:   return 0x75;
        default:                   return 0xFF;
    }
}

std::string evdev_to_qcode(uint32_t key, bool swap_ctrl_cmd) {
    switch (key) {
        case KEY_A: return "a"; case KEY_B: return "b"; case KEY_C: return "c"; case KEY_D: return "d";
        case KEY_E: return "e"; case KEY_F: return "f"; case KEY_G: return "g"; case KEY_H: return "h";
        case KEY_I: return "i"; case KEY_J: return "j"; case KEY_K: return "k"; case KEY_L: return "l";
        case KEY_M: return "m"; case KEY_N: return "n"; case KEY_O: return "o"; case KEY_P: return "p";
        case KEY_Q: return "q"; case KEY_R: return "r"; case KEY_S: return "s"; case KEY_T: return "t";
        case KEY_U: return "u"; case KEY_V: return "v"; case KEY_W: return "w"; case KEY_X: return "x";
        case KEY_Y: return "y"; case KEY_Z: return "z";
        case KEY_1: return "1"; case KEY_2: return "2"; case KEY_3: return "3"; case KEY_4: return "4";
        case KEY_5: return "5"; case KEY_6: return "6"; case KEY_7: return "7"; case KEY_8: return "8";
        case KEY_9: return "9"; case KEY_0: return "0";
        case KEY_F1: return "f1"; case KEY_F2: return "f2"; case KEY_F3: return "f3"; case KEY_F4: return "f4";
        case KEY_F5: return "f5"; case KEY_F6: return "f6"; case KEY_F7: return "f7"; case KEY_F8: return "f8";
        case KEY_F9: return "f9"; case KEY_F10: return "f10"; case KEY_F11: return "f11"; case KEY_F12: return "f12";
        case KEY_ENTER: return "ret";
        case KEY_KPENTER: return "kp_enter";
        case KEY_TAB: return "tab";
        case KEY_SPACE: return "spc";
        case KEY_BACKSPACE: return "backspace";
        case KEY_ESC: return "esc";
        case KEY_DELETE: return "delete";
        case KEY_INSERT: return "insert";
        case KEY_HOME: return "home";
        case KEY_END: return "end";
        case KEY_PAGEUP: return "pgup";
        case KEY_PAGEDOWN: return "pgdn";
        case KEY_LEFT: return "left";
        case KEY_RIGHT: return "right";
        case KEY_UP: return "up";
        case KEY_DOWN: return "down";
        case KEY_CAPSLOCK: return "caps_lock";
        case KEY_LEFTSHIFT: return "shift";
        case KEY_RIGHTSHIFT: return "shift_r";
        case KEY_LEFTALT: return "alt";
        case KEY_RIGHTALT: return "alt_r";
        case KEY_LEFTCTRL:  return swap_ctrl_cmd ? "meta_l" : "ctrl";
        case KEY_RIGHTCTRL: return swap_ctrl_cmd ? "meta_r" : "ctrl_r";
        case KEY_LEFTMETA:  return swap_ctrl_cmd ? "ctrl"   : "meta_l";
        case KEY_RIGHTMETA: return swap_ctrl_cmd ? "ctrl_r" : "meta_r";
        case KEY_SEMICOLON: return "semicolon";
        case KEY_EQUAL: return "equal";
        case KEY_COMMA: return "comma";
        case KEY_MINUS: return "minus";
        case KEY_DOT: return "dot";
        case KEY_SLASH: return "slash";
        case KEY_GRAVE: return "grave_accent";
        case KEY_LEFTBRACE: return "bracket_left";
        case KEY_BACKSLASH: return "backslash";
        case KEY_RIGHTBRACE: return "bracket_right";
        case KEY_APOSTROPHE: return "apostrophe";
        case KEY_102ND: return "less";
        case KEY_KPASTERISK: return "kp_multiply";
        case KEY_KPPLUS: return "kp_add";
        case KEY_KPMINUS: return "kp_subtract";
        case KEY_KPDOT: return "kp_decimal";
        case KEY_KPSLASH: return "kp_divide";
        case KEY_KP0: return "kp_0"; case KEY_KP1: return "kp_1"; case KEY_KP2: return "kp_2";
        case KEY_KP3: return "kp_3"; case KEY_KP4: return "kp_4"; case KEY_KP5: return "kp_5";
        case KEY_KP6: return "kp_6"; case KEY_KP7: return "kp_7"; case KEY_KP8: return "kp_8";
        case KEY_KP9: return "kp_9";
        default: return {};
    }
}

uint32_t KeyboardState::modifiers_mask() const noexcept {
    uint32_t mask = 0;
    for (uint32_t key : pressed_keys) {
        if (key == KEY_LEFTSHIFT || key == KEY_RIGHTSHIFT) mask |= (1u << 0);
        else if (key == KEY_LEFTCTRL || key == KEY_RIGHTCTRL) mask |= (1u << 1);
        else if (key == KEY_LEFTALT || key == KEY_RIGHTALT) mask |= (1u << 2);
        else if (key == KEY_LEFTMETA || key == KEY_RIGHTMETA) mask |= (1u << 3);
    }
    return mask;
}

std::optional<proto::InputKeyEvent> KeyboardState::handle_key(uint32_t evdev_key, uint32_t state) {
    if (focused_wid == 0) return std::nullopt;

    const bool down = (state != WL_KEYBOARD_KEY_STATE_RELEASED);
    const bool repeat = (state == 2 /*WL_KEYBOARD_KEY_STATE_REPEATED*/);

    if (down) {
        if (std::find(pressed_keys.begin(), pressed_keys.end(), evdev_key) == pressed_keys.end()) {
            pressed_keys.push_back(evdev_key);
        }
    } else {
        pressed_keys.erase(
            std::remove(pressed_keys.begin(), pressed_keys.end(), evdev_key),
            pressed_keys.end());
    }

    proto::InputKeyEvent ev{};
    ev.window_id = focused_wid;
    ev.vk_code = kLinuxEvdevKeyMask | (evdev_key & 0xFFFFu);
    ev.mac_keycode = evdev_to_mac_keycode(evdev_key);
    ev.modifiers = modifiers_mask();
    ev.pressed = down ? 1 : 0;
    ev.repeat = repeat ? 1 : 0;
    return ev;
}

std::vector<proto::InputKeyEvent> KeyboardState::release_all(bool clear_focus) {
    std::vector<proto::InputKeyEvent> events;
    const uint64_t wid = focused_wid;
    if (wid != 0 && !pressed_keys.empty()) {
        events.reserve(pressed_keys.size());
        while (!pressed_keys.empty()) {
            const uint32_t key = pressed_keys.back();
            pressed_keys.pop_back();
            proto::InputKeyEvent ev{};
            ev.window_id = wid;
            ev.vk_code = kLinuxEvdevKeyMask | (key & 0xFFFFu);
            ev.mac_keycode = evdev_to_mac_keycode(key);
            ev.modifiers = modifiers_mask();
            ev.pressed = 0;
            ev.repeat = 0;
            events.push_back(ev);
        }
    } else {
        pressed_keys.clear();
    }
    if (clear_focus) {
        focused_wid = 0;
    }
    return events;
}

struct RootlessCompositor::Impl {
    struct WindowEntry {
        Impl* owner = nullptr;
        uint64_t window_id = 0;
        uint32_t pid = 0;
        std::string title;
        std::string app_id = "wsml.app";
        proto::WindowRect bounds{};
        bool visible = true;
        bool focused = false;
        bool is_menu_popup = false;
        bool client_chrome = false;
        bool configured = false;
        bool needs_recreate = false;
        uint32_t fractional_scale_120 = 120;
        uint64_t frames_presented = 0;

        // Wayland objects
        wl_surface* wl_surf = nullptr;
        xdg_surface* xdg_surf = nullptr;
        xdg_toplevel* xdg_top = nullptr;
        xdg_popup* xdg_pop = nullptr;
        wp_viewport* viewport = nullptr;
        wp_fractional_scale_v1* frac_scale = nullptr;

        // Icon SHM resources
        int icon_fd = -1;
        void* icon_map = nullptr;
        size_t icon_bytes = 0;
        wl_shm_pool* icon_pool = nullptr;
        wl_buffer* icon_buf = nullptr;

        // Vulkan per-window swapchain + persistent VRAM canvas
        VkSurfaceKHR vk_surface = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        std::vector<VkImage> swapchain_images;
        std::vector<VkSemaphore> present_semaphores;
        VkImage canvas_image = VK_NULL_HANDLE;
        VkDeviceMemory canvas_mem = VK_NULL_HANDLE;
        bool canvas_initialized = false;
        uint32_t surface_w = 0;
        uint32_t surface_h = 0;
    };

    enum class CmdKind { CreateOrUpdate, Destroy, SetIdentity, Quit };
    struct Cmd {
        CmdKind kind = CmdKind::CreateOrUpdate;
        proto::WindowDescriptor desc{};
        std::string title;
        uint64_t window_id = 0;
        std::string app_id;
        std::string icon_path;
    };

    InputCallbacks callbacks;
    std::atomic<bool> running{false};
    bool headless_mode = false;
    bool tiling_mode = false;
    std::thread pump_thread;
    int wakeup_fd = -1;

    // Wayland globals
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* wl_comp = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wm_base = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    wp_viewporter* viewporter = nullptr;
    wp_fractional_scale_manager_v1* frac_mgr = nullptr;
    xdg_toplevel_icon_manager_v1* icon_mgr = nullptr;
    xdg_activation_v1* activation_mgr = nullptr;

    wl_cursor_theme* cursor_theme = nullptr;
    wl_surface* cursor_surface = nullptr;
    wl_cursor_image* default_cursor_img = nullptr;

    // Seat input tracking
    uint64_t pointer_wid = 0;
    int32_t pointer_x = 0;
    int32_t pointer_y = 0;
    KeyboardState kbd_state;

    void emit_key_events(const std::vector<proto::InputKeyEvent>& events) {
        if (!callbacks.on_key) return;
        for (const auto& ev : events) {
            callbacks.on_key(ev);
        }
    }
    bool pending_caption_drag = false;
    uint32_t caption_drag_serial = 0;
    int32_t caption_drag_start_x = 0;
    int32_t caption_drag_start_y = 0;
    uint64_t caption_drag_wid = 0;

    // Vulkan device & shared transfer resources
    VkInstance vk_instance = VK_NULL_HANDLE;
    VkPhysicalDevice vk_phys = VK_NULL_HANDLE;
    VkDevice vk_device = VK_NULL_HANDLE;
    VkQueue vk_queue = VK_NULL_HANDLE;
    uint32_t vk_queue_family = 0;
    VkPhysicalDeviceMemoryProperties vk_mem_props{};
    VkCommandPool vk_cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer vk_cmd = VK_NULL_HANDLE;
    VkFence vk_acquire_fence = VK_NULL_HANDLE;
    VkFence vk_submit_fence = VK_NULL_HANDLE;
    VkBuffer staging_buf = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    void* staging_mapped = nullptr;
    size_t staging_capacity = 0;
    std::string adapter_name;

    mutable std::recursive_mutex mutex;
    std::mutex cmd_mutex;
    std::deque<Cmd> cmd_queue;
    std::unordered_map<uint64_t, std::unique_ptr<WindowEntry>> windows;
    std::unordered_map<wl_surface*, uint64_t> surface_to_id;

    // ------------------------ Vulkan Helpers ------------------------

    bool find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags props, uint32_t& out_idx) const {
        for (uint32_t i = 0; i < vk_mem_props.memoryTypeCount; ++i) {
            if ((type_bits & (1u << i)) && (vk_mem_props.memoryTypes[i].propertyFlags & props) == props) {
                out_idx = i;
                return true;
            }
        }
        return false;
    }

    bool ensure_staging(size_t needed) {
        if (staging_buf != VK_NULL_HANDLE && staging_capacity >= needed) return true;
        if (staging_buf != VK_NULL_HANDLE) {
            if (staging_mapped) { vkUnmapMemory(vk_device, staging_mem); staging_mapped = nullptr; }
            vkDestroyBuffer(vk_device, staging_buf, nullptr);
            vkFreeMemory(vk_device, staging_mem, nullptr);
            staging_buf = VK_NULL_HANDLE;
            staging_mem = VK_NULL_HANDLE;
            staging_capacity = 0;
        }
        size_t alloc_sz = std::max<size_t>(needed, 16u * 1024u * 1024u);
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = alloc_sz;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(vk_device, &bci, nullptr, &staging_buf) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(vk_device, staging_buf, &req);
        uint32_t mem_idx = 0;
        if (!find_memory_type(req.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              mem_idx)) {
            vkDestroyBuffer(vk_device, staging_buf, nullptr);
            staging_buf = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mem_idx;
        if (vkAllocateMemory(vk_device, &mai, nullptr, &staging_mem) != VK_SUCCESS ||
            vkBindBufferMemory(vk_device, staging_buf, staging_mem, 0) != VK_SUCCESS ||
            vkMapMemory(vk_device, staging_mem, 0, alloc_sz, 0, &staging_mapped) != VK_SUCCESS) {
            if (staging_buf) vkDestroyBuffer(vk_device, staging_buf, nullptr);
            if (staging_mem) vkFreeMemory(vk_device, staging_mem, nullptr);
            staging_buf = VK_NULL_HANDLE;
            staging_mem = VK_NULL_HANDLE;
            return false;
        }
        staging_capacity = alloc_sz;
        return true;
    }

    bool init_vulkan(std::string& err) {
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "WSML Compositor";
        app.applicationVersion = VK_MAKE_VERSION(0, 2, 1);
        app.pEngineName = "WSML";
        app.engineVersion = VK_MAKE_VERSION(0, 2, 1);
        app.apiVersion = VK_API_VERSION_1_3;

        std::vector<const char*> inst_exts;
        if (!headless_mode) {
            inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
            inst_exts.push_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
        }

        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
        ici.ppEnabledExtensionNames = inst_exts.empty() ? nullptr : inst_exts.data();

        if (vkCreateInstance(&ici, nullptr, &vk_instance) != VK_SUCCESS) {
            err = "vkCreateInstance failed";
            return false;
        }

        uint32_t dev_count = 0;
        vkEnumeratePhysicalDevices(vk_instance, &dev_count, nullptr);
        if (dev_count == 0) {
            err = "No Vulkan physical devices found";
            return false;
        }
        std::vector<VkPhysicalDevice> devs(dev_count);
        vkEnumeratePhysicalDevices(vk_instance, &dev_count, devs.data());

        for (auto d : devs) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(d, &props);
            uint32_t qcount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qcount, nullptr);
            std::vector<VkQueueFamilyProperties> qprops(qcount);
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qcount, qprops.data());

            for (uint32_t q = 0; q < qcount; ++q) {
                if (!(qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
                if (!headless_mode &&
                    !vkGetPhysicalDeviceWaylandPresentationSupportKHR(d, q, display)) {
                    continue;
                }
                if (vk_phys == VK_NULL_HANDLE || props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                    vk_phys = d;
                    vk_queue_family = q;
                    adapter_name = props.deviceName;
                    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) break;
                }
            }
            if (vk_phys != VK_NULL_HANDLE &&
                props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
                adapter_name == props.deviceName) {
                break;
            }
        }

        if (vk_phys == VK_NULL_HANDLE) {
            err = "No Vulkan GPU queue supports Wayland presentation";
            return false;
        }
        vkGetPhysicalDeviceMemoryProperties(vk_phys, &vk_mem_props);

        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = vk_queue_family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        std::vector<const char*> dev_exts;
        if (!headless_mode) dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
        dci.ppEnabledExtensionNames = dev_exts.empty() ? nullptr : dev_exts.data();

        if (vkCreateDevice(vk_phys, &dci, nullptr, &vk_device) != VK_SUCCESS) {
            err = "vkCreateDevice failed";
            return false;
        }
        vkGetDeviceQueue(vk_device, vk_queue_family, 0, &vk_queue);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.queueFamilyIndex = vk_queue_family;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(vk_device, &cpci, nullptr, &vk_cmd_pool) != VK_SUCCESS) {
            err = "vkCreateCommandPool failed";
            return false;
        }

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = vk_cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        vkAllocateCommandBuffers(vk_device, &cbai, &vk_cmd);

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        vkCreateFence(vk_device, &fci, nullptr, &vk_acquire_fence);
        vkCreateFence(vk_device, &fci, nullptr, &vk_submit_fence);
        return true;
    }

    void destroy_entry_vulkan(WindowEntry& e) {
        if (!vk_device) return;
        vkDeviceWaitIdle(vk_device);
        for (auto sem : e.present_semaphores) {
            if (sem) vkDestroySemaphore(vk_device, sem, nullptr);
        }
        e.present_semaphores.clear();
        e.swapchain_images.clear();
        if (e.swapchain) {
            vkDestroySwapchainKHR(vk_device, e.swapchain, nullptr);
            e.swapchain = VK_NULL_HANDLE;
        }
        if (e.vk_surface) {
            vkDestroySurfaceKHR(vk_instance, e.vk_surface, nullptr);
            e.vk_surface = VK_NULL_HANDLE;
        }
        if (e.canvas_image) {
            vkDestroyImage(vk_device, e.canvas_image, nullptr);
            e.canvas_image = VK_NULL_HANDLE;
        }
        if (e.canvas_mem) {
            vkFreeMemory(vk_device, e.canvas_mem, nullptr);
            e.canvas_mem = VK_NULL_HANDLE;
        }
        e.canvas_initialized = false;
        e.surface_w = 0;
        e.surface_h = 0;
    }

    bool ensure_canvas_and_swapchain(WindowEntry& e, uint32_t w, uint32_t h) {
        if (w == 0) w = 1;
        if (h == 0) h = 1;

        if (e.canvas_image != VK_NULL_HANDLE && e.surface_w == w && e.surface_h == h &&
            (headless_mode || (e.swapchain != VK_NULL_HANDLE && !e.needs_recreate))) {
            return true;
        }

        vkDeviceWaitIdle(vk_device);

        // Recreate VRAM persistent canvas when dimensions change
        if (e.canvas_image == VK_NULL_HANDLE || e.surface_w != w || e.surface_h != h) {
            if (e.canvas_image) vkDestroyImage(vk_device, e.canvas_image, nullptr);
            if (e.canvas_mem) vkFreeMemory(vk_device, e.canvas_mem, nullptr);
            e.canvas_image = VK_NULL_HANDLE;
            e.canvas_mem = VK_NULL_HANDLE;
            e.canvas_initialized = false;

            VkImageCreateInfo ici{};
            ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_B8G8R8A8_UNORM;
            ici.extent = {w, h, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(vk_device, &ici, nullptr, &e.canvas_image) != VK_SUCCESS) return false;

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(vk_device, e.canvas_image, &req);
            uint32_t mem_idx = 0;
            if (!find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem_idx)) {
                return false;
            }
            VkMemoryAllocateInfo mai{};
            mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = mem_idx;
            if (vkAllocateMemory(vk_device, &mai, nullptr, &e.canvas_mem) != VK_SUCCESS ||
                vkBindImageMemory(vk_device, e.canvas_image, e.canvas_mem, 0) != VK_SUCCESS) {
                return false;
            }
        }

        if (headless_mode) {
            e.surface_w = w;
            e.surface_h = h;
            return true;
        }

        if (!e.wl_surf || !e.configured) return false;

        if (e.vk_surface == VK_NULL_HANDLE) {
            VkWaylandSurfaceCreateInfoKHR sci{};
            sci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
            sci.display = display;
            sci.surface = e.wl_surf;
            if (vkCreateWaylandSurfaceKHR(vk_instance, &sci, nullptr, &e.vk_surface) != VK_SUCCESS) {
                return false;
            }
        }

        VkSurfaceCapabilitiesKHR caps{};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk_phys, e.vk_surface, &caps) != VK_SUCCESS) {
            return false;
        }

        VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) {
            alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        } else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) {
            alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
        }

        uint32_t pm_count = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(vk_phys, e.vk_surface, &pm_count, nullptr);
        std::vector<VkPresentModeKHR> pms(pm_count);
        if (pm_count) vkGetPhysicalDeviceSurfacePresentModesKHR(vk_phys, e.vk_surface, &pm_count, pms.data());
        // Prefer MAILBOX / IMMEDIATE on Wayland so non-visible or background benchmark surfaces never block on frame callbacks
        VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
        for (auto pm : pms) {
            if (pm == VK_PRESENT_MODE_MAILBOX_KHR) { present_mode = pm; break; }
            if (pm == VK_PRESENT_MODE_IMMEDIATE_KHR) present_mode = pm;
        }

        uint32_t img_count = std::max(caps.minImageCount, 2u);
        if (caps.maxImageCount > 0 && img_count > caps.maxImageCount) img_count = caps.maxImageCount;

        VkSwapchainKHR old_sc = e.swapchain;
        VkSwapchainCreateInfoKHR scci{};
        scci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        scci.surface = e.vk_surface;
        scci.minImageCount = img_count;
        scci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        scci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        scci.imageExtent = {w, h};
        scci.imageArrayLayers = 1;
        scci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        scci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        scci.preTransform = caps.currentTransform;
        scci.compositeAlpha = alpha;
        scci.presentMode = present_mode;
        scci.clipped = VK_TRUE;
        scci.oldSwapchain = old_sc;

        VkSwapchainKHR new_sc = VK_NULL_HANDLE;
        VkResult sr = vkCreateSwapchainKHR(vk_device, &scci, nullptr, &new_sc);
        if (old_sc) vkDestroySwapchainKHR(vk_device, old_sc, nullptr);
        for (auto sem : e.present_semaphores) if (sem) vkDestroySemaphore(vk_device, sem, nullptr);
        e.present_semaphores.clear();
        e.swapchain_images.clear();

        if (sr != VK_SUCCESS) {
            e.swapchain = VK_NULL_HANDLE;
            return false;
        }
        e.swapchain = new_sc;

        uint32_t sc_imgs = 0;
        vkGetSwapchainImagesKHR(vk_device, e.swapchain, &sc_imgs, nullptr);
        e.swapchain_images.resize(sc_imgs);
        vkGetSwapchainImagesKHR(vk_device, e.swapchain, &sc_imgs, e.swapchain_images.data());
        e.present_semaphores.resize(sc_imgs, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo sem_ci{};
        sem_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        for (uint32_t i = 0; i < sc_imgs; ++i) {
            vkCreateSemaphore(vk_device, &sem_ci, nullptr, &e.present_semaphores[i]);
        }

        if (e.viewport && e.bounds.width > 0 && e.bounds.height > 0) {
            wp_viewport_set_destination(e.viewport, e.bounds.width, e.bounds.height);
        }

        e.surface_w = w;
        e.surface_h = h;
        e.needs_recreate = false;
        return true;
    }

    // ------------------------ Wayland Listeners ------------------------

    void wake_pump() {
        if (wakeup_fd >= 0) {
            uint64_t one = 1;
            ssize_t r = ::write(wakeup_fd, &one, sizeof(one));
            (void)r;
        }
    }

    static void on_wm_ping(void*, xdg_wm_base* wm, uint32_t serial) {
        xdg_wm_base_pong(wm, serial);
    }
    static constexpr xdg_wm_base_listener kWmListener = { on_wm_ping };

    static void on_xdg_surface_configure(void* data, xdg_surface* surf, uint32_t serial) {
        xdg_surface_ack_configure(surf, serial);
        auto* e = static_cast<WindowEntry*>(data);
        if (e) e->configured = true;
    }
    static constexpr xdg_surface_listener kXdgSurfaceListener = { on_xdg_surface_configure };

    static void on_toplevel_configure(void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array* states) {
        auto* e = static_cast<WindowEntry*>(data);
        if (!e || !e->owner) return;
        bool activated = false;
        if (states && states->data) {
            auto* p = static_cast<uint32_t*>(states->data);
            size_t count = states->size / sizeof(uint32_t);
            for (size_t i = 0; i < count; ++i) {
                if (p[i] == XDG_TOPLEVEL_STATE_ACTIVATED) activated = true;
            }
        }
        if (activated != e->focused) {
            e->focused = activated;
            if (activated && e->owner->callbacks.on_window_action) {
                proto::WindowActionEvent ev{};
                ev.window_id = e->window_id;
                ev.action = static_cast<uint32_t>(proto::WindowActionKind::Focus);
                e->owner->callbacks.on_window_action(ev);
            }
        }
        if (e->owner->tiling_mode && w > 0 && h > 0 &&
            (w != e->bounds.width || h != e->bounds.height)) {
            e->bounds.width = w;
            e->bounds.height = h;
            if (e->viewport) wp_viewport_set_destination(e->viewport, w, h);
            if (e->owner->callbacks.on_window_action) {
                proto::WindowActionEvent ev{};
                ev.window_id = e->window_id;
                ev.action = static_cast<uint32_t>(proto::WindowActionKind::Resize);
                ev.arg1 = w;
                ev.arg2 = h;
                e->owner->callbacks.on_window_action(ev);
            }
        }
    }

    static void on_toplevel_close(void* data, xdg_toplevel*) {
        auto* e = static_cast<WindowEntry*>(data);
        if (e && e->owner && e->owner->callbacks.on_window_action) {
            proto::WindowActionEvent ev{};
            ev.window_id = e->window_id;
            ev.action = static_cast<uint32_t>(proto::WindowActionKind::Close);
            e->owner->callbacks.on_window_action(ev);
        }
    }

    static void on_toplevel_configure_bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
    static void on_toplevel_wm_capabilities(void*, xdg_toplevel*, wl_array*) {}
    static constexpr xdg_toplevel_listener kToplevelListener = {
        on_toplevel_configure,
        on_toplevel_close,
        on_toplevel_configure_bounds,
        on_toplevel_wm_capabilities,
    };

    static void on_popup_configure(void* data, xdg_popup*, int32_t x, int32_t y, int32_t w, int32_t h) {
        auto* e = static_cast<WindowEntry*>(data);
        if (!e) return;
        (void)x; (void)y;
        if (w > 0 && h > 0 && e->viewport) {
            wp_viewport_set_destination(e->viewport, w, h);
        }
    }
    static void on_popup_done(void* data, xdg_popup*) {
        auto* e = static_cast<WindowEntry*>(data);
        if (e && e->owner && e->owner->callbacks.on_window_action) {
            proto::WindowActionEvent ev{};
            ev.window_id = e->window_id;
            ev.action = static_cast<uint32_t>(proto::WindowActionKind::Close);
            e->owner->callbacks.on_window_action(ev);
        }
    }
    static void on_popup_repositioned(void*, xdg_popup*, uint32_t) {}
    static constexpr xdg_popup_listener kPopupListener = {
        on_popup_configure, on_popup_done, on_popup_repositioned
    };

    static void on_preferred_scale(void* data, wp_fractional_scale_v1*, uint32_t scale_120) {
        auto* e = static_cast<WindowEntry*>(data);
        if (e && scale_120 > 0) e->fractional_scale_120 = scale_120;
    }
    static constexpr wp_fractional_scale_v1_listener kFracListener = { on_preferred_scale };

    // ------------------------ Seat Input Listeners ------------------------

    static void on_ptr_enter(void* data, wl_pointer* ptr, uint32_t serial, wl_surface* surf, wl_fixed_t sx, wl_fixed_t sy) {
        auto* self = static_cast<Impl*>(data);
        std::lock_guard<std::recursive_mutex> lk(self->mutex);
        auto it = self->surface_to_id.find(surf);
        self->pointer_wid = (it != self->surface_to_id.end()) ? it->second : 0;
        self->pointer_x = wl_fixed_to_int(sx);
        self->pointer_y = wl_fixed_to_int(sy);
        if (self->cursor_surface && self->default_cursor_img) {
            wl_buffer* cbuf = wl_cursor_image_get_buffer(self->default_cursor_img);
            if (cbuf) {
                wl_pointer_set_cursor(ptr, serial, self->cursor_surface,
                                      self->default_cursor_img->hotspot_x,
                                      self->default_cursor_img->hotspot_y);
                wl_surface_attach(self->cursor_surface, cbuf, 0, 0);
                wl_surface_damage(self->cursor_surface, 0, 0,
                                  self->default_cursor_img->width, self->default_cursor_img->height);
                wl_surface_commit(self->cursor_surface);
            }
        }
    }

    static void on_ptr_leave(void* data, wl_pointer*, uint32_t, wl_surface*) {
        auto* self = static_cast<Impl*>(data);
        self->pointer_wid = 0;
        self->pending_caption_drag = false;
    }

    static void on_ptr_motion(void* data, wl_pointer*, uint32_t, wl_fixed_t sx, wl_fixed_t sy) {
        auto* self = static_cast<Impl*>(data);
        int32_t x = wl_fixed_to_int(sx);
        int32_t y = wl_fixed_to_int(sy);
        self->pointer_x = x;
        self->pointer_y = y;

        if (self->pending_caption_drag && self->pointer_wid == self->caption_drag_wid) {
            int dx = x - self->caption_drag_start_x;
            int dy = y - self->caption_drag_start_y;
            if (dx * dx + dy * dy >= 16) {
                self->pending_caption_drag = false;
                // Release synthetic click in guest, then hand window drag to Hyprland natively
                if (self->callbacks.on_mouse_button) {
                    proto::InputMouseButtonEvent rel{};
                    rel.window_id = self->caption_drag_wid;
                    rel.x = self->caption_drag_start_x;
                    rel.y = self->caption_drag_start_y;
                    rel.button = 0;
                    rel.pressed = 0;
                    rel.modifiers = self->kbd_state.modifiers_mask();
                    self->callbacks.on_mouse_button(rel);
                }
                std::lock_guard<std::recursive_mutex> lk(self->mutex);
                auto it = self->windows.find(self->caption_drag_wid);
                if (it != self->windows.end() && it->second->xdg_top && self->seat) {
                    xdg_toplevel_move(it->second->xdg_top, self->seat, self->caption_drag_serial);
                }
                return;
            }
        }

        if (self->pointer_wid != 0 && self->callbacks.on_mouse_move) {
            proto::InputMouseMoveEvent ev{};
            ev.window_id = self->pointer_wid;
            ev.x = x;
            ev.y = y;
            ev.modifiers = self->kbd_state.modifiers_mask();
            self->callbacks.on_mouse_move(ev);
        }
    }

    static void on_ptr_button(void* data, wl_pointer*, uint32_t serial, uint32_t, uint32_t button, uint32_t state) {
        auto* self = static_cast<Impl*>(data);
        uint64_t wid = self->pointer_wid;
        if (wid == 0) return;

        bool pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
        uint8_t btn = 0;
        if (button == BTN_LEFT) btn = 0;
        else if (button == BTN_RIGHT) btn = 1;
        else if (button == BTN_MIDDLE) btn = 2;
        else return;

        if (!pressed && btn == 0) {
            self->pending_caption_drag = false;
        }

        if (pressed && btn == 0 && self->callbacks.hit_caption) {
            bool is_client_chrome = false;
            xdg_toplevel* top = nullptr;
            {
                std::lock_guard<std::recursive_mutex> lk(self->mutex);
                auto it = self->windows.find(wid);
                if (it != self->windows.end()) {
                    is_client_chrome = it->second->client_chrome && !it->second->is_menu_popup;
                    top = it->second->xdg_top;
                }
            }
            if (is_client_chrome) {
                int ht = self->callbacks.hit_caption(wid, self->pointer_x, self->pointer_y);
                if (ht == kHitMinButton) {
                    if (top) xdg_toplevel_set_minimized(top);
                    return;
                }
                if (ht == kHitMaxButton) {
                    return;
                }
                if (ht == kHitCaption) {
                    self->pending_caption_drag = true;
                    self->caption_drag_serial = serial;
                    self->caption_drag_start_x = self->pointer_x;
                    self->caption_drag_start_y = self->pointer_y;
                    self->caption_drag_wid = wid;
                }
            }
        }

        if (self->callbacks.on_mouse_button) {
            proto::InputMouseButtonEvent ev{};
            ev.window_id = wid;
            ev.x = self->pointer_x;
            ev.y = self->pointer_y;
            ev.button = btn;
            ev.pressed = pressed ? 1 : 0;
            ev.clicks = 1;
            ev.modifiers = self->kbd_state.modifiers_mask();
            self->callbacks.on_mouse_button(ev);
        }
    }

    static void on_ptr_axis(void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
        auto* self = static_cast<Impl*>(data);
        if (self->pointer_wid == 0 || !self->callbacks.on_scroll) return;
        double v = wl_fixed_to_double(value);
        if (std::abs(v) < 0.01) return;
        proto::InputScrollEvent ev{};
        ev.window_id = self->pointer_wid;
        ev.x = self->pointer_x;
        ev.y = self->pointer_y;
        // Wayland axis positive is down/right; original WSM positive delta_y is wheel-up
        if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            ev.delta_y = static_cast<float>(-v / 15.0);
        } else {
            ev.delta_x = static_cast<float>(-v / 15.0);
        }
        ev.modifiers = self->kbd_state.modifiers_mask();
        self->callbacks.on_scroll(ev);
    }

    static void on_ptr_frame(void*, wl_pointer*) {}
    static void on_ptr_axis_source(void*, wl_pointer*, uint32_t) {}
    static void on_ptr_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
    static void on_ptr_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}
    static void on_ptr_axis_value120(void*, wl_pointer*, uint32_t, int32_t) {}
    static void on_ptr_axis_rel_dir(void*, wl_pointer*, uint32_t, uint32_t) {}
#ifdef WL_POINTER_WARP_SINCE_VERSION
    static void on_ptr_warp(void*, wl_pointer*, wl_fixed_t, wl_fixed_t) {}
#endif

    static constexpr wl_pointer_listener kPointerListener = {
        on_ptr_enter, on_ptr_leave, on_ptr_motion, on_ptr_button, on_ptr_axis,
        on_ptr_frame, on_ptr_axis_source, on_ptr_axis_stop, on_ptr_axis_discrete,
        on_ptr_axis_value120, on_ptr_axis_rel_dir
#ifdef WL_POINTER_WARP_SINCE_VERSION
        , on_ptr_warp
#endif
    };

    static void on_kbd_keymap(void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t) {
        if (fd >= 0) ::close(fd);
    }

    static void on_kbd_enter(void* data, wl_keyboard*, uint32_t, wl_surface* surf, wl_array*) {
        auto* self = static_cast<Impl*>(data);
        uint64_t new_wid = 0;
        {
            std::lock_guard<std::recursive_mutex> lk(self->mutex);
            auto it = self->surface_to_id.find(surf);
            new_wid = (it != self->surface_to_id.end()) ? it->second : 0;
        }
        std::vector<proto::InputKeyEvent> released;
        if (self->kbd_state.focused_wid != new_wid) {
            released = self->kbd_state.release_all(true);
            self->kbd_state.focused_wid = new_wid;
        }
        self->emit_key_events(released);
    }

    static void on_kbd_leave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
        auto* self = static_cast<Impl*>(data);
        auto released = self->kbd_state.release_all(true);
        self->emit_key_events(released);
    }

    static void on_kbd_key(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
        auto* self = static_cast<Impl*>(data);
        if (auto ev = self->kbd_state.handle_key(key, state); ev && self->callbacks.on_key) {
            self->callbacks.on_key(*ev);
        }
    }

    static void on_kbd_modifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void on_kbd_repeat_info(void*, wl_keyboard*, int32_t, int32_t) {}

    static constexpr wl_keyboard_listener kKeyboardListener = {
        on_kbd_keymap, on_kbd_enter, on_kbd_leave, on_kbd_key, on_kbd_modifiers, on_kbd_repeat_info
    };

    static void on_seat_caps(void* data, wl_seat* seat, uint32_t caps) {
        auto* self = static_cast<Impl*>(data);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) && !self->pointer) {
            self->pointer = wl_seat_get_pointer(seat);
            wl_pointer_add_listener(self->pointer, &kPointerListener, self);
        } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && self->pointer) {
            wl_pointer_destroy(self->pointer);
            self->pointer = nullptr;
        }
        if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !self->keyboard) {
            self->keyboard = wl_seat_get_keyboard(seat);
            wl_keyboard_add_listener(self->keyboard, &kKeyboardListener, self);
        } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && self->keyboard) {
            auto released = self->kbd_state.release_all(true);
            self->emit_key_events(released);
            wl_keyboard_destroy(self->keyboard);
            self->keyboard = nullptr;
        }
    }
    static void on_seat_name(void*, wl_seat*, const char*) {}
    static constexpr wl_seat_listener kSeatListener = { on_seat_caps, on_seat_name };

    static void on_registry_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
        auto* self = static_cast<Impl*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->wl_comp = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 4u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(
                wl_registry_bind(reg, name, &wl_shm_interface, 1u));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wm_base = static_cast<xdg_wm_base*>(
                wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 5u)));
            xdg_wm_base_add_listener(self->wm_base, &kWmListener, self);
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            self->seat = static_cast<wl_seat*>(
                wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 8u)));
            wl_seat_add_listener(self->seat, &kSeatListener, self);
        } else if (std::strcmp(iface, wp_viewporter_interface.name) == 0) {
            self->viewporter = static_cast<wp_viewporter*>(
                wl_registry_bind(reg, name, &wp_viewporter_interface, 1u));
        } else if (std::strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
            self->frac_mgr = static_cast<wp_fractional_scale_manager_v1*>(
                wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1u));
        } else if (std::strcmp(iface, xdg_toplevel_icon_manager_v1_interface.name) == 0) {
            self->icon_mgr = static_cast<xdg_toplevel_icon_manager_v1*>(
                wl_registry_bind(reg, name, &xdg_toplevel_icon_manager_v1_interface, 1u));
        } else if (std::strcmp(iface, xdg_activation_v1_interface.name) == 0) {
            self->activation_mgr = static_cast<xdg_activation_v1*>(
                wl_registry_bind(reg, name, &xdg_activation_v1_interface, 1u));
        }
    }
    static void on_registry_remove(void*, wl_registry*, uint32_t) {}
    static constexpr wl_registry_listener kRegistryListener = { on_registry_global, on_registry_remove };

    // ------------------------ Window Lifecycle ------------------------

    void free_entry_icon(WindowEntry& e) {
        if (e.icon_buf) { wl_buffer_destroy(e.icon_buf); e.icon_buf = nullptr; }
        if (e.icon_pool) { wl_shm_pool_destroy(e.icon_pool); e.icon_pool = nullptr; }
        if (e.icon_map && e.icon_bytes) { ::munmap(e.icon_map, e.icon_bytes); e.icon_map = nullptr; e.icon_bytes = 0; }
        if (e.icon_fd >= 0) { ::close(e.icon_fd); e.icon_fd = -1; }
    }

    void destroy_entry_wayland(WindowEntry& e) {
        free_entry_icon(e);
        if (e.frac_scale) { wp_fractional_scale_v1_destroy(e.frac_scale); e.frac_scale = nullptr; }
        if (e.viewport) { wp_viewport_destroy(e.viewport); e.viewport = nullptr; }
        if (e.xdg_pop) { xdg_popup_destroy(e.xdg_pop); e.xdg_pop = nullptr; }
        if (e.xdg_top) { xdg_toplevel_destroy(e.xdg_top); e.xdg_top = nullptr; }
        if (e.xdg_surf) { xdg_surface_destroy(e.xdg_surf); e.xdg_surf = nullptr; }
        if (e.wl_surf) {
            surface_to_id.erase(e.wl_surf);
            wl_surface_destroy(e.wl_surf);
            e.wl_surf = nullptr;
        }
    }

    void handle_create_or_update(const proto::WindowDescriptor& desc, const std::string& title) {
        std::lock_guard<std::recursive_mutex> lk(mutex);
        auto it = windows.find(desc.window_id);
        int w = desc.bounds.width > 0 ? desc.bounds.width : 800;
        int h = desc.bounds.height > 0 ? desc.bounds.height : 600;

        if (it == windows.end()) {
            auto entry = std::make_unique<WindowEntry>();
            entry->owner = this;
            entry->window_id = desc.window_id;
            entry->pid = desc.pid;
            entry->title = title.empty() ? "macOS Application (WSML)" : title;
            entry->bounds = {desc.bounds.x, desc.bounds.y, w, h};
            entry->visible = desc.visible != 0;
            entry->client_chrome = (desc.style_flags & (1u << 3)) != 0;
            entry->is_menu_popup = (desc.style_flags & (1u << 6)) != 0;

            if (headless_mode) {
                entry->configured = true;
                windows[desc.window_id] = std::move(entry);
                return;
            }

            entry->wl_surf = wl_compositor_create_surface(wl_comp);
            if (!entry->wl_surf) return;
            entry->xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, entry->wl_surf);
            xdg_surface_add_listener(entry->xdg_surf, &kXdgSurfaceListener, entry.get());

            if (viewporter) {
                entry->viewport = wp_viewporter_get_viewport(viewporter, entry->wl_surf);
            }
            if (frac_mgr) {
                entry->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(frac_mgr, entry->wl_surf);
                wp_fractional_scale_v1_add_listener(entry->frac_scale, &kFracListener, entry.get());
            }

            // Try anchored xdg_popup for transient menus/dropdowns/sheets if a configured parent exists
            WindowEntry* parent_entry = nullptr;
            if (entry->is_menu_popup) {
                if (desc.parent_window_id != 0) {
                    auto pit = windows.find(desc.parent_window_id);
                    if (pit != windows.end() && pit->second->xdg_surf && pit->second->configured) {
                        parent_entry = pit->second.get();
                    }
                }
                if (!parent_entry) {
                    for (auto& [id, cand] : windows) {
                        if (cand->pid == desc.pid && !cand->is_menu_popup && cand->xdg_surf && cand->configured) {
                            parent_entry = cand.get();
                            break;
                        }
                    }
                }
            }

            if (parent_entry) {
                xdg_positioner* pos = xdg_wm_base_create_positioner(wm_base);
                int rel_x = desc.bounds.x - parent_entry->bounds.x;
                int rel_y = desc.bounds.y - parent_entry->bounds.y;
                xdg_positioner_set_size(pos, w, h);
                xdg_positioner_set_anchor_rect(pos, rel_x, rel_y, 1, 1);
                xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
                xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
                xdg_positioner_set_constraint_adjustment(
                    pos,
                    XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                    XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
                entry->xdg_pop = xdg_surface_get_popup(entry->xdg_surf, parent_entry->xdg_surf, pos);
                xdg_positioner_destroy(pos);
                xdg_popup_add_listener(entry->xdg_pop, &kPopupListener, entry.get());
            } else {
                entry->xdg_top = xdg_surface_get_toplevel(entry->xdg_surf);
                xdg_toplevel_add_listener(entry->xdg_top, &kToplevelListener, entry.get());
                xdg_toplevel_set_title(entry->xdg_top, entry->title.c_str());
                entry->app_id = entry->is_menu_popup ? "wsml.popup" : "wsml.app";
                xdg_toplevel_set_app_id(entry->xdg_top, entry->app_id.c_str());
                if (!tiling_mode && entry->client_chrome) {
                    xdg_toplevel_set_min_size(entry->xdg_top, w, h);
                    xdg_toplevel_set_max_size(entry->xdg_top, w, h);
                }
            }

            surface_to_id[entry->wl_surf] = desc.window_id;
            wl_surface_commit(entry->wl_surf);
            // Perform quick roundtrip on the Wayland pump thread so initial xdg_surface.configure is acked immediately
            wl_display_roundtrip(display);

            windows[desc.window_id] = std::move(entry);
        } else {
            auto& entry = *it->second;
            if (!title.empty() && entry.title != title) {
                entry.title = title;
                if (entry.xdg_top) xdg_toplevel_set_title(entry.xdg_top, title.c_str());
            }
            entry.visible = desc.visible != 0;
            bool size_changed = (entry.bounds.width != w || entry.bounds.height != h);
            entry.bounds = {desc.bounds.x, desc.bounds.y, w, h};
            if (size_changed && !headless_mode) {
                if (entry.xdg_top && !tiling_mode && entry.client_chrome) {
                    xdg_toplevel_set_min_size(entry.xdg_top, w, h);
                    xdg_toplevel_set_max_size(entry.xdg_top, w, h);
                }
                if (entry.viewport) {
                    wp_viewport_set_destination(entry.viewport, w, h);
                }
                if (entry.wl_surf) wl_surface_commit(entry.wl_surf);
            }
        }
    }

    void handle_destroy(uint64_t wid) {
        std::vector<proto::InputKeyEvent> released;
        {
            std::lock_guard<std::recursive_mutex> lk(mutex);
            auto it = windows.find(wid);
            if (it == windows.end()) return;
            if (pointer_wid == wid) pointer_wid = 0;
            if (kbd_state.focused_wid == wid) {
                released = kbd_state.release_all(true);
            }
            destroy_entry_vulkan(*it->second);
            destroy_entry_wayland(*it->second);
            windows.erase(it);
            if (display) wl_display_flush(display);
        }
        emit_key_events(released);
    }

    void handle_set_identity(uint64_t wid, const std::string& app_id, const std::string& icon_path) {
        std::lock_guard<std::recursive_mutex> lk(mutex);
        auto it = windows.find(wid);
        if (it == windows.end()) return;
        auto& e = *it->second;
        if (!app_id.empty()) {
            e.app_id = normalize_app_id(app_id);
            if (e.xdg_top) {
                xdg_toplevel_set_app_id(e.xdg_top, e.app_id.c_str());
            }
        }
        if (!icon_path.empty() && !headless_mode && e.xdg_top && icon_mgr && shm) {
            uint32_t iw = 0, ih = 0;
            std::vector<uint8_t> argb;
            if (load_png_argb(icon_path, iw, ih, argb) && iw > 0 && ih == iw) {
                free_entry_icon(e);
                e.icon_bytes = argb.size();
                e.icon_fd = ::memfd_create("wsml-icon", MFD_CLOEXEC);
                if (e.icon_fd >= 0 && ::ftruncate(e.icon_fd, static_cast<off_t>(e.icon_bytes)) == 0) {
                    e.icon_map = ::mmap(nullptr, e.icon_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, e.icon_fd, 0);
                    if (e.icon_map != MAP_FAILED) {
                        std::memcpy(e.icon_map, argb.data(), e.icon_bytes);
                        e.icon_pool = wl_shm_create_pool(shm, e.icon_fd, static_cast<int32_t>(e.icon_bytes));
                        e.icon_buf = wl_shm_pool_create_buffer(
                            e.icon_pool, 0, static_cast<int32_t>(iw), static_cast<int32_t>(ih),
                            static_cast<int32_t>(iw * 4), WL_SHM_FORMAT_ARGB8888);
                        xdg_toplevel_icon_v1* icon = xdg_toplevel_icon_manager_v1_create_icon(icon_mgr);
                        xdg_toplevel_icon_v1_add_buffer(icon, e.icon_buf, 1);
                        xdg_toplevel_icon_manager_v1_set_icon(icon_mgr, e.xdg_top, icon);
                        xdg_toplevel_icon_v1_destroy(icon);
                    } else {
                        e.icon_map = nullptr;
                    }
                }
            }
        }
        if (e.wl_surf) {
            wl_surface_commit(e.wl_surf);
            wl_display_flush(display);
        }
    }
};

RootlessCompositor::RootlessCompositor() : impl_(std::make_unique<Impl>()) {}
RootlessCompositor::~RootlessCompositor() { stop(); }

bool RootlessCompositor::start(InputCallbacks callbacks, std::string& err) {
    if (impl_->running.load()) return true;
    impl_->callbacks = std::move(callbacks);
    impl_->tiling_mode = std::filesystem::exists(core::resolve_wsm_root() + "/runtime/config/hyprland-tile");

    if (core::env_str("WSML_HEADLESS_COMPOSITOR") == "1") {
        impl_->headless_mode = true;
    } else {
        impl_->display = wl_display_connect(nullptr);
        if (!impl_->display) {
            if (core::env_str("WSML_ALLOW_HEADLESS") == "1") {
                impl_->headless_mode = true;
            } else {
                err = "Could not connect to Wayland display (WAYLAND_DISPLAY unset or unreachable).";
                return false;
            }
        }
    }

    if (!impl_->headless_mode) {
        impl_->registry = wl_display_get_registry(impl_->display);
        wl_registry_add_listener(impl_->registry, &Impl::kRegistryListener, impl_.get());
        wl_display_roundtrip(impl_->display);
        wl_display_roundtrip(impl_->display);

        if (!impl_->wl_comp || !impl_->wm_base) {
            err = "Wayland compositor lacks wl_compositor or xdg_wm_base.";
            wl_display_disconnect(impl_->display);
            impl_->display = nullptr;
            return false;
        }
        if (impl_->shm) {
            impl_->cursor_theme = wl_cursor_theme_load(nullptr, 24, impl_->shm);
            if (impl_->cursor_theme) {
                wl_cursor* cur = wl_cursor_theme_get_cursor(impl_->cursor_theme, "left_ptr");
                if (!cur) cur = wl_cursor_theme_get_cursor(impl_->cursor_theme, "default");
                if (cur && cur->image_count > 0) {
                    impl_->default_cursor_img = cur->images[0];
                    impl_->cursor_surface = wl_compositor_create_surface(impl_->wl_comp);
                }
            }
        }
        apply_hyprland_rules_once(impl_->tiling_mode);
    }

    if (!impl_->init_vulkan(err)) {
        if (impl_->display) {
            wl_display_disconnect(impl_->display);
            impl_->display = nullptr;
        }
        return false;
    }

    impl_->wakeup_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    std::atomic<bool> ready{false};
    impl_->pump_thread = std::thread([this, &ready]() {
        impl_->running.store(true);
        ready.store(true);

        bool quit = false;
        while (!quit) {
            if (!impl_->headless_mode && impl_->display) {
                {
                    std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
                    wl_display_dispatch_pending(impl_->display);
                    wl_display_flush(impl_->display);
                }
                struct pollfd fds[2]{};
                fds[0].fd = wl_display_get_fd(impl_->display);
                fds[0].events = POLLIN;
                fds[1].fd = impl_->wakeup_fd;
                fds[1].events = POLLIN;
                int pr = ::poll(fds, 2, 25);
                {
                    std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
                    if (wl_display_prepare_read(impl_->display) == 0) {
                        struct pollfd dfd{wl_display_get_fd(impl_->display), POLLIN, 0};
                        if (::poll(&dfd, 1, 0) > 0 && (dfd.revents & POLLIN)) {
                            wl_display_read_events(impl_->display);
                        } else {
                            wl_display_cancel_read(impl_->display);
                        }
                    }
                    wl_display_dispatch_pending(impl_->display);
                }
                if (pr > 0 && (fds[1].revents & POLLIN)) {
                    uint64_t val = 0;
                    ssize_t r = ::read(impl_->wakeup_fd, &val, sizeof(val));
                    (void)r;
                }
            } else {
                struct pollfd pfd{impl_->wakeup_fd, POLLIN, 0};
                if (::poll(&pfd, 1, 25) > 0) {
                    uint64_t val = 0;
                    ssize_t r = ::read(impl_->wakeup_fd, &val, sizeof(val));
                    (void)r;
                }
            }

            std::deque<Impl::Cmd> batch;
            {
                std::lock_guard<std::mutex> qlk(impl_->cmd_mutex);
                batch.swap(impl_->cmd_queue);
            }
            for (const auto& cmd : batch) {
                switch (cmd.kind) {
                    case Impl::CmdKind::CreateOrUpdate:
                        impl_->handle_create_or_update(cmd.desc, cmd.title);
                        break;
                    case Impl::CmdKind::Destroy:
                        impl_->handle_destroy(cmd.window_id);
                        break;
                    case Impl::CmdKind::SetIdentity:
                        impl_->handle_set_identity(cmd.window_id, cmd.app_id, cmd.icon_path);
                        break;
                    case Impl::CmdKind::Quit:
                        quit = true;
                        break;
                }
            }
        }

        std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
        for (auto& [id, e] : impl_->windows) {
            impl_->destroy_entry_vulkan(*e);
            impl_->destroy_entry_wayland(*e);
        }
        impl_->windows.clear();
        impl_->surface_to_id.clear();
        impl_->running.store(false);
    });

    while (!ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void RootlessCompositor::stop() {
    if (impl_->running.load()) {
        {
            std::lock_guard<std::mutex> qlk(impl_->cmd_mutex);
            Impl::Cmd c{};
            c.kind = Impl::CmdKind::Quit;
            impl_->cmd_queue.push_back(std::move(c));
        }
        impl_->wake_pump();
    }
    if (impl_->pump_thread.joinable()) {
        impl_->pump_thread.join();
    }
    if (impl_->wakeup_fd >= 0) {
        ::close(impl_->wakeup_fd);
        impl_->wakeup_fd = -1;
    }

    if (impl_->vk_device) {
        vkDeviceWaitIdle(impl_->vk_device);
        if (impl_->staging_mapped) {
            vkUnmapMemory(impl_->vk_device, impl_->staging_mem);
            impl_->staging_mapped = nullptr;
        }
        if (impl_->staging_buf) { vkDestroyBuffer(impl_->vk_device, impl_->staging_buf, nullptr); impl_->staging_buf = VK_NULL_HANDLE; }
        if (impl_->staging_mem) { vkFreeMemory(impl_->vk_device, impl_->staging_mem, nullptr); impl_->staging_mem = VK_NULL_HANDLE; }
        impl_->staging_capacity = 0;
        if (impl_->vk_acquire_fence) { vkDestroyFence(impl_->vk_device, impl_->vk_acquire_fence, nullptr); impl_->vk_acquire_fence = VK_NULL_HANDLE; }
        if (impl_->vk_submit_fence) { vkDestroyFence(impl_->vk_device, impl_->vk_submit_fence, nullptr); impl_->vk_submit_fence = VK_NULL_HANDLE; }
        if (impl_->vk_cmd_pool) { vkDestroyCommandPool(impl_->vk_device, impl_->vk_cmd_pool, nullptr); impl_->vk_cmd_pool = VK_NULL_HANDLE; }
        vkDestroyDevice(impl_->vk_device, nullptr);
        impl_->vk_device = VK_NULL_HANDLE;
    }
    if (impl_->vk_instance) {
        vkDestroyInstance(impl_->vk_instance, nullptr);
        impl_->vk_instance = VK_NULL_HANDLE;
    }

    if (impl_->cursor_surface) { wl_surface_destroy(impl_->cursor_surface); impl_->cursor_surface = nullptr; }
    if (impl_->cursor_theme) { wl_cursor_theme_destroy(impl_->cursor_theme); impl_->cursor_theme = nullptr; }
    if (impl_->pointer) { wl_pointer_destroy(impl_->pointer); impl_->pointer = nullptr; }
    if (impl_->keyboard) { wl_keyboard_destroy(impl_->keyboard); impl_->keyboard = nullptr; }
    if (impl_->seat) { wl_seat_destroy(impl_->seat); impl_->seat = nullptr; }
    if (impl_->activation_mgr) { xdg_activation_v1_destroy(impl_->activation_mgr); impl_->activation_mgr = nullptr; }
    if (impl_->icon_mgr) { xdg_toplevel_icon_manager_v1_destroy(impl_->icon_mgr); impl_->icon_mgr = nullptr; }
    if (impl_->frac_mgr) { wp_fractional_scale_manager_v1_destroy(impl_->frac_mgr); impl_->frac_mgr = nullptr; }
    if (impl_->viewporter) { wp_viewporter_destroy(impl_->viewporter); impl_->viewporter = nullptr; }
    if (impl_->wm_base) { xdg_wm_base_destroy(impl_->wm_base); impl_->wm_base = nullptr; }
    if (impl_->shm) { wl_shm_destroy(impl_->shm); impl_->shm = nullptr; }
    if (impl_->wl_comp) { wl_compositor_destroy(impl_->wl_comp); impl_->wl_comp = nullptr; }
    if (impl_->registry) { wl_registry_destroy(impl_->registry); impl_->registry = nullptr; }
    if (impl_->display) { wl_display_disconnect(impl_->display); impl_->display = nullptr; }
}

bool RootlessCompositor::is_running() const noexcept {
    return impl_->running.load();
}

std::string RootlessCompositor::gpu_adapter_name() const {
    return impl_->adapter_name;
}

bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title) {
    if (!impl_->running.load()) return false;
    {
        std::lock_guard<std::mutex> qlk(impl_->cmd_mutex);
        Impl::Cmd c{};
        c.kind = Impl::CmdKind::CreateOrUpdate;
        c.desc = desc;
        c.title = title;
        impl_->cmd_queue.push_back(std::move(c));
    }
    impl_->wake_pump();
    return true;
}

bool RootlessCompositor::destroy_window(uint64_t window_id) {
    if (!impl_->running.load()) return false;
    {
        std::lock_guard<std::mutex> qlk(impl_->cmd_mutex);
        Impl::Cmd c{};
        c.kind = Impl::CmdKind::Destroy;
        c.window_id = window_id;
        impl_->cmd_queue.push_back(std::move(c));
    }
    impl_->wake_pump();
    return true;
}

bool RootlessCompositor::present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                                            uint32_t stride, const uint8_t* bgra_pixels,
                                            uint32_t dirty_x, uint32_t dirty_y,
                                            uint32_t dirty_w, uint32_t dirty_h) {
    if (!bgra_pixels || width == 0 || height == 0 || stride < width * 4u) return false;

    std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end()) return false;
    auto& entry = *it->second;
    if (!entry.configured) return false;

    if (!impl_->ensure_canvas_and_swapchain(entry, width, height)) return false;

    bool partial = (dirty_w > 0 && dirty_h > 0 &&
                    dirty_x + dirty_w <= width && dirty_y + dirty_h <= height &&
                    entry.canvas_initialized);

    uint32_t ux = partial ? dirty_x : 0;
    uint32_t uy = partial ? dirty_y : 0;
    uint32_t uw = partial ? dirty_w : width;
    uint32_t uh = partial ? dirty_h : height;

    size_t upload_bytes = static_cast<size_t>(uw) * uh * 4u;
    if (!impl_->ensure_staging(upload_bytes)) return false;

    auto* dst = static_cast<uint8_t*>(impl_->staging_mapped);
    const size_t dst_row = static_cast<size_t>(uw) * 4u;
    if (uw == width && stride == dst_row) {
        std::memcpy(dst, bgra_pixels + static_cast<size_t>(uy) * stride, upload_bytes);
    } else {
        for (uint32_t r = 0; r < uh; ++r) {
            const uint8_t* srow = bgra_pixels + static_cast<size_t>(uy + r) * stride + static_cast<size_t>(ux) * 4u;
            std::memcpy(dst + static_cast<size_t>(r) * dst_row, srow, dst_row);
        }
    }

    uint32_t img_idx = 0;
    if (!impl_->headless_mode) {
        vkResetFences(impl_->vk_device, 1, &impl_->vk_acquire_fence);
        VkResult ar = vkAcquireNextImageKHR(
            impl_->vk_device, entry.swapchain, 100'000'000ULL,
            VK_NULL_HANDLE, impl_->vk_acquire_fence, &img_idx);
        if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
            entry.needs_recreate = true;
            return false;
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) return false;
        if (vkWaitForFences(impl_->vk_device, 1, &impl_->vk_acquire_fence, VK_TRUE, 100'000'000ULL) != VK_SUCCESS) {
            return false;
        }
    }

    vkResetCommandBuffer(impl_->vk_cmd, 0);
    VkCommandBufferBeginInfo cbbi{};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(impl_->vk_cmd, &cbbi);

    // 1. Transition canvas_image -> TRANSFER_DST_OPTIMAL
    VkImageMemoryBarrier b_canvas_to_dst{};
    b_canvas_to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b_canvas_to_dst.oldLayout = entry.canvas_initialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    b_canvas_to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b_canvas_to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_canvas_to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_canvas_to_dst.image = entry.canvas_image;
    b_canvas_to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b_canvas_to_dst.srcAccessMask = entry.canvas_initialized ? VK_ACCESS_TRANSFER_READ_BIT : 0;
    b_canvas_to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(impl_->vk_cmd,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b_canvas_to_dst);

    // 2. Copy dirty rect from staging_buf -> canvas_image
    VkBufferImageCopy bic{};
    bic.bufferOffset = 0;
    bic.bufferRowLength = uw;
    bic.bufferImageHeight = uh;
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bic.imageOffset = {static_cast<int32_t>(ux), static_cast<int32_t>(uy), 0};
    bic.imageExtent = {uw, uh, 1};
    vkCmdCopyBufferToImage(impl_->vk_cmd, impl_->staging_buf, entry.canvas_image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

    // 3. Transition canvas_image -> TRANSFER_SRC_OPTIMAL
    VkImageMemoryBarrier b_canvas_to_src = b_canvas_to_dst;
    b_canvas_to_src.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b_canvas_to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b_canvas_to_src.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b_canvas_to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    if (!impl_->headless_mode) {
        VkImage sc_img = entry.swapchain_images[img_idx];
        VkImageMemoryBarrier barriers[2] = {b_canvas_to_src, {}};
        barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[1].image = sc_img;
        barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barriers[1].srcAccessMask = 0;
        barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(impl_->vk_cmd,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, barriers);

        // 4. VRAM-to-VRAM copy canvas_image -> swapchain image
        VkImageCopy ic{};
        ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.extent = {width, height, 1};
        vkCmdCopyImage(impl_->vk_cmd,
                       entry.canvas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &ic);

        // 5. Transition swapchain image -> PRESENT_SRC_KHR
        VkImageMemoryBarrier b_sc_to_present = barriers[1];
        b_sc_to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b_sc_to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b_sc_to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b_sc_to_present.dstAccessMask = 0;
        vkCmdPipelineBarrier(impl_->vk_cmd,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b_sc_to_present);
    } else {
        vkCmdPipelineBarrier(impl_->vk_cmd,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b_canvas_to_src);
    }

    vkEndCommandBuffer(impl_->vk_cmd);

    vkResetFences(impl_->vk_device, 1, &impl_->vk_submit_fence);
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &impl_->vk_cmd;
    VkSemaphore sig_sem = (!impl_->headless_mode) ? entry.present_semaphores[img_idx] : VK_NULL_HANDLE;
    if (sig_sem) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &sig_sem;
    }
    if (vkQueueSubmit(impl_->vk_queue, 1, &si, impl_->vk_submit_fence) != VK_SUCCESS) return false;
    vkWaitForFences(impl_->vk_device, 1, &impl_->vk_submit_fence, VK_TRUE, 500'000'000ULL);
    entry.canvas_initialized = true;

    if (!impl_->headless_mode) {
        wl_surface_damage_buffer(entry.wl_surf,
                                 static_cast<int32_t>(ux), static_cast<int32_t>(uy),
                                 static_cast<int32_t>(uw), static_cast<int32_t>(uh));
        VkPresentInfoKHR pi{};
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &sig_sem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &entry.swapchain;
        pi.pImageIndices = &img_idx;
        VkResult pr = vkQueuePresentKHR(impl_->vk_queue, &pi);
        wl_display_flush(impl_->display);
        if (pr == VK_ERROR_OUT_OF_DATE_KHR) {
            entry.needs_recreate = true;
            return false;
        }
        if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) return false;
    }

    entry.frames_presented++;
    return true;
}

RootlessCompositor::PerfMetrics RootlessCompositor::benchmark_present(uint32_t width, uint32_t height,
                                                                      uint32_t frame_count,
                                                                      bool dirty_rect_only) {
    PerfMetrics m{};
    if (!impl_->running.load() || frame_count == 0) return m;

    const uint64_t bench_wid = 88888;
    proto::WindowDescriptor desc{};
    desc.window_id = bench_wid;
    desc.pid = static_cast<uint32_t>(::getpid());
    desc.style_flags = (1u << 3);
    desc.bounds = {40, 40, static_cast<int32_t>(width), static_cast<int32_t>(height)};
    desc.visible = 1;
    create_or_update_window(desc, "WSML Wayland + Vulkan Benchmark");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u, 0xCC);
    std::vector<double> samples_us;
    samples_us.reserve(frame_count);

    present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());

    auto t_start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < frame_count; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        if (dirty_rect_only) {
            present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data(), 64, 64, 128, 64);
        } else {
            present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());
        }
        auto t1 = std::chrono::steady_clock::now();
        samples_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    auto t_end = std::chrono::steady_clock::now();

    destroy_window(bench_wid);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    if (samples_us.empty()) return m;
    std::sort(samples_us.begin(), samples_us.end());
    double sum = 0.0;
    for (double v : samples_us) sum += v;
    double total_sec = std::chrono::duration<double>(t_end - t_start).count();

    m.frames = samples_us.size();
    m.avg_us = sum / static_cast<double>(samples_us.size());
    m.p50_us = samples_us[samples_us.size() / 2];
    m.p99_us = samples_us[(samples_us.size() * 99) / 100];
    m.fps = total_sec > 0.0 ? static_cast<double>(m.frames) / total_sec : 0.0;
    return m;
}

bool RootlessCompositor::set_window_identity(uint64_t window_id, const std::string& app_id,
                                             const std::string& icon_path) {
    if (!impl_->running.load()) return false;
    {
        std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
        if (impl_->windows.find(window_id) == impl_->windows.end()) return false;
    }
    {
        std::lock_guard<std::mutex> qlk(impl_->cmd_mutex);
        Impl::Cmd c{};
        c.kind = Impl::CmdKind::SetIdentity;
        c.window_id = window_id;
        c.app_id = app_id;
        c.icon_path = icon_path;
        impl_->cmd_queue.push_back(std::move(c));
    }
    impl_->wake_pump();
    return true;
}

std::vector<WindowSummary> RootlessCompositor::list_windows() const {
    std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
    std::vector<WindowSummary> out;
    out.reserve(impl_->windows.size());
    for (const auto& [id, e] : impl_->windows) {
        WindowSummary s{};
        s.window_id = e->window_id;
        s.pid = e->pid;
        s.title = e->title;
        s.x = e->bounds.x;
        s.y = e->bounds.y;
        s.width = e->bounds.width;
        s.height = e->bounds.height;
        s.visible = e->visible;
        s.focused = e->focused;
        s.frames_presented = e->frames_presented;
        out.push_back(std::move(s));
    }
    return out;
}

} // namespace wsm::compositor
