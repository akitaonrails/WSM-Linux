#include "wsm/provisioner.hpp"
#include "wsm/provision_recovery_checks.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/runtime_host.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <random>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

// Setup runs on its own worker thread. Provisioner::cancel() raises the flag that worker points
// t_cancel at; every wait inside setup goes through sleep_ms(), which then unwinds the worker by
// throwing SetupCancelled. Other threads (HTTP handlers calling plan() or repair_first_boot())
// have no t_cancel, so they never see the exception.
struct SetupCancelled {};
thread_local const std::atomic<bool>* t_cancel = nullptr;

bool cancel_requested() { return t_cancel && t_cancel->load(); }

void sleep_ms(uint32_t ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        if (cancel_requested()) throw SetupCancelled{};
        const auto now = std::chrono::steady_clock::now();
        if (now >= end) return;
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(end - now, std::chrono::milliseconds(100)));
    }
}

std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o.push_back('\\'); o.push_back(c); }
        else if (c == '\n') o += "\\n";
        else if (static_cast<unsigned char>(c) >= 0x20) o.push_back(c);
    }
    return o;
}

constexpr const char* kColourFns =
    "G(){ printf '\\033[42m'; printf '\\033[2J\\033[3J\\033[H'; i=0; while [ $i -lt 40 ]; do printf '%130s\\n' ''; i=$((i+1)); done; printf '\\033[0m'; };"
    "R(){ printf '\\033[41m'; printf '\\033[2J\\033[3J\\033[H'; i=0; while [ $i -lt 40 ]; do printf '%130s\\n' ''; i=$((i+1)); done; printf '\\033[0m'; };";

enum class Verdict { None, Green, Red };

int run_quiet(const std::string& cmdline, uint32_t timeout_ms) {
    pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int dn = ::open("/dev/null", O_RDWR);
        if (dn >= 0) {
            ::dup2(dn, STDIN_FILENO);
            ::dup2(dn, STDOUT_FILENO);
            ::dup2(dn, STDERR_FILENO);
            ::close(dn);
        }
        ::execl("/bin/sh", "sh", "-c", cmdline.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int st = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        if (::waitpid(pid, &st, WNOHANG) == pid) {
            return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
        }
        if (cancel_requested()) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &st, 0);
            throw SetupCancelled{};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(pid, SIGKILL);
    ::waitpid(pid, &st, 0);
    return 255;
}

std::string read_all(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string kcpassword(const std::string& pw) {
    static const unsigned char key[] = {0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F};
    std::string b = pw + '\0';
    while (b.size() % 12) b.push_back('\0');
    for (size_t i = 0; i < b.size(); ++i) {
        b[i] = static_cast<char>(static_cast<unsigned char>(b[i]) ^ key[i % sizeof(key)]);
    }
    return b;
}

Verdict read_verdict(const std::vector<uint8_t>& px, int w, int h) {
    size_t green = 0, red = 0, total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; i += 3) {
        int r = px[i * 3], g = px[i * 3 + 1], b = px[i * 3 + 2];
        if (g > 120 && g > r + 40 && g > b + 40) ++green;
        else if (r > 140 && r > g + 50 && r > b + 50) ++red;
    }
    double gf = green / (total / 3.0), rf = red / (total / 3.0);
    if (gf > 0.04 && gf > rf) return Verdict::Green;
    if (rf > 0.04) return Verdict::Red;
    return Verdict::None;
}

Verdict wait_verdict(const std::function<bool(std::vector<uint8_t>&, int&, int&)>& dump,
                     int timeout_s, const std::function<void(int)>& tick) {
    for (int t = 0; t < timeout_s; t += 3) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (dump(px, w, h)) {
            auto v = read_verdict(px, w, h);
            if (v != Verdict::None) return v;
        }
        if (tick) tick(t);
        sleep_ms(3000);
    }
    return Verdict::None;
}

} // namespace

const char* prov_state_name(ProvState s) {
    switch (s) {
        case ProvState::Idle: return "idle";
        case ProvState::Preparing: return "preparing";
        case ProvState::Downloading: return "downloading";
        case ProvState::CreatingRuntime: return "creating";
        case ProvState::BootingRecovery: return "booting";
        case ProvState::PreparingDisk: return "disk";
        case ProvState::CopyingInstaller: return "copying";
        case ProvState::Installing: return "installing";
        case ProvState::FirstBoot: return "first_boot";
        case ProvState::Finishing: return "finishing";
        case ProvState::Ready: return "ready";
        case ProvState::Failed: return "failed";
    }
    return "unknown";
}

Provisioner::Provisioner(std::string root) : root_(std::move(root)) {
    vm_dir_ = root_ + "/runtime/reims-ctl/vms/wsm-default";
    reims_ctl_ = core::resolve_internal_bin("reims-ctl");
    share_dir_ = root_ + "/fs";
    if (fs::exists(root_ + "/runtime/config/runtime-ready.json")) {
        snap_.state = ProvState::Ready;
        snap_.percent = 100;
        snap_.title = "macOS is ready";
    }
}

