#include "wsm/app_installer.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/compositor.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/protocol.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/services.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/uninstaller.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/webdav_server.hpp"
#include "wsm/window_streamer.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_running{true};
// Set once removal of macOS support starts: background loops stand down and the API refuses
// everything except the uninstall page and its status, so nothing can restart the runtime.
std::atomic<bool> g_uninstalling{false};
std::atomic<uint64_t> g_launch_generation{0};

void signal_handler(int) {
    g_running.store(false);
}

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

std::string read_file_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string read_full_http_request(int client) {
    struct timeval tv{2, 0};
    ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string req;
    char buf[4096];
    size_t header_end = std::string::npos;
    size_t content_length = 0;

    while (req.size() < 262144) {
        ssize_t n = ::recv(client, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));

        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                std::string lower = req.substr(0, header_end);
                for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                auto cl_pos = lower.find("content-length:");
                if (cl_pos != std::string::npos) {
                    size_t val_start = cl_pos + 15;
                    while (val_start < lower.size() && (lower[val_start] == ' ' || lower[val_start] == '\t')) ++val_start;
                    content_length = static_cast<size_t>(std::strtoull(lower.c_str() + val_start, nullptr, 10));
                }
            }
        }
        if (header_end != std::string::npos) {
            size_t body_have = req.size() - (header_end + 4);
            if (body_have >= content_length) break;
        }
    }
    return req;
}

