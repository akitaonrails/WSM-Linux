#include "wsm/runtime_host.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace wsm::runtime {

const char* rt_state_name(RtState s) {
    switch (s) {
        case RtState::NotInstalled: return "not_installed";
        case RtState::Off: return "stopped";
        case RtState::Starting: return "starting";
        case RtState::Running: return "ready";
        case RtState::Paused: return "paused";
        case RtState::Stopping: return "stopping";
    }
    return "unknown";
}

void RuntimeHost::ensure_reims_layout(const std::string& root) {
    std::error_code ec;
    fs::path data_dir = fs::path(root) / "runtime" / "reims-ctl";
    fs::path cfg_dir  = fs::path(root) / "runtime" / "reims-ctl-config";
    fs::path qemu_dir = data_dir / "qemu";
    fs::create_directories(qemu_dir, ec);
    fs::create_directories(cfg_dir, ec);
    fs::create_directories(fs::path(root) / "logs", ec);

    fs::path cur_link = qemu_dir / "current";
    // If current is missing or is a dangling symlink (e.g. AppImage remounted at new /tmp/.mount_*), refresh it
    if (!fs::exists(cur_link / "bin" / "qemu-system-x86_64", ec)) {
        std::string bundled = core::resolve_bundled_qemu_dir();
        if (!bundled.empty() && bundled != cur_link.string() &&
            fs::exists(fs::path(bundled) / "bin" / "qemu-system-x86_64", ec)) {
            fs::path target = fs::weakly_canonical(bundled, ec);
            if (ec) target = bundled;
            fs::remove_all(cur_link, ec);
            fs::create_directory_symlink(target, cur_link, ec);
        }
    }

    // Seed bundled ambrosia ARM64 translator into REIMS_CTL_DATA_DIR if not yet present
    fs::path dst_amb = data_dir / "ambrosia";
    fs::path src_amb = fs::path(core::resolve_bundle_root()) / "reims-ctl" / "ambrosia";
    if (!fs::exists(dst_amb, ec) && fs::is_directory(src_amb, ec)) {
        fs::create_directories(dst_amb, ec);
        for (const auto& entry : fs::directory_iterator(src_amb, ec)) {
            if (entry.is_regular_file(ec)) {
                fs::copy_file(entry.path(), dst_amb / entry.path().filename(),
                              fs::copy_options::overwrite_existing, ec);
            }
        }
    }
}

RuntimeHost::RuntimeHost(std::string root, std::string vm) : root_(std::move(root)), vm_(std::move(vm)) {
    vm_dir_ = root_ + "/runtime/reims-ctl/vms/" + vm_;
    reims_ctl_ = core::resolve_internal_bin("reims-ctl");
    ensure_reims_layout(root_);
}

std::string RuntimeHost::qmp_socket() const {
    return core::resolve_reims_qmp_socket(vm_dir_, vm_);
}

int RuntimeHost::reims(const std::string& args, std::string* out) const {
    ensure_reims_layout(root_);
    std::string util_bin = core::resolve_internal_bin("reims-util");
    std::string ctl_dir = fs::path(reims_ctl_).parent_path().string();
    std::string cmd = "\"" + reims_ctl_ + "\" " + args;

    int pipefd[2]{-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) return -1;

    pid_t child = ::fork();
    if (child < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return -1;
    }

    if (child == 0) {
        ::close(pipefd[0]);
        int dn = ::open("/dev/null", O_RDONLY);
        if (dn >= 0) { ::dup2(dn, STDIN_FILENO); ::close(dn); }
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);

        ::setenv("XDG_DATA_HOME", (root_ + "/runtime").c_str(), 1);
        ::setenv("XDG_CACHE_HOME", (root_ + "/cache").c_str(), 1);
        ::setenv("REIMS_CTL_DATA_DIR", (root_ + "/runtime/reims-ctl").c_str(), 1);
        ::setenv("REIMS_CTL_CONFIG_DIR", (root_ + "/runtime/reims-ctl-config").c_str(), 1);
        if (::access(util_bin.c_str(), X_OK) == 0) {
            ::setenv("REIMS_CTL_UTIL", util_bin.c_str(), 1);
        }
        std::string cur_path = core::env_str("PATH");
        ::setenv("PATH", (ctl_dir + ":" + cur_path).c_str(), 1);

        std::error_code ec;
        fs::create_directories(root_, ec);
        if (::chdir(root_.c_str()) != 0) {}

        ::execl("/bin/sh", "sh", "-c", ("exec " + cmd).c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }

    ::close(pipefd[1]);
    std::string acc;
    char chunk[2048];
    ssize_t n = 0;
    while ((n = ::read(pipefd[0], chunk, sizeof(chunk))) > 0) {
        acc.append(chunk, static_cast<size_t>(n));
    }
    ::close(pipefd[0]);

    int st = 0;
    ::waitpid(child, &st, 0);
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;

    std::error_code ec;
    fs::create_directories(root_ + "/logs", ec);
    std::ofstream(root_ + "/logs/runtime.log", std::ios::app)
        << "reims-ctl " << args << " -> " << code << "\n" << acc << "\n";
    if (out) *out = acc;
    return code;
}