Provisioner::~Provisioner() {
    if (worker_.joinable()) worker_.detach();
}

std::string Provisioner::qmp_sock() const {
    return core::resolve_reims_qmp_socket(vm_dir_, vm_);
}

void Provisioner::log(const std::string& line) const {
    std::error_code ec;
    fs::create_directories(root_ + "/logs", ec);
    std::ofstream f(root_ + "/logs/provision.log", std::ios::app);
    std::time_t now = std::time(nullptr);
    std::tm lt{};
    ::localtime_r(&now, &lt);
    char ts[32];
    std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d ", lt.tm_hour, lt.tm_min, lt.tm_sec);
    f << ts << line << "\n";
}

void Provisioner::set(ProvState s, double pct, const std::string& title, const std::string& detail) {
    std::lock_guard<std::mutex> l(mu_);
    snap_.state = s;
    snap_.percent = pct;
    snap_.title = title;
    snap_.detail = detail;
    log(std::string("[") + prov_state_name(s) + "] " + title + (detail.empty() ? "" : " — " + detail));
}

void Provisioner::fail(const std::string& why) {
    {
        std::lock_guard<std::mutex> l(mu_);
        snap_.state = ProvState::Failed;
        snap_.error = why;
    }
    log("[failed] " + why);
}

ProvSnapshot Provisioner::snapshot() const {
    std::lock_guard<std::mutex> l(mu_);
    return snap_;
}

std::string Provisioner::to_json() const {
    auto s = snapshot();
    std::ostringstream o;
    o << "{\"state\":\"" << prov_state_name(s.state) << "\",\"percent\":" << s.percent
      << ",\"title\":\"" << esc(s.title) << "\",\"detail\":\"" << esc(s.detail)
      << "\",\"error\":\"" << esc(s.error) << "\",\"busy\":" << (running_ ? "true" : "false") << "}";
    return o.str();
}

ProvPlan Provisioner::plan() const {
    ProvPlan p;
    const auto kvm = wsm::core::probe_kvm(true);
    p.kvm_ready = kvm.hypervisor_present && kvm.partition_create_verified && kvm.kernel_supported;
    std::error_code ec;
    fs::path inst = fs::path(root_) / "runtime" / "reims-ctl" / "installers";
    for (auto& e : fs::directory_iterator(inst, ec)) {
        auto n = e.path().filename().string();
        if (n.find("-offline-installer.img") != std::string::npos && n.find(".part") == std::string::npos &&
            e.file_size(ec) > 10ull * 1000 * 1000 * 1000) {
            p.reuse_installer = true;
            p.installer_path = e.path().string();
            if (n.rfind("macOS-", 0) == 0) {
                auto rest = n.substr(6);
                auto dash = rest.find('-');
                if (dash != std::string::npos) {
                    p.macos_name = "macOS " + rest.substr(0, dash) + " " +
                                   rest.substr(dash + 1, rest.find('-', dash + 1) - dash - 1);
                }
            }
        }
    }
    p.download_bytes = p.reuse_installer ? 0 : 19700000000ull;
    p.disk_needed_bytes = (p.reuse_installer ? 0 : 19700000000ull) + 40000000000ull;
    p.drive = root_;

    fs::path check_dir = root_;
    while (!check_dir.empty() && !fs::exists(check_dir, ec)) {
        if (check_dir == check_dir.parent_path()) break;
        check_dir = check_dir.parent_path();
    }
    auto sp = fs::space(check_dir.empty() ? "/" : check_dir, ec);
    if (!ec) p.free_bytes = sp.available;
    p.minutes = p.reuse_installer ? 25 : 45;
    return p;
}

int Provisioner::reims(const std::string& args, std::string* out) const {
    RuntimeHost::ensure_reims_layout(root_);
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
        ::setpgid(0, 0);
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

    ::setpgid(child, child);  // also from the parent, so cancel() never races the child's own call
    child_pgid_.store(child);
    if (cancel_requested()) ::kill(-child, SIGTERM);
    ::close(pipefd[1]);
    std::string acc;
    char chunk[4096];
    ssize_t n = 0;
    while ((n = ::read(pipefd[0], chunk, sizeof(chunk))) > 0) {
        acc.append(chunk, static_cast<size_t>(n));
        auto pct = acc.rfind('%');
        if (pct != std::string::npos && pct >= 2) {
            size_t b = pct;
            while (b > 0 && (std::isdigit(static_cast<unsigned char>(acc[b - 1])) || acc[b - 1] == '.')) --b;
            if (b < pct) {
                double v = std::atof(acc.substr(b, pct - b).c_str());
                std::lock_guard<std::mutex> l(mu_);
                if (snap_.state == ProvState::Downloading) snap_.percent = 2 + v * 0.38;
            }
        }
    }
    ::close(pipefd[0]);

    int st = 0;
    ::waitpid(child, &st, 0);
    child_pgid_.store(0);
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    if (cancel_requested()) {
        log("reims-ctl " + args + " stopped: setup cancelled");
        throw SetupCancelled{};
    }
    log("reims-ctl " + args + " -> " + std::to_string(code) + "\n" +
        acc.substr(acc.size() > 4000 ? acc.size() - 4000 : 0));
    if (out) *out = acc;
    return code;
}