std::string run_capture_stdout(const std::vector<std::string>& args, int* exit_code = nullptr) {
    if (args.empty()) return {};
    int pfd[2]{-1, -1};
    if (::pipe2(pfd, O_CLOEXEC) != 0) return {};
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return {};
    }
    if (pid == 0) {
        ::close(pfd[0]);
        int dn = ::open("/dev/null", O_RDONLY);
        if (dn >= 0) { ::dup2(dn, STDIN_FILENO); ::close(dn); }
        int err_dn = ::open("/dev/null", O_WRONLY);
        if (err_dn >= 0) { ::dup2(err_dn, STDERR_FILENO); ::close(err_dn); }
        ::dup2(pfd[1], STDOUT_FILENO);
        ::close(pfd[1]);
        std::vector<char*> cargs;
        for (const auto& a : args) cargs.push_back(const_cast<char*>(a.c_str()));
        cargs.push_back(nullptr);
        ::execvp(cargs[0], cargs.data());
        ::_exit(127);
    }
    ::close(pfd[1]);
    std::string out;
    char buf[1024];
    ssize_t n = 0;
    while ((n = ::read(pfd[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(pfd[0]);
    int st = 0;
    ::waitpid(pid, &st, 0);
    if (exit_code) *exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 127;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

void spawn_double_fork(const std::vector<std::string>& args) {
    if (args.empty()) return;
    pid_t p1 = ::fork();
    if (p1 == 0) {
        ::setsid();
        pid_t p2 = ::fork();
        if (p2 == 0) {
            int dn = ::open("/dev/null", O_RDWR);
            if (dn >= 0) {
                ::dup2(dn, STDIN_FILENO);
                ::dup2(dn, STDOUT_FILENO);
                ::dup2(dn, STDERR_FILENO);
                ::close(dn);
            }
            std::vector<char*> cargs;
            for (const auto& a : args) cargs.push_back(const_cast<char*>(a.c_str()));
            cargs.push_back(nullptr);
            ::execvp(cargs[0], cargs.data());
            ::_exit(0);
        }
        ::_exit(0);
    } else if (p1 > 0) {
        int st = 0;
        ::waitpid(p1, &st, 0);
    }
}

// Opens native XDG Desktop Portal file chooser via wsmllaunch --pick-file (GtkFileChooserNative).
std::string pick_macos_file_dialog() {
    std::string launcher = wsm::core::resolve_internal_bin("wsmllaunch");
    if (::access(launcher.c_str(), X_OK) == 0) {
        int rc = 1;
        std::string out = run_capture_stdout({launcher, "--pick-file"}, &rc);
        if (rc == 0 && !out.empty()) return out;
        if (rc == 2) return {}; // user cancelled cleanly
    }
    int rc = 1;
    std::string z = run_capture_stdout({
        "zenity", "--file-selection",
        "--title=Select a macOS Application (.dmg, .pkg, .zip, .app)",
        "--file-filter=macOS Apps & Installers | *.dmg *.pkg *.mpkg *.zip *.tgz *.tar.gz *.app",
        "--file-filter=All Files | *"
    }, &rc);
    return (rc == 0) ? z : std::string{};
}

std::string extract_http_body(const std::string& req) {
    auto pos = req.find("\r\n\r\n");
    if (pos == std::string::npos) return {};
    return req.substr(pos + 4);
}

// Case-insensitive header lookup in the raw request head; empty when absent.
std::string http_header(const std::string& req, const std::string& name) {
    auto end = req.find("\r\n\r\n");
    std::istringstream in(req.substr(0, end));
    std::string line;
    std::getline(in, line);  // request line
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto colon = line.find(':');
        if (colon == std::string::npos || colon != name.size()) continue;
        bool same = true;
        for (size_t i = 0; i < colon && same; ++i)
            same = std::tolower(static_cast<unsigned char>(line[i])) == std::tolower(static_cast<unsigned char>(name[i]));
        if (!same) continue;
        std::string v = line.substr(colon + 1);
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        return v;
    }
    return {};
}

// The API listens on loopback, but any web page in the user's browser can still send requests
// to it, and DNS rebinding can make them look same-origin. State-changing requests are only
// accepted from the WSML UI itself (same origin) or from local tools that send no Origin.
bool request_from_this_app(const std::string& req) {
    std::string host = http_header(req, "Host");
    if (!host.empty() && host != "127.0.0.1" && host != "127.0.0.1:17421" &&
        host != "localhost" && host != "localhost:17421") return false;
    std::string origin = http_header(req, "Origin");
    if (origin.empty()) return true;
    return origin == "http://127.0.0.1:17421" || origin == "http://localhost:17421";
}

std::string json_string_field(const std::string& body, const std::string& key) {
    auto k = body.find("\"" + key + "\"");
    if (k == std::string::npos) return {};
    auto colon = body.find(':', k + key.size() + 2);
    if (colon == std::string::npos) return {};
    auto q1 = body.find('"', colon + 1);
    if (q1 == std::string::npos) return {};
    auto q2 = body.find('"', q1 + 1);
    if (q2 == std::string::npos) return {};
    return body.substr(q1 + 1, q2 - q1 - 1);
}

bool json_bool_field(const std::string& body, const std::string& key, bool fallback) {
    auto k = body.find("\"" + key + "\"");
    if (k == std::string::npos) return fallback;
    auto colon = body.find(':', k + key.size() + 2);
    if (colon == std::string::npos) return fallback;
    auto v = body.find_first_not_of(" \t", colon + 1);
    if (v == std::string::npos) return fallback;
    if (body.compare(v, 4, "true") == 0) return true;
    if (body.compare(v, 5, "false") == 0) return false;
    return fallback;
}

std::string http_response(int code, const std::string& status, const std::string& body,
                          const std::string& content_type = "application/json") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    return oss.str();
}

std::string url_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else if (s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string json_escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

// Returns PNG bytes for a registered app's icon.
std::string icon_png_cached(const std::string& root, const wsm::runtime::AppBundleInfo& info) {
    std::error_code ec;
    std::string png_file = root + "/runtime/apps/icons/" + info.id + ".png";
    if (fs::exists(png_file, ec)) {
        return read_file_text(png_file);
    }
    if (!info.icon_path.empty() && fs::exists(info.icon_path, ec)) {
        if (fs::path(info.icon_path).extension() == ".png") {
            fs::create_directories(root + "/runtime/apps/icons", ec);
            fs::copy_file(info.icon_path, png_file, fs::copy_options::overwrite_existing, ec);
            return read_file_text(info.icon_path);
        }
        if (wsm::runtime::extract_icns_png(info.icon_path, png_file)) {
            return read_file_text(png_file);
        }
    }
    std::string ico = root + "/runtime/apps/icons/" + info.id + ".ico";
    if (!fs::exists(ico, ec) && !info.icon_path.empty()) {
        wsm::runtime::convert_icns_to_ico(info.icon_path, ico);
    }
    std::string d = read_file_text(ico);
    auto p = d.find("\x89PNG");
    return p == std::string::npos ? std::string{} : d.substr(p);
}

void read_host_mem_mb(uint64_t& total_mb, uint64_t& avail_mb) {
    total_mb = 0;
    avail_mb = 0;
    std::ifstream mem("/proc/meminfo");
    std::string key;
    uint64_t val = 0;
    while (mem >> key >> val) {
        if (key == "MemTotal:") total_mb = val / 1024ULL;
        else if (key == "MemAvailable:") avail_mb = val / 1024ULL;
        std::string rest;
        std::getline(mem, rest);
    }
}

// Collects logs into ~/Downloads/WSML-diagnostics-<stamp>.txt with username & $HOME redacted.
bool export_diagnostics(const std::string& root, std::string& out_path) {
    std::string home = wsm::core::home_dir();
    std::string user = wsm::core::env_str("USER");
    if (user.empty()) {
        if (struct passwd* pw = ::getpwuid(::getuid())) user = pw->pw_name ? pw->pw_name : "";
    }

    auto redact = [&](std::string s) {
        std::error_code ec;
        std::string canon_home = fs::weakly_canonical(home, ec).string();
        for (const std::string& needle : {canon_home, home, user}) {
            if (needle.size() < 2) continue;
            for (size_t p; (p = s.find(needle)) != std::string::npos;) {
                s.replace(p, needle.size(), "<redacted>");
            }
        }
        return s;
    };

    auto tail = [](const fs::path& p, size_t max) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return std::string("(missing)\n");
        std::string d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return d.size() > max ? d.substr(d.size() - max) : d;
    };

    uint64_t total_mb = 0, avail_mb = 0;
    read_host_mem_mb(total_mb, avail_mb);
    auto rep = wsm::core::probe_host_system(root);

    std::ostringstream r;
    r << "WSML (Subsystem for macOS on Linux) diagnostic report\n\n";
    r << "OS:     " << rep.os_version << " (" << rep.kernel_release << ")\n";
    r << "Desktop:" << rep.desktop_session << (rep.hyprland_active ? " [Hyprland]" : "") << "\n";
    r << "CPU:    " << rep.cpu_name << " (" << rep.logical_cpus << " threads)\n";
    r << "GPU:    " << rep.primary_gpu.name << " (Vulkan "
      << rep.primary_gpu.vulkan_api_major << "." << rep.primary_gpu.vulkan_api_minor << ")\n";
    r << "KVM:    verified=" << (rep.kvm.partition_create_verified ? "yes" : "no")
      << " udmabuf=" << (rep.kvm.udmabuf_accessible ? "yes" : "no")
      << " max_map_count=" << rep.kvm.vm_max_map_count << "\n";
    r << "RAM:    " << total_mb << " MiB total, " << avail_mb << " MiB available\n";

    fs::path vmdir = fs::path(root) / "runtime" / "reims-ctl" / "vms" / "wsm-default";
    r << "\n== vm.toml ==\n" << tail(vmdir / "vm.toml", 8192);
    r << "\n== qemu.log (tail) ==\n" << tail(vmdir / "logs" / "qemu.log", 64 * 1024);
    r << "\n== runtime.log (tail) ==\n" << tail(fs::path(root) / "logs" / "runtime.log", 32 * 1024);
    r << "\n== provision.log (tail) ==\n" << tail(fs::path(root) / "logs" / "provision.log", 32 * 1024);
    r << "\n== apps.json ==\n" << tail(fs::path(root) / "runtime" / "config" / "apps.json", 32 * 1024);

    time_t now_t = ::time(nullptr);
    struct tm lt{};
    ::localtime_r(&now_t, &lt);
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d",
                  lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                  lt.tm_hour, lt.tm_min, lt.tm_sec);

    std::error_code ec;
    fs::path dir = fs::path(home) / "Downloads";
    if (!fs::is_directory(dir, ec)) dir = fs::path(home);
    fs::path out = dir / (std::string("WSML-diagnostics-") + stamp + ".txt");
    std::ofstream o(out, std::ios::binary | std::ios::trunc);
    if (!o) return false;
    o << redact(r.str());
    out_path = out.string();
    return true;
}

struct ProvisionState {
    std::mutex mutex;
    bool running = false;
    std::string stage = "idle";
    int percent = 0;
    int exit_code = 0;
    pid_t pid = -1;
    std::vector<std::string> logs;

    void append_log(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        logs.push_back(line);
        if (logs.size() > 250) logs.erase(logs.begin());

        if (line.find("download") != std::string::npos || line.find("Download") != std::string::npos || line.find("Fetching") != std::string::npos) {
            stage = "Downloading macOS installer from Apple...";
            if (percent < 35) percent = 35;
        } else if (line.find("OpenCore") != std::string::npos || line.find("opencore") != std::string::npos) {
            stage = "Configuring OpenCore & reims-vgpu Metal-on-Vulkan drivers...";
            if (percent < 65) percent = 65;
        } else if (line.find("disk") != std::string::npos || line.find("qcow2") != std::string::npos || line.find("Creating") != std::string::npos) {
            stage = "Allocating APFS virtual disk on " + wsm::core::resolve_wsm_root() + "...";
            if (percent < 80) percent = 80;
        } else if (line.find("Starting") != std::string::npos || line.find("QEMU") != std::string::npos) {
            stage = "Booting KVM macOS environment...";
            if (percent < 92) percent = 92;
        } else if (line.find("Guest agent deployed") != std::string::npos) {
            stage = "WSML Guest Agent installed and running";
            percent = 100;
        }
    }

    bool start_command(const std::string& cmdline, const std::string& initial_stage) {
        std::lock_guard<std::mutex> lock(mutex);
        if (running) return false;
        logs.clear();
        running = true;
        stage = initial_stage;
        percent = 10;
        exit_code = 0;

        int pfd[2]{-1, -1};
        if (::pipe2(pfd, O_CLOEXEC) != 0) {
            running = false;
            stage = "Failed to create output pipe";
            return false;
        }

        std::string root = wsm::core::resolve_wsm_root();
        wsm::runtime::RuntimeHost::ensure_reims_layout(root);

        pid_t child = ::fork();
        if (child < 0) {
            ::close(pfd[0]);
            ::close(pfd[1]);
            running = false;
            stage = "Failed to launch process";
            return false;
        }
        if (child == 0) {
            ::setsid();
            ::close(pfd[0]);
            int dn = ::open("/dev/null", O_RDONLY);
            if (dn >= 0) { ::dup2(dn, STDIN_FILENO); ::close(dn); }
            ::dup2(pfd[1], STDOUT_FILENO);
            ::dup2(pfd[1], STDERR_FILENO);
            ::close(pfd[1]);

            ::setenv("XDG_DATA_HOME", (root + "/runtime").c_str(), 1);
            ::setenv("XDG_CACHE_HOME", (root + "/cache").c_str(), 1);
            ::setenv("REIMS_CTL_DATA_DIR", (root + "/runtime/reims-ctl").c_str(), 1);
            ::setenv("REIMS_CTL_CONFIG_DIR", (root + "/runtime/reims-ctl-config").c_str(), 1);
            std::string util_bin = wsm::core::resolve_internal_bin("reims-util");
            if (::access(util_bin.c_str(), X_OK) == 0) ::setenv("REIMS_CTL_UTIL", util_bin.c_str(), 1);

            std::error_code ec;
            fs::create_directories(root + "/runtime", ec);
            if (::chdir((root + "/runtime").c_str()) != 0) {}

            ::execl("/bin/sh", "sh", "-c", cmdline.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }

        ::close(pfd[1]);
        pid = child;
        int read_fd = pfd[0];

        std::thread([this, read_fd, child]() {
            char buf[512];
            ssize_t n = 0;
            std::string partial;
            while ((n = ::read(read_fd, buf, sizeof(buf) - 1)) > 0) {
                buf[n] = '\0';
                partial += buf;
                size_t pos = 0;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!line.empty()) append_log(line);
                    partial.erase(0, pos + 1);
                }
            }
            if (!partial.empty()) append_log(partial);
            ::close(read_fd);

            int st = 0;
            ::waitpid(child, &st, 0);
            int code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;

            std::lock_guard<std::mutex> lk(mutex);
            pid = -1;
            exit_code = code;
            running = false;
            if (code == 0) {
                percent = 100;
                stage = "Completed successfully";
            } else {
                stage = "Exited with code " + std::to_string(code);
            }
        }).detach();
        return true;
    }

    void cancel() {
        std::lock_guard<std::mutex> lock(mutex);
        if (pid > 0) {
            if (::kill(-pid, SIGTERM) != 0) ::kill(pid, SIGTERM);
        }
    }

    std::string to_json() {
        std::lock_guard<std::mutex> lock(mutex);
        std::string root = wsm::core::resolve_wsm_root();
        std::string rctl = wsm::core::resolve_internal_bin("reims-ctl");
        std::string qbin = wsm::core::resolve_bundled_qemu_dir() + "/bin/qemu-system-x86_64";
        bool rctl_ok = (::access(rctl.c_str(), X_OK) == 0);
        bool qemu_ok = (::access(qbin.c_str(), X_OK) == 0);
        bool vm_ok = fs::exists(root + "/runtime/reims-ctl/vms/wsm-default/vm.toml");

        std::ostringstream oss;
        oss << "{\"running\":" << (running ? "true" : "false")
            << ",\"stage\":\"" << json_escape_str(stage) << "\""
            << ",\"percent\":" << percent
            << ",\"exit_code\":" << exit_code
            << ",\"reims_ctl_ready\":" << (rctl_ok ? "true" : "false")
            << ",\"qemu_ready\":" << (qemu_ok ? "true" : "false")
            << ",\"vm_exists\":" << (vm_ok ? "true" : "false")
            << ",\"logs\":[";
        for (size_t i = 0; i < logs.size(); ++i) {
            oss << "\"" << json_escape_str(logs[i]) << "\"" << (i + 1 < logs.size() ? "," : "");
        }
        oss << "]}";
        return oss.str();
    }
};

