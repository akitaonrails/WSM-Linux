#include "wsm/vm_manager.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

namespace wsm::core {

namespace {
uint64_t monotonic_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace

VmManager::~VmManager() = default;

std::string VmManager::build_qemu_command(const VmConfig& cfg) const {
    std::ostringstream cmd;
    cmd << "\"" << cfg.qemu_binary << "\" "
        << "-name \"" << cfg.name << "\" "
        << "-machine q35,memory-backend=ram,max-ram-below-4g=1G,dump-guest-core=off "
        << "-object memory-backend-memfd,id=ram,size=" << cfg.ram_mb << "M,share=on,prealloc=on ";

    if (cfg.enable_kvm) {
        cmd << "-accel kvm ";
    }

    cmd << "-m " << cfg.ram_mb << "M "
        << "-cpu Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,"
           "+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check "
        << "-smp " << cfg.vcpus << ",sockets=1,cores=" << cfg.vcpus << ",threads=1 "
        << "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        << "-global ICH9-LPC.disable_s3=1 "
        << "-device pcie-root-port,bus=pcie.0,addr=0x1,slot=1,speed=16,width=32 ";

    if (!cfg.smc_osk.empty()) {
        cmd << "-device isa-applesmc,osk=\"" << cfg.smc_osk << "\" ";
    }

    cmd << "-smbios type=2 "
        << "-smbios type=17,speed=2666,memory_type=26 "
        << "-drive if=pflash,format=raw,readonly=on,file=\"" << cfg.ovmf_code_path << "\" "
        << "-drive if=pflash,format=raw,file=\"" << cfg.ovmf_vars_path << "\" ";

    cmd << "-device ich9-ahci,id=sata,addr=0x2 ";
    if (std::filesystem::exists(cfg.opencore_disk)) {
        cmd << "-drive id=OpenCore,if=none,format=qcow2,file=\"" << cfg.opencore_disk << "\" "
            << "-device ide-hd,bus=sata.2,drive=OpenCore,bootindex=1 ";
    }
    if (std::filesystem::exists(cfg.system_disk)) {
        cmd << "-drive id=MacHDD,if=none,format=qcow2,cache.no-flush=on,file=\"" << cfg.system_disk << "\" "
            << "-device ide-hd,bus=sata.3,drive=MacHDD,rotation_rate=1 ";
    }

    if (cfg.enable_reims_vgpu) {
        cmd << "-vga none "
            << "-device reims-graphics-pci,id=gfx,bus=pcie.0,addr=0x4,resolution="
            << cfg.display_width << "x" << cfg.display_height;
        if (std::filesystem::exists(cfg.reims_rom_path)) {
            cmd << ",romfile=\"" << cfg.reims_rom_path << "\"";
        }
        cmd << " ";
    } else {
        cmd << "-vga std ";
    }

    if (cfg.headless) {
        cmd << "-display none ";
    }

    cmd << "-device qemu-xhci,id=xhci,addr=0x5,conditional-intr-mapping=on,p2=7,p3=7 "
        << "-device usb-kbd,bus=xhci.0 "
        << "-device usb-tablet,bus=xhci.0 ";

    cmd << "-netdev user,id=net0,ipv6=off,"
        << "hostfwd=tcp:127.0.0.1:" << cfg.agent_port << "-:" << cfg.agent_port << ","
        << "hostfwd=tcp:127.0.0.1:" << cfg.ssh_forward_port << "-:22 "
        << "-device virtio-net-pci,netdev=net0,addr=0x3 ";

    cmd << "-audiodev pipewire,id=snd0 "
        << "-device virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1 ";

    cmd << "-qmp tcp:127.0.0.1:" << cfg.qmp_port << ",server=on,wait=off "
        << "-serial file:\"" << cfg.log_dir << "/" << cfg.name << "-serial.log\"";

    return cmd.str();
}

std::string VmManager::read_qemu_log_tail(size_t max_lines) const {
    if (max_lines == 0) return {};
    std::string path = qemu_log_path_;
    if (path.empty()) {
        path = resolve_wsm_root() + "/runtime/reims-ctl/vms/wsm-default/logs/qemu.log";
    }
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};

