#include "wsm/window_streamer.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/captured_ppm.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <tuple>

namespace wsm::runtime {

namespace fs = std::filesystem;

namespace {

std::string b64_decode(const std::string& in) {
    static int T[256];
    static bool init = false;
    if (!init) {
        for (int& v : T) v = -1;
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) T[static_cast<unsigned char>(a[i])] = i;
        init = true;
    }
    std::string out;
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        if (T[c] < 0) continue;
        val = (val << 6) + T[c];
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

std::string b64_encode(const std::string& in) {
    const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        bits += 8;
        while (bits >= 0) {
            out.push_back(a[(val >> bits) & 0x3F]);
            bits -= 6;
        }
    }
    if (bits > -6) out.push_back(a[((val << 8) >> (bits + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

const char* const kDisconnected = "\x01";

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// Runtime-side window reporter. Prints "S <w> <h>" once, then "W <list>" whenever the set of
// windows or their geometry changes ("K" as a keepalive otherwise). Entries are
// wid|pid|layer|x|y|w|h|owner|bundle, separated by ';'. Runs until the SSH session closes.
const char* kWindowScript = R"JXA(
ObjC.import('CoreGraphics'); ObjC.import('AppKit');
var so = $.NSFileHandle.fileHandleWithStandardOutput;
function out(s) { so.writeData($(s + "\n").dataUsingEncoding($.NSUTF8StringEncoding)); }
try {
  var dir = "/Users/wsm/Library/Application Support/WSM", png = dir + "/backdrop.png";
  var fm = $.NSFileManager.defaultManager;
  fm.createDirectoryAtPathWithIntermediateDirectoriesAttributesError(dir, true, $(), null);
  if (!fm.fileExistsAtPath(png)) {
    var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
      null, 8, 8, 8, 3, false, false, "NSDeviceRGBColorSpace", 0, 0);
    var c = $.NSColor.colorWithDeviceRedGreenBlueAlpha(18/255, 20/255, 22/255, 1);
    for (var y = 0; y < 8; y++) for (var x = 0; x < 8; x++) rep.setColorAtXY(c, x, y);
    rep.representationUsingTypeProperties(4 /* PNG */, $()).writeToFileAtomically(png, true);
  }
  var u = $.NSURL.fileURLWithPath(png), ws = $.NSWorkspace.sharedWorkspace, sc = $.NSScreen.mainScreen;
  var cur = ws.desktopImageURLForScreen(sc);
  if (!cur || cur.isNil() || ObjC.unwrap(cur.path) != png) ws.setDesktopImageURLForScreenOptionsError(u, sc, $(), null);
} catch (e) {}
var f = $.NSScreen.mainScreen.frame;
out("S " + Math.round(f.size.width) + " " + Math.round(f.size.height));
var skip = {"Window Server":1,"Dock":1,"SystemUIServer":1,"Control Center":1,"Spotlight":1,
  "Notification Center":1,"NotificationCenter":1,"WindowManager":1,"Wallpaper":1,"loginwindow":1,
  "TextInputMenuAgent":1,"TextInputSwitcher":1,"universalAccessAuthWarn":1,"CursorUIViewService":1,
  "Finder":1,"KeyboardSetupAssistant":1,"Installer Progress":1,"Setup Assistant":1,"SetupAssistantSpringboard":1};
var bundles = {};
function bid(pid) {
  if (bundles[pid] !== undefined) return bundles[pid];
  var a = $.NSRunningApplication.runningApplicationWithProcessIdentifier(pid);
  var b = (a && a.bundleIdentifier && !a.bundleIdentifier.isNil()) ? ObjC.unwrap(a.bundleIdentifier) : "";
  bundles[pid] = b; return b;
}
var last = "", n = 0;
var pb = $.NSPasteboard.generalPasteboard, pbCount = pb.changeCount;
while (true) {
  if (pb.changeCount != pbCount) {
    pbCount = pb.changeCount;
    var t = pb.stringForType("public.utf8-plain-text");
    if (t && !t.isNil() && t.length < 1000000)
      out("C " + ObjC.unwrap(t.dataUsingEncoding($.NSUTF8StringEncoding).base64EncodedStringWithOptions(0)));
  }
  var l = ObjC.deepUnwrap(ObjC.castRefToObject($.CGWindowListCopyWindowInfo(1 | 16, 0))) || [];
  var r = [];
  for (var i = l.length - 1; i >= 0; i--) {
    var w = l[i], L = w.kCGWindowLayer, o = w.kCGWindowOwnerName || "";
    if (L < 0 || L >= 500 || L == 20 || L == 24 || L == 25) continue;
    if (skip[o] || w.kCGWindowAlpha === 0) continue;
    var b = w.kCGWindowBounds;
    if (b.Width < 24 || b.Height < 16) continue;
    if (b.Width > 2 * f.size.width || b.Height > 2 * f.size.height) continue;
    r.push([w.kCGWindowNumber, w.kCGWindowOwnerPID, L, Math.round(b.X), Math.round(b.Y),
            Math.round(b.Width), Math.round(b.Height), o.replace(/[|;]/g, " "), bid(w.kCGWindowOwnerPID)].join("|"));
  }
  var s = r.join(";");
  if (s != last || ++n % 40 == 0) { out("W " + s); last = s; } else out("K");
  delay(0.1);
}
)JXA";

// Legacy fallback for ASCII/VK codes in unit tests; real Wayland input uses evdev_to_qcode.
std::string legacy_vk_to_qcode(uint32_t vk, bool swap_ctrl_cmd) {
    if (vk >= 'A' && vk <= 'Z') return std::string(1, static_cast<char>(vk - 'A' + 'a'));
    if (vk >= '0' && vk <= '9') return std::string(1, static_cast<char>(vk));
    if (vk >= 0x70 && vk <= 0x7B) return "f" + std::to_string(vk - 0x70 + 1);
    switch (vk) {
        case 0x0D: return "ret";       case 0x09: return "tab";
        case 0x20: return "spc";       case 0x08: return "backspace";
        case 0x1B: return "esc";       case 0x2E: return "delete";
        case 0x2D: return "insert";    case 0x24: return "home";
        case 0x23: return "end";       case 0x21: return "pgup";
        case 0x22: return "pgdn";      case 0x25: return "left";
        case 0x27: return "right";     case 0x26: return "up";
        case 0x28: return "down";      case 0x14: return "caps_lock";
        case 0x11: case 0xA2: return swap_ctrl_cmd ? "meta_l" : "ctrl";
        case 0xA3: return swap_ctrl_cmd ? "meta_r" : "ctrl_r";
        case 0x5B: return swap_ctrl_cmd ? "ctrl" : "meta_l";
        case 0x5C: return swap_ctrl_cmd ? "ctrl_r" : "meta_r";
        case 0x10: case 0xA0: return "shift";
        case 0xA1: return "shift_r";
        case 0x12: case 0xA4: return "alt";
        case 0xA5: return "alt_r";
        default: return {};
    }
}

std::string shell_quote_single(const std::string& s) {
    std::string o = "'";
    for (char c : s) {
        if (c == '\'') o += "'\\''";
        else o += c;
    }
    return o + "'";
}

std::string sanitize_app_id_part(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') out.push_back(c);
        else out.push_back('_');
    }
    return out;
}

struct Proc {
    pid_t pid = -1;
    int in_w = -1;
    int out_r = -1;
};

bool spawn_argv(const std::vector<std::string>& args, Proc& p, bool nonblock_out = true) {
    if (args.empty()) return false;
    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    if (::pipe2(in_pipe, O_CLOEXEC) != 0) return false;
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        return false;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        ::setsid();
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(out_pipe[1], STDERR_FILENO);
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);

        std::vector<char*> cargs;
        cargs.reserve(args.size() + 1);
        for (const auto& a : args) cargs.push_back(const_cast<char*>(a.c_str()));
        cargs.push_back(nullptr);
        ::execvp(cargs[0], cargs.data());
        ::_exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    if (nonblock_out) {
        int fl = ::fcntl(out_pipe[0], F_GETFL, 0);
        if (fl >= 0) ::fcntl(out_pipe[0], F_SETFL, fl | O_NONBLOCK);
    }
    p.pid = pid;
    p.in_w = in_pipe[1];
    p.out_r = out_pipe[0];
    return true;
}

void kill_proc_group(pid_t pid) {
    if (pid <= 0) return;
    if (::kill(-pid, SIGTERM) != 0) ::kill(pid, SIGTERM);
}

int reap_proc(Proc& p, bool kill_first = false) {
    if (p.in_w >= 0) { ::close(p.in_w); p.in_w = -1; }
    if (p.out_r >= 0) { ::close(p.out_r); p.out_r = -1; }
    int code = 255;
    if (p.pid > 0) {
        if (kill_first) {
            kill_proc_group(p.pid);
            int st = 0;
            bool reaped = false;
            for (int i = 0; i < 10; ++i) {
                if (::waitpid(p.pid, &st, WNOHANG) == p.pid) {
                    code = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
                    reaped = true;
                    break;
                }
                sleep_ms(15);
            }
            if (!reaped) {
                if (::kill(-p.pid, SIGKILL) != 0) ::kill(p.pid, SIGKILL);
                if (::waitpid(p.pid, &st, 0) == p.pid) {
                    code = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
                }
            }
        } else {
            int st = 0;
            if (::waitpid(p.pid, &st, 0) == p.pid) {
                code = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
            }
        }
        p.pid = -1;
    }
    return code;
}

bool write_all_fd(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const char*>(data);
    while (len > 0) {
        ssize_t w = ::write(fd, p, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += w;
        len -= static_cast<size_t>(w);
    }
    return true;
}

bool is_process_running_by_name(const char* target_comm) {
    DIR* dir = ::opendir("/proc");
    if (!dir) return false;
    bool found = false;
    while (struct dirent* ent = ::readdir(dir)) {
        if (!std::isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
        std::ifstream comm(std::string("/proc/") + ent->d_name + "/comm");
        std::string name;
        if (std::getline(comm, name)) {
            while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
            if (name == target_comm) { found = true; break; }
        }
    }
    ::closedir(dir);
    return found;
}

#pragma pack(push, 1)
struct BmpFileHdr {
    uint16_t bfType = 0x4D42;
    uint32_t bfSize = 0;
    uint16_t bfReserved1 = 0;
    uint16_t bfReserved2 = 0;
    uint32_t bfOffBits = 54;
};
struct BmpInfoHdr {
    uint32_t biSize = 40;
    int32_t  biWidth = 0;
    int32_t  biHeight = 0;
    uint16_t biPlanes = 1;
    uint16_t biBitCount = 32;
    uint32_t biCompression = 0;
    uint32_t biSizeImage = 0;
    int32_t  biXPelsPerMeter = 0;
    int32_t  biYPelsPerMeter = 0;
    uint32_t biClrUsed = 0;
    uint32_t biClrImportant = 0;
};
#pragma pack(pop)

// Scale the guest origin and extent separately, as in the window descriptor.
std::pair<int, int> clipped_axis(int origin, int extent, double scale, int limit) {
    const int64_t first = static_cast<int64_t>(origin * scale);
    const int64_t count = static_cast<int64_t>(extent * scale);
    const int start = static_cast<int>(std::clamp<int64_t>(first, 0, limit));
    const int end = static_cast<int>(std::clamp<int64_t>(first + count, 0, limit));
    return {start, end - start};
}

// The buffers do not alias. Let x86 hosts use byte shuffles for packed RGB.
#if defined(__x86_64__) && defined(__ELF__) && defined(__GNUC__)
__attribute__((target_clones("ssse3", "default")))
#endif
void copy_rgb_row(const uint8_t* __restrict__ src, uint8_t* __restrict__ dst, int width) {
    for (int x = 0; x < width; ++x, src += 3, dst += 4) {
        dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = 255;
    }
}

// Keep the pixels used to reconstruct portions covered by another app. A
// large unobscured crop already exists in the immutable RGB source snapshot.
struct CleanCrop {
    int width = 0, height = 0;
    int left = 0, top = 0;
    std::shared_ptr<const CapturedPpm> source;
    std::vector<uint8_t> bgra;

    void restore(uint8_t* dst, int row, int col, int count) const {
        if (source) {
            const size_t offset = static_cast<size_t>(top + row) * source->width + left + col;
            copy_rgb_row(source->pixels + offset * 3, dst, count);
        } else {
            const size_t offset = static_cast<size_t>(row) * width + col;
            std::memcpy(dst, bgra.data() + offset * 4, static_cast<size_t>(count) * 4);
        }
    }
};

// Makes the runtime's flat desktop colour transparent inside a window's corner squares and
// un-blends the anti-aliased edge, so the window keeps macOS's exact rounded shape on Wayland.
// Writes premultiplied BGRA (matching our Vulkan swapchain VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR).
void cut_corners(uint8_t* px, int w, int h, const uint8_t key[3]) {
    int R = std::min(40, std::min(w, h) / 3);
    if (R < 4) return;
    auto dist = [](const uint8_t* a, const uint8_t* k) {
        int d0 = std::abs(a[0] - k[0]), d1 = std::abs(a[1] - k[1]), d2 = std::abs(a[2] - k[2]);
        return std::max(d0, std::max(d1, d2));
    };
    const int cx[4] = {0, w - R, 0, w - R}, cy[4] = {0, 0, h - R, h - R};
    for (int c = 0; c < 4; ++c) {
        int rx = (c & 1) ? w - R - 1 : R, ry = (c & 2) ? h - R - 1 : R;
        const uint8_t* ref = px + (static_cast<size_t>(ry) * w + rx) * 4;
        int D = dist(ref, key);
        for (int y = cy[c]; y < cy[c] + R; ++y) {
            uint8_t* p = px + (static_cast<size_t>(y) * w + cx[c]) * 4;
            for (int x = 0; x < R; ++x, p += 4) {
                int d = dist(p, key);
                if (d >= D && D > 0) continue;
                if (D < 24) { if (d <= 3) { p[0] = p[1] = p[2] = p[3] = 0; } continue; }
                double a = static_cast<double>(d) / D;
                if (a < 0.02) { p[0] = p[1] = p[2] = p[3] = 0; continue; }
                for (int k = 0; k < 3; ++k) {
                    double v = p[k] - (1.0 - a) * key[k];
                    p[k] = static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
                }
                p[3] = static_cast<uint8_t>(a * 255.0 + 0.5);
            }
        }
    }
}

bool sock_read(int s, void* buf, size_t len) {
    auto* p = static_cast<char*>(buf);
    while (len > 0) {
        size_t chunk = len > (1u << 20) ? (1u << 20) : len;
        ssize_t n = ::recv(s, p, chunk, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool sock_write(int s, const void* buf, size_t len) {
    auto* p = static_cast<const char*>(buf);
    while (len > 0) {
        ssize_t n = ::send(s, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

} // namespace

WindowStreamer::WindowStreamer(compositor::RootlessCompositor& compositor, std::string wsm_root)
    : compositor_(compositor), root_(std::move(wsm_root)) {
    ::signal(SIGPIPE, SIG_IGN);
    // Screendump goes to $XDG_RUNTIME_DIR/wsml (RAM-backed tmpfs on Linux) so frame captures
    // never touch NVMe/SSD storage at all.
    ppm_path_ = core::resolve_runtime_sock_dir() + "/wsml_stream_frame_" + std::to_string(::getpid()) + ".ppm";
}

WindowStreamer::~WindowStreamer() { stop(); }

std::vector<std::string> WindowStreamer::ssh_args(const std::string& remote_cmd) const {
    std::string key = root_ + "/runtime/config/guest/id_ed25519";
    ::chmod(key.c_str(), 0600);
    return {
        // Only the runtime's key: not the user's ssh config or agent (see Provisioner::ssh_ok).
        "ssh", "-F", "/dev/null", "-i", key, "-p", "2222",
        "-o", "IdentitiesOnly=yes",
        "-o", "BatchMode=yes",
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "LogLevel=ERROR",
        "-o", "ConnectTimeout=10",
        "-o", "ServerAliveInterval=10",
        "-o", "ServerAliveCountMax=3",
        "wsm@127.0.0.1",
        remote_cmd
    };
}

int WindowStreamer::guest_exec(const std::string& command, std::string* out, uint32_t timeout_ms,
                               const std::function<void(const std::string&)>& on_line) const {
    last_activity_ms_.store(now_ms());
    struct Touch { std::atomic<int64_t>& t; ~Touch() { t.store(now_ms()); } } touch{last_activity_ms_};

    Proc p;
    if (!spawn_argv(ssh_args(command), p, true)) return -1;
    ::close(p.in_w);
    p.in_w = -1;

    size_t fed = 0;
    auto feed = [&](std::string& b) {
        if (!on_line) return;
        size_t pos;
        while ((pos = b.find('\n', fed)) != std::string::npos) {
            std::string line = b.substr(fed, pos - fed);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            on_line(line);
            fed = pos + 1;
        }
    };

    std::string buf;
    char tmp[4096];
    int64_t deadline = now_ms() + timeout_ms;
    bool timed_out = false;
    int exit_code = 255;

    for (;;) {
        for (;;) {
            ssize_t n = ::read(p.out_r, tmp, sizeof(tmp));
            if (n > 0) {
                buf.append(tmp, static_cast<size_t>(n));
                feed(buf);
            } else {
                break;
            }
        }
        int st = 0;
        pid_t wr = ::waitpid(p.pid, &st, WNOHANG);
        if (wr == p.pid) {
            for (;;) {
                ssize_t n = ::read(p.out_r, tmp, sizeof(tmp));
                if (n > 0) buf.append(tmp, static_cast<size_t>(n));
                else break;
            }
            buf += "\n";
            feed(buf);
            buf.pop_back();
            exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
            p.pid = -1;
            break;
        }
        if (now_ms() > deadline) {
            timed_out = true;
            break;
        }
        struct pollfd pfd{p.out_r, POLLIN | POLLHUP, 0};
        ::poll(&pfd, 1, 30);
    }

    if (timed_out) {
        reap_proc(p, true);
        exit_code = 255;
    } else {
        reap_proc(p, false);
    }
    if (out) *out = buf;
    return exit_code;
}

int WindowStreamer::scp(const std::string& from, const std::string& to, uint32_t timeout_ms) const {
    std::string key = root_ + "/runtime/config/guest/id_ed25519";
    ::chmod(key.c_str(), 0600);
    std::vector<std::string> args = {
        "scp", "-q", "-F", "/dev/null", "-i", key, "-P", "2222",
        "-o", "IdentitiesOnly=yes",
        "-o", "BatchMode=yes",
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "LogLevel=ERROR",
        "-o", "ConnectTimeout=10",
        from, to
    };

    Proc p;
    if (!spawn_argv(args, p, true)) return -1;
    ::close(p.in_w);
    p.in_w = -1;

    char tmp[1024];
    int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        while (::read(p.out_r, tmp, sizeof(tmp)) > 0) {}
        int st = 0;
        if (::waitpid(p.pid, &st, WNOHANG) == p.pid) {
            int code = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
            p.pid = -1;
            reap_proc(p, false);
            return code;
        }
        if (now_ms() > deadline) {
            reap_proc(p, true);
            return 255;
        }
        struct pollfd pfd{p.out_r, POLLIN | POLLHUP, 0};
        ::poll(&pfd, 1, 50);
    }
}

bool WindowStreamer::copy_to_guest(const std::string& local, const std::string& remote_rel) const {
    return scp(local, "wsm@127.0.0.1:" + remote_rel, 30 * 60 * 1000) == 0;
}

bool WindowStreamer::copy_from_guest(const std::string& remote, const std::string& local) const {
    return scp("wsm@127.0.0.1:" + remote, local, 120000) == 0;
}

void WindowStreamer::kick() {
    kick_watch_.store(true);
    int wp = watch_pid_.load();
    if (wp > 0) kill_proc_group(wp);
}

// One SSH session kept open with a shell on the other end: commands run in milliseconds
// instead of paying for a new SSH connection (~1 s) each time.
int WindowStreamer::quick(const std::string& command, std::string* out, uint32_t timeout_ms) {
    last_activity_ms_.store(now_ms());
    std::lock_guard<std::mutex> lk(sh_mu_);

    auto reset_sh = [&]() {
        Proc old{sh_pid_, sh_in_fd_, sh_out_fd_};
        reap_proc(old, true);
        sh_pid_ = -1;
        sh_in_fd_ = -1;
        sh_out_fd_ = -1;
    };

    for (int attempt = 0; attempt < 2; ++attempt) {
        int st = 0;
        if (sh_pid_ <= 0 || ::waitpid(sh_pid_, &st, WNOHANG) == sh_pid_) {
            if (sh_pid_ > 0) {
                if (sh_in_fd_ >= 0) ::close(sh_in_fd_);
                if (sh_out_fd_ >= 0) ::close(sh_out_fd_);
                sh_pid_ = -1; sh_in_fd_ = -1; sh_out_fd_ = -1;
            }
            Proc p;
            if (!spawn_argv(ssh_args("exec /bin/zsh -s"), p, true)) return -1;
            sh_pid_ = p.pid;
            sh_in_fd_ = p.in_w;
            sh_out_fd_ = p.out_r;
        }

        std::string line = command + " 2>&1; echo \"__WSM_RC__ $?\"\n";
        if (!write_all_fd(sh_in_fd_, line.data(), line.size())) {
            reset_sh();
            continue;
        }

        std::string buf;
        char tmp[4096];
        int64_t deadline = now_ms() + timeout_ms;
        for (;;) {
            size_t m = buf.find("__WSM_RC__ ");
            if (m != std::string::npos && buf.find('\n', m) != std::string::npos) {
                int rc = std::atoi(buf.c_str() + m + 11);
                if (out) *out = buf.substr(0, m);
                last_activity_ms_.store(now_ms());
                return rc;
            }
            bool got_any = false;
            for (;;) {
                ssize_t n = ::read(sh_out_fd_, tmp, sizeof(tmp));
                if (n > 0) { buf.append(tmp, static_cast<size_t>(n)); got_any = true; }
                else break;
            }
            if (got_any) continue;

            if (::waitpid(sh_pid_, &st, WNOHANG) == sh_pid_) {
                if (sh_in_fd_ >= 0) ::close(sh_in_fd_);
                if (sh_out_fd_ >= 0) ::close(sh_out_fd_);
                sh_pid_ = -1; sh_in_fd_ = -1; sh_out_fd_ = -1;
                break;
            }
            if (now_ms() > deadline) {
                reset_sh();
                return -1;
            }
            struct pollfd pfd{sh_out_fd_, POLLIN | POLLHUP, 0};
            ::poll(&pfd, 1, 10);
        }
    }
    return -1;
}

void WindowStreamer::set_guest_clipboard(const std::string& text) {
    if (text.empty() || text.size() > 1000000 || !watching_.load()) return;
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        if (text == last_clip_) return;
        last_clip_ = text;
    }
    std::thread([this, text] {
        quick("printf %s '" + b64_encode(text) + "' | base64 -D | LANG=en_US.UTF-8 pbcopy", nullptr, 15000);
    }).detach();
}

bool WindowStreamer::launch_app(const std::string& app, std::string& err) {
    std::string cmd;
    if (app.find('/') != std::string::npos) cmd = "open " + shell_quote_single(app);
    else if (app.find('.') != std::string::npos) cmd = "open -b " + shell_quote_single(app);
    else cmd = "open -a " + shell_quote_single(app);
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (hidden_bundle_ == app) hidden_bundle_.clear();
    }
    std::string out;
    int rc = quick(cmd, &out, 30000);
    if (rc != 0) { err = out.empty() ? ("exit " + std::to_string(rc)) : out; return false; }
    last_input_ms_.store(now_ms());
    if (app.find('/') == std::string::npos && app.find('.') != std::string::npos) remember_recent(app);
    return true;
}

void WindowStreamer::remember_recent(const std::string& id) {
    std::lock_guard<std::mutex> lk(recent_mu_);
    std::error_code ec;
    fs::create_directories(root_ + "/runtime/config", ec);
    const std::string path = root_ + "/runtime/config/recent-apps.txt";
    std::vector<std::string> ids{id};
    std::ifstream in(path);
    for (std::string l; std::getline(in, l) && ids.size() < 6;) {
        if (!l.empty() && l != id) ids.push_back(l);
    }
    in.close();
    std::ofstream o(path, std::ios::trunc);
    for (auto& x : ids) o << x << "\n";
}

void WindowStreamer::set_share(const std::string& url, bool on) {
    {
        std::lock_guard<std::mutex> lk(share_mu_);
        share_url_ = url;
        share_on_ = on;
    }
    if (watching_.load()) std::thread([this] { mount_share(); }).detach();
}

void WindowStreamer::mount_share() {
    std::string url;
    bool on;
    {
        std::lock_guard<std::mutex> lk(share_mu_);
        url = share_url_;
        on = share_on_;
    }
    if (url.empty()) return;
    for (char c : url) if (c == '\'' || c == '"' || c == '\\') return;
    if (on) {
        quick("mkdir -p ~/Linux; [ -L ~/Windows ] || [ ! -e ~/Windows ] && ln -sfn ~/Linux ~/Windows; "
              "mount | grep -q \" on $HOME/Linux \" || /sbin/mount_webdav -S -v Linux '" + url + "' ~/Linux",
              nullptr, 30000);
    } else {
        quick("mount | grep -q \" on $HOME/Linux \" && umount ~/Linux; true", nullptr, 30000);
    }
}

void WindowStreamer::prewarm_apps() {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lk(recent_mu_);
        std::ifstream in(root_ + "/runtime/config/recent-apps.txt");
        for (std::string l; std::getline(in, l) && ids.size() < 3;) {
            bool ok = !l.empty() && l.size() < 200;
            for (char c : l) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) ok = false;
            if (ok) ids.push_back(l);
        }
    }
    if (ids.empty()) return;
    std::string first = ids.front(), out;
    quick("(p=$(osascript -l JavaScript -e \"ObjC.import('AppKit'); $.NSWorkspace.sharedWorkspace.URLForApplicationWithBundleIdentifier('" +
          first + "').path.js\" 2>/dev/null); if [[ -z $p ]]; then echo MISSING; else "
          "pgrep -qf \"$p/Contents/MacOS/\" && echo RUNNING || open -g -j -b " + shell_quote_single(first) + "; fi)", &out, 20000);
    if (out.find("RUNNING") == std::string::npos && out.find("MISSING") == std::string::npos) {
        std::lock_guard<std::mutex> lk(mu_);
        hidden_bundle_ = first;
        hidden_until_ms_ = now_ms() + 10 * 60 * 1000;
    }
    std::string list;
    for (auto& id : ids) list += " " + id;
    std::thread([this, list] {
        quick("( ( for id in" + list + "; do "
              "p=$(osascript -l JavaScript -e \"ObjC.import('AppKit'); $.NSWorkspace.sharedWorkspace.URLForApplicationWithBundleIdentifier('$id').path.js\" 2>/dev/null); "
              "[[ -n $p ]] && taskpolicy -b find \"$p/\" -type f -size -96M -exec cat {} + >/dev/null 2>&1; "
              "done ) </dev/null &>/dev/null & )", nullptr, 15000);
    }).detach();
}

void WindowStreamer::start() {
    if (running_.exchange(true)) return;
    std::error_code ec;
    fs::create_directories(root_ + "/cache/tmp", ec);
    std::string key = root_ + "/runtime/config/guest/id_ed25519";
    if (fs::exists(key, ec)) ::chmod(key.c_str(), 0600);

    watch_thread_ = std::thread(&WindowStreamer::watch_loop, this);
    capture_thread_ = std::thread(&WindowStreamer::capture_loop, this);
    vnc_thread_ = std::thread(&WindowStreamer::vnc_loop, this);
    input_thread_ = std::thread(&WindowStreamer::input_loop, this);
}

void WindowStreamer::stop() {
    if (!running_.exchange(false)) return;
    int wp = watch_pid_.load();
    if (wp > 0) kill_proc_group(wp);
    cap_cv_.notify_all();
    in_cv_.notify_all();
    int vs = vnc_sock_.exchange(-1);
    if (vs >= 0) {
        ::shutdown(vs, SHUT_RDWR);
        ::close(vs);
    }
    {
        std::lock_guard<std::mutex> lk(sh_mu_);
        Proc old{sh_pid_, sh_in_fd_, sh_out_fd_};
        reap_proc(old, true);
        sh_pid_ = -1; sh_in_fd_ = -1; sh_out_fd_ = -1;
    }
    if (vnc_thread_.joinable()) vnc_thread_.join();
    if (watch_thread_.joinable()) watch_thread_.join();
    if (capture_thread_.joinable()) capture_thread_.join();
    if (input_thread_.joinable()) input_thread_.join();
    std::error_code ec;
    fs::remove(ppm_path_, ec);
}

std::string WindowStreamer::debug_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "[";
    bool first = true;
    for (auto& [wid, g] : wins_) {
        o << (first ? "" : ",") << "{\"wid\":" << wid << ",\"pid\":" << g.pid
          << ",\"layer\":" << g.layer << ",\"z\":" << g.z
          << ",\"x\":" << g.x << ",\"y\":" << g.y << ",\"w\":" << g.w << ",\"h\":" << g.h
          << ",\"missing\":" << g.missing << ",\"covered\":" << g.covered_rects << "}";
        first = false;
    }
    o << "]";
    return o.str();
}

bool WindowStreamer::debug_dump_frame(uint32_t wid, const std::string& path) {
    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_by_win_.find(wid);
    if (it == frames_by_win_.end() || it->second.px.empty()) return false;
    const Frame& f = it->second;
    BmpFileHdr bf{};
    BmpInfoHdr bi{};
    bi.biWidth = f.w;
    bi.biHeight = -f.h;
    bi.biSizeImage = static_cast<uint32_t>(f.px.size());
    bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bf.bfSize = bf.bfOffBits + static_cast<uint32_t>(f.px.size());
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o.write(reinterpret_cast<const char*>(&bf), sizeof(bf));
    o.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
    o.write(reinterpret_cast<const char*>(f.px.data()), static_cast<std::streamsize>(f.px.size()));
    return static_cast<bool>(o);
}

size_t WindowStreamer::window_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return wins_.size();
}

void WindowStreamer::watch_loop() {
    while (running_.load()) {
        Proc p;
        // Blocking read on out_r for watch_loop
        if (!spawn_argv(ssh_args("osascript -l JavaScript -"), p, false)) {
            sleep_ms(2000);
            continue;
        }
        watch_pid_.store(p.pid);
        write_all_fd(p.in_w, kWindowScript, std::strlen(kWindowScript));
        ::close(p.in_w);
        p.in_w = -1;

        std::string acc, last_list;
        char buf[8192];
        while (running_.load()) {
            ssize_t n = ::read(p.out_r, buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            acc.append(buf, static_cast<size_t>(n));
            size_t pos;
            while ((pos = acc.find('\n')) != std::string::npos) {
                std::string line = acc.substr(0, pos);
                acc.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("S ", 0) == 0) {
                    int w = 0, h = 0;
                    if (std::sscanf(line.c_str() + 2, "%d %d", &w, &h) == 2 && w > 0 && h > 0) {
                        std::lock_guard<std::mutex> lk(mu_);
                        screen_w_ = w;
                        screen_h_ = h;
                    }
                    if (!watching_.exchange(true)) {
                        std::thread([this] {
                            quick("mkdir -p ~/Library/Caches/WSM/icons ~/Library/Caches/WSM/inbox", nullptr, 15000);
                            std::string trim_sh = core::resolve_guest_script("agent/wsm-trim.sh");
                            if (copy_to_guest(trim_sh, "Library/Caches/WSM/wsm-trim.sh")) {
                                std::string out;
                                int trc = guest_exec("zsh ~/Library/Caches/WSM/wsm-trim.sh", &out, 120000);
                                trim_report_ = out;
                                if (trc == 0) post_setup_cleanup();
                                prewarm_apps();
                                mount_share();
                            }
                        }).detach();
                    }
                } else if (line.rfind("C ", 0) == 0) {
                    std::string text = b64_decode(line.substr(2));
                    {
                        std::lock_guard<std::mutex> lk(clip_mu_);
                        if (text == last_clip_) continue;
                        last_clip_ = text;
                    }
                    if (on_guest_clipboard_) on_guest_clipboard_(text);
                } else if (line.rfind("W", 0) == 0) {
                    last_list = line.size() > 2 ? line.substr(2) : std::string();
                    apply_window_list(last_list);
                } else if (line == "K") {
                    apply_window_list(last_list);
                }
            }
        }
        watching_.store(false);
        watch_pid_.store(-1);
        reap_proc(p, true);
        apply_window_list(kDisconnected);
        for (int i = 0; i < 30 && running_.load() && !kick_watch_.exchange(false); ++i) sleep_ms(100);
    }
}

void WindowStreamer::post_setup_cleanup() {
    std::error_code ec;
    const std::string cfg = root_ + "/runtime/config/";
    if (!fs::exists(cfg + "runtime-ready.json", ec) || fs::exists(cfg + "setup-cleaned", ec)) return;

    std::string out;
    std::string shrink_sh = core::resolve_guest_script("agent/wsm-shrink.sh");
    if (!copy_to_guest(shrink_sh, "Library/Caches/WSM/wsm-shrink.sh") ||
        guest_exec("zsh ~/Library/Caches/WSM/wsm-shrink.sh --leftovers-only", &out, 15 * 60 * 1000) != 0)
        return;

    uint64_t freed = 0;
    const std::string inst = root_ + "/runtime/reims-ctl/installers";
    {
        int lk = ::open((inst + "/.lock").c_str(), O_RDWR | O_CLOEXEC);
        if (lk >= 0) {
            bool busy = (::flock(lk, LOCK_EX | LOCK_NB) != 0);
            if (!busy) ::flock(lk, LOCK_UN);
            ::close(lk);
            if (busy) return;
        }
        if (is_process_running_by_name("reims-util")) return;
    }
    for (auto& e : fs::directory_iterator(inst, ec)) {
        auto ext = e.path().extension().string();
        for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (!e.is_regular_file(ec) || (ext != ".img" && ext != ".dmg" && ext != ".pkg")) continue;
        uint64_t sz = e.file_size(ec);
        if (fs::remove(e.path(), ec)) freed += sz;
    }
    std::ofstream(cfg + "setup-cleaned") << "installer images removed: " << (freed >> 20) << " MB\n" << out;
    std::ofstream(cfg + "compact-pending") << "after setup\n";
}

void WindowStreamer::apply_window_list(const std::string& list) {
    std::map<uint32_t, GuestWin> seen;
    std::stringstream ss(list);
    std::string item;
    while (std::getline(ss, item, ';')) {
        std::vector<std::string> f;
        std::stringstream is(item);
        std::string part;
        while (std::getline(is, part, '|')) f.push_back(part);
        if (f.size() < 9) continue;
        GuestWin g;
        g.wid = static_cast<uint32_t>(std::stoul(f[0]));
        g.pid = static_cast<uint32_t>(std::stoul(f[1]));
        g.layer = std::stoi(f[2]);
        g.x = std::stoi(f[3]); g.y = std::stoi(f[4]);
        g.w = std::stoi(f[5]); g.h = std::stoi(f[6]);
        g.owner = f[7]; g.bundle = f[8];
        g.z = static_cast<int>(seen.size());
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!hidden_bundle_.empty() && g.bundle == hidden_bundle_ && now_ms() < hidden_until_ms_) continue;
        }
        seen[g.wid] = g;
    }