std::string vm_state_to_string(wsm::core::VmState s) {
    switch (s) {
        case wsm::core::VmState::NotInstalled:    return "not_installed";
        case wsm::core::VmState::Stopped:         return "stopped";
        case wsm::core::VmState::Starting:        return "starting";
        case wsm::core::VmState::Booting:         return "booting";
        case wsm::core::VmState::WaitingForGuest: return "waiting_for_guest";
        case wsm::core::VmState::Ready:           return "ready";
        case wsm::core::VmState::Paused:          return "paused";
        case wsm::core::VmState::Stopping:        return "stopping";
        case wsm::core::VmState::Crashed:         return "crashed";
    }
    return "unknown";
}

struct StorageInfo {
    std::string drive;
    std::string bus = "other";
    bool spinning = false;
    bool removable = false;
};

StorageInfo probe_storage(const std::string& path) {
    StorageInfo out;
    std::error_code ec;
    fs::path target = path;
    while (!target.empty() && !fs::exists(target, ec)) {
        if (target == target.parent_path()) break;
        target = target.parent_path();
    }
    fs::path canon = fs::weakly_canonical(target, ec);
    if (!ec && !canon.empty()) target = canon;

    struct stat st{};
    if (::stat(target.c_str(), &st) != 0) {
        out.drive = target.string();
        return out;
    }

    unsigned int maj = major(st.st_dev);
    unsigned int min = minor(st.st_dev);
    std::string sys_dev = "/sys/dev/block/" + std::to_string(maj) + ":" + std::to_string(min);
    char link_buf[4096]{};
    ssize_t ln = ::readlink(sys_dev.c_str(), link_buf, sizeof(link_buf) - 1);
    std::string block_name;
    std::string sys_link;
    if (ln > 0) {
        link_buf[ln] = '\0';
        sys_link = link_buf;
        fs::path lp(sys_link);
        block_name = lp.filename().string();
        // If partition (contains 'partition' file in sys_dev), parent directory is the whole disk
        if (fs::exists(sys_dev + "/partition", ec)) {
            block_name = lp.parent_path().filename().string();
        }
        // If device-mapper (dm-*), check slaves/ for underlying nvme/sd disk
        if (block_name.rfind("dm-", 0) == 0 && fs::is_directory(sys_dev + "/slaves", ec)) {
            for (const auto& sl : fs::directory_iterator(sys_dev + "/slaves", ec)) {
                std::string sname = sl.path().filename().string();
                if (sname.rfind("nvme", 0) == 0 && sname.find('p') != std::string::npos) {
                    auto ppos = sname.rfind('p');
                    if (ppos > 4) sname = sname.substr(0, ppos);
                } else {
                    while (!sname.empty() && std::isdigit(static_cast<unsigned char>(sname.back()))) sname.pop_back();
                }
                if (!sname.empty()) { block_name = sname; break; }
            }
        }
    }

    // Find mount point from /proc/mounts for clean user display
    std::ifstream mounts("/proc/mounts");
    std::string m_dev, m_pt, m_rest;
    std::string best_mp = "/";
    std::string best_dev;
    std::string tstr = target.string();
    while (mounts >> m_dev >> m_pt) {
        std::getline(mounts, m_rest);
        if (tstr == m_pt || (m_pt != "/" && tstr.rfind(m_pt + "/", 0) == 0) || m_pt == "/") {
            if (m_pt.size() >= best_mp.size()) {
                best_mp = m_pt;
                best_dev = m_dev;
            }
        }
    }

    if (block_name.empty() && best_dev.rfind("/dev/", 0) == 0) {
        std::string bn = best_dev.substr(5);
        if (bn.rfind("nvme", 0) == 0) {
            auto ppos = bn.rfind('p');
            if (ppos != std::string::npos && ppos > 4) bn = bn.substr(0, ppos);
        } else {
            while (!bn.empty() && std::isdigit(static_cast<unsigned char>(bn.back()))) bn.pop_back();
        }
        block_name = bn;
    }

    out.drive = !best_dev.empty() && best_dev.rfind("/dev/", 0) == 0 ? best_dev : best_mp;
    if (!block_name.empty()) {
        std::string sb = "/sys/block/" + block_name;
        int rot = 0, rem = 0;
        std::ifstream(sb + "/queue/rotational") >> rot;
        std::ifstream(sb + "/removable") >> rem;
        out.spinning = (rot != 0);
        out.removable = (rem != 0);

        char sb_link[4096]{};
        ssize_t sbl = ::readlink(sb.c_str(), sb_link, sizeof(sb_link) - 1);
        std::string sbp = sbl > 0 ? std::string(sb_link, static_cast<size_t>(sbl)) : sys_link;
        if (block_name.rfind("nvme", 0) == 0 || sbp.find("/nvme/") != std::string::npos) out.bus = "nvme";
        else if (sbp.find("/usb") != std::string::npos) out.bus = "usb";
        else if (block_name.rfind("sd", 0) == 0 || sbp.find("/ata") != std::string::npos) out.bus = "sata";
    }
    return out;
}

std::pair<int, int> runtime_size(const std::string& root) {
    uint32_t rec_cpus = 4, rec_mem = 4096;
    wsm::core::compute_recommended_guest_resources(rec_cpus, rec_mem);
    int cpus = static_cast<int>(rec_cpus), mem = static_cast<int>(rec_mem);
    std::ifstream f(root + "/runtime/reims-ctl/vms/wsm-default/vm.toml");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("cpus = ", 0) == 0) cpus = std::atoi(line.c_str() + 7);
        else if (line.rfind("memory_mib = ", 0) == 0) mem = std::atoi(line.c_str() + 13);
    }
    return {cpus, mem};
}

std::string read_omarchy_theme_json() {
    std::string accent;
    std::string colors_path = wsm::core::home_dir() + "/.local/state/omarchy/current/theme/colors.toml";
    if (!fs::exists(colors_path)) {
        colors_path = wsm::core::xdg_config_home() + "/omarchy/current/theme/colors.toml";
    }
    std::ifstream f(colors_path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("accent", 0) == 0) {
            auto q1 = line.find('"');
            auto q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos) {
                accent = line.substr(q1 + 1, q2 - q1 - 1);
                break;
            }
        }
    }

    int rounding = -1;
    if (!wsm::core::env_str("HYPRLAND_INSTANCE_SIGNATURE").empty()) {
        int rc = 1;
        std::string hj = run_capture_stdout({"hyprctl", "getoption", "decoration:rounding", "-j"}, &rc);
        if (rc == 0) {
            auto ip = hj.find("\"int\":");
            if (ip != std::string::npos) rounding = std::atoi(hj.c_str() + ip + 6);
        }
    }

    std::ostringstream o;
    o << "{\"omarchy\":" << (!accent.empty() ? "true" : "false")
      << ",\"accent\":\"" << json_escape_str(accent) << "\""
      << ",\"rounding\":" << rounding << "}";
    return o.str();
}

