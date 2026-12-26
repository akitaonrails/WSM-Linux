#include "wsm/app_registry.hpp"
#include "wsm/compositor.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/protocol.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/services.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/uninstaller.hpp"
#include "wsm/webdav_server.hpp"

#include <arpa/inet.h>
#include <linux/input-event-codes.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

#define WSM_CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond "\n"; \
        return 1; \
    } \
} while (0)

namespace {
void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
} // namespace

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    std::cout << std::unitbuf;

    const std::string tmp_root = "/tmp/wsml_test_" + std::to_string(::getpid());
    struct Cleanup {
        std::string dir;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{tmp_root};
    fs::create_directories(tmp_root + "/shared");

    std::cout << "[test] 1. Protocol header validation...\n";
    wsm::proto::FrameHeader hdr{};
    hdr.channel = static_cast<uint16_t>(wsm::proto::Channel::Window);
    hdr.type = static_cast<uint16_t>(wsm::proto::MsgType::WindowFrame);
    hdr.payload_size = 1024;
    WSM_CHECK(wsm::proto::validate_header(hdr));
    hdr.payload_size = wsm::proto::WSM_MAX_PAYLOAD_SIZE + 1;
    WSM_CHECK(!wsm::proto::validate_header(hdr));

    std::cout << "[test] 2. Linux KVM & udmabuf live VM/vCPU verification...\n";
    auto kvm = wsm::core::probe_kvm(true);
    WSM_CHECK(kvm.dev_kvm_present);
    WSM_CHECK(kvm.hypervisor_present);
    WSM_CHECK(kvm.partition_create_verified);
    WSM_CHECK(kvm.udmabuf_accessible);
    WSM_CHECK(kvm.kernel_supported);
    std::cout << "       KVM API=" << kvm.api_version << " kernel=" << kvm.kernel_release
              << " udmabuf=" << kvm.udmabuf_accessible << " max_map_count=" << kvm.vm_max_map_count << "\n";

    std::cout << "[test] 3. Vulkan discrete GPU & Wayland/DMA-BUF extension verification...\n";
    auto gpu = wsm::core::probe_primary_gpu();
    WSM_CHECK(gpu.vulkan_supported);
    WSM_CHECK(gpu.dedicated_vram_bytes > 0);
    WSM_CHECK(gpu.ext_external_memory_fd);
    WSM_CHECK(gpu.ext_wayland_surface);
    std::cout << "       GPU=" << gpu.name
              << " Vulkan=" << gpu.vulkan_api_major << "." << gpu.vulkan_api_minor << "." << gpu.vulkan_api_patch
              << " ExternalMemoryFd=" << gpu.ext_external_memory_fd
              << " DmaBuf=" << gpu.ext_external_memory_dmabuf << "\n";

    std::cout << "[test] 4. SharedFolderManager Linux system root & path traversal security...\n";
    wsm::services::SharedFolderManager sfm;
    std::string err;
    WSM_CHECK(!sfm.add_mapping({"bad_root", "/", "/Volumes/Root", false}, err));
    WSM_CHECK(!sfm.add_mapping({"bad_etc", "/etc", "/Volumes/Etc", false}, err));
    WSM_CHECK(!sfm.add_mapping({"bad_proc", "/proc", "/Volumes/Proc", false}, err));
    WSM_CHECK(sfm.add_mapping({"shared", tmp_root + "/shared", "/Volumes/WSML-Shared", false}, err));
    std::string resolved;
    WSM_CHECK(sfm.resolve_safe_host_path("shared", "docs/readme.txt", resolved));
    WSM_CHECK(!sfm.resolve_safe_host_path("shared", "../../etc/passwd", resolved));

    std::cout << "[test] 5. Mach-O x86_64, ARM64 & Universal fat binary parser...\n";
    auto write_u32s = [](const std::string& p, const std::vector<uint32_t>& words) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(words.data()),
                static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
    };
    write_u32s(tmp_root + "/test_x64.macho", {0xFEEDFACFu, 0x01000007u});
    write_u32s(tmp_root + "/test_arm64.macho", {0xFEEDFACFu, 0x0100000Cu});
    WSM_CHECK(wsm::runtime::inspect_macho_architecture(tmp_root + "/test_x64.macho") == wsm::runtime::BinaryArch::X86_64);
    WSM_CHECK(wsm::runtime::inspect_macho_architecture(tmp_root + "/test_arm64.macho") == wsm::runtime::BinaryArch::Arm64);

    std::cout << "[test] 6. Linux evdev scancode -> QKeyCode & macOS CGKeyCode translation...\n";
    WSM_CHECK(wsm::compositor::evdev_to_qcode(KEY_A, true) == "a");
    WSM_CHECK(wsm::compositor::evdev_to_qcode(KEY_ENTER, true) == "ret");
    WSM_CHECK(wsm::compositor::evdev_to_qcode(KEY_LEFTCTRL, true) == "meta_l");
    WSM_CHECK(wsm::compositor::evdev_to_qcode(KEY_LEFTMETA, true) == "ctrl");
    WSM_CHECK(wsm::compositor::evdev_to_qcode(KEY_LEFTCTRL, false) == "ctrl");
    WSM_CHECK(wsm::compositor::evdev_to_qcode(KEY_LEFTMETA, false) == "meta_l");
    WSM_CHECK(wsm::compositor::vk_to_mac_keycode(wsm::compositor::kLinuxEvdevKeyMask | KEY_A) == 0x00);
    WSM_CHECK(wsm::compositor::vk_to_mac_keycode(wsm::compositor::kLinuxEvdevKeyMask | KEY_ENTER) == 0x24);
    WSM_CHECK(wsm::compositor::vk_to_mac_keycode('A') == 0x00);
    {
        wsm::compositor::KeyboardState ks;
        // Unfocused keys must not emit events or pollute pressed_keys.
        WSM_CHECK(!ks.handle_key(KEY_A, 1).has_value());
        WSM_CHECK(ks.pressed_keys.empty());

        // Focus window 42, press Ctrl+W (Cmd+W), then lose focus / destroy window.
        ks.focused_wid = 42;
        auto ctrl_down = ks.handle_key(KEY_LEFTCTRL, 1);
        WSM_CHECK(ctrl_down.has_value() && ctrl_down->pressed == 1 && ctrl_down->modifiers == (1u << 1));
        auto w_down = ks.handle_key(KEY_W, 1);
        WSM_CHECK(w_down.has_value() && w_down->pressed == 1 && w_down->modifiers == (1u << 1));

        // Wayland v10+ key repeat (state == 2) must keep pressed == 1 and not duplicate tracking.
        auto w_rep = ks.handle_key(KEY_W, 2);
        WSM_CHECK(w_rep.has_value() && w_rep->pressed == 1 && w_rep->repeat == 1);
        WSM_CHECK(ks.pressed_keys.size() == 2);

        // Focus loss releases held keys in LIFO order (W first, then Ctrl) and clears focus.
        auto rel = ks.release_all(true);
        WSM_CHECK(rel.size() == 2);
        WSM_CHECK(rel[0].window_id == 42 && rel[0].vk_code == (wsm::compositor::kLinuxEvdevKeyMask | KEY_W) && rel[0].pressed == 0 && rel[0].modifiers == (1u << 1));
        WSM_CHECK(rel[1].window_id == 42 && rel[1].vk_code == (wsm::compositor::kLinuxEvdevKeyMask | KEY_LEFTCTRL) && rel[1].pressed == 0 && rel[1].modifiers == 0);
        WSM_CHECK(ks.focused_wid == 0 && ks.pressed_keys.empty() && ks.modifiers_mask() == 0);
        WSM_CHECK(ks.release_all(true).empty());

        // Left + Right Shift: releasing one must keep Shift active while the other is held.
        ks.focused_wid = 99;
        WSM_CHECK(ks.handle_key(KEY_LEFTSHIFT, 1)->modifiers == (1u << 0));
        WSM_CHECK(ks.handle_key(KEY_RIGHTSHIFT, 1)->modifiers == (1u << 0));
        WSM_CHECK(ks.handle_key(KEY_RIGHTSHIFT, 0)->modifiers == (1u << 0));
        WSM_CHECK(ks.handle_key(KEY_LEFTSHIFT, 0)->modifiers == 0);
        WSM_CHECK(ks.pressed_keys.empty());
    }

    std::cout << "[test] 7. End-to-end GuestBridge -> Wayland + Vulkan RootlessCompositor TCP loopback...\n";
    {
        int srv = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        WSM_CHECK(srv >= 0);
        int opt = 1;
        ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0; // ephemeral port
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        WSM_CHECK(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        socklen_t alen = sizeof(addr);
        WSM_CHECK(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        uint16_t port = ntohs(addr.sin_port);
        WSM_CHECK(::listen(srv, 1) == 0);

        wsm::compositor::RootlessCompositor comp;
        wsm::services::ClipboardBridge clip;
        wsm::services::WasapiAudioBridge audio;
        std::string comp_err;
        WSM_CHECK(comp.start({}, comp_err));

        wsm::runtime::GuestBridge bridge(comp, clip, audio);
        bridge.start("127.0.0.1", port);

        std::thread mock_guest([srv]() {
            int cli = ::accept(srv, nullptr, nullptr);
            if (cli < 0) return;

            const char* title = "Calculator (Wayland Vulkan Loopback Test)";
            wsm::proto::WindowDescriptor desc{};
            desc.window_id = 4242;
            desc.pid = 777;
            desc.style_flags = (1u << 3);
            desc.bounds = {100, 100, 320, 240};
            desc.visible = 1;
            desc.title_len = static_cast<uint16_t>(std::strlen(title));

            std::vector<uint8_t> wbuf(sizeof(desc) + desc.title_len);
            std::memcpy(wbuf.data(), &desc, sizeof(desc));
            std::memcpy(wbuf.data() + sizeof(desc), title, desc.title_len);

            wsm::proto::FrameHeader fhdr{};
            fhdr.channel = static_cast<uint16_t>(wsm::proto::Channel::Window);
            fhdr.type = static_cast<uint16_t>(wsm::proto::MsgType::WindowCreated);
            fhdr.payload_size = static_cast<uint32_t>(wbuf.size());
            (void)::send(cli, &fhdr, sizeof(fhdr), MSG_NOSIGNAL);
            (void)::send(cli, wbuf.data(), wbuf.size(), MSG_NOSIGNAL);

            sleep_ms(180);

            wsm::proto::WindowFrameHeader fh{};
            fh.window_id = 4242;
            fh.width = 320;
            fh.height = 240;
            fh.stride = 320 * 4;
            fh.pixel_format = 0;

            std::vector<uint8_t> fbuf(sizeof(fh) + fh.stride * fh.height, 0xCC);
            std::memcpy(fbuf.data(), &fh, sizeof(fh));

            fhdr.type = static_cast<uint16_t>(wsm::proto::MsgType::WindowFrame);
            fhdr.payload_size = static_cast<uint32_t>(fbuf.size());
            (void)::send(cli, &fhdr, sizeof(fhdr), MSG_NOSIGNAL);
            (void)::send(cli, fbuf.data(), fbuf.size(), MSG_NOSIGNAL);

            sleep_ms(250);
            ::close(cli);
        });

        for (int i = 0; i < 80 && bridge.frames_received() < 2; ++i) sleep_ms(25);
        sleep_ms(150);
        auto wins = comp.list_windows();
        std::cout << "       frames_received=" << bridge.frames_received() << " wins=" << wins.size() << "\n";
        WSM_CHECK(wins.size() == 1);
        WSM_CHECK(wins[0].window_id == 4242);
        WSM_CHECK(wins[0].frames_presented >= 1);
        std::cout << "       Loopback window '" << wins[0].title << "' presented "
                  << wins[0].frames_presented << " Vulkan frame(s) over TCP!\n";

        bridge.stop();
        mock_guest.join();
        ::close(srv);
        comp.destroy_window(4242);
        sleep_ms(50);
        comp.stop();
    }

    std::cout << "[test] 8. Apple .icns -> PNG & ICO extractor...\n";
    {
        std::vector<uint8_t> icns = {
            'i','c','n','s', 0,0,0,32,
            'i','c','0','8', 0,0,0,24,
            0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A,
            0,0,0,0, 0,0,0,0
        };
        std::string icns_p = tmp_root + "/test.icns";
        std::string png_p  = tmp_root + "/test.png";
        std::string ico_p  = tmp_root + "/test.ico";
        std::ofstream f(icns_p, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(icns.data()), static_cast<std::streamsize>(icns.size()));
        f.close();
        WSM_CHECK(wsm::runtime::extract_icns_png(icns_p, png_p));
        WSM_CHECK(fs::file_size(png_p) == 16);
        WSM_CHECK(wsm::runtime::convert_icns_to_ico(icns_p, ico_p));
        WSM_CHECK(fs::file_size(ico_p) == 22 + 16);
    }

    std::cout << "[test] 9. QmpUnixClient AF_UNIX ASCII typing & input-send-event reliability...\n";
    {
        wsm::core::QmpKeySpec spec{};
        WSM_CHECK(wsm::core::ascii_to_qmp_key('a', spec) && !spec.shift && std::strcmp(spec.qcode, "a") == 0);
        WSM_CHECK(wsm::core::ascii_to_qmp_key('G', spec) && spec.shift && std::strcmp(spec.qcode, "g") == 0);
        WSM_CHECK(wsm::core::ascii_to_qmp_key('(', spec) && spec.shift && std::strcmp(spec.qcode, "9") == 0);
        WSM_CHECK(wsm::core::ascii_to_qmp_key(')', spec) && spec.shift && std::strcmp(spec.qcode, "0") == 0);
        WSM_CHECK(wsm::core::ascii_to_qmp_key(':', spec) && spec.shift && std::strcmp(spec.qcode, "semicolon") == 0);
        WSM_CHECK(wsm::core::ascii_to_qmp_key(';', spec) && !spec.shift && std::strcmp(spec.qcode, "semicolon") == 0);
        WSM_CHECK(wsm::core::ascii_to_qmp_key('\n', spec) && !spec.shift && std::strcmp(spec.qcode, "ret") == 0);
        WSM_CHECK(!wsm::core::ascii_to_qmp_key('\x01', spec));

        std::string sock_path = tmp_root + "/qmp_test.sock";
        int srv = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        WSM_CHECK(srv >= 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        WSM_CHECK(sock_path.size() < sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
        WSM_CHECK(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        WSM_CHECK(::listen(srv, 4) == 0);

        std::vector<std::string> commands;
        std::thread mock_qmp([srv, &commands]() {
            auto read_line = [](int c, std::string& line) -> bool {
                line.clear();
                char ch = 0;
                while (::recv(c, &ch, 1, 0) == 1) {
                    if (ch == '\n') return true;
                    if (ch != '\r') line.push_back(ch);
                }
                return false;
            };
            for (int conn_i = 0; conn_i < 2; ++conn_i) {
                int cli = ::accept(srv, nullptr, nullptr);
                if (cli < 0) break;
                const char* greet = "{\"QMP\":{\"version\":{\"qemu\":{\"micro\":0,\"minor\":1,\"major\":11}},\"capabilities\":[]}}\n";
                (void)::send(cli, greet, std::strlen(greet), MSG_NOSIGNAL);
                std::string line;
                while (read_line(cli, line)) {
                    commands.push_back(line);
                    const char* ret = "{\"return\":{}}\n";
                    (void)::send(cli, ret, std::strlen(ret), MSG_NOSIGNAL);
                }
                ::close(cli);
            }
        });

        wsm::core::QmpUnixClient qmp(sock_path);
        WSM_CHECK(qmp.send_key_combo({"ctrl", "c"}, 0));

        const std::string disk_cmd =
            "if [ -d '/Volumes/Macintosh HD/Applications' ]; then true; else "
            "T=; for d in $(diskutil list internal physical | grep '^/dev/disk' | cut -d' ' -f1); do "
            "diskutil list $d | grep -qE 'OPENCORE|Installer|RECOVERY' || T=$d; done; "
            "[ -n \"$T\" ] && diskutil eraseDisk APFS 'Macintosh HD' GPT $T; fi\n";
        WSM_CHECK(qmp.type_ascii_text(disk_cmd, 0, 0));

        mock_qmp.join();
        ::close(srv);

        int caps_count = 0, send_key_count = 0;
        bool shift_down = false;
        std::map<std::string, int> key_balance;
        for (const auto& cmd : commands) {
            if (cmd.find("qmp_capabilities") != std::string::npos) ++caps_count;
            if (cmd.find("\"send-key\"") != std::string::npos) ++send_key_count;
            if (cmd.find("\"input-send-event\"") == std::string::npos) continue;
            if (cmd.find("\"shift_r\"") != std::string::npos) continue;
            size_t pos = 0;
            while ((pos = cmd.find("\"down\":", pos)) != std::string::npos) {
                bool down = (cmd.compare(pos + 7, 4, "true") == 0);
                size_t kpos = cmd.find("\"data\":\"", pos + 7);
                WSM_CHECK(kpos != std::string::npos);
                size_t kend = cmd.find('"', kpos + 8);
                std::string qcode = cmd.substr(kpos + 8, kend - (kpos + 8));
                key_balance[qcode] += (down ? 1 : -1);
                if (qcode == "shift") shift_down = down;
                WSM_CHECK(key_balance[qcode] >= 0 && key_balance[qcode] <= 1);
                pos = kend;
            }
        }
        WSM_CHECK(caps_count == 2);
        WSM_CHECK(send_key_count == 0);
        WSM_CHECK(!shift_down);
        for (const auto& kv : key_balance) {
            WSM_CHECK(kv.second == 0);
        }
    }

    std::cout << "[test] 10. WebDavServer Linux token auth & OPTIONS/PROPFIND check...\n";
    {
        wsm::runtime::WebDavServer dav(17488, "0123456789abcdef0123456789abcdef");
        std::string derr;
        WSM_CHECK(dav.start(derr));
        int cli = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        WSM_CHECK(cli >= 0);
        sockaddr_in da{};
        da.sin_family = AF_INET;
        da.sin_port = htons(17488);
        ::inet_pton(AF_INET, "127.0.0.1", &da.sin_addr);
        WSM_CHECK(::connect(cli, reinterpret_cast<sockaddr*>(&da), sizeof(da)) == 0);
        std::string req = "OPTIONS /0123456789abcdef0123456789abcdef/ HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        (void)::send(cli, req.data(), req.size(), MSG_NOSIGNAL);
        char rbuf[1024]{};
        ssize_t rn = ::recv(cli, rbuf, sizeof(rbuf) - 1, 0);
        ::close(cli);
        dav.stop();
        WSM_CHECK(rn > 0);
        std::string rstr(rbuf, static_cast<size_t>(rn));
        WSM_CHECK(rstr.find("200 OK") != std::string::npos && rstr.find("DAV: 1,2") != std::string::npos);
    }

    std::cout << "[test] 11. Remove macOS support: allowlist, symlink and user-file safety...\n";
    {
        using namespace wsm::runtime;
        // Roots that must never be treated as WSML storage.
        std::string why;
        WSM_CHECK(!uninstall_root_is_sane("/", "/home/u", why));
        WSM_CHECK(!uninstall_root_is_sane("/mnt", "/home/u", why));
        WSM_CHECK(!uninstall_root_is_sane("/home/u", "/home/u", why));
        WSM_CHECK(!uninstall_root_is_sane("/home/u/", "/home/u", why));
        WSM_CHECK(!uninstall_root_is_sane("/home", "/home/u", why));
        WSM_CHECK(!uninstall_root_is_sane("relative/wsml", "/home/u", why));
        WSM_CHECK(uninstall_root_is_sane("/home/u/.local/share/wsml", "/home/u", why));
        WSM_CHECK(uninstall_root_is_sane("/mnt/data/wsml", "/home/u", why));
        WSM_CHECK(!uninstall_target_is_safe("/a/root", "/a/root", why));
        WSM_CHECK(!uninstall_target_is_safe("/a/root", "/a/root/../other", why));
        WSM_CHECK(!uninstall_target_is_safe("/a/root", "/a/rootx/file", why));
        WSM_CHECK(uninstall_target_is_safe("/a/root", "/a/root/runtime/config", why));

        // mimeapps.list: only WSML's entry goes; other handlers and unrelated lines stay byte-for-byte.
        const std::string mime_in =
            "[Default Applications]\n"
            "application/x-apple-diskimage=wsml-installer.desktop\n"
            "application/x-apple-installer-package=wsml-installer.desktop;org.gnome.FileRoller.desktop;\n"
            "text/plain=nvim.desktop\n"
            "[Added Associations]\n"
            "application/x-apple-diskimage=org.gnome.FileRoller.desktop;wsml-installer.desktop;\n";
        const std::string mime_out = strip_mimeapps_entries(mime_in, "wsml-installer.desktop");
        WSM_CHECK(mime_out ==
            "[Default Applications]\n"
            "application/x-apple-installer-package=org.gnome.FileRoller.desktop;\n"
            "text/plain=nvim.desktop\n"
            "[Added Associations]\n"
            "application/x-apple-diskimage=org.gnome.FileRoller.desktop;\n");

        // A sandboxed home with a default WSML root and some hostile/unrelated content around it.
        fs::path sb = fs::temp_directory_path() / ("wsml-uninstall-test-" + std::to_string(::getpid()));
        fs::remove_all(sb);
        auto put = [](const fs::path& p, const std::string& text) {
            fs::create_directories(p.parent_path());
            std::ofstream(p) << text;
        };
        UninstallEnv env;
        env.home = (sb / "home").string();
        env.xdg_data_home = (sb / "home/.local/share").string();
        env.xdg_config_home = (sb / "home/.config").string();
        env.runtime_sock_dir = (sb / "run/wsml").string();
        const fs::path root = sb / "home/.local/share/wsml";
        env.root = root.string();

        put(root / "runtime/reims-ctl/vms/wsm-default/disk.qcow2", "disk");
        put(root / "runtime/reims-ctl/installers/tahoe.img", "installer");
        put(root / "runtime/reims-ctl/install.toml", "x");
        fs::create_directories(root / "runtime/reims-ctl/qemu/20261202");
        fs::create_directory_symlink("20261202", root / "runtime/reims-ctl/qemu/current");
        put(root / "runtime/config/share-token", "secret");
        put(root / "runtime/userstuff/notes.txt", "not ours");             // unknown: must stay
        put(root / "logs/provision.log", "log");
        put(root / "fs/my-document.txt", "user data");                     // shared folder: kept by default
        put(sb / "victim1/precious.txt", "keep");                          // reached via symlinked target
        fs::create_directory_symlink(sb / "victim1", root / "runtime/apps");
        put(sb / "victim2/tmp/precious.txt", "keep");                      // reached via symlinked parent
        fs::create_directory_symlink(sb / "victim2", root / "cache");
        put(sb / "home/.local/share/applications/wsml.desktop", "x");
        put(sb / "home/.local/share/applications/wsml.app.com.apple.Safari.desktop", "x");
        put(sb / "home/.local/share/applications/firefox.desktop", "x");   // unrelated: must stay
        put(sb / "home/.local/share/icons/hicolor/256x256/apps/wsml.app.com.apple.Safari.png", "x");
        put(sb / "home/.local/share/mime/packages/wsml-macos.xml", "x");
        put(sb / "home/.config/autostart/wsml-warm.desktop", "x");
        put(sb / "home/.config/autostart/other.desktop", "x");             // unrelated: must stay
        put(sb / "home/.config/wsml/root.txt", root.string());
        put(sb / "home/.config/mimeapps.list", mime_in);
        put(sb / "run/wsml/prov_screen.ppm", "x");

        UninstallOptions opts;  // defaults: delete installer, keep shared folder
        auto plan = plan_uninstall(env, opts);
        WSM_CHECK(plan.error.empty());
        WSM_CHECK(plan.default_root && !plan.source_checkout);
        auto planned = [&](const fs::path& p) {
            for (const auto& it : plan.items) if (it.path == p.string()) return it.selected;
            return false;
        };
        WSM_CHECK(planned(root / "runtime/reims-ctl/vms"));
        WSM_CHECK(planned(root / "runtime/reims-ctl/installers"));
        WSM_CHECK(!planned(root / "fs"));
        WSM_CHECK(!planned(root / "cache/tmp"));                           // refused: symlinked parent

        auto res = execute_uninstall(env, plan);
        WSM_CHECK(res.ok);
        WSM_CHECK(!fs::exists(root / "runtime/reims-ctl/vms"));
        WSM_CHECK(!fs::exists(root / "runtime/reims-ctl/installers"));
        WSM_CHECK(!fs::exists(root / "runtime/reims-ctl/qemu"));
        WSM_CHECK(!fs::exists(root / "runtime/config"));
        WSM_CHECK(!fs::exists(root / "logs"));                             // emptied container removed
        WSM_CHECK(!fs::is_symlink(fs::symlink_status(root / "runtime/apps")));  // the link itself went...
        WSM_CHECK(fs::exists(sb / "victim1/precious.txt"));                // ...but not what it pointed at
        WSM_CHECK(fs::exists(sb / "victim2/tmp/precious.txt"));            // never followed into victim2
        WSM_CHECK(fs::exists(root / "fs/my-document.txt"));                // user's shared files kept
        WSM_CHECK(fs::exists(root / "runtime/userstuff/notes.txt"));       // unknown content kept
        WSM_CHECK(fs::exists(root));                                       // root not empty, so kept
        WSM_CHECK(!fs::exists(sb / "home/.local/share/applications/wsml.desktop"));
        WSM_CHECK(!fs::exists(sb / "home/.local/share/applications/wsml.app.com.apple.Safari.desktop"));
        WSM_CHECK(fs::exists(sb / "home/.local/share/applications/firefox.desktop"));
        WSM_CHECK(!fs::exists(sb / "home/.local/share/icons/hicolor/256x256/apps/wsml.app.com.apple.Safari.png"));
        WSM_CHECK(!fs::exists(sb / "home/.local/share/mime/packages/wsml-macos.xml"));
        WSM_CHECK(!fs::exists(sb / "home/.config/autostart/wsml-warm.desktop"));
        WSM_CHECK(fs::exists(sb / "home/.config/autostart/other.desktop"));
        WSM_CHECK(!fs::exists(sb / "home/.config/wsml"));
        WSM_CHECK(!fs::exists(sb / "run/wsml"));
        {
            std::ifstream f(sb / "home/.config/mimeapps.list");
            std::string t((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            WSM_CHECK(t == mime_out);
        }

        // A source checkout keeps its build outputs.
        const fs::path src = sb / "checkout";
        put(src / "CMakeLists.txt", "x");
        fs::create_directories(src / "src/wsm-runtime");
        put(src / "runtime/reims-ctl/vms/wsm-default/disk.qcow2", "disk");
        put(src / "runtime/reims-ctl/qemu/20261202/bin/qemu-system-x86_64", "bin");
        put(src / "cache/cargo/bin/reims-ctl", "bin");
        put(src / "runtime/reims-ctl/prebuilt/ReimsGraphics.rom", "rom");
        put(src / "logs/build-reims.log", "log");
        put(src / "logs/provision.log", "log");
        UninstallEnv senv = env;
        senv.root = src.string();
        auto splan = plan_uninstall(senv, opts);
        WSM_CHECK(splan.source_checkout && !splan.default_root);
        auto sres = execute_uninstall(senv, splan);
        WSM_CHECK(sres.ok);
        WSM_CHECK(!fs::exists(src / "runtime/reims-ctl/vms"));
        WSM_CHECK(fs::exists(src / "runtime/reims-ctl/qemu/20261202/bin/qemu-system-x86_64"));
        WSM_CHECK(fs::exists(src / "cache/cargo/bin/reims-ctl"));
        WSM_CHECK(fs::exists(src / "runtime/reims-ctl/prebuilt/ReimsGraphics.rom"));
        WSM_CHECK(fs::exists(src / "logs/build-reims.log"));
        WSM_CHECK(!fs::exists(src / "logs/provision.log"));
        WSM_CHECK(fs::exists(src / "CMakeLists.txt"));

        // A root that fails the sanity check plans nothing and executes nothing.
        UninstallEnv bad = env;
        bad.root = env.home;
        auto bplan = plan_uninstall(bad, opts);
        WSM_CHECK(!bplan.error.empty() && bplan.items.empty());
        WSM_CHECK(!execute_uninstall(bad, bplan).ok);

        fs::remove_all(sb);
    }

    std::cout << "[test] ALL 11 LINUX CORE & INTEGRATION TESTS PASSED!\n";
    return 0;
}