    std::vector<uint32_t> gone;
    std::lock_guard<std::mutex> lk(mu_);
    {
        std::string sig;
        for (auto& [wid, g] : seen)
            sig += std::to_string(wid) + ":" + std::to_string(g.z) + ":" + std::to_string(g.x) + "," + std::to_string(g.y) + "," +
                   std::to_string(g.w) + "," + std::to_string(g.h) + ";";
        if (sig != stack_sig_ && list != kDisconnected) { stack_sig_ = sig; stack_changed_ms_.store(now_ms()); }
    }
    // Linux desktop behaviour: closing an app's last window quits the app inside macOS after a short grace.
    {
        std::map<uint32_t, int> now_count;
        for (auto& [wid, g] : seen) if (g.layer == 0) now_count[g.pid]++;
        int64_t t = now_ms();
        for (auto& [wid, g] : wins_)
            if (g.layer == 0 && !now_count.count(g.pid) && list != kDisconnected) pid_empty_since_.emplace(g.pid, t);
        for (auto it = pid_empty_since_.begin(); it != pid_empty_since_.end();) {
            if (now_count.count(it->first)) { it = pid_empty_since_.erase(it); continue; }
            if (t - it->second > 2500) {
                uint32_t pid = it->first;
                std::thread([this, pid] { quick("kill -TERM " + std::to_string(pid), nullptr, 15000); }).detach();
                pid_offset_.erase(pid);
                it = pid_empty_since_.erase(it);
                continue;
            }
            ++it;
        }
    }
    const bool disconnected = list == kDisconnected;
    for (auto& [wid, g] : wins_) {
        if (seen.count(wid)) { g.missing = 0; continue; }
        if (disconnected || ++g.missing >= 3) gone.push_back(wid);
    }
    for (uint32_t wid : gone) {
        compositor_.destroy_window(kIdBase | wid);
        wins_.erase(wid);
    }
    for (auto& [wid, s] : seen) {
        auto it = wins_.find(wid);
        if (it == wins_.end()) {
            wins_[wid] = s;
            sync_host_window(wins_[wid]);
        } else {
            GuestWin& g = it->second;
            bool moved = g.x != s.x || g.y != s.y || g.w != s.w || g.h != s.h;
            g.x = s.x; g.y = s.y; g.w = s.w; g.h = s.h; g.layer = s.layer; g.z = s.z;
            if (moved) { g.last_hash = 0; g.changed_ms = now_ms(); sync_host_window(g); }
        }
    }
}