bool Provisioner::vm_running() const {
    std::string resp;
    return wsm::core::QmpUnixClient(qmp_sock()).execute("{\"execute\":\"query-status\"}", resp, 1500);
}

uint64_t Provisioner::disk_bytes() const {
    std::error_code ec;
    auto s = fs::file_size(vm_dir_ + "/disk.qcow2", ec);
    return ec ? 0 : s;
}

bool Provisioner::screen_dump(std::vector<uint8_t>& rgb, int& w, int& h) const {
    std::string tmp_dir = core::resolve_runtime_sock_dir();
    std::string ppm = tmp_dir + "/prov_screen.ppm", err;
    if (!wsm::core::QmpUnixClient(qmp_sock()).capture_screendump_ppm(ppm, err)) return false;
    std::ifstream f(ppm, std::ios::binary);
    std::string magic; int maxv = 0;
    f >> magic >> w >> h >> maxv; f.get();
    if (magic != "P6" || w <= 0 || h <= 0) return false;
    rgb.resize(static_cast<size_t>(w) * h * 3);
    f.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    return static_cast<size_t>(f.gcount()) == rgb.size();
}

double Provisioner::screen_fraction_nonblack() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return -1;
    size_t lit = 0, total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; i += 7) {
        if (px[i * 3] + px[i * 3 + 1] + px[i * 3 + 2] > 60) ++lit;
    }
    return static_cast<double>(lit) / (total / 7.0);
}

bool Provisioner::guest_shell(const std::string& cmd) {
    wsm::core::QmpUnixClient q(qmp_sock());
    std::string line = std::string(kColourFns) + " printf '\\033[0m'; printf '\\033[2J\\033[3J\\033[H'; ( " + cmd + " ) && G || R";
    log("guest$ " + cmd);
    q.send_key_combo({"ctrl", "c"}, 40);
    sleep_ms(200);
    if (!q.type_ascii_text("\nprintf '\\033[0m\\033[2J\\033[3J\\033[H'\n")) return false;
    for (int i = 0; i < 60; ++i) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (screen_dump(px, w, h) && read_verdict(px, w, h) == Verdict::None) break;
        sleep_ms(1000);
    }
    return q.type_ascii_text(line + "\n");
}

bool Provisioner::terminal_visible() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return false;
    size_t hit = 0, n = 0;
    for (int y = 0; y < h; y += 6) {
        for (int x = 0; x < w; x += 6, ++n) {
            const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
            if (std::abs(p[0] - 38) <= 9 && std::abs(p[1] - 44) <= 9 && std::abs(p[2] - 56) <= 9 && p[2] >= p[0] + 10) ++hit;
        }
    }
    return n && hit * 20 > n;
}

bool Provisioner::open_recovery_terminal() {
    wsm::core::QmpUnixClient q(qmp_sock());
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    for (int attempt = 0; attempt < 4; ++attempt) {
        q.send_key_qcode("esc");
        sleep_ms(800);
        q.send_key_combo({"shift", "meta_l", "t"}, 100);
        sleep_ms(6000);
        if (!terminal_visible()) {
            q.send_mouse_click(static_cast<int>(122.0 / 872 * 32767), static_cast<int>(7.0 / 492 * 32767));
            sleep_ms(1200);
            q.send_mouse_click(static_cast<int>(125.0 / 872 * 32767), static_cast<int>(48.0 / 492 * 32767));
            sleep_ms(5000);
        }
        if (terminal_visible()) {
            sleep_ms(3000);
            guest_shell("true");
            if (wait_verdict(dump, 30, nullptr) == Verdict::Green) return true;
        }
        log("Terminal not confirmed, retrying");
        q.send_key_qcode("esc");
        sleep_ms(5000);
    }
    return false;
}

bool Provisioner::step_create_runtime() {
    if (fs::exists(vm_dir_ + "/vm.toml")) {
        log("reusing existing runtime definition");
        reims("set wsm-default --env REIMS_VGPU_WINDOW=0");
        return true;
    }
    auto p = plan();
    set(p.reuse_installer ? ProvState::CreatingRuntime : ProvState::Downloading, 2,
        p.reuse_installer ? "Preparing macOS" : "Downloading macOS from Apple",
        p.reuse_installer ? "Using the installer already on this PC" : "About 19.7 GB");

    uint32_t vcpus = 6, ram_mb = 8192;
    core::compute_recommended_guest_resources(vcpus, ram_mb);
    uint32_t ram_gb = std::max(5u, ram_mb / 1024u);

    int rc = reims("create wsm-default --macos tahoe --offline --memory " + std::to_string(ram_gb) +
                   "G --cpus " + std::to_string(vcpus) + " --ssh-port 2222 --network false");
    if (rc != 0) {
        fail("macOS couldn't be prepared. Check the internet connection and free disk space, then try again.");
        return false;
    }
    // Keep reims-graphics-pci 100% headless on Linux Vulkan even during Recovery setup
    reims("set wsm-default --env REIMS_VGPU_WINDOW=0");
    return true;
}

