#pragma once
// Automated, headless macOS provisioning for WSML on Linux KVM + reims-vgpu.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime {

enum class ProvState {
    Idle, Preparing, Downloading, CreatingRuntime, BootingRecovery, PreparingDisk,
    CopyingInstaller, Installing, FirstBoot, Finishing, Ready, Failed
};

struct ProvSnapshot {
    ProvState state = ProvState::Idle;
    double percent = 0;
    std::string title, detail, error;
};

struct ProvPlan {
    bool reuse_installer = false;
    bool kvm_ready = false;
    std::string installer_path, macos_name = "macOS Tahoe";
    uint64_t download_bytes = 0, disk_needed_bytes = 0, free_bytes = 0;
    std::string drive;
    int minutes = 35;
};

class Provisioner {
public:
    explicit Provisioner(std::string wsm_root);
    ~Provisioner();

    ProvPlan plan() const;
    bool begin(bool license_accepted, std::string& err);
    ProvSnapshot snapshot() const;
    std::string to_json() const;
    bool busy() const { return running_.load(); }
    // Stops a running setup: kills the reims-ctl child (and its downloads) and unwinds the worker
    // at its next wait. Returns false if the worker did not stop within timeout_ms.
    bool cancel(uint32_t timeout_ms = 30000);
    bool repair_first_boot(const std::string& vm, int ssh_port, std::string& err);
    // The last "reims-ctl: <reason>" line of a failed reims-ctl run, without the prefix and capped
    // in length; empty when the output has no such line (e.g. it only holds progress lines).
    static std::string tool_error_line(const std::string& output);

private:
    void run();
    void set(ProvState s, double pct, const std::string& title, const std::string& detail = {});
    void fail(const std::string& why);
    bool step_create_runtime();
    bool step_boot_recovery();
    bool step_install();
    bool step_wait_first_boot(bool resumed);
    std::string installed_marker() const;
    std::string configured_marker() const;
    bool step_first_boot_setup();
    bool first_sign_in();
    bool step_finish();

    bool make_payload(std::string& dir, std::string& err);
    bool boot_into_recovery();
    bool restart_vm();
    struct SetupLock {
        explicit SetupLock(const std::string& root);
        ~SetupLock();
        std::string path_;
    };
    bool ssh_ok(uint32_t timeout_ms) const;
    bool click_blue_button();

    int reims(const std::string& args, std::string* out = nullptr) const;
    bool vm_running() const;
    std::string qmp_sock() const;
    bool screen_dump(std::vector<uint8_t>& rgb, int& w, int& h) const;
    double screen_fraction_nonblack() const;
    bool open_recovery_terminal();
    bool terminal_visible() const;
    bool guest_shell(const std::string& cmd);
    uint64_t disk_bytes() const;
    void log(const std::string& line) const;

    std::string root_, vm_dir_, reims_ctl_, share_dir_;
    std::string vm_ = "wsm-default";
    int ssh_port_ = 2222;
    mutable std::mutex mu_;
    mutable ProvSnapshot snap_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    mutable std::atomic<int> child_pgid_{0};
    std::thread worker_;
};

const char* prov_state_name(ProvState s);

} // namespace wsm::runtime