// Caller holds mu_.
void WindowStreamer::sync_host_window(GuestWin& g) {
    auto off = pid_offset_.find(g.pid);
    if (off == pid_offset_.end()) {
        int ox = 0, oy = 0;
        if (g.x + g.w > screen_w_) ox = screen_w_ - (g.x + g.w);
        if (g.y + g.h > screen_h_) oy = screen_h_ - (g.y + g.h);
        if (g.x + ox < 0) ox = -g.x;
        if (g.y + oy < 0) oy = -g.y;
        off = pid_offset_.emplace(g.pid, std::make_pair(ox, oy)).first;
    }
    proto::WindowDescriptor d{};
    d.window_id = kIdBase | g.wid;
    d.pid = g.pid;
    d.style_flags = (1u << 3) | (g.layer != 0 ? (1u << 6) : 0u);
    d.bounds = {g.x + off->second.first, g.y + off->second.second, g.w, g.h};
    d.visible = 1;
    compositor_.create_or_update_window(d, g.owner);
    if (!g.created) {
        g.created = true;
        std::string bundle = g.bundle;
        std::string safe_id = sanitize_app_id_part(bundle);
        std::string png = root_ + "/runtime/apps/icons/" + bundle + ".png";
        if (!fs::exists(png)) {
            png = core::xdg_data_home() + "/icons/hicolor/256x256/apps/wsml.app." + safe_id + ".png";
        }
        uint64_t id = d.window_id;
        std::thread([this, id, safe_id, png] {
            for (int i = 0; i < 20; ++i) {
                sleep_ms(50);
                if (compositor_.set_window_identity(id,
                                                    safe_id.empty() ? "wsml.app" : ("wsml.app." + safe_id),
                                                    fs::exists(png) ? png : "")) break;
            }
        }).detach();
    }
}