bool Provisioner::step_boot_recovery() {
    set(ProvState::BootingRecovery, 42, "Starting the macOS installer");
    if (!vm_running() && reims("start wsm-default") != 0) {
        fail("The macOS installer didn't start.");
        return false;
    }
    for (int t = 0; t < 600; t += 5) {
        double lit = screen_fraction_nonblack();
        if (lit > 0.02) { sleep_ms(15000); break; }
        sleep_ms(5000);
        if (t >= 595) {
            fail("The macOS installer didn't finish starting within 10 minutes.");
            return false;
        }
    }
    if (!open_recovery_terminal()) {
        fail("WSML couldn't take control of the macOS installer.");
        return false;
    }
    return true;
}

bool Provisioner::step_install(bool preserve_existing) {
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    set(ProvState::PreparingDisk, 46, "Preparing the disk");
    if (preserve_existing) {
        const std::string probe = detail::staged_install_probe;
        if (!guest_shell(probe) || wait_verdict(dump, 90, nullptr) != Verdict::Green) {
            fail("The staged macOS installation could no longer be verified. No disk was erased.");
            return false;
        }
        // Never prepare a disk or copy an installer on this path. Repeat the check in
        // the command that actually starts the installer so a stale receipt is not enough.
        set(ProvState::Installing, 58, "Installing macOS", "Reusing the existing disk and installer");
        if (!guest_shell(probe + " && \"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\" ")) {
            fail("The macOS installer command could not be sent.");
            return false;
        }
        return true;
    }

    guest_shell(
        "if [ -d '/Volumes/Macintosh HD/Applications' ] || [ -d /Volumes/MacintoshHD/Applications ]; then true; else "
        "T=; for d in $(diskutil list internal physical | grep '^/dev/disk' | cut -d' ' -f1); do "
        "diskutil list $d | grep -qE 'OPENCORE|Installer|RECOVERY' || T=$d; done; "
        "[ -n \"$T\" ] && diskutil eraseDisk APFS 'Macintosh HD' GPT $T; fi");
    if (wait_verdict(dump, 180, nullptr) != Verdict::Green) {
        fail("The disk for macOS couldn't be prepared.");
        return false;
    }

    const std::string pick_target =
        "V=; for c in '/Volumes/Macintosh HD' /Volumes/MacintoshHD; do "
        "diskutil info \"$c\" 2>/dev/null | grep -qE '(Volume Read-Only|Read-Only Volume): *No' && V=$c; done; [ -n \"$V\" ]";
    guest_shell(pick_target);
    if (wait_verdict(dump, 60, nullptr) != Verdict::Green) {
        fail("The prepared disk wasn't available to the installer.");
        return false;
    }

    set(ProvState::CopyingInstaller, 50, "Copying the installer", "This takes a few minutes");
    guest_shell(pick_target + " && A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app 2>/dev/null | head -1); "
                "if [ -z \"$A\" ]; then L=\"${V}Applications\"; mkdir -p \"$V/Applications\"; ln -sfn \"$V/Applications\" \"$L\"; "
                "CM_BUILD=CM_BUILD installer -pkg /Volumes/Installer/InstallAssistant.pkg -target \"$V\"; rm -f \"$L\"; "
                "A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app | head -1); fi; "
                "[ -f \"$A/Contents/SharedSupport/SharedSupport.dmg\" ] || { mkdir -p \"$A/Contents/SharedSupport\"; "
                "cp /Volumes/Installer/InstallAssistant.pkg \"$A/Contents/SharedSupport/SharedSupport.dmg\"; }; "
                "chmod -R 755 \"$A\" && [ -x \"$A/Contents/Resources/startosinstall\" ]");
    if (wait_verdict(dump, 1800, [this](int t) {
            std::lock_guard<std::mutex> l(mu_);
            snap_.percent = 50 + std::min(8.0, t / 60.0);
        }) != Verdict::Green) {
        fail("The macOS installer couldn't be copied to the disk.");
        return false;
    }

    set(ProvState::Installing, 58, "Installing macOS", "Your Linux desktop can be used normally meanwhile");
    if (!guest_shell(pick_target + " && A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app | head -1) && "
                "\"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\"")) {
        fail("The macOS installer command could not be sent.");
        return false;
    }
    return true;
}

std::string Provisioner::installed_marker() const {
    // Lives in the VM directory so deleting the runtime also forgets that macOS was installed.
    return vm_dir_ + "/.wsml-macos-installed";
}

std::string Provisioner::install_started_marker() const {
    // This is a receipt, not proof macOS finished installing.
    return vm_dir_ + "/.wsml-install-started";
}