uint32_t RuntimeHost::pid() const {
    std::ifstream f(vm_dir_ + "/qemu.pid");
    uint32_t p = 0;
    if (!(f >> p) || !p) return 0;
    if (::kill(static_cast<pid_t>(p), 0) != 0) return 0;
    std::ifstream comm("/proc/" + std::to_string(p) + "/comm");
    std::string cname;
    std::getline(comm, cname);
    if (!cname.empty() && cname.find("qemu") == std::string::npos) return 0;
    return p;
}

bool RuntimeHost::qmp(const std::string& json, std::string& resp, uint32_t timeout_ms) const {
    return wsm::core::QmpUnixClient(qmp_socket()).execute(json, resp, timeout_ms);
}

RtStatus RuntimeHost::status() const {
    RtStatus s;
    if (!fs::exists(vm_dir_ + "/vm.toml")) { s.state = RtState::NotInstalled; return s; }
    s.pid = pid();
    if (!s.pid && !fs::exists(qmp_socket())) return s;
    std::string r;
    if (!qmp("{\"execute\":\"query-status\"}", r, 1500)) s.state = s.pid ? RtState::Starting : RtState::Off;
    else if (r.find("\"running\": true") != std::string::npos || r.find("\"running\":true") != std::string::npos) s.state = RtState::Running;
    else if (r.find("\"paused\"") != std::string::npos) s.state = RtState::Paused;
    else if (r.find("shutdown") != std::string::npos) s.state = RtState::Stopping;
    else s.state = RtState::Starting;

    if (!s.pid) return s;
    std::ifstream statm("/proc/" + std::to_string(s.pid) + "/statm");
    uint64_t total_pages = 0, rss_pages = 0;
    if (statm >> total_pages >> rss_pages) {
        long page_sz = ::sysconf(_SC_PAGESIZE);
        if (page_sz > 0) {
            s.working_set_mb = (rss_pages * static_cast<uint64_t>(page_sz)) >> 20;
        }
    }
    return s;
}

bool RuntimeHost::pause(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"stop\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::resume(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"cont\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::ensure_running(std::string& err, uint64_t* took_ms) {
    auto t0 = std::chrono::steady_clock::now();
    auto done = [&] {
        if (took_ms) {
            *took_ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count());
        }
        return true;
    };
    auto st = status();
    if (st.state == RtState::NotInstalled) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "/runtime/config/setup-running")) { err = "macOS is still being set up."; return false; }
    if (st.state == RtState::Running || st.state == RtState::Starting) return done();
    if (st.state == RtState::Paused) { if (!resume(err)) return false; return done(); }
    std::lock_guard<std::mutex> l(mu_);
    apply_profile();
    std::string out;
    if (reims("start " + vm_, &out) != 0) {
        err = "The macOS runtime didn't start" + (out.empty() ? "." : (": " + out));
        return false;
    }
    return done();
}

void RuntimeHost::apply_profile() {
    const std::string mark = vm_dir_ + "/wsm-profile";
    std::string all;
    {
        std::ifstream toml(vm_dir_ + "/vm.toml");
        all.assign(std::istreambuf_iterator<char>(toml), std::istreambuf_iterator<char>());
    }
    if (all.find("REIMS_VGPU_WINDOW = \"0\"") == std::string::npos) {
        reims("set " + vm_ + " --env REIMS_VGPU_WINDOW=0");
    }
    std::string sock_dir = core::resolve_runtime_sock_dir();
    std::string in_sock = sock_dir + "/wsml-in.sock";
    std::string cap_sock = sock_dir + "/wsml-cap.sock";
    if (all.find(cap_sock) == std::string::npos) {
        reims("set " + vm_ + " --extra-args \"-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on"
              " -qmp unix:" + in_sock + ",server=on,wait=off -qmp unix:" + cap_sock + ",server=on,wait=off\"");
    }
    std::string v = profile_state();
    if (v.empty() || v == "0") {
        v = "1";
        std::ofstream(mark, std::ios::trunc) << v << "\n";
    }
    if (v == "1" && fs::exists(root_ + "/runtime/config/runtime-ready.json") &&
        reims("set " + vm_ + " --disk-controller virtio") == 0) {
        std::ofstream(mark, std::ios::trunc) << "2-trial\n";
    }
}

std::string RuntimeHost::profile_state() const {
    std::ifstream in(vm_dir_ + "/wsm-profile");
    std::string v;
    std::getline(in, v);
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}

void RuntimeHost::confirm_disk_profile(bool came_up) {
    if (profile_state() != "2-trial") return;
    const std::string mark = vm_dir_ + "/wsm-profile";
    if (came_up) { std::ofstream(mark, std::ios::trunc) << "2\n"; return; }
    std::string e;
    {
        std::lock_guard<std::mutex> l(mu_);
        reims("stop " + vm_ + " --force");
        reims("set " + vm_ + " --disk-controller ahci");
        std::ofstream(mark, std::ios::trunc) << "2-ahci\n";
    }
    ensure_running(e);
}