bool WindowStreamer::lookup(uint64_t host_id, GuestWin& out) const {
    if ((host_id & kIdBase) == 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = wins_.find(static_cast<uint32_t>(host_id & 0xFFFFFFFFu));
    if (it == wins_.end()) return false;
    out = it->second;
    return true;
}

void WindowStreamer::vnc_loop() {
    while (running_.load()) {
        if (!watching_.load()) { vnc_live_.store(false); sleep_ms(500); continue; }
        int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kVncPort);
        ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (s < 0 || ::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            if (s >= 0) ::close(s);
            vnc_live_.store(false);
            for (int i = 0; i < 30 && running_.load(); ++i) sleep_ms(100);
            continue;
        }
        int nd = 1;
        ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
        int rcv = 8 << 20;
        ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        vnc_sock_.store(s);

        bool ok = true;
        uint8_t b[64];
        ok = ok && sock_read(s, b, 12) && std::memcmp(b, "RFB ", 4) == 0 && sock_write(s, "RFB 003.008\n", 12);
        uint8_t ntypes = 0;
        ok = ok && sock_read(s, &ntypes, 1) && ntypes > 0 && sock_read(s, b, ntypes);
        uint8_t none = 1;
        ok = ok && sock_write(s, &none, 1) && sock_read(s, b, 4) && be32(b) == 0;
        uint8_t shared = 1;
        ok = ok && sock_write(s, &shared, 1) && sock_read(s, b, 24);
        int w = ok ? be16(b) : 0, h = ok ? be16(b + 2) : 0;
        uint32_t name_len = ok ? be32(b + 20) : 0;
        std::vector<uint8_t> name(name_len);
        ok = ok && (name_len == 0 || sock_read(s, name.data(), name_len));
        const uint8_t setfmt[20] = {0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};
        ok = ok && sock_write(s, setfmt, sizeof(setfmt));
        const uint8_t setenc[12] = {2, 0, 0, 2, 0, 0, 0, 0 /*raw*/, 0xFF, 0xFF, 0xFF, 0x21 /*DesktopSize*/};
        ok = ok && sock_write(s, setenc, sizeof(setenc));

        auto request = [&](bool incremental) {
            uint8_t r[10] = {3, static_cast<uint8_t>(incremental ? 1 : 0), 0, 0, 0, 0,
                             static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w),
                             static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h)};
            std::lock_guard<std::mutex> lw(vnc_write_mu_);
            return sock_write(s, r, sizeof(r));
        };
        if (ok) {
            std::lock_guard<std::mutex> lk(fb_mu_);
            fb_w_ = w; fb_h_ = h;
            fb_.assign(static_cast<size_t>(w) * h * 4, 0);
        }
        ok = ok && request(false);
        if (ok) vnc_live_.store(true);

        std::vector<uint8_t> row;
        struct timeval rto{3, 0};
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof(rto));
        while (ok && running_.load()) {
            uint8_t type = 0;
            if (!watching_.load()) break;
            if (!sock_read(s, &type, 1)) {
                if ((errno == EAGAIN || errno == EWOULDBLOCK) && watching_.load()) continue;
                break;
            }
            if (type == 0) {
                if (!sock_read(s, b, 3)) break;
                int n = be16(b + 1);
                int dx0 = INT_MAX, dy0 = INT_MAX, dx1 = 0, dy1 = 0;
                for (int i = 0; i < n && ok; ++i) {
                    if (!sock_read(s, b, 12)) { ok = false; break; }
                    int rx = be16(b), ry = be16(b + 2), rw = be16(b + 4), rh = be16(b + 6);
                    int32_t enc = static_cast<int32_t>(be32(b + 8));
                    if (enc == 0) {
                        row.resize(static_cast<size_t>(rw) * 4);
                        for (int y = 0; y < rh; ++y) {
                            if (!sock_read(s, row.data(), row.size())) { ok = false; break; }
                            std::lock_guard<std::mutex> lk(fb_mu_);
                            if (ry + y < fb_h_ && rx + rw <= fb_w_)
                                std::memcpy(&fb_[(static_cast<size_t>(ry + y) * fb_w_ + rx) * 4], row.data(), row.size());
                        }
                        dx0 = std::min(dx0, rx); dy0 = std::min(dy0, ry);
                        dx1 = std::max(dx1, rx + rw); dy1 = std::max(dy1, ry + rh);
                    } else if (enc == -223) {
                        w = rw; h = rh;
                        std::lock_guard<std::mutex> lk(fb_mu_);
                        fb_w_ = w; fb_h_ = h;
                        fb_.assign(static_cast<size_t>(w) * h * 4, 0);
                        dx0 = 0; dy0 = 0; dx1 = w; dy1 = h;
                    } else {
                        ok = false;
                    }
                }
                if (!ok) break;
                if (dx1 > dx0) {
                    std::lock_guard<std::mutex> lk(fb_mu_);
                    dirty_x0_ = std::min(dirty_x0_, dx0); dirty_y0_ = std::min(dirty_y0_, dy0);
                    dirty_x1_ = std::max(dirty_x1_, dx1); dirty_y1_ = std::max(dirty_y1_, dy1);
                }
                cap_kick_.store(true);
                cap_cv_.notify_one();
                ok = request(true);
            } else if (type == 1) {
                if (!sock_read(s, b, 5)) break;
                std::vector<uint8_t> skip(static_cast<size_t>(be16(b + 3)) * 6);
                if (!sock_read(s, skip.data(), skip.size())) break;
            } else if (type == 2) {
            } else if (type == 3) {
                if (!sock_read(s, b, 7)) break;
                std::vector<uint8_t> skip(be32(b + 3));
                if (!skip.empty() && !sock_read(s, skip.data(), skip.size())) break;
            } else break;
        }
        vnc_live_.store(false);
        int expected = s;
        if (vnc_sock_.compare_exchange_strong(expected, -1)) {
            ::close(s);
        }
        for (int i = 0; i < 10 && running_.load(); ++i) sleep_ms(100);
    }
}