std::string Provisioner::install_retry_marker() const {
    // Recovery positively identified an incomplete install. Retry must reuse the disk.
    return vm_dir_ + "/.wsml-install-retry";
}

std::string Provisioner::configured_marker() const {
    // Written once the Recovery pass has created the runtime's account and turned on remote login.
    return vm_dir_ + "/.wsml-guest-configured";
}

bool Provisioner::step_wait_first_boot(bool resumed) {
    // macOS keeps writing small amounts (logs, Spotlight) even while idle at Setup Assistant, so
    // "settled" means under 256 MiB of growth in the last 4 minutes, not zero growth. Setup
    // Assistant also lets the display sleep, so wake it before judging the screen.
    constexpr uint64_t kSettledGrowth = 256ull * 1024 * 1024;
    constexpr int kWindowSec = 240, kPollSec = 20;
    const uint64_t start = disk_bytes();
    std::deque<uint64_t> window;  // disk size samples covering the last kWindowSec
    for (int t = 0; t < 4 * 3600; t += kPollSec) {
        sleep_ms(kPollSec * 1000);
        if (!vm_running()) {
            log("runtime stopped during install; starting it again");
            reims("start wsm-default");
            window.clear();
            continue;
        }
        const uint64_t now = disk_bytes();
        if (!resumed) {
            double grown = static_cast<double>(now > start ? now - start : 0) / (14.0 * 1024 * 1024 * 1024);
            std::lock_guard<std::mutex> l(mu_);
            snap_.percent = std::max(snap_.percent, std::min(92.0, 58 + grown * 34));
        }
        window.push_back(now);
        if (window.size() <= kWindowSec / kPollSec) continue;
        window.pop_front();
        const bool installed = resumed || (now > start && now - start > 6ull * 1024 * 1024 * 1024);
        const bool settled = now >= window.front() && now - window.front() < kSettledGrowth;
        if (!installed || !settled) continue;
        wsm::core::QmpUnixClient(qmp_sock()).send_key_combo({"shift"}, 30);
        sleep_ms(3000);
        const double lit = screen_fraction_nonblack();
        log("first boot check: lit=" + std::to_string(lit));
        if (lit > 0.05) return true;
    }
    fail("Installing macOS took longer than 4 hours and was stopped.");
    return false;
}

