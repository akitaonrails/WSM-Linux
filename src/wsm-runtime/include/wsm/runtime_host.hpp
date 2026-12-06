#pragma once
// RuntimeHost — single owner of the macOS runtime's lifecycle on Linux KVM + reims-vgpu.
#include <cstdint>
#include <mutex>
#include <string>

namespace wsm::runtime {

enum class RtState { NotInstalled, Off, Starting, Running, Paused, Stopping };

struct RtStatus {
    RtState state = RtState::Off;
    uint32_t pid = 0;
    uint64_t working_set_mb = 0;
};

class RuntimeHost {
public:
    explicit RuntimeHost(std::string wsm_root, std::string vm = "wsm-default");

    RtStatus status() const;
    bool ensure_running(std::string& err, uint64_t* took_ms = nullptr);
    bool pause(std::string& err);
    bool resume(std::string& err);
    bool shutdown(std::string& err, uint32_t expected_pid = 0);
    // Stops QEMU without waiting on the guest (used before deleting the runtime): reims-ctl stop
    // --force, then QMP quit, then SIGKILL of the verified qemu process. True once QEMU is gone.
    bool force_stop(std::string& err);
    bool compact(std::string& err, uint64_t* before_bytes = nullptr, uint64_t* after_bytes = nullptr);
    std::string profile_state() const;
    void confirm_disk_profile(bool came_up);
    bool qmp(const std::string& json, std::string& resp, uint32_t timeout_ms = 3000) const;
    std::string vm_dir() const { return vm_dir_; }
    std::string qmp_socket() const;

    static void ensure_reims_layout(const std::string& root);

private:
    int reims(const std::string& args, std::string* out = nullptr) const;
    void apply_profile();
    uint32_t pid() const;

    std::string root_, vm_, vm_dir_, reims_ctl_;
    mutable std::mutex mu_;
};

const char* rt_state_name(RtState s);

} // namespace wsm::runtime
