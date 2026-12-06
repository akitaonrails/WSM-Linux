#include "wsm/app_registry.hpp"
#include "wsm/compositor.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/services.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/uninstaller.hpp"
#include "wsm/vm_manager.hpp"

#include <arpa/inet.h>
#include <sstream>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

int connect_wsmld() {
    int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(17421);
    ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(s);
        return -1;
    }
    return s;
}

bool ensure_wsmld() {
    int s = connect_wsmld();
    if (s >= 0) { ::close(s); return true; }
    std::string appimage = wsm::core::env_str("APPIMAGE");
    bool use_appimage = (!appimage.empty() && ::access(appimage.c_str(), X_OK) == 0);
    std::string daemon_bin = use_appimage ? appimage : wsm::core::resolve_internal_bin("wsmld");
    if (::access(daemon_bin.c_str(), X_OK) != 0) return false;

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
            if (use_appimage) {
                ::unsetenv("APPDIR");
                ::unsetenv("WSML_BUNDLE_ROOT");
                ::unsetenv("ARGV0");
                ::unsetenv("OWD");
                ::execl(daemon_bin.c_str(), daemon_bin.c_str(), "--daemon", static_cast<char*>(nullptr));
            } else {
                ::execl(daemon_bin.c_str(), daemon_bin.c_str(), static_cast<char*>(nullptr));
            }
            ::_exit(127);
        }
        ::_exit(0);
    } else if (p1 > 0) {
        int st = 0;
        ::waitpid(p1, &st, 0);
    }

    for (int i = 0; i < 80; ++i) {
        sleep_ms(100);
        s = connect_wsmld();
        if (s >= 0) { ::close(s); return true; }
    }
    return false;
}

std::string http_post_daemon(const std::string& path, const std::string& body) {
    int s = connect_wsmld();
    if (s < 0) return {};
    struct timeval tv{60, 0};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string req = "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    (void)::send(s, req.data(), req.size(), MSG_NOSIGNAL);
    std::string resp;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, static_cast<size_t>(n));
    ::close(s);
    auto p = resp.find("\r\n\r\n");
    return p == std::string::npos ? resp : resp.substr(p + 4);
}