bool Provisioner::make_payload(std::string& dir, std::string& err) {
    const std::string guest = root_ + "/runtime/config/guest";
    const std::string key = guest + "/id_ed25519", pwfile = guest + "/password";
    std::error_code ec;
    fs::create_directories(guest, ec);
    ::chmod(guest.c_str(), 0700);

    if (!fs::exists(key, ec)) {
        int rc = run_quiet("ssh-keygen -q -t ed25519 -N '' -C wsml-runtime -f \"" + key + "\"", 60000);
        if (rc != 0 || !fs::exists(key + ".pub", ec)) {
            err = "OpenSSH client (ssh-keygen) isn't available.";
            return false;
        }
    }
    ::chmod(key.c_str(), 0600);

    std::string pw = read_all(pwfile);
    while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r' || pw.back() == ' ')) pw.pop_back();
    if (pw.empty()) {
        static const char cs[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz23456789";
        std::random_device rd;
        for (int i = 0; i < 20; ++i) pw.push_back(cs[rd() % (sizeof(cs) - 1)]);
        std::ofstream(pwfile, std::ios::binary | std::ios::trunc) << pw;
        ::chmod(pwfile.c_str(), 0600);
    }

    dir = root_ + "/cache/tmp/wsm-payload";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::ofstream(dir + "/authorized_keys", std::ios::binary) << read_all(key + ".pub");
    std::ofstream(dir + "/password", std::ios::binary) << pw;
    std::string kc = kcpassword(pw);
    std::ofstream(dir + "/kcpassword", std::ios::binary).write(kc.data(), static_cast<std::streamsize>(kc.size()));

    std::string setup_sh = core::resolve_guest_script("provision/wsm-offline-setup.sh");
    fs::copy_file(setup_sh, dir + "/wsm-offline-setup.sh", fs::copy_options::overwrite_existing, ec);
    if (ec) {
        err = "WSML's setup script is missing (" + setup_sh + ").";
        return false;
    }
    return true;
}

Provisioner::SetupLock::SetupLock(const std::string& root) : path_(root + "/runtime/config/setup-running") {
    std::error_code ec;
    fs::create_directories(fs::path(path_).parent_path(), ec);
    std::ofstream(path_) << "setup\n";
}
Provisioner::SetupLock::~SetupLock() {
    std::error_code ec;
    fs::remove(path_, ec);
}

bool Provisioner::restart_vm() {
    reims("stop " + vm_ + " --force");
    for (int i = 0; i < 30 && vm_running(); ++i) sleep_ms(1000);
    sleep_ms(3000);
    for (int t = 0; t < 4; ++t) {
        if (reims("start " + vm_) == 0) return true;
        log("start failed, retrying");
        reims("stop " + vm_ + " --force");
        sleep_ms(5000);
    }
    return false;
}

bool Provisioner::boot_into_recovery() {
    wsm::core::QmpUnixClient q(qmp_sock());
    auto key_events = [&](bool down, std::initializer_list<const char*> keys) {
        std::string ev;
        for (const char* k : keys) {
            ev += std::string(ev.empty() ? "" : ",") + "{\"type\":\"key\",\"data\":{\"down\":" +
                  (down ? "true" : "false") + ",\"key\":{\"type\":\"qcode\",\"data\":\"" + k + "\"}}}";
        }
        std::string r;
        q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + ev + "]}}", r, 1000);
    };
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };

    for (int attempt = 0; attempt < 4; ++attempt) {
        if (!restart_vm()) return false;
        for (int i = 0; i < 50; ++i) {
            std::string r;
            if (q.execute("{\"execute\":\"query-status\"}", r, 500)) break;
            sleep_ms(200);
        }
        auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(25)) {
            key_events(true, {"meta_l", "r"});
            sleep_ms(40);
            key_events(false, {"r"});
            sleep_ms(40);
        }
        key_events(false, {"meta_l"});

        auto signature = [&](uint64_t& sig) {
            std::vector<uint8_t> px; int w = 0, h = 0;
            if (!screen_dump(px, w, h)) return false;
            uint64_t s = 1469598103934665603ull; size_t lit = 0, n = 0;
            std::vector<bool> seen(4096, false);
            int colours = 0;
            for (int y = 0; y < h; y += 8) {
                for (int x = 0; x < w; x += 8, ++n) {
                    const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
                    s = (s ^ (p[0] >> 3) ^ ((p[1] >> 3) << 5) ^ ((p[2] >> 3) << 10)) * 1099511628211ull;
                    if (p[0] + p[1] + p[2] > 60) ++lit;
                    int qc = (p[0] >> 4) << 8 | (p[1] >> 4) << 4 | (p[2] >> 4);
                    if (!seen[qc]) { seen[qc] = true; ++colours; }
                }
            }
            sig = (n && lit * 20 > n && colours >= 24) ? s : 0;
            return true;
        };

        uint64_t prev = 0;
        int settled = 0;
        bool opened = false;
        for (int t = 0; t < 300 && !opened; t += 5) {
            sleep_ms(5000);
            uint64_t sig = 0;
            bool got = signature(sig);
            log("recovery wait " + std::to_string(t) + " s: " + (!got ? "no screen" : sig == 0 ? "not a UI yet" : "UI") +
                ", still " + std::to_string(sig != 0 && sig == prev ? settled + 1 : 0));
            if (!got || sig == 0) { settled = 0; prev = 0; continue; }
            settled = (sig == prev) ? settled + 1 : 0;
            prev = sig;
            if (settled < 3) continue;
            for (int tries = 0; tries < 3 && !opened; ++tries) {
                uint64_t before = sig, after = 0;
                q.send_key_qcode("esc");
                sleep_ms(800);
                q.send_key_combo({"shift", "meta_l", "t"}, 100);
                sleep_ms(6000);
                signature(after);
                bool term = terminal_visible();
                log(std::string("terminal shortcut: screen ") + (after != before ? "changed" : "unchanged") +
                    ", terminal " + (term ? "seen" : "not seen"));
                if (after != 0 && after != before && term) opened = true;
            }
            if (!opened) { settled = 0; prev = 0; }
        }
        if (opened) {
            sleep_ms(3000);
            guest_shell("ls /Volumes/*/wsm-offline-setup.sh >/dev/null");
            if (wait_verdict(dump, 60, nullptr) == Verdict::Green) return true;
        }
        log("Recovery Terminal not confirmed (attempt " + std::to_string(attempt + 1) + ")");
    }
    return false;
}

bool Provisioner::ssh_ok(uint32_t timeout_ms) const {
    // -F /dev/null and IdentitiesOnly: use only the runtime's key, never the user's ssh config or
    // agent (an agent with several keys exhausts sshd's MaxAuthTries before this key is offered).
    std::string cmd = "ssh -F /dev/null -i \"" + root_ + "/runtime/config/guest/id_ed25519\"" +
                      " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
                      " -o ConnectTimeout=8 -p " + std::to_string(ssh_port_) +
                      " wsm@127.0.0.1 \"sudo -n true && [ \\\"\\$(stat -f %Su /dev/console)\\\" = wsm ]\"";
    return run_quiet(cmd, timeout_ms) == 0;
}

bool Provisioner::click_blue_button() {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return false;
    long sx = 0, sy = 0, n = 0;
    for (int y = h / 2; y < h; y += 2) {
        for (int x = w / 4; x < w * 3 / 4; x += 2) {
            const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
            if (p[2] > 190 && p[0] < 60 && p[1] > 90 && p[1] < 170) { sx += x; sy += y; ++n; }
        }
    }
    if (n < 150) return false;
    int cx = static_cast<int>(sx / n), cy = static_cast<int>(sy / n);
    log("clicking the blue button at " + std::to_string(cx) + "," + std::to_string(cy));
    wsm::core::QmpUnixClient(qmp_sock()).send_mouse_click(cx * 32767 / w, cy * 32767 / h);
    return true;
}