void WindowStreamer::capture_loop() {
    const std::string vmd = root_ + "/runtime/reims-ctl/vms/wsm-default";
    const std::string sock_dir = core::resolve_runtime_sock_dir();
    wsm::core::QmpSession qmp(sock_dir + "/wsml-cap.sock", core::resolve_reims_qmp_socket(vmd));

    std::map<uint32_t, std::vector<uint8_t>> prev;
    std::map<uint32_t, std::tuple<int, int, int, int>> prev_geom;
    std::map<uint32_t, CleanCrop> clean;
    std::set<uint32_t> redo;
    uint8_t key[3] = {22, 20, 18};
    int64_t last_full = 0;

    while (running_.load()) {
        std::vector<GuestWin> list;
        int sw, sh;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [wid, g] : wins_) list.push_back(g);
            sw = screen_w_; sh = screen_h_;
        }
        auto alive = [&](uint32_t wid) { for (auto& g : list) if (g.wid == wid) return true; return false; };
        for (auto it = prev.begin(); it != prev.end();) it = alive(it->first) ? std::next(it) : prev.erase(it);
        for (auto it = prev_geom.begin(); it != prev_geom.end();) it = alive(it->first) ? std::next(it) : prev_geom.erase(it);
        for (auto it = clean.begin(); it != clean.end();) it = alive(it->first) ? std::next(it) : clean.erase(it);
        const bool settled = now_ms() - stack_changed_ms_.load() > 250;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            for (auto it = frames_by_win_.begin(); it != frames_by_win_.end();)
                it = alive(it->first) ? std::next(it) : frames_by_win_.erase(it);
        }
        if (list.empty()) {
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(150));
            continue;
        }

        int64_t t0 = now_ms();
        const bool typing = now_ms() - last_input_ms_.load() < 1500;
        const bool vnc = vnc_live_.load() && !typing;
        std::shared_ptr<const CapturedPpm> dump;
        int bpp = 4;

        std::unique_lock<std::mutex> fb_lock(fb_mu_, std::defer_lock);
        const uint8_t* src = nullptr;
        int fw = 0, fh = 0;
        int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
        if (vnc) {
            fb_lock.lock();
            src = fb_.data(); fw = fb_w_; fh = fb_h_;
            dx0 = dirty_x0_; dy0 = dirty_y0_; dx1 = dirty_x1_; dy1 = dirty_y1_;
            dirty_x0_ = dirty_y0_ = INT_MAX; dirty_x1_ = dirty_y1_ = 0;
            if (fw <= 0 || fh <= 0) { fb_lock.unlock(); sleep_ms(50); continue; }
            if (now_ms() - last_full > 2000) { dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh; last_full = now_ms(); }
        } else {
            std::string err;
            int64_t td = now_ms();
            if (!qmp.capture_screendump_ppm(ppm_path_, err)) { sleep_ms(300); continue; }
            diag_dump_ms_.store(now_ms() - td);
            dump = std::make_shared<CapturedPpm>(ppm_path_);
            if (!dump->pixels) { sleep_ms(50); continue; }
            fw = dump->width;
            fh = dump->height;
            src = dump->pixels;
            bpp = 3;
            dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh;
        }

        double sx = static_cast<double>(fw) / sw, sy = static_cast<double>(fh) / sh;

        {
            const int pts[4][2] = {{4, 40}, {sw - 5, 40}, {4, sh - 5}, {sw - 5, sh - 5}};
            for (auto& pt : pts) {
                if (pt[0] < 0 || pt[0] >= sw || pt[1] < 0 || pt[1] >= sh) continue;
                bool covered = false;
                for (auto& g : list)
                    covered |= pt[0] >= g.x && pt[0] < static_cast<int64_t>(g.x) + g.w &&
                               pt[1] >= g.y && pt[1] < static_cast<int64_t>(g.y) + g.h;
                if (covered) continue;
                const uint8_t* s = src + (static_cast<size_t>(pt[1] * sy) * fw + static_cast<size_t>(pt[0] * sx)) * bpp;
                if (bpp == 4) { key[0] = s[0]; key[1] = s[1]; key[2] = s[2]; }
                else { key[0] = s[2]; key[1] = s[1]; key[2] = s[0]; }
                break;
            }
        }

        struct Out { uint32_t wid; int pw, ph, y0, y1; bool full; std::vector<uint8_t> px; };
        std::vector<Out> outs;
        for (const GuestWin& g : list) {
            const auto [px, pw] = clipped_axis(g.x, g.w, sx, fw);
            const auto [py, ph] = clipped_axis(g.y, g.h, sy, fh);
            if (pw <= 0 || ph <= 0) continue;
            if (now_ms() - g.changed_ms < 120) continue;
            auto geom = std::make_tuple(px, py, pw, ph);
            bool geom_changed = prev_geom[g.wid] != geom;
            const bool must_redo = settled && redo.count(g.wid);
            if (!must_redo && !geom_changed && prev.count(g.wid) && !(dx0 < px + pw && px < dx1 && dy0 < py + ph && py < dy1)) continue;
            if (settled) redo.erase(g.wid); else redo.insert(g.wid);

            struct Rc { int x0, y0, x1, y1; };
            std::vector<Rc> cover;
            for (const GuestWin& w2 : list) {
                if (w2.wid == g.wid || w2.z <= g.z) continue;
                if (w2.pid == g.pid) continue;
                const int sh_side = w2.layer == 0 ? 28 : 12, sh_below = w2.layer == 0 ? 44 : 16;
                int ox0 = static_cast<int>((w2.x - sh_side) * sx) - px, oy0 = static_cast<int>((w2.y - sh_side) * sy) - py;
                int ox1 = static_cast<int>((w2.x + w2.w + sh_side) * sx) - px, oy1 = static_cast<int>((w2.y + w2.h + sh_below) * sy) - py;
                ox0 = std::max(ox0, 0); oy0 = std::max(oy0, 0); ox1 = std::min(ox1, pw); oy1 = std::min(oy1, ph);
                if (ox0 < ox1 && oy0 < oy1) cover.push_back({ox0, oy0, ox1, oy1});
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (auto wi = wins_.find(g.wid); wi != wins_.end()) wi->second.covered_rects = static_cast<int>(cover.size());
            }
            Out o{g.wid, pw, ph, 0, ph - 1, true, {}};
            o.px.resize(static_cast<size_t>(pw) * ph * 4);
            const size_t stride = static_cast<size_t>(pw) * 4;
            for (int row = 0; row < ph; ++row) {
                const uint8_t* r = src + (static_cast<size_t>(py + row) * fw + px) * bpp;
                if (bpp == 4) { std::memcpy(&o.px[row * stride], r, stride); continue; }
                uint8_t* d = &o.px[row * stride];
                copy_rgb_row(r, d, pw);
            }
            if (!cover.empty()) {
                auto pit = clean.find(g.wid);
                const bool have_prev = pit != clean.end() && pit->second.width == pw && pit->second.height == ph;
                uint8_t fill[4] = {236, 236, 236, 255};
                if (!have_prev) {
                    std::map<uint32_t, int> hist;
                    for (int row = std::min(ph - 1, 60); row < ph; row += std::max(1, ph / 16))
                        for (int c = 0; c < pw; c += 3) {
                            bool hid = false;
                            for (auto& rc : cover) hid |= c >= rc.x0 && c < rc.x1 && row >= rc.y0 && row < rc.y1;
                            if (hid) continue;
                            const uint8_t* q = &o.px[(static_cast<size_t>(row) * pw + c) * 4];
                            hist[q[0] | (q[1] << 8) | (q[2] << 16)]++;
                        }
                    int best = 0;
                    for (auto& [k, n] : hist)
                        if (n > best) { best = n; fill[0] = k & 255; fill[1] = (k >> 8) & 255; fill[2] = (k >> 16) & 255; }
                }
                for (auto& rc : cover)
                    for (int row = rc.y0; row < rc.y1; ++row) {
                        uint8_t* d = &o.px[(static_cast<size_t>(row) * pw + rc.x0) * 4];
                        const size_t n = static_cast<size_t>(rc.x1 - rc.x0) * 4;
                        if (have_prev) pit->second.restore(d, row, rc.x0, rc.x1 - rc.x0);
                        else for (size_t i = 0; i < n; i += 4) std::memcpy(d + i, fill, 4);
                    }
            }
            if (settled) {
                auto& saved = clean[g.wid];
                saved.width = pw; saved.height = ph;
                // Bound retained source memory by the size of the BGRA copy it replaces.
                if (dump && cover.empty() && dump->byte_size() <= o.px.size()) {
                    saved.source = dump;
                    saved.left = px; saved.top = py;
                    std::vector<uint8_t>().swap(saved.bgra);
                } else {
                    saved.source.reset();
                    saved.bgra = o.px;
                }
            } else if (auto ci = clean.find(g.wid); ci != clean.end() &&
                       (ci->second.width != pw || ci->second.height != ph)) {
                clean.erase(ci);
            }
            prev_geom[g.wid] = geom;
            outs.push_back(std::move(o));
        }
        if (fb_lock.owns_lock()) fb_lock.unlock();
        dump.reset();

        for (Out& o : outs) {
            const size_t stride = static_cast<size_t>(o.pw) * 4;
            for (size_t i = 3; i < o.px.size(); i += 4) o.px[i] = 255;
            cut_corners(o.px.data(), o.pw, o.ph, key);
            auto& last = prev[o.wid];
            o.full = last.size() != o.px.size();
            if (!o.full) {
                while (o.y0 < o.ph && std::memcmp(&last[o.y0 * stride], &o.px[o.y0 * stride], stride) == 0) ++o.y0;
                if (o.y0 == o.ph) continue;
                while (o.y1 > o.y0 && std::memcmp(&last[o.y1 * stride], &o.px[o.y1 * stride], stride) == 0) --o.y1;
            }
            bool ok = o.full ? compositor_.present_bgra_frame(kIdBase | o.wid, o.pw, o.ph, o.pw * 4, o.px.data())
                             : compositor_.present_bgra_frame(kIdBase | o.wid, o.pw, o.ph, o.pw * 4, o.px.data(),
                                                              0, o.y0, o.pw, o.y1 - o.y0 + 1);
            if (!ok) continue;
            frames_.fetch_add(1);
            if (diag_wait_.exchange(false)) diag_lat_ms_.store(now_ms() - last_input_ms_.load());
            if (o.full || o.y0 < 56) {
                long yx = 0, yy = 0, yn = 0, gx = 0, gy = 0, gn = 0;
                for (int ry = 0; ry < std::min(o.ph, 56); ++ry)
                    for (int rx = 0; rx < std::min(o.pw, 110); ++rx) {
                        const uint8_t* q = &o.px[(static_cast<size_t>(ry) * o.pw + rx) * 4];
                        if (q[3] < 200) continue;
                        if (q[2] > 220 && q[1] > 150 && q[1] < 215 && q[0] < 110) { yx += rx; yy += ry; ++yn; }
                        else if (q[1] > 160 && q[2] < 130 && q[0] < 130) { gx += rx; gy += ry; ++gn; }
                    }
                std::lock_guard<std::mutex> lk2(mu_);
                auto w = wins_.find(o.wid);
                if (w != wins_.end()) {
                    if (yn > 30) { w->second.min_x = static_cast<int>(yx / yn); w->second.min_y = static_cast<int>(yy / yn); }
                    if (gn > 30) { w->second.zoom_x = static_cast<int>(gx / gn); w->second.zoom_y = static_cast<int>(gy / gn); }
                }
            }
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                Frame& fr = frames_by_win_[o.wid];
                fr.w = o.pw; fr.h = o.ph; fr.px = o.px;
            }
            last = std::move(o.px);
        }

        if (vnc) {
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(250), [&] { return cap_kick_.exchange(false) || !running_.load(); });
        } else {
            int64_t budget = typing ? 8 : 160;
            int64_t spent = now_ms() - t0;
            if (typing) diag_cycle_ms_.store(spent);
            if (spent < budget) {
                std::unique_lock<std::mutex> lk(cap_mu_);
                cap_cv_.wait_for(lk, std::chrono::milliseconds(budget - spent), [&] { return cap_kick_.exchange(false) || !running_.load(); });
            }
        }
    }
}

