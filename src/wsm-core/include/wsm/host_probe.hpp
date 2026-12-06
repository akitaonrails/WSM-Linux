#pragma once
#include "wsm/paths.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::core {

struct KvmCapabilities {
    bool dev_kvm_present = false;
    bool dll_present = false;               // Compat alias for dev_kvm_present
    bool hypervisor_present = false;        // KVM_GET_API_VERSION == 12
    bool partition_create_verified = false; // Live KVM_CREATE_VM + KVM_CREATE_VCPU ioctl verified
    bool udmabuf_accessible = false;        // /dev/udmabuf readable & writable
    bool kernel_supported = false;          // Linux >= 7.2 required by reims-vgpu
    std::string kernel_release;
    uint32_t api_version = 0;
    uint64_t vm_max_map_count = 0;
    uint64_t recommended_max_map_count = 0;
    std::string error_detail;
};

using WhpxCapabilities = KvmCapabilities;

struct GpuAdapterInfo {
    std::string name;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint64_t dedicated_vram_bytes = 0;
    bool vulkan_supported = false;
    uint32_t vulkan_api_major = 0;
    uint32_t vulkan_api_minor = 0;
    uint32_t vulkan_api_patch = 0;
    bool ext_external_memory_fd = false;
    bool ext_external_memory_dmabuf = false;
    bool ext_external_semaphore_fd = false;
    bool ext_wayland_surface = false;
    bool is_discrete = false;
    bool is_software = false;
};

struct HostSystemReport {
    std::string os_version;
    std::string kernel_release;
    std::string desktop_session;
    bool hyprland_active = false;
    std::string cpu_name;
    uint32_t logical_cpus = 0;
    uint64_t total_ram_bytes = 0;
    uint64_t avail_ram_bytes = 0;
    KvmCapabilities kvm;
    GpuAdapterInfo primary_gpu;
    std::string wsm_root;
    uint64_t storage_free_bytes = 0;
};

KvmCapabilities probe_kvm(bool verify_vm_lifecycle = true);
inline KvmCapabilities probe_whpx(bool verify_vm_lifecycle = true) {
    return probe_kvm(verify_vm_lifecycle);
}
GpuAdapterInfo probe_primary_gpu();
HostSystemReport probe_host_system(const std::string& wsm_root = wsm::core::resolve_wsm_root());
std::vector<std::string> host_readiness_issues(const HostSystemReport& r);
std::string host_report_to_json(const HostSystemReport& r);

} // namespace wsm::core