bool Provisioner::step_first_boot_setup() {
    set(ProvState::FirstBoot, 93, "Setting up macOS for WSML", "Creating the runtime's account");
    if (fs::exists(configured_marker())) {
        log("first-boot setup: macOS was already set up for WSML; going straight to sign-in");
        return first_sign_in();
    }
    std::string dir, err;
    if (!make_payload(dir, err)) { fail(err); return false; }

    reims("stop " + vm_);
    reims("set " + vm_ + " --extra-args \"-drive if=none,id=wsmpayload,driver=vvfat,dir=" + dir +
          ",fat-type=16,label=WSMPAYLOAD,read-only=on -device usb-storage,bus=xhci.0,drive=wsmpayload,removable=on\"");
    bool ok = boot_into_recovery();
    if (ok) {
        set(ProvState::FirstBoot, 95, "Setting up macOS for WSML", "Account, sign-in and remote access");
        auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
        const std::string setup =
            "P=$(dirname \"$(ls /Volumes/*/wsm-offline-setup.sh | head -1)\") && sh \"$P/wsm-offline-setup.sh\"";
        const bool sent = guest_shell(setup + " \"$P\"");
        const auto result = sent ? wait_verdict(dump, 300, nullptr) : Verdict::None;
        ok = result == Verdict::Green;
        if (!ok) {
            err = "macOS couldn't be set up for WSML.";
            const bool verified = read_all(installed_marker()) == "Recovery setup verified\n";
            if (vm_ == "wsm-default" && !verified && result == Verdict::Red &&
                guest_shell(detail::staged_install_probe) &&
                wait_verdict(dump, 60, nullptr) == Verdict::Green) {
                if (std::ofstream(install_retry_marker()) << "Recovery confirmed a staged-only install\n") {
                    log("Recovery identified a staged install with no APFS System or Data volume");
                    err = "macOS installation did not finish. Try again to reuse the existing disk and installer.";
                }
            }
        }
    } else {
        err = "WSML couldn't start macOS's recovery system to finish the setup.";
    }

    if (ok) {
        guest_shell("sync; sync");
        sleep_ms(10000);
        wsm::core::QmpUnixClient q(qmp_sock());
        std::string r;
        q.execute("{\"execute\":\"stop\"}", r, 30000);
        q.execute("{\"execute\":\"quit\"}", r, 30000);
        for (int i = 0; i < 60 && vm_running(); ++i) sleep_ms(1000);
    }
    reims("stop " + vm_ + " --force");
    reims("set " + vm_ + " --extra-args \"\"");
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (!ok) { fail(err); return false; }
    std::ofstream(installed_marker()) << "Recovery setup verified\n";
    fs::remove(install_started_marker(), ec);
    fs::remove(install_retry_marker(), ec);
    std::ofstream(configured_marker()) << "account and remote login set up\n";
    return first_sign_in();
}

bool Provisioner::first_sign_in() {
    set(ProvState::FirstBoot, 96, "Starting macOS", "First sign-in");
    // WSML reaches the runtime over SSH on a forwarded localhost port, which needs the VM's
    // (user-mode, host-only) network. Install and Recovery run with it off.
    reims("set " + vm_ + " --network true");
    if (!restart_vm()) { fail("macOS didn't start after setup."); return false; }
    for (int t = 0; t < 20 * 60; t += 20) {
        if (ssh_ok(20000)) { log("first-boot setup: runtime reachable after " + std::to_string(t) + " s"); return true; }
        if (t >= 120) click_blue_button();
        sleep_ms(20000);
    }
    // Let the next attempt redo the Recovery pass rather than skip it again.
    std::error_code ec;
    fs::remove(configured_marker(), ec);
    fail("macOS started, but WSML couldn't sign in to it.");
    return false;
}

bool Provisioner::repair_first_boot(const std::string& vm, int ssh_port, std::string& err) {
    if (running_.exchange(true)) { err = "Setup is already running."; return false; }
    vm_ = vm;
    ssh_port_ = ssh_port;
    vm_dir_ = root_ + "/runtime/reims-ctl/vms/" + vm;
    { std::lock_guard<std::mutex> l(mu_); snap_ = {}; }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this] {
        SetupLock lock(root_);
        if (step_first_boot_setup()) {
            if (vm_ == "wsm-default" && !fs::exists(root_ + "/runtime/config/runtime-ready.json")) step_finish();
            else set(ProvState::Ready, 100, "macOS is set up for WSML");
        }
        vm_ = "wsm-default";
        ssh_port_ = 2222;
        vm_dir_ = root_ + "/runtime/reims-ctl/vms/wsm-default";
        running_ = false;
    });
    return true;
}