void apply_hyprland_mode_live(bool tiling) {
    if (wsm::core::env_str("HYPRLAND_INSTANCE_SIGNATURE").empty()) return;
    std::string lua = tiling
        ? "if hl and hl.window_rule then hl.window_rule { name = 'wsml-mac-apps', match = { class = '^wsml\\\\.app\\\\..*' }, float = false, no_blur = true, opaque = false } end"
        : "if hl and hl.window_rule then hl.window_rule { name = 'wsml-mac-apps', match = { class = '^wsml\\\\.app\\\\..*' }, float = true, border_size = 0, no_blur = true, opaque = false } end";
    run_capture_stdout({"hyprctl", "eval", lua});
}

} // namespace

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = signal_handler;
    ::sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    const std::string wsm_root = wsm::core::resolve_wsm_root();
    const std::string ui_dir = wsm::core::resolve_ui_dir();
    std::error_code init_ec;
    fs::create_directories(wsm_root + "/runtime/config", init_ec);
    fs::create_directories(wsm_root + "/fs", init_ec);

    wsm::core::VmManager vm;
    wsm::core::VmConfig vm_cfg;
    wsm::core::compute_recommended_guest_resources(vm_cfg.vcpus, vm_cfg.ram_mb);
    vm_cfg.shared_dir = wsm_root + "/fs";

    ProvisionState provision;
    wsm::runtime::Provisioner provisioner(wsm_root);
    wsm::runtime::RuntimeHost runtime(wsm_root);
    wsm::compositor::RootlessCompositor compositor;
    wsm::services::ClipboardBridge clipboard;
    wsm::services::WasapiAudioBridge audio;
    wsm::services::SharedFolderManager shared_folders;
    wsm::runtime::AppRegistry apps(wsm_root + "/runtime/config/apps.json");
    apps.load();

    wsm::runtime::GuestBridge guest_bridge(compositor, clipboard, audio);
    wsm::runtime::WindowStreamer streamer(compositor, wsm_root);
    std::mutex apps_mu;
    wsm::runtime::AppInstaller installer(wsm_root, runtime, streamer, apps, apps_mu);

    wsm::compositor::InputCallbacks input_cbs{};
    input_cbs.on_key = [&](const wsm::proto::InputKeyEvent& ev) {
        if (streamer.on_key(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputKey, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_move = [&](const wsm::proto::InputMouseMoveEvent& ev) {
        if (streamer.on_mouse_move(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseMove, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_button = [&](const wsm::proto::InputMouseButtonEvent& ev) {
        if (streamer.on_mouse_button(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseButton, &ev, sizeof(ev));
    };
    input_cbs.on_scroll = [&](const wsm::proto::InputScrollEvent& ev) {
        if (streamer.on_scroll(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputScroll, &ev, sizeof(ev));
    };
    input_cbs.on_window_action = [&](const wsm::proto::WindowActionEvent& ev) {
        if (streamer.on_window_action(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::WindowAction, &ev, sizeof(ev));
    };
    input_cbs.hit_caption = [&](uint64_t id, int x, int y) { return streamer.hit_caption(id, x, y); };

    std::string err;
    if (compositor.start(input_cbs, err)) {
        std::cout << "[wsmld] Wayland + Vulkan compositor ready on " << compositor.gpu_adapter_name() << "\n";
    } else {
        std::cerr << "[wsmld] Compositor warning: " << err << "\n";
    }

    clipboard.start([&](const std::string& text) { streamer.set_guest_clipboard(text); });
    streamer.set_on_guest_clipboard([&](const std::string& text) { clipboard.set_host_text(text); });
    streamer.start();

    // Host files shared into macOS at ~/Linux (and ~/Windows symlink) via localhost WebDAV.
    const std::string share_token_file = wsm_root + "/runtime/config/share-token";
    std::string share_token;
    {
        std::ifstream in(share_token_file);
        std::getline(in, share_token);
        bool good = share_token.size() == 32;
        for (char c : share_token) good = good && std::isxdigit(static_cast<unsigned char>(c));
        if (!good) {
            std::random_device rd;
            static const char* hex = "0123456789abcdef";
            share_token.clear();
            for (int i = 0; i < 32; ++i) share_token.push_back(hex[rd() % 16]);
            std::ofstream(share_token_file, std::ios::trunc) << share_token << "\n";
            ::chmod(share_token_file.c_str(), 0600);
        }
    }
    wsm::runtime::WebDavServer share(17422, share_token);
    const std::string share_off_file = wsm_root + "/runtime/config/share-off";
    {
        std::string serr;
        bool on = !fs::exists(share_off_file);
        share.set_enabled(on);
        if (share.start(serr)) streamer.set_share(share.guest_url(), on);
        else std::fprintf(stderr, "[wsmld] Host files not shared: %s\n", serr.c_str());
    }

    // Register XDG desktop & MIME associations (skipped for /tmp test roots)
    if (wsm::core::env_str("WSML_NO_SHELL_REGISTER").empty() && wsm_root.rfind("/tmp/", 0) != 0) {
        std::string launcher = wsm::core::resolve_internal_bin("wsmllaunch");
        std::string assoc_err;
        wsm::runtime::register_linux_shell_associations(launcher, assoc_err);

        if (fs::exists(wsm_root + "/runtime/config/runtime-ready.json") &&
            !fs::exists(wsm_root + "/runtime/config/no-autostart")) {
            fs::path autostart_dir = fs::path(wsm::core::xdg_config_home()) / "autostart";
            std::error_code aec;
            fs::create_directories(autostart_dir, aec);
            std::string appimage = wsm::core::env_str("APPIMAGE");
            std::string bg_cmd = (!appimage.empty() && ::access(appimage.c_str(), X_OK) == 0)
                ? ("\"" + appimage + "\" --background")
                : ("\"" + launcher + "\" --background");
            std::ofstream as(autostart_dir / "wsml-warm.desktop", std::ios::trunc);
            if (as) {
                as << "[Desktop Entry]\n"
                   << "Type=Application\n"
                   << "Name=WSML Background Runtime\n"
                   << "Exec=" << bg_cmd << "\n"
                   << "Terminal=false\n"
                   << "NoDisplay=true\n";
            }
        }
    }

    std::mutex runtime_lifecycle_mu;
    std::mutex shutdown_result_mu;
    std::atomic<bool> shutdown_running{false};
    std::atomic<uint32_t> shutdown_pid{0};
    bool skip_warm_start = false;
    std::string shutdown_error;
    std::thread shutdown_thread;
    auto shutdown_runtime = [&] {
        std::string error;
        auto current = runtime.status();
        if (current.pid) shutdown_pid.store(current.pid);
        if (current.state == wsm::runtime::RtState::Paused) runtime.resume(error);
        if (current.pid && (streamer.watching() || current.state == wsm::runtime::RtState::Paused)) {
            streamer.quick("sync; sudo shutdown -h now", nullptr, 6000);
        }
        runtime.shutdown(error, shutdown_pid.load());
        {
            std::lock_guard result_lock(shutdown_result_mu);
            shutdown_error = error;
            if (error.empty()) shutdown_pid.store(0);
            shutdown_running.store(false);
        }
        return error;
    };

    // Warm runtime lifecycle, virtio disk profile confirmation, auto-pause, and idle zstd compaction
    std::thread([&] {
        sleep_ms(3000);
        std::string e;
        {
            std::lock_guard lifecycle_lock(runtime_lifecycle_mu);
            if (g_running.load() && !skip_warm_start && !g_uninstalling.load() &&
                runtime.status().state != wsm::runtime::RtState::NotInstalled &&
                fs::exists(wsm_root + "/runtime/config/runtime-ready.json")) {
                runtime.ensure_running(e);
            }
        }
        int64_t idle_since = 0;
        bool reached = false;
        while (g_running.load()) {
            for (int i = 0; i < 50 && g_running.load(); ++i) sleep_ms(100);
            if (!g_running.load()) break;
            std::unique_lock lifecycle_lock(runtime_lifecycle_mu, std::try_to_lock);
            if (!lifecycle_lock.owns_lock() || shutdown_running.load() || g_uninstalling.load()) continue;

            auto st = runtime.status().state;
            reached |= streamer.watching();
            {
                static int64_t trial_since = 0;
                int64_t tnow = steady_ms();
                if (st == wsm::runtime::RtState::Running && runtime.profile_state() == "2-trial") {
                    if (trial_since == 0) trial_since = tnow;
                    if (streamer.watching()) { runtime.confirm_disk_profile(true); trial_since = 0; }
                    else if (tnow - trial_since > 12 * 60 * 1000) { runtime.confirm_disk_profile(false); trial_since = 0; }
                } else {
                    trial_since = 0;
                }
            }
            int64_t now = steady_ms();
            bool idle = st == wsm::runtime::RtState::Running && reached && streamer.window_count() == 0 &&
                        !installer.busy() && now - streamer.last_activity_ms() > 3 * 60 * 1000 &&
                        !fs::exists(wsm_root + "/runtime/config/no-autopause") &&
                        ![&] { std::lock_guard<std::mutex> l(provision.mutex); return provision.running; }();
            if (!idle) { idle_since = 0; continue; }
            if (idle_since == 0) idle_since = now;
            if (now - idle_since > 3 * 60 * 1000) {
                idle_since = 0;
                const std::string pending = wsm_root + "/runtime/config/compact-pending";
                static int compact_tries = 0;
                if (fs::exists(pending) && ++compact_tries > 3) {
                    std::error_code rec;
                    fs::remove(pending, rec);
                }
                if (fs::exists(pending)) {
                    std::string qb;
                    bool zeroes = runtime.qmp("{\"execute\":\"query-block\"}", qb, 5000) &&
                                  (qb.find("\"detect_zeroes\": \"on\"") != std::string::npos ||
                                   qb.find("\"detect_zeroes\":\"on\"") != std::string::npos);
                    std::string shrink_sh = wsm::core::resolve_guest_script("agent/wsm-shrink.sh");
                    if (zeroes && streamer.copy_to_guest(shrink_sh, "Library/Caches/WSM/wsm-shrink.sh")) {
                        streamer.guest_exec("zsh ~/Library/Caches/WSM/wsm-shrink.sh", nullptr, 40 * 60 * 1000);
                    }
                    if (streamer.window_count() == 0 && !installer.busy()) {
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        runtime.shutdown(e);
                        uint64_t b0 = 0, b1 = 0;
                        if (zeroes && runtime.compact(e, &b0, &b1)) {
                            std::error_code rec;
                            fs::remove(pending, rec);
                            std::ofstream(wsm_root + "/runtime/config/compact-last")
                                << (b0 >> 20) << " MB -> " << (b1 >> 20) << " MB\n";
                        }
                        runtime.ensure_running(e);
                    }
                    continue;
                }
                runtime.pause(e);
            }
        }
    }).detach();

    // Auto-sync Mac App Store / in-guest /Applications installs into Linux desktop launcher
    std::thread([&] {
        const std::string hidden_file = wsm_root + "/runtime/config/hidden-apps.txt";
        while (g_running.load()) {
            for (int i = 0; i < 200 && g_running.load(); ++i) sleep_ms(100);
            if (!g_running.load()) break;
            if (g_uninstalling.load()) continue;
            if (!streamer.watching() || installer.busy() ||
                !fs::exists(wsm_root + "/runtime/config/runtime-ready.json"))
                continue;
            std::string out;
            if (streamer.quick("for a in /Applications/*.app /Applications/*/*.app; do [ -L \"$a\" ] && continue; "
                               "i=$(defaults read \"$a/Contents/Info\" CFBundleIdentifier 2>/dev/null) && echo \"APP|$i|$a\"; "
                               "done 2>/dev/null; true", &out, 30000) != 0)
                continue;
            std::set<std::string> hidden;
            {
                std::ifstream in(hidden_file);
                for (std::string l; std::getline(in, l);) if (!l.empty()) hidden.insert(l);
            }
            {
                std::set<std::string> present, keep;
                std::istringstream ls(out);
                for (std::string l; std::getline(ls, l);) {
                    size_t bar = l.rfind("APP|", 0) == 0 ? l.find('|', 4) : std::string::npos;
                    if (bar != std::string::npos) present.insert(l.substr(4, bar - 4));
                }
                for (auto& h : hidden) if (h.rfind("com.apple.", 0) == 0 || present.count(h)) keep.insert(h);
                if (keep.size() != hidden.size()) {
                    std::ofstream o(hidden_file, std::ios::trunc);
                    for (auto& h : keep) o << h << "\n";
                    hidden.swap(keep);
                }
            }
            std::istringstream lines(out);
            for (std::string l; std::getline(lines, l);) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (l.rfind("APP|", 0) != 0) continue;
                size_t bar = l.find('|', 4);
                if (bar == std::string::npos) continue;
                std::string id = l.substr(4, bar - 4), path = l.substr(bar + 1);
                if (id.empty() || hidden.count(id)) continue;
                wsm::runtime::AppBundleInfo known;
                bool have;
                { std::lock_guard<std::mutex> lk(apps_mu); have = apps.find(id, known); }
                if (have) continue;
                if (installer.start_builtin(path, false)) break;
            }
        }
    }).detach();

    if (audio.initialize(48000, 2)) {
        std::cout << "[wsmld] PipeWire audio bridge ready on " << audio.device_name() << "\n";
    }

    {
        std::string sf_err;
        shared_folders.add_mapping({"default", wsm_root + "/runtime/shared", "/Volumes/WSML-Shared", false}, sf_err);
    }

    int listen_sock = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (listen_sock < 0) {
        std::cerr << "[wsmld] Failed to create listen socket\n";
        return 1;
    }

    int reuse = 1;
    ::setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(17421);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (::bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_sock, 16) != 0) {
        std::cerr << "[wsmld] Failed to bind 127.0.0.1:17421\n";
        ::close(listen_sock);
        return 1;
    }

    std::cout << "[wsmld] WSML Runtime Daemon listening on http://127.0.0.1:17421\n";

    struct UninstallJob {
        std::mutex mu;
        std::string state = "idle";   // idle | stopping | removing | done | failed
        std::string step, error, result_json = "null";
        bool removed_anything = false;
        std::string token;            // one-time, issued with the plan the user reviewed
        std::chrono::steady_clock::time_point token_expiry{};
        wsm::runtime::UninstallOptions opts;
    } uninstall_job;

    std::mutex api_mutex;
    while (g_running.load()) {
        struct pollfd pfd{listen_sock, POLLIN, 0};
        if (::poll(&pfd, 1, 250) <= 0 || !(pfd.revents & POLLIN)) continue;

        int client = ::accept4(listen_sock, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) continue;

        std::string req = read_full_http_request(client);
        if (req.empty()) {
            ::close(client);
            continue;
        }
        std::istringstream iss(req);
        std::string method, path, query;
        iss >> method >> path;
        std::unique_lock<std::mutex> apps_lock(apps_mu);
        if (auto q = path.find('?'); q != std::string::npos) { query = path.substr(q + 1); path = path.substr(0, q); }

        std::string resp;
        std::lock_guard<std::mutex> lock(api_mutex);

        const bool is_get = (method == "GET" || method == "HEAD");
        const bool starts_runtime = method == "POST" && (path == "/api/vm/start" || path == "/api/apps/launch" ||
            path == "/api/apps/install" || path == "/api/apps/add-builtin" || path == "/api/setup/begin");
        const bool uninstall_view = is_get && (path == "/uninstall" ||
            (g_uninstalling.load() && (path == "/" || path == "/index.html" || path == "/setup" || path == "/setup.html")));
        if (!is_get && method != "OPTIONS" && !request_from_this_app(req)) {
            resp = http_response(403, "Forbidden", "{\"ok\":false,\"error\":\"Request refused: it did not come from the WSML app.\"}");
        } else if (g_uninstalling.load() && !uninstall_view && method != "OPTIONS" &&
                   !(is_get && (path.rfind("/ui/", 0) == 0 || path == "/api/uninstall/status"))) {
            resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"WSML is being removed from this computer.\"}");
        } else if (shutdown_running.load() && !is_get && method != "OPTIONS") {
            resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"macOS is shutting down. Try again when it has stopped.\"}");
        } else if (starts_runtime && shutdown_pid.load() && !fs::exists(runtime.vm_dir() + "/qemu.pid")) {
            resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"The previous macOS process may still be running. Retry shutdown first.\"}");
        } else if (method == "OPTIONS") {
            resp = http_response(204, "No Content", "");
        } else if (uninstall_view) {
            std::string html = read_file_text(ui_dir + "/uninstall.html");
            resp = html.empty() ? http_response(404, "Not Found", "Uninstall page not found", "text/plain")
                                : http_response(200, "OK", method == "HEAD" ? "" : html, "text/html; charset=utf-8");
        } else if (method == "POST" && path == "/api/uninstall/plan") {
            std::string body = extract_http_body(req);
            wsm::runtime::UninstallOptions opts;
            opts.remove_installer = json_bool_field(body, "remove_installer", true);
            opts.remove_shared_folder = json_bool_field(body, "remove_shared_folder", false);
            auto env = wsm::runtime::UninstallEnv::current();
            env.root = wsm_root;
            auto plan = wsm::runtime::plan_uninstall(env, opts);
            std::string token;
            if (plan.error.empty()) {
                std::random_device rd;
                static const char hex[] = "0123456789abcdef";
                for (int i = 0; i < 32; ++i) token.push_back(hex[rd() % 16]);
                std::lock_guard<std::mutex> ul(uninstall_job.mu);
                uninstall_job.token = token;
                uninstall_job.token_expiry = std::chrono::steady_clock::now() + std::chrono::minutes(10);
                uninstall_job.opts = opts;
            }
            std::ostringstream o;
            o << "{\"token\":\"" << token << "\",\"setup_running\":" << (provisioner.busy() ? "true" : "false")
              << ",\"app_installing\":" << (installer.busy() ? "true" : "false")
              << ",\"appimage\":\"" << json_escape_str(wsm::core::env_str("APPIMAGE")) << "\""
              << ",\"package\":\"" << json_escape_str(wsm::core::env_str("WSML_PACKAGE")) << "\""
              << ",\"plan\":" << wsm::runtime::uninstall_plan_to_json(plan) << "}";
            resp = http_response(200, "OK", o.str());
        } else if (method == "POST" && path == "/api/uninstall/begin") {
            std::string body = extract_http_body(req);
            std::string token = json_string_field(body, "token"), confirm = json_string_field(body, "confirm");
            std::unique_lock<std::mutex> ul(uninstall_job.mu);
            const bool token_ok = !uninstall_job.token.empty() && token == uninstall_job.token &&
                                  std::chrono::steady_clock::now() < uninstall_job.token_expiry;
            if (uninstall_job.state == "stopping" || uninstall_job.state == "removing" || uninstall_job.state == "done") {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Removal is already running.\"}");
            } else if (!token_ok) {
                resp = http_response(403, "Forbidden", "{\"ok\":false,\"error\":\"This confirmation expired. Review the list again.\"}");
            } else if (confirm != "REMOVE") {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Type REMOVE to confirm.\"}");
            } else if (installer.busy()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"A Mac app is being installed. Try again when it finishes.\"}");
            } else {
                uninstall_job.token.clear();  // single use
                uninstall_job.state = "stopping";
                uninstall_job.step = "Stopping macOS";
                uninstall_job.error.clear();
                uninstall_job.result_json = "null";
                const auto opts = uninstall_job.opts;
                ul.unlock();
                g_uninstalling.store(true);
                std::thread([&, opts] {
                    auto set = [&](const std::string& st, const std::string& step) {
                        std::lock_guard<std::mutex> l(uninstall_job.mu);
                        uninstall_job.state = st;
                        uninstall_job.step = step;
                    };
                    auto fail = [&](const std::string& why) {
                        std::cerr << "[wsmld] uninstall stopped: " << why << "\n";
                        std::lock_guard<std::mutex> l(uninstall_job.mu);
                        uninstall_job.state = "failed";
                        uninstall_job.error = why;
                    };
                    std::cerr << "[wsmld] removing macOS support from " << wsm_root << "\n";
                    if (provisioner.busy()) {
                        set("stopping", "Stopping macOS setup");
                        if (!provisioner.cancel(45000)) {
                            fail("macOS setup didn't stop, so nothing was removed. Quit WSML and try again.");
                            return;
                        }
                    }
                    set("stopping", "Stopping the macOS runtime");
                    streamer.stop();
                    share.stop();
                    std::string e;
                    if (!runtime.force_stop(e)) {
                        fail(e + " Nothing was removed. Quit WSML and try again.");
                        return;
                    }
                    set("removing", "Removing files");
                    auto env = wsm::runtime::UninstallEnv::current();
                    env.root = wsm_root;
                    auto plan = wsm::runtime::plan_uninstall(env, opts);
                    if (!plan.error.empty()) { fail(plan.error + " Nothing was removed."); return; }
                    {
                        std::lock_guard<std::mutex> l(uninstall_job.mu);
                        uninstall_job.removed_anything = true;
                    }
                    auto r = wsm::runtime::execute_uninstall(env, plan, [&](const std::string& label) { set("removing", label); });
                    for (const auto& f : r.failed) std::cerr << "[wsmld] uninstall could not remove " << f << "\n";
                    std::cerr << "[wsmld] uninstall finished: " << r.removed.size() << " removed, "
                              << r.failed.size() << " failed, " << (r.freed_bytes >> 20) << " MB freed\n";
                    {
                        std::lock_guard<std::mutex> l(uninstall_job.mu);
                        uninstall_job.result_json = wsm::runtime::uninstall_result_to_json(r);
                        uninstall_job.state = r.ok ? "done" : "failed";
                        uninstall_job.error = r.ok ? "" : "Some items couldn't be removed.";
                        uninstall_job.step = r.ok ? "Done" : "Finished with problems";
                    }
                    // Leave time for the window to show the result, then exit so nothing re-creates
                    // WSML's files. Opening the WSML app again sets everything up from scratch.
                    std::this_thread::sleep_for(std::chrono::seconds(20));
                    g_running.store(false);
                }).detach();
                resp = http_response(200, "OK", "{\"ok\":true}");
            }
        } else if (is_get && path == "/api/uninstall/status") {
            std::lock_guard<std::mutex> ul(uninstall_job.mu);
            resp = http_response(200, "OK",
                std::string("{\"state\":\"") + uninstall_job.state + "\",\"step\":\"" + json_escape_str(uninstall_job.step) +
                "\",\"error\":\"" + json_escape_str(uninstall_job.error) + "\",\"removed_anything\":" +
                (uninstall_job.removed_anything ? "true" : "false") + ",\"result\":" + uninstall_job.result_json + "}");
        } else if (is_get && (path == "/" || path == "/index.html")) {
            std::string html = read_file_text(ui_dir + "/index.html");
            resp = html.empty() ? http_response(404, "Not Found", "UI not found", "text/plain")
                                : http_response(200, "OK", method == "HEAD" ? "" : html, "text/html; charset=utf-8");
        } else if (is_get && (path == "/setup" || path == "/setup.html")) {
            std::string html = read_file_text(ui_dir + "/setup.html");
            resp = html.empty() ? http_response(404, "Not Found", "Setup not found", "text/plain")
                                : http_response(200, "OK", method == "HEAD" ? "" : html, "text/html; charset=utf-8");
        } else if (method == "GET" && path == "/api/setup/plan") {
            auto p = provisioner.plan();
            std::ostringstream o;
            o << "{\"reuse_installer\":" << (p.reuse_installer ? "true" : "false")
              << ",\"kvm_ready\":" << (p.kvm_ready ? "true" : "false")
              << ",\"whpx_ready\":" << (p.kvm_ready ? "true" : "false")
              << ",\"macos_name\":\"" << json_escape_str(p.macos_name) << "\""
              << ",\"download_bytes\":" << p.download_bytes
              << ",\"disk_needed_bytes\":" << p.disk_needed_bytes
              << ",\"free_bytes\":" << p.free_bytes
              << ",\"drive\":\"" << json_escape_str(p.drive) << "\""
              << ",\"minutes\":" << p.minutes << "}";
            resp = http_response(200, "OK", o.str());
        } else if (method == "GET" && path == "/api/setup/progress") {
            resp = http_response(200, "OK", provisioner.to_json());
        } else if (method == "POST" && path == "/api/setup/begin") {
            std::string body = extract_http_body(req);
            bool accepted = body.find("\"license_accepted\":true") != std::string::npos;
            std::string berr;
            if (provisioner.begin(accepted, berr)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(berr) + "\"}");
        } else if (method == "POST" && path == "/api/setup/repair") {
            std::string body = extract_http_body(req), vm_name = "wsm-default";
            int port = 2222;
            {
                std::istringstream in(body);
                std::string v; int p = 0;
                if (in >> v) vm_name = v;
                if (in >> p && p > 0 && p < 65536) port = p;
            }
            bool safe = !vm_name.empty() && vm_name.size() < 40;
            for (char c : vm_name) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) safe = false;
            std::string rerr = safe ? "" : "Bad runtime name.";
            if (safe && provisioner.repair_first_boot(vm_name, port, rerr)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(rerr) + "\"}");
        } else if (is_get && path.rfind("/ui/", 0) == 0 &&
                   path.find("..") == std::string::npos && path.find('\\') == std::string::npos &&
                   fs::is_regular_file(ui_dir + "/" + path.substr(4))) {
            std::string name = path.substr(4);
            std::string data = method == "HEAD" ? "" : read_file_text(ui_dir + "/" + name);
            auto ext = fs::path(name).extension().string();
            const char* ct = ext == ".css" ? "text/css; charset=utf-8"
                           : ext == ".js" ? "application/javascript; charset=utf-8"
                           : ext == ".png" ? "image/png"
                           : ext == ".svg" ? "image/svg+xml"
                           : ext == ".webp" ? "image/webp" : "application/octet-stream";
            resp = http_response(200, "OK", data, ct);
        } else if (method == "GET" && path == "/api/apps/icon") {
            std::string id = query.rfind("id=", 0) == 0 ? url_decode(query.substr(3)) : "";
            wsm::runtime::AppBundleInfo info;
            std::string png;
            if (!id.empty() && apps.find(id, info)) png = icon_png_cached(wsm_root, info);
            resp = png.empty() ? http_response(404, "Not Found", "", "text/plain")
                               : http_response(200, "OK", png, "image/png");
        } else if (method == "POST" && path == "/api/diagnostics/export") {
            std::string out;
            bool ok = export_diagnostics(wsm_root, out);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") +
                                 ",\"path\":\"" + json_escape_str(out) + "\"}");
        } else if (method == "GET" && path == "/api/health") {
            resp = http_response(200, "OK", "{\"status\":\"ok\",\"version\":\"0.3.1\",\"service\":\"wsmld\"}");
        } else if (method == "GET" && path == "/api/theme") {
            resp = http_response(200, "OK", read_omarchy_theme_json());
        } else if (method == "GET" && path == "/api/settings") {
            bool ctrl_as_cmd = !fs::exists(wsm_root + "/runtime/config/no-ctrl-swap");
            bool hypr_tile = fs::exists(wsm_root + "/runtime/config/hyprland-tile");
            bool share_on = share.enabled();
            bool autopause = !fs::exists(wsm_root + "/runtime/config/no-autopause");
            std::ostringstream o;
            o << "{\"ctrl_as_cmd\":" << (ctrl_as_cmd ? "true" : "false")
              << ",\"hyprland_tiling\":" << (hypr_tile ? "true" : "false")
              << ",\"share_host\":" << (share_on ? "true" : "false")
              << ",\"autopause\":" << (autopause ? "true" : "false") << "}";
            resp = http_response(200, "OK", o.str());
        } else if (method == "POST" && path == "/api/settings") {
            std::string body = extract_http_body(req);
            std::error_code sec;
            fs::create_directories(wsm_root + "/runtime/config", sec);
            if (body.find("\"ctrl_as_cmd\":true") != std::string::npos) {
                fs::remove(wsm_root + "/runtime/config/no-ctrl-swap", sec);
            } else if (body.find("\"ctrl_as_cmd\":false") != std::string::npos) {
                std::ofstream(wsm_root + "/runtime/config/no-ctrl-swap") << "off\n";
            }
            if (body.find("\"hyprland_tiling\":true") != std::string::npos) {
                std::ofstream(wsm_root + "/runtime/config/hyprland-tile") << "on\n";
                apply_hyprland_mode_live(true);
            } else if (body.find("\"hyprland_tiling\":false") != std::string::npos) {
                fs::remove(wsm_root + "/runtime/config/hyprland-tile", sec);
                apply_hyprland_mode_live(false);
            }
            if (body.find("\"autopause\":true") != std::string::npos) {
                fs::remove(wsm_root + "/runtime/config/no-autopause", sec);
            } else if (body.find("\"autopause\":false") != std::string::npos) {
                std::ofstream(wsm_root + "/runtime/config/no-autopause") << "off\n";
            }
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/share") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (share.enabled() ? "true" : "false") +
                                 ",\"mac_path\":\"~/Linux\"}");
        } else if (method == "POST" && path == "/api/share") {
            bool on = extract_http_body(req).find("on") != std::string::npos;
            std::error_code rec;
            if (on) fs::remove(share_off_file, rec);
            else std::ofstream(share_off_file) << "off\n";
            share.set_enabled(on);
            streamer.set_share(share.guest_url(), on);
            resp = http_response(200, "OK", std::string("{\"ok\":true,\"enabled\":") + (on ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/system/storage") {
            std::string disk_p = wsm_root + "/runtime/reims-ctl/vms/wsm-default/disk.qcow2";
            std::string where = fs::exists(disk_p) ? disk_p : wsm_root;
            auto st = probe_storage(where);
            bool slow = st.spinning;
            resp = http_response(200, "OK", "{\"drive\":\"" + json_escape_str(st.drive) + "\",\"bus\":\"" + st.bus +
                                 "\",\"spinning\":" + (st.spinning ? "true" : "false") + ",\"slow\":" + (slow ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/system") {
            auto rep = wsm::core::probe_host_system(wsm_root);
            resp = http_response(200, "OK", wsm::core::host_report_to_json(rep));
        } else if (method == "GET" && path == "/api/vm/status") {
            const bool stopping_before_status = shutdown_running.load();
            auto st = vm.status(guest_bridge.is_connected());
            // Leave QEMU's control socket to the shutdown worker while it is stopping the guest.
            auto rt = stopping_before_status
                ? wsm::runtime::RtStatus{wsm::runtime::RtState::Stopping, shutdown_pid.load(), 0}
                : runtime.status();
            std::ostringstream body;
            std::string state = wsm::runtime::rt_state_name(rt.state);
            if (rt.state == wsm::runtime::RtState::Running && !streamer.watching()) state = "waiting_for_guest";
            std::string stop_error;
            {
                std::lock_guard result_lock(shutdown_result_mu);
                if (stopping_before_status || shutdown_running.load()) state = "stopping";
                stop_error = shutdown_error;
                if (state == "stopped" && !stop_error.empty()) state = "shutdown_failed";
            }
            auto rsz = runtime_size(wsm_root);
            body << "{\"state\":\"" << state << "\",\"working_set_mb\":" << rt.working_set_mb
                 << ",\"legacy_state\":\"" << vm_state_to_string(st.state)
                 << "\",\"pid\":" << rt.pid
                 << ",\"exit_code\":" << st.last_exit_code
                 << ",\"uptime_ms\":" << st.uptime_ms
                 << ",\"qmp_reachable\":" << (st.qmp_reachable ? "true" : "false")
                 << ",\"guest_connected\":" << (streamer.watching() ? "true" : "false")
                 << ",\"open_windows\":" << streamer.window_count()
                 << ",\"last_error\":\"" << json_escape_str(st.last_error) << "\""
                 << ",\"shutdown_error\":\"" << json_escape_str(stop_error) << "\""
                 << ",\"qemu_log_tail\":\"" << json_escape_str(vm.read_qemu_log_tail(25)) << "\""
                 << ",\"vcpus\":" << rsz.first
                 << ",\"ram_mb\":" << rsz.second
                 << ",\"headless\":" << (vm_cfg.headless ? "true" : "false")
                 << ",\"reims_vgpu\":" << (vm_cfg.enable_reims_vgpu ? "true" : "false")
                 << ",\"compositor_gpu\":\"" << json_escape_str(compositor.gpu_adapter_name())
                 << "\",\"audio_device\":\"" << json_escape_str(audio.device_name())
                 << "\"}";
            resp = http_response(200, "OK", body.str());
        } else if (method == "GET" && path == "/api/vm/log") {
            resp = http_response(200, "OK", "{\"log\":\"" + json_escape_str(vm.read_qemu_log_tail(100)) + "\"}");
        } else if (method == "POST" && path == "/api/vm/start") {
            std::string start_err;
            uint64_t ms = 0;
            if (runtime.ensure_running(start_err, &ms)) {
                resp = http_response(200, "OK", "{\"ok\":true,\"state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\",\"ms\":" + std::to_string(ms) + "}");
            } else {
                resp = http_response(500, "Internal Server Error",
                                     "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/vm/sleep") {
            std::string e; bool ok = runtime.pause(e);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/vm/stop") {
            std::unique_lock lifecycle_lock(runtime_lifecycle_mu, std::try_to_lock);
            if (installer.busy() || provisioner.busy()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Try again after the installation finishes.\"}");
            } else if (!lifecycle_lock.owns_lock()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"WSML is finishing a runtime operation. Try again shortly.\"}");
            } else {
                if (shutdown_thread.joinable()) shutdown_thread.join();
                skip_warm_start = true;
                g_launch_generation.fetch_add(1);
                {
                    std::lock_guard result_lock(shutdown_result_mu);
                    shutdown_error.clear();
                    shutdown_running.store(true);
                }
                if (query == "background=1") {
                    shutdown_thread = std::thread([&] {
                        std::lock_guard lifecycle_lock(runtime_lifecycle_mu);
                        shutdown_runtime();
                    });
                    resp = http_response(202, "Accepted", "{\"ok\":true,\"state\":\"stopping\"}");
                } else {
                    std::string error = shutdown_runtime();
                    resp = error.empty() ? http_response(200, "OK", "{\"ok\":true,\"state\":\"stopped\"}")
                        : http_response(503, "Service Unavailable", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
                }
            }
        } else if (method == "POST" && path == "/api/vm/compact") {
            std::ofstream(wsm_root + "/runtime/config/compact-pending") << "asked\n";
            resp = http_response(200, "OK", "{\"ok\":true,\"scheduled\":true}");
        } else if (method == "GET" && path == "/api/vm/cmdline") {
            std::string cmd = vm.build_qemu_command(vm_cfg);
            resp = http_response(200, "OK", "{\"cmdline\":\"" + json_escape_str(cmd) + "\"}");
        } else if (method == "POST" && path == "/api/compositor/test-window") {
            wsm::proto::WindowDescriptor desc{};
            desc.window_id = 9001;
            desc.pid = static_cast<uint32_t>(::getpid());
            desc.style_flags = (1u << 3);
            desc.bounds = {160, 140, 560, 340};
            desc.visible = 1;
            compositor.create_or_update_window(desc, "WSML Hardware Surface (" + compositor.gpu_adapter_name() + ")");
            sleep_ms(120);
            std::vector<uint8_t> px(560u * 340u * 4u, 255);
            for (uint32_t y = 0; y < 340; ++y) {
                for (uint32_t x = 0; x < 560; ++x) {
                    size_t i = (y * 560u + x) * 4u;
                    px[i + 0] = static_cast<uint8_t>(40 + (x * 160) / 560);
                    px[i + 1] = static_cast<uint8_t>(32 + (y * 140) / 340);
                    px[i + 2] = 28;
                    px[i + 3] = 255;
                }
            }
            bool ok = compositor.present_bgra_frame(9001, 560, 340, 560 * 4, px.data());
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/compositor/close-test") {
            compositor.destroy_window(9001);
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/provision/status") {
            resp = http_response(200, "OK", provision.to_json());
        } else if (method == "POST" && path == "/api/provision/start") {
            resp = http_response(410, "Gone", "{\"ok\":false,\"error\":\"Use /api/setup/begin.\"}");
        } else if (method == "POST" && path == "/api/provision/delete") {
            resp = http_response(410, "Gone", "{\"ok\":false,\"error\":\"Use Settings > Remove macOS support.\"}");
        } else if (method == "GET" && path == "/api/setup/frame") {
            wsm::core::QmpUnixClient qmp(runtime.qmp_socket());
            std::string ppm_path = wsm::core::resolve_runtime_sock_dir() + "/wsml_setup_frame.ppm";
            std::string qerr;
            std::vector<uint8_t> bmp;
            if (qmp.capture_screendump_ppm(ppm_path, qerr) && wsm::core::ppm_file_to_bmp_bytes(ppm_path, bmp)) {
                std::string body(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                resp = http_response(200, "OK", body, "image/bmp");
            } else {
                resp = http_response(503, "Service Unavailable", "{\"error\":\"" + json_escape_str(qerr) + "\"}");
            }
        } else if (method == "POST" && path == "/api/setup/click") {
            std::string body = extract_http_body(req);
            int x = 0, y = 0;
            auto comma = body.find(',');
            if (comma != std::string::npos) {
                x = std::atoi(body.substr(0, comma).c_str());
                y = std::atoi(body.substr(comma + 1).c_str());
            }
            wsm::core::QmpUnixClient qmp(runtime.qmp_socket());
            bool ok = qmp.send_mouse_click(x, y, "left");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/setup/key") {
            std::string qcode = extract_http_body(req);
            wsm::core::QmpUnixClient qmp(runtime.qmp_socket());
            bool ok = !qcode.empty() && qmp.send_key_qcode(qcode);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/setup/telemetry") {
            uint64_t disk_bytes = 0;
            std::error_code ec;
            auto disk_p = fs::path(wsm_root + "/runtime/reims-ctl/vms/wsm-default/disk.qcow2");
            if (fs::exists(disk_p, ec)) disk_bytes = fs::file_size(disk_p, ec);
            bool has_template = fs::exists(wsm_root + "/runtime/templates/macos-base.qcow2", ec);
            uint64_t total_mb = 0, avail_mb = 0;
            read_host_mem_mb(total_mb, avail_mb);
            std::ostringstream oss;
            oss << "{\"disk_mb\":" << (disk_bytes / (1024ULL * 1024ULL))
                << ",\"host_free_ram_mb\":" << avail_mb
                << ",\"has_template\":" << (has_template ? "true" : "false") << "}";
            resp = http_response(200, "OK", oss.str());
        } else if (method == "POST" && path == "/api/template/save") {
            std::error_code tec;
            fs::create_directories(wsm_root + "/runtime/templates", tec);
            std::string cmd = "cp --reflink=auto -f \"" + wsm_root + "/runtime/reims-ctl/vms/wsm-default/disk.qcow2\" \"" +
                              wsm_root + "/runtime/templates/macos-base.qcow2\" && "
                              "cp -f \"" + wsm_root + "/runtime/reims-ctl/vms/wsm-default/OVMF_VARS.fd\" \"" +
                              wsm_root + "/runtime/templates/OVMF_VARS.fd\" && "
                              "echo 'Reusable runtime template saved.'";
            bool ok = provision.start_command(cmd, "Saving reusable macOS runtime template...");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/provision/stop") {
            provision.cancel();
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "POST" && path == "/api/fs/open") {
            std::string target = wsm_root + "/fs";
            std::error_code fec;
            fs::create_directories(target, fec);
            spawn_double_fork({"xdg-open", target});
            resp = http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(target) + "\"}");
        } else if (method == "POST" && path == "/api/dialog/pick-app") {
            std::string picked = pick_macos_file_dialog();
            if (picked.empty()) {
                resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
            } else {
                resp = http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(picked) + "\"}");
            }
        } else if (method == "GET" && path == "/api/apps") {
            resp = http_response(200, "OK", apps.to_json());
        } else if (method == "POST" && path == "/api/apps/import") {
            std::string app_path = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            std::string imp_err;
            if (apps.register_app(app_path, info, imp_err)) {
                std::string png_out = wsm_root + "/runtime/apps/icons/" + info.id + ".png";
                std::string ico_out = wsm_root + "/runtime/apps/icons/" + info.id + ".ico";
                if (!info.icon_path.empty()) {
                    wsm::runtime::extract_icns_png(info.icon_path, png_out);
                    wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
                }
                std::string desktop_file;
                wsm::runtime::create_app_start_menu_shortcut(info.name, info.id,
                                                             fs::exists(png_out) ? png_out : ico_out, desktop_file);
                resp = http_response(200, "OK", "{\"ok\":true,\"id\":\"" + json_escape_str(info.id) + "\",\"name\":\"" + json_escape_str(info.name) + "\"}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(imp_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/launch") {
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(app_id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else {
                std::string start_err;
                auto t0 = steady_ms();
                const bool was_running = runtime.status().state == wsm::runtime::RtState::Running;
                runtime.ensure_running(start_err);
                if (!was_running || !streamer.watching()) streamer.kick();
                std::string launch_err;
                bool sent = streamer.launch_app(info.id, launch_err);
                if (!sent) {
                    std::string id = info.id;
                    std::thread([&streamer, id, generation = g_launch_generation.load()] {
                        std::string e;
                        for (int i = 0; i < 60 && g_running.load() && generation == g_launch_generation.load(); ++i) {
                            if (streamer.launch_app(id, e)) break;
                            sleep_ms(3000);
                        }
                    }).detach();
                }
                resp = http_response(200, "OK",
                                     std::string("{\"ok\":true,\"dispatched\":") + (sent ? "true" : "false") +
                                     ",\"ms\":" + std::to_string(steady_ms() - t0) +
                                     ",\"runtime_state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/remove") {
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo gone;
            if (apps.find(app_id, gone)) {
                wsm::runtime::remove_app_shortcuts(gone.id);
                wsm::runtime::remove_app_shortcuts(gone.name);
                if (gone.id.rfind("com.apple.", 0) != 0 &&
                    gone.bundle_path.rfind("/Applications/", 0) == 0 && gone.bundle_path.find("..") == std::string::npos &&
                    gone.bundle_path.size() > 18 && gone.bundle_path.find('\'') == std::string::npos) {
                    std::string b = gone.bundle_path;
                    std::thread([&streamer, b] {
                        streamer.quick("pkill -f '" + b + "/Contents/MacOS/'; sudo rm -rf '" + b + "'", nullptr, 60000);
                    }).detach();
                }
                std::error_code rec;
                fs::remove(wsm_root + "/runtime/apps/icons/" + gone.id + ".ico", rec);
                fs::remove(wsm_root + "/runtime/apps/icons/" + gone.id + ".png", rec);
            }
            bool removed = apps.remove_app(app_id);
            if (removed) std::ofstream(wsm_root + "/runtime/config/hidden-apps.txt", std::ios::app) << app_id << "\n";
            resp = http_response(200, "OK", std::string("{\"ok\":") + (removed ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/apps/install") {
            std::string file = extract_http_body(req);
            uint64_t job = installer.start(file, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"Another app is being installed. Try again when it finishes.\"}"));
        } else if (method == "POST" && path == "/api/apps/add-builtin") {
            std::string app = extract_http_body(req);
            while (!app.empty() && (app.back() == '\r' || app.back() == '\n' || app.back() == ' ')) app.pop_back();
            uint64_t job = installer.start_builtin(app, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"WSML is busy adding another app. Try again when it finishes.\"}"));
        } else if (method == "GET" && path == "/api/apps/install/status") {
            resp = http_response(200, "OK", installer.status_json());
        } else if (method == "GET" && path == "/api/stream/status") {
            resp = http_response(200, "OK", std::string("{\"watching\":") + (streamer.watching() ? "true" : "false") +
                                 ",\"windows\":" + std::to_string(streamer.window_count()) +
                                 ",\"frames\":" + std::to_string(streamer.frames_presented()) +
                                 ",\"transport\":\"" + (streamer.vnc_live() ? "vnc" : "screendump") + "\"}");
        } else if (method == "GET" && path == "/api/stream/latency") {
            resp = http_response(200, "OK", streamer.latency_json());
        } else if (method == "POST" && path == "/api/stream/key") {
            streamer.debug_key(extract_http_body(req));
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/stream/windows") {
            resp = http_response(200, "OK", streamer.debug_json());
        } else if (method == "POST" && path == "/api/stream/dump") {
            std::string body = extract_http_body(req);
            std::string out = wsm_root + "/cache/tmp/frame-" + std::to_string(std::strtoul(body.c_str(), nullptr, 10)) + ".bmp";
            bool ok = streamer.debug_dump_frame(static_cast<uint32_t>(std::strtoul(body.c_str(), nullptr, 10)), out);
            resp = http_response(ok ? 200 : 404, ok ? "OK" : "Not Found", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/windows") {
            auto wins = compositor.list_windows();
            std::ostringstream body;
            body << "[";
            for (size_t i = 0; i < wins.size(); ++i) {
                body << "{\"id\":" << wins[i].window_id
                     << ",\"pid\":" << wins[i].pid
                     << ",\"title\":\"" << json_escape_str(wins[i].title) << "\""
                     << ",\"width\":" << wins[i].width
                     << ",\"height\":" << wins[i].height
                     << ",\"frames\":" << wins[i].frames_presented << "}"
                     << (i + 1 < wins.size() ? "," : "");
            }
            body << "]";
            resp = http_response(200, "OK", body.str());
        } else {
            resp = http_response(404, "Not Found", "{\"error\":\"not_found\"}");
        }

        const char* p = resp.data();
        size_t rem = resp.size();
        while (rem > 0) {
            ssize_t w = ::send(client, p, rem, MSG_NOSIGNAL);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            p += w;
            rem -= static_cast<size_t>(w);
        }
        ::close(client);
    }

    ::close(listen_sock);
    if (shutdown_thread.joinable()) shutdown_thread.join();

    // A removal in progress owns the runtime, streamer and files; let it finish before tearing down.
    for (int i = 0; i < 1200; ++i) {
        std::string st;
        { std::lock_guard<std::mutex> ul(uninstall_job.mu); st = uninstall_job.state; }
        if (st != "stopping" && st != "removing") break;
        sleep_ms(100);
    }

    // Cleanly flush and shut down macOS if SIGTERM/SIGINT ended the session
    if (!g_uninstalling.load()) {
        auto st = runtime.status().state;
        if (st == wsm::runtime::RtState::Paused) {
            std::string e;
            runtime.resume(e);
            sleep_ms(1200);
        }
        if (st == wsm::runtime::RtState::Running || st == wsm::runtime::RtState::Paused) {
            streamer.quick("sync; sudo shutdown -h now", nullptr, 6000);
            std::string e;
            runtime.shutdown(e);
        }
    }

    share.stop();
    streamer.stop();
    guest_bridge.stop();
    audio.shutdown();
    clipboard.stop();
    compositor.stop();
    return 0;
}