void WindowStreamer::queue_events(const std::string& events_json) {
    last_input_ms_.store(now_ms());
    diag_wait_.store(true);
    last_activity_ms_.store(now_ms());
    cap_kick_.store(true);
    cap_cv_.notify_one();
    {
        std::lock_guard<std::mutex> lk(in_mu_);
        in_q_.push_back(events_json);
    }
    in_cv_.notify_one();
}

void WindowStreamer::queue_abs(int gx, int gy) {
    int sw, sh;
    { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
    if (sw < 2) sw = 1920;
    if (sh < 2) sh = 1080;
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= sw) gx = sw - 1;
    if (gy >= sh) gy = sh - 1;
    long ax = static_cast<long>(gx) * 32767 / (sw - 1);
    long ay = static_cast<long>(gy) * 32767 / (sh - 1);
    queue_events("M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) +
                 "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}");
}

void WindowStreamer::input_loop() {
    const std::string vmd = root_ + "/runtime/reims-ctl/vms/wsm-default";
    const std::string sock_dir = core::resolve_runtime_sock_dir();
    wsm::core::QmpSession qmp(sock_dir + "/wsml-in.sock", core::resolve_reims_qmp_socket(vmd));

    while (running_.load()) {
        std::deque<std::string> batch;
        {
            std::unique_lock<std::mutex> lk(in_mu_);
            in_cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return !in_q_.empty() || !running_.load(); });
            batch.swap(in_q_);
        }
        if (batch.empty()) continue;
        std::string events;
        for (size_t i = 0; i < batch.size(); ++i) {
            const std::string& e = batch[i];
            if (e[0] == 'M' && i + 1 < batch.size() && batch[i + 1][0] == 'M') continue;
            if (!events.empty()) events += ",";
            events += (e[0] == 'M' || e[0] == 'E') ? e.substr(1) : e;
        }
        std::string resp;
        qmp.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + events + "]}}", resp, 1000);
    }
}