bool Provisioner::step_finish() {
    set(ProvState::Finishing, 98, "Finishing up");
    reims("eject wsm-default");
    reims("set wsm-default --network true");
    reims("set wsm-default --env REIMS_VGPU_WINDOW=0");
    fs::create_directories(root_ + "/runtime/config");
    std::ofstream(root_ + "/runtime/config/runtime-ready.json") << "{\"runtime\":\"full\",\"vm\":\"wsm-default\"}\n";
    set(ProvState::Ready, 100, "macOS is ready");
    return true;
}

bool Provisioner::begin(bool license_accepted, std::string& err) {
    if (!license_accepted) { err = "Apple's license must be accepted before macOS can be installed."; return false; }
    if (running_.exchange(true)) { err = "Setup is already running."; return false; }
    fs::create_directories(root_ + "/runtime/config");
    std::time_t now = std::time(nullptr);
    std::tm lt{};
    ::localtime_r(&now, &lt);
    char ts[40];
    std::snprintf(ts, sizeof(ts), "%04d-%02d-%02dT%02d:%02d:%02d",
                  lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
    std::ofstream(root_ + "/runtime/config/license-acceptance.json")
        << "{\"license\":\"Apple macOS Software License Agreement\",\"accepted\":true,\"accepted_at\":\"" << ts
        << "\",\"accepted_via\":\"Install in WSML setup\"}\n";
    { std::lock_guard<std::mutex> l(mu_); snap_ = {}; }
    if (worker_.joinable()) worker_.join();
    cancel_.store(false);
    worker_ = std::thread([this] {
        t_cancel = &cancel_;
        try {
            SetupLock lock(root_);
            run();
        } catch (const SetupCancelled&) {
            log("setup cancelled");
            std::lock_guard<std::mutex> l(mu_);
            snap_.state = ProvState::Failed;
            snap_.error = "Setup was cancelled.";
        }
        t_cancel = nullptr;
        running_ = false;
    });
    return true;
}

bool Provisioner::cancel(uint32_t timeout_ms) {
    if (!running_.load()) {
        if (worker_.joinable()) worker_.join();
        return true;
    }
    cancel_.store(true);
    // Ask the reims-ctl child to stop for the first half of the timeout, then force it.
    const auto start = std::chrono::steady_clock::now();
    const auto escalate_at = start + std::chrono::milliseconds(timeout_ms / 2);
    const auto deadline = start + std::chrono::milliseconds(timeout_ms);
    while (running_.load()) {
        const auto now = std::chrono::steady_clock::now();
        if (now > deadline) return false;
        if (pid_t g = child_pgid_.load(); g > 0) ::kill(-g, now < escalate_at ? SIGTERM : SIGKILL);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (worker_.joinable()) worker_.join();
    return true;
}

void Provisioner::run() {
    set(ProvState::Preparing, 1, "Checking this Linux host");
    if (::access(reims_ctl_.c_str(), X_OK) != 0) {
        fail("WSML's runtime components (reims-ctl) are missing. Run packaging/build-reims-linux.sh or reinstall WSML.");
        return;
    }
    const auto kvm = wsm::core::probe_kvm(true);
    if (!kvm.hypervisor_present || !kvm.partition_create_verified) {
        log("KVM preflight failed: " + kvm.error_detail);
        fail("Linux KVM is not available (" + kvm.error_detail + "). Enable AMD-V / VT-x in BIOS and add your user to the 'kvm' group.");
        return;
    }
    if (!kvm.kernel_supported) {
        fail("reims-vgpu requires Linux kernel 7.2 or newer (detected " + kvm.kernel_release + ").");
        return;
    }
    if (!step_create_runtime()) return;
    const bool retry_install = detail::should_retry_staged_install(
        fs::exists(install_retry_marker()),
        read_all(installed_marker()) == "Recovery setup verified\n",
        fs::exists(configured_marker()));
    // Legacy builds wrote .wsml-macos-installed at launch, not on completion.
    // In either case resume cautiously and let Recovery verify the installation.
    const bool resumed = !retry_install &&
        (fs::exists(install_started_marker()) || fs::exists(installed_marker()) ||
         fs::exists(configured_marker()));
    if (resumed) {
        log("A macOS install was previously started; resuming at first boot");
        set(ProvState::Installing, 92, "Installing macOS", "Your Linux desktop can be used normally meanwhile");
    } else {
        if (!step_boot_recovery()) return;
        if (!step_install(retry_install)) return;
        if (!(std::ofstream(install_started_marker()) << "installer command submitted\n")) {
            fail("Could not save macOS installation progress.");
            return;
        }
        // Keep a receipt for interrupted attempts. A later Recovery pass can classify it again.
        std::error_code ec;
        fs::remove(install_retry_marker(), ec);
        if (ec) { fail("Could not save macOS installation retry state."); return; }
    }
    // Once the Recovery pass has configured macOS, a restarted setup only needs to sign in.
    if (!fs::exists(configured_marker()) && !step_wait_first_boot(resumed)) return;
    if (!step_first_boot_setup()) return;
    step_finish();
}

} // namespace wsm::runtime