bool RuntimeHost::compact(std::string& err, uint64_t* before_bytes, uint64_t* after_bytes) {
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "The runtime must be stopped first."; return false; }
    ensure_reims_layout(root_);
    std::string bin = core::resolve_bundled_qemu_dir() + "/bin/qemu-img";
    if (::access(bin.c_str(), X_OK) != 0) bin = "qemu-img";

    const std::string disk = vm_dir_ + "/disk.qcow2";
    const std::string tmp  = vm_dir_ + "/disk.compact.qcow2";
    const std::string old  = vm_dir_ + "/disk.old.qcow2";
    std::error_code ec;
    uint64_t before = fs::file_size(disk, ec);
    if (ec) { err = "The runtime's disk wasn't found."; return false; }

    auto space = fs::space(vm_dir_, ec);
    if (!ec && space.available < before / 2) { err = "Not enough free space to compact the runtime."; return false; }
    fs::remove(tmp, ec);

    auto run_img = [](const std::vector<std::string>& args, uint32_t timeout_s) -> int {
        pid_t p = ::fork();
        if (p < 0) return -1;
        if (p == 0) {
            ::setpriority(PRIO_PROCESS, 0, 10);
            int dn = ::open("/dev/null", O_RDWR);
            if (dn >= 0) { ::dup2(dn, STDIN_FILENO); ::dup2(dn, STDOUT_FILENO); ::dup2(dn, STDERR_FILENO); ::close(dn); }
            std::vector<char*> cargs;
            for (const auto& s : args) cargs.push_back(const_cast<char*>(s.c_str()));
            cargs.push_back(nullptr);
            ::execvp(cargs[0], cargs.data());
            ::_exit(127);
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
        int st = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            if (::waitpid(p, &st, WNOHANG) == p) return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        ::kill(p, SIGKILL);
        ::waitpid(p, &st, 0);
        return 124;
    };

    int rc = run_img({bin, "convert", "-c", "-m", "8", "-W", "-O", "qcow2", "-o", "compression_type=zstd", disk, tmp}, 3 * 3600);
    if (rc != 0 || run_img({bin, "check", "-q", tmp}, 1800) != 0) {
        fs::remove(tmp, ec);
        err = "The runtime's disk couldn't be compacted.";
        return false;
    }
    fs::remove(old, ec);
    fs::rename(disk, old, ec);
    if (ec) { fs::remove(tmp, ec); err = "The runtime's disk is in use."; return false; }
    fs::rename(tmp, disk, ec);
    if (ec) { std::error_code e2; fs::rename(old, disk, e2); err = "The compacted disk couldn't be put in place."; return false; }
    fs::remove(old, ec);
    if (before_bytes) *before_bytes = before;
    if (after_bytes) *after_bytes = fs::file_size(disk, ec);
    return true;
}

bool RuntimeHost::force_stop(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    auto gone = [this] {
        std::string r;
        return pid() == 0 && !qmp("{\"execute\":\"query-status\"}", r, 1000);
    };
    auto wait_gone = [&](int seconds) {
        for (int i = 0; i < seconds * 4; ++i) {
            if (gone()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        return gone();
    };
    if (gone()) return true;
    const uint32_t known_pid = pid();
    reims("stop " + vm_ + " --force");
    if (wait_gone(15)) return true;
    std::string r;
    qmp("{\"execute\":\"quit\"}", r, 3000);
    if (wait_gone(10)) return true;
    if (known_pid) {
        std::ifstream comm("/proc/" + std::to_string(known_pid) + "/comm");
        std::string cname;
        std::getline(comm, cname);
        if (cname.find("qemu") != std::string::npos) ::kill(static_cast<pid_t>(known_pid), SIGKILL);
        if (wait_gone(5)) return true;
    }
    err = "The macOS runtime (QEMU) is still running.";
    return false;
}

bool RuntimeHost::shutdown(std::string& err, uint32_t expected_pid) {
    std::lock_guard<std::mutex> l(mu_);
    err.clear();
    const uint32_t original_pid = expected_pid ? expected_pid : pid();
    auto gone = [&] {
        if (original_pid != 0) {
            // Keep checking the original process even if reims removed the PID file.
            std::ifstream stat("/proc/" + std::to_string(original_pid) + "/stat");
            std::string line;
            if (std::getline(stat, line)) {
                const auto name_end = line.rfind(')');
                if (name_end == std::string::npos || name_end + 2 >= line.size()) return false;
                const char state = line[name_end + 2];
                if (state != 'Z' && state != 'X') return false;
            }
        }
        std::string response;
        return !qmp("{\"execute\":\"query-status\"}", response, 1000);
    };
    if (gone()) return true;
    std::string r;
    qmp("{\"execute\":\"cont\"}", r);
    const int result = reims("stop " + vm_);
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (gone()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (gone()) return true;
    err = result == 0 ? "The macOS process is still running." : "macOS did not shut down cleanly.";
    return false;
}

} // namespace wsm::runtime