bool WindowStreamer::on_mouse_move(const proto::InputMouseMoveEvent& ev) {
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
    queue_abs(g.x + ev.x, g.y + ev.y);
    return true;
}

bool WindowStreamer::on_mouse_button(const proto::InputMouseButtonEvent& ev) {
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
    queue_abs(g.x + ev.x, g.y + ev.y);
    const char* b = ev.button == 1 ? "right" : ev.button == 2 ? "middle" : "left";
    queue_events(std::string("E{\"type\":\"btn\",\"data\":{\"down\":") + (ev.pressed ? "true" : "false") +
                 ",\"button\":\"" + b + "\"}}");
    return true;
}

bool WindowStreamer::on_scroll(const proto::InputScrollEvent& ev) {
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
    int steps = static_cast<int>(ev.delta_y >= 0 ? ev.delta_y + 0.5f : -ev.delta_y + 0.5f);
    if (steps < 1) steps = 1;
    const char* b = ev.delta_y > 0 ? "wheel-up" : "wheel-down";
    for (int i = 0; i < steps * 3; ++i) {
        queue_events(std::string("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"") + b +
                     "\"}},{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + b + "\"}}");
    }
    return true;
}

bool WindowStreamer::on_key(const proto::InputKeyEvent& ev) {
    if ((ev.window_id & kIdBase) == 0) return false;
    std::error_code ec;
    const bool swap_ctrl_cmd = !fs::exists(root_ + "/runtime/config/no-ctrl-swap", ec);
    std::string q;
    if (ev.vk_code & compositor::kLinuxEvdevKeyMask) {
        q = compositor::evdev_to_qcode(ev.vk_code & 0xFFFFu, swap_ctrl_cmd);
    } else {
        q = legacy_vk_to_qcode(ev.vk_code, swap_ctrl_cmd);
    }
    if (q.empty()) return true;
    queue_events(std::string("E{\"type\":\"key\",\"data\":{\"down\":") + (ev.pressed ? "true" : "false") +
                 ",\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    return true;
}

void WindowStreamer::debug_key(const std::string& q) {
    for (char c : q) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return;
    queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
}

int WindowStreamer::hit_caption(uint64_t window_id, int x, int y) {
    GuestWin g;
    if (!lookup(window_id, g) || g.layer != 0) return 0;
    auto close_to = [&](int cx, int cy) { return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= 81; };
    if (close_to(g.min_x, g.min_y)) return compositor::kHitMinButton;
    if (close_to(g.zoom_x, g.zoom_y)) return compositor::kHitMaxButton;
    if (y < 0 || y >= 52 || x < 80) return 0;

    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_by_win_.find(g.wid);
    if (it == frames_by_win_.end()) return 0;
    const Frame& f = it->second;
    if (x >= f.w - 8 || y >= f.h) return 0;

    const uint8_t* c = &f.px[(static_cast<size_t>(y) * f.w + x) * 4];
    auto px_at = [&](int xx, int yy) { return &f.px[(static_cast<size_t>(yy) * f.w + xx) * 4]; };
    auto diff = [](const uint8_t* a, const uint8_t* b) {
        return std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
    };

    bool smooth = true;
    for (int dy = -5; dy <= 5 && smooth; ++dy) {
        int yy = y + dy;
        if (yy < 0 || yy + 1 >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = x + dx;
            if (xx < 0 || xx + 1 >= f.w) continue;
            const uint8_t* q = px_at(xx, yy);
            if (diff(q, px_at(xx + 1, yy)) > 8 || diff(q, px_at(xx, yy + 1)) > 8) { smooth = false; break; }
        }
    }
    if (smooth) return compositor::kHitCaption;

    int plain = 0, total = 0;
    for (int dy = -5; dy <= 5; ++dy) {
        int yy = y + dy;
        if (yy < 0 || yy >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = x + dx;
            if (xx < 0 || xx >= f.w) continue;
            const uint8_t* q = px_at(xx, yy);
            ++total;
            if (diff(q, c) <= 6) { ++plain; continue; }
            bool grey = std::abs(q[0] - q[1]) <= 10 && std::abs(q[1] - q[2]) <= 10;
            if (!grey) return 0;
        }
    }
    if (total == 0 || plain * 2 < total) return 0;
    return compositor::kHitCaption;
}

bool WindowStreamer::on_window_action(const proto::WindowActionEvent& ev) {
    GuestWin g;
    if (!lookup(ev.window_id, g)) return (ev.window_id & kIdBase) != 0;
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Focus) && g.layer == 0 && !g.bundle.empty()) {
        int64_t t = now_ms();
        if (t - last_raise_ms_.load() > 300 || last_raise_pid_.load() != g.pid) {
            last_raise_ms_.store(t);
            last_raise_pid_.store(g.pid);
            std::string b = g.bundle;
            std::thread([this, b] { quick("open -b " + shell_quote_single(b), nullptr, 15000); }).detach();
        }
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Move)) {
        if (g.layer == 0) {
            std::lock_guard<std::mutex> lk(mu_);
            pid_offset_[g.pid] = {ev.arg1 - g.x, ev.arg2 - g.y};
        }
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Resize)) {
        // Hyprland Tiling Mode: propagate compositor-configured width/height into macOS window
        if (g.layer == 0 && ev.arg1 > 80 && ev.arg2 > 60 &&
            (std::abs(ev.arg1 - g.w) > 4 || std::abs(ev.arg2 - g.h) > 4)) {
            int64_t t = now_ms();
            if (t - last_resize_ms_.load() > 250) {
                last_resize_ms_.store(t);
                uint32_t pid = g.pid;
                int nw = ev.arg1, nh = ev.arg2;
                std::thread([this, pid, nw, nh] {
                    std::string jxa =
                        "osascript -l JavaScript -e \"try { var se = Application('System Events'); "
                        "var ps = se.processes.whose({unixId: " + std::to_string(pid) + "}); "
                        "if (ps.length > 0 && ps[0].windows.length > 0) ps[0].windows[0].size = [" +
                        std::to_string(nw) + ", " + std::to_string(nh) + "]; } catch(e) {}\" >/dev/null 2>&1";
                    quick(jxa, nullptr, 5000);
                }).detach();
            }
        }
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Close)) {
        queue_abs(g.x + g.w / 2, g.y + 8);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"w\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"w\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
    }
    return true;
}

} // namespace wsm::runtime