void print_usage() {
    std::cout << "WSML — Subsystem for macOS on Linux (CLI v0.3.1)\n"
              << "Usage:\n"
              << "  wsml doctor              Probe Linux KVM, udmabuf, Vulkan/GPU, Wayland/Hyprland, and storage\n"
              << "  wsml vm-cmd              Print the configured QEMU KVM + reims-vgpu + PipeWire command\n"
              << "  wsml inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
              << "  wsml apps                List registered macOS applications\n"
              << "  wsml import <path>       Import a macOS .app/.dmg/.pkg and create Linux .desktop launcher\n"
              << "  wsml open <path>         Install or open a .dmg/.pkg/.zip/.app package\n"
              << "  wsml launch <bundle_id>  Auto-start WSML daemon/runtime and launch a registered macOS app\n"
              << "  wsml register-shell      Register .dmg, .pkg, .mpkg MIME types & WSML .desktop entries\n"
              << "  wsml relink-shortcuts    Rebuild XDG .desktop shortcuts and icons for all installed apps\n"
              << "  wsml bench               Measure Wayland + Vulkan full-frame & dirty-rect presentation latency\n"
              << "  wsml compositor-verify   Verify Wayland + Vulkan hardware rootless surface on discrete GPU\n"
              << "  wsml audio-verify        Verify PipeWire low-latency float32 audio endpoint\n"
              << "  wsml uninstall --dry-run List exactly what removing macOS support would delete and keep\n"
              << "                           (the removal itself runs from Settings in the WSML app)\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 0;
    }

    std::string cmd = argv[1];
    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        print_usage();
        return 0;
    }
    if (cmd == "uninstall") {
        // Read-only preview. Removal has to stop the daemon's runtime first, so it lives in the app.
        if (argc < 3 || std::string(argv[2]) != "--dry-run") {
            std::cerr << "Removing macOS support runs from the WSML app: Settings > Remove macOS support.\n"
                         "Use 'wsml uninstall --dry-run' to preview what it removes.\n";
            return 2;
        }
        wsm::runtime::UninstallOptions opts;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--keep-installer") opts.remove_installer = false;
            if (a == "--remove-shared-folder") opts.remove_shared_folder = true;
        }
        auto env = wsm::runtime::UninstallEnv::current();
        auto plan = wsm::runtime::plan_uninstall(env, opts);
        auto gb = [](uint64_t b) { std::ostringstream o; o.setf(std::ios::fixed); o.precision(1); o << b / 1073741824.0 << " GB"; return o.str(); };
        std::cout << "Storage location: " << plan.root << (plan.source_checkout ? "  (source checkout: build outputs are kept)" : "") << "\n";
        if (!plan.error.empty()) { std::cout << plan.error << "\n"; return 1; }
        std::cout << "\nWould remove (" << gb(plan.total_bytes) << "):\n";
        for (const auto& it : plan.items)
            if (it.selected) std::cout << "  - " << it.label << "\n      " << it.path << "  [" << gb(it.bytes) << "]\n";
        bool any_opt = false;
        for (const auto& it : plan.items) if (!it.selected) {
            if (!any_opt) { std::cout << "\nKept by your options:\n"; any_opt = true; }
            std::cout << "  - " << it.label << "\n      " << it.path << "  [" << gb(it.bytes) << "]\n";
        }
        if (!plan.kept.empty()) {
            std::cout << "\nLeft in place:\n";
            for (const auto& k : plan.kept) std::cout << "  - " << k << "\n";
        }
        return 0;
    }
    const std::string root = wsm::core::resolve_wsm_root();
    const std::string vm_dir = root + "/runtime/reims-ctl/vms/wsm-default";
    const std::string qmp_sock = wsm::core::resolve_reims_qmp_socket(vm_dir, "wsm-default");

    if (cmd == "qmp" && argc >= 3) {
        wsm::core::QmpUnixClient qmp(qmp_sock);
        int rc = 0;
        for (int i = 2; i < argc; ++i) {
            std::string resp;
            bool ok = qmp.execute(argv[i], resp, 5000);
            std::cout << resp << "\n";
            if (!ok) rc = 1;
            sleep_ms(60);
        }
        return rc;
    }

    if (cmd == "qmp-reset-hold" && argc >= 4) {
        wsm::core::QmpUnixClient qmp(qmp_sock);
        std::string resp;
        std::string keys;
        std::string combo = argv[2];
        size_t start = 0;
        while (start <= combo.size()) {
            size_t plus = combo.find('+', start);
            std::string k = combo.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
            keys += std::string(keys.empty() ? "" : ",") + "{\"type\":\"qcode\",\"data\":\"" + k + "\"}";
            if (plus == std::string::npos) break;
            start = plus + 1;
        }
        qmp.execute("{\"execute\":\"system_reset\"}", resp);
        auto until = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(static_cast<int64_t>(std::atof(argv[3]) * 1000.0));
        int sent = 0;
        while (std::chrono::steady_clock::now() < until) {
            qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[" + keys + "],\"hold-time\":250}}", resp, 1500);
            ++sent;
        }
        std::cout << "reset, held " << combo << " (" << sent << " presses)\n";
        return 0;
    }

    if (cmd == "relink-shortcuts") {
        wsm::runtime::AppRegistry reg(root + "/runtime/config/apps.json");
        reg.load();
        for (const auto& a : reg.list()) {
            wsm::runtime::remove_app_shortcuts(a.id);
            wsm::runtime::remove_app_shortcuts(a.name);
            std::string png = root + "/runtime/apps/icons/" + a.id + ".png";
            std::string ico = root + "/runtime/apps/icons/" + a.id + ".ico";
            if (!fs::exists(png) && !a.icon_path.empty()) {
                wsm::runtime::extract_icns_png(a.icon_path, png);
            }
            std::string icon = fs::exists(png) ? png : ico;
            std::string desktop_path;
            bool ok = wsm::runtime::create_app_start_menu_shortcut(a.name, a.id, icon, desktop_path);
            std::cout << (ok ? "linked  " : "FAILED  ") << a.name << "  " << desktop_path << "\n";
        }
        return 0;
    }

    if (cmd == "doctor") {
        auto report = wsm::core::probe_host_system(root);
        std::cout << wsm::core::host_report_to_json(report) << "\n";
        return (report.kvm.partition_create_verified && report.primary_gpu.vulkan_supported) ? 0 : 1;
    }

    if (cmd == "vm-cmd") {
        wsm::core::VmManager vm;
        wsm::core::VmConfig cfg;
        wsm::core::compute_recommended_guest_resources(cfg.vcpus, cfg.ram_mb);
        std::cout << vm.build_qemu_command(cfg) << "\n";
        return 0;
    }

    if (cmd == "inspect" && argc >= 3) {
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!wsm::runtime::inspect_macos_app(argv[2], info, err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        std::cout << "Name:       " << info.name << "\n"
                  << "Bundle ID:  " << info.id << "\n"
                  << "Version:    " << info.version << "\n"
                  << "Min macOS:  " << info.min_macos << "\n"
                  << "Arch:       " << wsm::runtime::arch_to_string(info.arch) << "\n"
                  << "ARM64 JIT:  " << (info.requires_arm64_translation ? "required" : "native x86_64") << "\n"
                  << "Executable: " << info.executable_path << "\n";
        return 0;
    }

    if (cmd == "apps") {
        wsm::runtime::AppRegistry reg(root + "/runtime/config/apps.json");
        reg.load();
        std::cout << reg.to_json();
        return 0;
    }

    if (cmd == "import" && argc >= 3) {
        wsm::runtime::AppRegistry reg(root + "/runtime/config/apps.json");
        reg.load();
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(argv[2], info, err)) {
            std::cerr << "Import failed: " << err << "\n";
            return 1;
        }
        std::string png_out = root + "/runtime/apps/icons/" + info.id + ".png";
        std::string ico_out = root + "/runtime/apps/icons/" + info.id + ".ico";
        if (!info.icon_path.empty()) {
            wsm::runtime::extract_icns_png(info.icon_path, png_out);
            wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
        }
        std::string desktop_path;
        wsm::runtime::create_app_start_menu_shortcut(info.name, info.id,
                                                     fs::exists(png_out) ? png_out : ico_out, desktop_path);
        std::cout << "Imported: " << info.name << " (" << info.id << ") ["
                  << wsm::runtime::arch_to_string(info.arch) << "]\n"
                  << "Desktop Entry: " << desktop_path << "\n";
        return 0;
    }

    if ((cmd == "open" || cmd == "install") && argc >= 3) {
        std::string target = argv[2];
        std::string launcher = wsm::core::resolve_internal_bin("wsmllaunch");
        if (::access(launcher.c_str(), X_OK) == 0 && fs::exists(root + "/runtime/config/runtime-ready.json")) {
            ::execl(launcher.c_str(), launcher.c_str(), "--install", target.c_str(), static_cast<char*>(nullptr));
        }
        wsm::runtime::AppRegistry reg(root + "/runtime/config/apps.json");
        reg.load();
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(target, info, err)) {
            std::cerr << "Open failed: " << err << "\n";
            return 1;
        }
        std::string png_out = root + "/runtime/apps/icons/" + info.id + ".png";
        if (!info.icon_path.empty()) wsm::runtime::extract_icns_png(info.icon_path, png_out);
        std::string desktop_path;
        wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, png_out, desktop_path);
        std::cout << "Registered & ready to launch: " << info.name << " (" << info.id << ")\n";
        return 0;
    }

    if (cmd == "launch" && argc >= 3) {
        if (!ensure_wsmld()) {
            std::cerr << "Failed to start wsmld daemon.\n";
            return 1;
        }
        std::string r = http_post_daemon("/api/apps/launch", argv[2]);
        if (r.empty() || r.find("\"ok\":false") != std::string::npos) {
            std::cerr << "Launch failed: " << (r.empty() ? "no response from wsmld" : r) << "\n";
            return 1;
        }
        std::cout << r << "\n";
        return 0;
    }

    if (cmd == "register-shell") {
        std::string err;
        std::string launcher = wsm::core::resolve_internal_bin("wsmllaunch");
        if (!wsm::runtime::register_linux_shell_associations(launcher, err)) {
            std::cerr << "Desktop integration failed: " << err << "\n";
            return 1;
        }
        std::cout << "Registered XDG MIME handlers (.dmg, .pkg, .mpkg) and WSML .desktop entry.\n";
        return 0;
    }

    if (cmd == "qmp-status") {
        wsm::core::QmpUnixClient qmp(qmp_sock);
        std::string resp;
        if (!qmp.execute("{\"execute\":\"query-status\"}", resp)) {
            std::cerr << "QMP AF_UNIX query failed: " << resp << "\n";
            return 1;
        }
        std::cout << resp << "\n";
        return 0;
    }

    if (cmd == "qmp-type" && argc >= 3) {
        wsm::core::QmpUnixClient qmp(qmp_sock);
        std::string resp;
        qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\"ctrl\"},{\"type\":\"qcode\",\"data\":\"c\"}],\"hold-time\":40}}", resp);
        sleep_ms(200);
        qmp.type_ascii_text(std::string(argv[2]) + "\n");
        std::cout << "Cleared prompt and typed command into guest via AF_UNIX QMP.\n";
        return 0;
    }

    if (cmd == "qmp-dump" && argc >= 3) {
        wsm::core::QmpUnixClient qmp(qmp_sock);
        std::string ppm = wsm::core::resolve_runtime_sock_dir() + "/cli_screendump.ppm";
        std::string err;
        if (!qmp.capture_screendump_ppm(ppm, err)) {
            std::cerr << "QMP screendump failed: " << err << "\n";
            return 1;
        }
        std::vector<uint8_t> bmp;
        if (!wsm::core::ppm_file_to_bmp_bytes(ppm, bmp)) {
            std::cerr << "PPM -> BMP conversion failed\n";
            return 1;
        }
        std::ofstream f(argv[2], std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
        std::cout << "Captured headless setup frame to " << argv[2] << " (" << bmp.size() << " bytes)\n";
        return 0;
    }

    if (cmd == "bench") {
        wsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "Benchmarking Wayland + Vulkan RootlessCompositor on " << comp.gpu_adapter_name() << " (1920x1080, 120 frames)...\n";
        constexpr uint32_t samples = 120;
        auto full = comp.benchmark_present(1920, 1080, samples, false);
        auto dirty = comp.benchmark_present(1920, 1080, samples, true);
        auto print_result = [samples](const char* label, const auto& m) {
            std::cout << label << ": " << m.frames << "/" << samples << " frames presented";
            if (m.frames > 0) {
                std::cout << ", avg=" << m.avg_us << " us, p50=" << m.p50_us
                          << " us, p99=" << m.p99_us << " us (" << m.fps << " FPS)";
            }
            std::cout << '\n';
        };
        print_result("  Full-frame 1080p ", full);
        print_result("  Dirty-rect 128x64", dirty);
        comp.stop();
        return full.frames == samples && dirty.frames == samples ? 0 : 1;
    }

    if (cmd == "compositor-verify") {
        wsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "Wayland + Vulkan compositor initialized on GPU: " << comp.gpu_adapter_name() << "\n";

        wsm::proto::WindowDescriptor desc{};
        desc.window_id = 1001;
        desc.pid = static_cast<uint32_t>(::getpid());
        desc.style_flags = (1u << 3);
        desc.bounds = {120, 120, 640, 360};
        desc.visible = 1;
        comp.create_or_update_window(desc, "WSML Wayland + Vulkan Hardware Surface Check");
        sleep_ms(150);

        std::vector<uint8_t> pixels(640u * 360u * 4u, 0xFF);
        for (uint32_t y = 0; y < 360; ++y) {
            for (uint32_t x = 0; x < 640; ++x) {
                size_t idx = (y * 640u + x) * 4u;
                pixels[idx + 0] = static_cast<uint8_t>((x * 255) / 640); // B
                pixels[idx + 1] = static_cast<uint8_t>((y * 255) / 360); // G
                pixels[idx + 2] = 48;                                    // R
                pixels[idx + 3] = 255;                                   // A
            }
        }
        bool presented = comp.present_bgra_frame(1001, 640, 360, 640 * 4, pixels.data());
        auto wins = comp.list_windows();
        std::cout << "Presented hardware frame: " << (presented ? "OK" : "FAIL")
                  << " | Active windows: " << wins.size() << "\n";
        sleep_ms(250);
        comp.destroy_window(1001);
        sleep_ms(100);
        comp.stop();
        return presented ? 0 : 1;
    }

    if (cmd == "audio-verify") {
        wsm::services::WasapiAudioBridge audio;
        if (!audio.initialize(48000, 2)) {
            std::cerr << "PipeWire audio initialization failed.\n";
            return 1;
        }
        std::cout << "PipeWire audio initialized on endpoint: " << audio.device_name() << "\n";
        std::vector<float> silence(480 * 2, 0.0f);
        bool ok = audio.write_float_pcm(silence.data(), 480);
        std::cout << "PCM buffer submission: " << (ok ? "OK" : "FAIL") << "\n";
        audio.shutdown();
        return ok ? 0 : 1;
    }

    print_usage();
    return 1;
}