    const std::streamoff end = f.tellg();
    if (end <= 0) return {};
    std::array<char, 8192> block;
    std::streamoff pos = end;
    std::streamoff start = 0;
    size_t remaining = max_lines;
    while (pos > 0 && remaining > 0) {
        const auto count = std::min(pos, static_cast<std::streamoff>(block.size()));
        pos -= count;
        f.seekg(pos);
        if (!f.read(block.data(), count)) return {};
        for (auto i = count; i > 0; --i) {
            // A final newline terminates the last line without introducing another one.
            if (block[i - 1] == '\n' && pos + i != end && --remaining == 0) {
                start = pos + i;
                break;
            }
        }
    }

    f.seekg(start);
    std::string tail;
    std::string line;
    for (size_t i = 0; i < max_lines && std::getline(f, line); ++i) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (i != 0) tail += '\n';
        tail += line;
    }
    return tail;
}

bool VmManager::start(const VmConfig& cfg, std::string& err) {
    if (pid_ > 0) {
        int st = 0;
        pid_t r = ::waitpid(pid_, &st, WNOHANG);
        if (r == 0 && ::kill(pid_, 0) == 0) {
            err = "VM is already running (PID " + std::to_string(pid_) + ").";
            return false;
        }
        pid_ = 0;
    }

    if (!std::filesystem::exists(cfg.qemu_binary)) {
        err = "QEMU binary not found: " + cfg.qemu_binary;
        last_error_ = err;
        return false;
    }
    if (!std::filesystem::exists(cfg.opencore_disk) || !std::filesystem::exists(cfg.system_disk)) {
        err = "macOS virtual disk or OpenCore image not found. Provision macOS in Setup first.";
        last_error_ = err;
        state_ = VmState::NotInstalled;
        return false;
    }

    {
        std::string probe;
        config_ = cfg;
        if (send_qmp_command("{\"execute\":\"query-status\"}", probe)) {
            err = "Another QEMU instance is already listening on QMP port " + std::to_string(cfg.qmp_port) + ".";
            last_error_ = err;
            return false;
        }
    }

    std::filesystem::create_directories(cfg.log_dir);
    qemu_log_path_ = cfg.log_dir + "/" + cfg.name + "-qemu.log";
    last_cmdline_ = build_qemu_command(cfg);

    int log_fd = ::open(qemu_log_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    pid_t child = ::fork();
    if (child < 0) {
        if (log_fd >= 0) ::close(log_fd);
        err = "fork() failed for QEMU";
        last_error_ = err;
        state_ = VmState::Crashed;
        return false;
    }

    if (child == 0) {
        ::setsid();
        ::setenv("REIMS_VGPU_WINDOW", cfg.headless ? "0" : "1", 1);
        ::setenv("REIMS_VGPU_LOG", "info", 1);
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) { ::dup2(devnull, STDIN_FILENO); ::close(devnull); }
        if (log_fd >= 0) {
            ::dup2(log_fd, STDOUT_FILENO);
            ::dup2(log_fd, STDERR_FILENO);
            ::close(log_fd);
        }
        ::execl("/bin/sh", "sh", "-c", ("exec " + last_cmdline_).c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }

    if (log_fd >= 0) ::close(log_fd);
    pid_ = static_cast<int>(child);
    last_exit_code_ = 0;
    start_tick_ms_ = monotonic_ms();
    state_ = VmState::Starting;
    last_error_.clear();

    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    int st = 0;
    pid_t r = ::waitpid(pid_, &st, WNOHANG);
    if (r == pid_) {
        last_exit_code_ = WIFEXITED(st) ? static_cast<uint32_t>(WEXITSTATUS(st)) : 1u;
        pid_ = 0;
        state_ = VmState::Crashed;
        std::string tail = read_qemu_log_tail(12);
        err = "QEMU exited immediately (code " + std::to_string(last_exit_code_) + "): " +
              (tail.empty() ? "no stderr output" : tail);
        last_error_ = err;
        return false;
    }

    state_ = VmState::Booting;
    return true;
}

bool VmManager::send_qmp_command(const std::string& json_cmd, std::string& response) const {
    int sock = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (sock < 0) return false;

    struct timeval tv{};
    tv.tv_sec = 1;
    tv.tv_usec = 500000;
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.qmp_port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (::connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(sock);
        return false;
    }

    char buf[4096];
    ::recv(sock, buf, sizeof(buf) - 1, 0);

    const char* caps = "{\"execute\":\"qmp_capabilities\"}\n";
    ::send(sock, caps, std::strlen(caps), MSG_NOSIGNAL);
    ::recv(sock, buf, sizeof(buf) - 1, 0);

    std::string payload = json_cmd + "\n";
    ::send(sock, payload.c_str(), payload.size(), MSG_NOSIGNAL);
    ssize_t n = ::recv(sock, buf, sizeof(buf) - 1, 0);
    if (n > 0) {
        buf[n] = '\0';
        response = buf;
    }

    ::close(sock);
    return n > 0;
}

bool VmManager::stop_graceful(uint32_t timeout_ms) {
    if (pid_ <= 0) return true;
    state_ = VmState::Stopping;
    std::string resp;
    send_qmp_command("{\"execute\":\"system_powerdown\"}", resp);

    uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        int st = 0;
        if (::waitpid(pid_, &st, WNOHANG) == pid_) {
            pid_ = 0;
            state_ = VmState::Stopped;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return force_terminate();
}

bool VmManager::force_terminate() {
    if (pid_ <= 0) {
        state_ = VmState::Stopped;
        return true;
    }
    ::kill(pid_, SIGTERM);
    for (int i = 0; i < 20; ++i) {
        int st = 0;
        if (::waitpid(pid_, &st, WNOHANG) == pid_) {
            pid_ = 0;
            state_ = VmState::Stopped;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::kill(pid_, SIGKILL);
    int st = 0;
    ::waitpid(pid_, &st, 0);
    pid_ = 0;
    state_ = VmState::Stopped;
    return true;
}

bool VmManager::save_snapshot(const std::string& tag, std::string& err) {
    std::string resp;
    std::string cmd = "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"savevm " + tag + "\"}}";
    if (!send_qmp_command(cmd, resp)) {
        err = "QMP savevm failed";
        return false;
    }
    return true;
}

bool VmManager::load_snapshot(const std::string& tag, std::string& err) {
    std::string resp;
    std::string cmd = "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"loadvm " + tag + "\"}}";
    if (!send_qmp_command(cmd, resp)) {
        err = "QMP loadvm failed";
        return false;
    }
    return true;
}

VmStatus VmManager::status(bool guest_agent_connected) const {
    VmStatus st{};
    st.state = state_;
    st.pid = static_cast<uint32_t>(pid_ > 0 ? pid_ : 0);
    st.last_exit_code = last_exit_code_;
    st.last_error = last_error_;
    st.qemu_log_path = qemu_log_path_;
    st.qemu_cmdline = last_cmdline_;

    if (pid_ <= 0) {
        if (!config_.system_disk.empty() && !std::filesystem::exists(config_.system_disk)) {
            st.state = VmState::NotInstalled;
        }
        return st;
    }

    int wst = 0;
    pid_t r = ::waitpid(pid_, &wst, WNOHANG);
    if (r == pid_) {
        uint32_t code = WIFEXITED(wst) ? static_cast<uint32_t>(WEXITSTATUS(wst)) : 1u;
        last_exit_code_ = code;
        st.last_exit_code = code;
        pid_ = 0;
        st.state = (code == 0) ? VmState::Stopped : VmState::Crashed;
        state_ = st.state;
        if (code != 0 && st.last_error.empty()) {
            std::string tail = read_qemu_log_tail(10);
            st.last_error = "QEMU exited with code " + std::to_string(code) +
                            (tail.empty() ? "" : ": " + tail);
            last_error_ = st.last_error;
        }
    } else {
        st.uptime_ms = monotonic_ms() - start_tick_ms_;
        std::string resp;
        st.qmp_reachable = send_qmp_command("{\"execute\":\"query-status\"}", resp);
        if (guest_agent_connected) {
            st.state = VmState::Ready;
        } else if (st.qmp_reachable) {
            st.state = VmState::WaitingForGuest;
        } else {
            st.state = VmState::Booting;
        }
    }
    return st;
}

} // namespace wsm::core
