#include "wsm/host_probe.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace wsm::core {

namespace {

constexpr uint32_t kIntegratedGpu = 1;
constexpr uint32_t kDiscreteGpu = 2;
constexpr uint32_t kVirtualGpu = 3;
constexpr uint32_t kCpuDevice = 4;

int device_preference(uint32_t type) {
    switch (type) {
        case kDiscreteGpu: return 4;
        case kIntegratedGpu: return 3;
        case kVirtualGpu: return 2;
        case kCpuDevice: return 0;
        default: return 1;
    }
}

using VkResult = int32_t;
using VkFlags = uint32_t;
using VkInstance = void*;
using VkPhysicalDevice = void*;

struct VkApplicationInfo {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limits_and_sparse[1024];
};

struct VkMemoryType {
    uint32_t propertyFlags;
    uint32_t heapIndex;
};

struct VkMemoryHeap {
    uint64_t size;
    uint32_t flags;
    uint32_t reserved;
};

struct VkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
};

struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};

using PFN_vkCreateInstance = VkResult(*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void(*)(VkInstance, const void*);
using PFN_vkEnumerateInstanceExtensionProperties = VkResult(*)(const char*, uint32_t*, VkExtensionProperties*);
using PFN_vkEnumeratePhysicalDevices = VkResult(*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using PFN_vkGetPhysicalDeviceProperties = void(*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
using PFN_vkGetPhysicalDeviceMemoryProperties = void(*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
using PFN_vkEnumerateDeviceExtensionProperties = VkResult(*)(VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*);

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string read_cpu_brand_string() {
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("model name", 0) == 0) {
            auto colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name = line.substr(colon + 1);
                while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(0, 1);
                while (!name.empty() && (name.back() == '\r' || name.back() == '\n' || name.back() == ' ')) name.pop_back();
                if (!name.empty()) return name;
            }
        }
    }
    return "Unknown x86_64 CPU";
}

std::string read_os_version() {
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("PRETTY_NAME=", 0) == 0) {
            std::string val = line.substr(12);
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                val = val.substr(1, val.size() - 2);
            }
            return val;
        }
    }
    return "Linux";
}

bool parse_kernel_major_minor(const std::string& rel, int& major, int& minor) {
    major = 0;
    minor = 0;
    return std::sscanf(rel.c_str(), "%d.%d", &major, &minor) == 2;
}

} // namespace

KvmCapabilities probe_kvm(bool verify_vm_lifecycle) {
    KvmCapabilities caps{};

    struct utsname uts{};
    if (::uname(&uts) == 0) {
        caps.kernel_release = uts.release;
        int maj = 0, min = 0;
        if (parse_kernel_major_minor(caps.kernel_release, maj, min)) {
            caps.kernel_supported = (maj > 7) || (maj == 7 && min >= 2);
        }
    }

    caps.udmabuf_accessible = (::access("/dev/udmabuf", R_OK | W_OK) == 0);

    {
        std::ifstream mf("/proc/sys/vm/max_map_count");
        mf >> caps.vm_max_map_count;
        uint32_t vcpus = 0, ram_mb = 8192;
        compute_recommended_guest_resources(vcpus, ram_mb);
        caps.recommended_max_map_count = static_cast<uint64_t>(ram_mb) * 256ULL + 24576ULL;
    }

    int kvm_fd = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm_fd < 0) {
        caps.error_detail = "Cannot open /dev/kvm (R/W). Enable AMD-V / VT-x in BIOS and ensure your user is in the 'kvm' group.";
        return caps;
    }
    caps.dev_kvm_present = true;
    caps.dll_present = true;

    int api = ::ioctl(kvm_fd, KVM_GET_API_VERSION, 0);
    if (api != 12) {
        ::close(kvm_fd);
        caps.error_detail = "Unexpected KVM_GET_API_VERSION: " + std::to_string(api);
        return caps;
    }
    caps.api_version = static_cast<uint32_t>(api);
    caps.hypervisor_present = true;

    if (verify_vm_lifecycle) {
        int vm_fd = ::ioctl(kvm_fd, KVM_CREATE_VM, 0UL);
        if (vm_fd >= 0) {
            int vcpu_fd = ::ioctl(vm_fd, KVM_CREATE_VCPU, 0UL);
            if (vcpu_fd >= 0) {
                caps.partition_create_verified = true;
                ::close(vcpu_fd);
            } else {
                caps.error_detail = "KVM_CREATE_VCPU failed";
            }
            ::close(vm_fd);
        } else {
            caps.error_detail = "KVM_CREATE_VM failed";
        }
    } else {
        caps.partition_create_verified = true;
    }

    ::close(kvm_fd);

    if (caps.partition_create_verified && !caps.udmabuf_accessible) {
        caps.error_detail = "Warning: /dev/udmabuf is not accessible (load udmabuf module and grant kvm group 0660 access).";
    } else if (caps.partition_create_verified && !caps.kernel_supported) {
        caps.error_detail = "Warning: reims-vgpu requires Linux kernel >= 7.2 (detected " + caps.kernel_release + ").";
    }
    return caps;
}

GpuAdapterInfo probe_primary_gpu() {
    GpuAdapterInfo info{};

    void* hVk = ::dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!hVk) hVk = ::dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!hVk) return info;

    auto fnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(::dlsym(hVk, "vkCreateInstance"));
    auto fnDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(::dlsym(hVk, "vkDestroyInstance"));
    auto fnEnumInstExt = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(::dlsym(hVk, "vkEnumerateInstanceExtensionProperties"));
    auto fnEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(::dlsym(hVk, "vkEnumeratePhysicalDevices"));
    auto fnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(::dlsym(hVk, "vkGetPhysicalDeviceProperties"));
    auto fnGetMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(::dlsym(hVk, "vkGetPhysicalDeviceMemoryProperties"));
    auto fnEnumExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(::dlsym(hVk, "vkEnumerateDeviceExtensionProperties"));

    if (fnEnumInstExt) {
        uint32_t icount = 0;
        if (fnEnumInstExt(nullptr, &icount, nullptr) == 0 && icount > 0) {
            std::vector<VkExtensionProperties> iexts(icount);
            if (fnEnumInstExt(nullptr, &icount, iexts.data()) == 0) {
                for (const auto& e : iexts) {
                    if (std::strcmp(e.extensionName, "VK_KHR_wayland_surface") == 0) {
                        info.ext_wayland_surface = true;
                    }
                }
            }
        }
    }

    if (fnCreateInstance && fnDestroyInstance && fnEnumPhys && fnGetProps && fnEnumExt) {
        VkApplicationInfo appInfo{};
        appInfo.sType = 0; // VK_STRUCTURE_TYPE_APPLICATION_INFO
        appInfo.pApplicationName = "WSML";
        appInfo.applicationVersion = 1;
        appInfo.pEngineName = "WSML";
        appInfo.engineVersion = 1;
        appInfo.apiVersion = (1u << 22) | (3u << 12); // Vulkan 1.3

        VkInstanceCreateInfo ci{};
        ci.sType = 1; // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
        ci.pApplicationInfo = &appInfo;

        VkInstance inst = nullptr;
        if (fnCreateInstance(&ci, nullptr, &inst) == 0 && inst != nullptr) {
            uint32_t devCount = 0;
            if (fnEnumPhys(inst, &devCount, nullptr) == 0 && devCount > 0) {
                std::vector<VkPhysicalDevice> devs(devCount);
                if (fnEnumPhys(inst, &devCount, devs.data()) == 0) {
                    VkPhysicalDevice chosen = devs[0];
                    VkPhysicalDeviceProperties chosenProps{};
                    fnGetProps(chosen, &chosenProps);
                    for (auto d : devs) {
                        VkPhysicalDeviceProperties p{};
                        fnGetProps(d, &p);
                        if (device_preference(p.deviceType) > device_preference(chosenProps.deviceType)) {
                            chosen = d;
                            chosenProps = p;
                        }
                    }

                    info.vulkan_supported = true;
                    info.name = chosenProps.deviceName;
                    info.vendor_id = chosenProps.vendorID;
                    info.device_id = chosenProps.deviceID;
                    info.is_discrete = chosenProps.deviceType == kDiscreteGpu;
                    info.is_software = chosenProps.deviceType == kCpuDevice;
                    info.vulkan_api_major = (chosenProps.apiVersion >> 22) & 0x7Fu;
                    info.vulkan_api_minor = (chosenProps.apiVersion >> 12) & 0x3FFu;
                    info.vulkan_api_patch = chosenProps.apiVersion & 0xFFFu;

                    if (fnGetMemProps) {
                        VkPhysicalDeviceMemoryProperties mp{};
                        fnGetMemProps(chosen, &mp);
                        uint64_t best_heap = 0;
                        for (uint32_t i = 0; i < mp.memoryHeapCount && i < 16; ++i) {
                            if (mp.memoryHeaps[i].flags & 0x1u) { // VK_MEMORY_HEAP_DEVICE_LOCAL_BIT
                                if (mp.memoryHeaps[i].size > best_heap) best_heap = mp.memoryHeaps[i].size;
                            }
                        }
                        info.dedicated_vram_bytes = best_heap;
                    }

                    uint32_t extCount = 0;
                    if (fnEnumExt(chosen, nullptr, &extCount, nullptr) == 0 && extCount > 0) {
                        std::vector<VkExtensionProperties> exts(extCount);
                        if (fnEnumExt(chosen, nullptr, &extCount, exts.data()) == 0) {
                            for (const auto& e : exts) {
                                if (std::strcmp(e.extensionName, "VK_KHR_external_memory_fd") == 0) {
                                    info.ext_external_memory_fd = true;
                                } else if (std::strcmp(e.extensionName, "VK_EXT_external_memory_dma_buf") == 0) {
                                    info.ext_external_memory_dmabuf = true;
                                } else if (std::strcmp(e.extensionName, "VK_KHR_external_semaphore_fd") == 0) {
                                    info.ext_external_semaphore_fd = true;
                                }
                            }
                        }
                    }
                }
            }
            fnDestroyInstance(inst, nullptr);
        }
    }

    ::dlclose(hVk);
    return info;
}

HostSystemReport probe_host_system(const std::string& wsm_root) {
    HostSystemReport r{};
    r.os_version = read_os_version();
    r.cpu_name = read_cpu_brand_string();
    r.wsm_root = wsm_root;
    r.desktop_session = env_str("XDG_CURRENT_DESKTOP");
    if (r.desktop_session.empty()) r.desktop_session = env_str("XDG_SESSION_TYPE");
    r.hyprland_active = !env_str("HYPRLAND_INSTANCE_SIGNATURE").empty();

    long nprocs = ::sysconf(_SC_NPROCESSORS_ONLN);
    r.logical_cpus = nprocs > 0 ? static_cast<uint32_t>(nprocs) : 1;

    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    uint64_t val_kb = 0;
    while (meminfo >> key >> val_kb) {
        if (key == "MemTotal:") r.total_ram_bytes = val_kb * 1024ULL;
        else if (key == "MemAvailable:") r.avail_ram_bytes = val_kb * 1024ULL;
        std::string rest;
        std::getline(meminfo, rest);
    }

    std::error_code ec;
    std::filesystem::path check_path = wsm_root;
    while (!check_path.empty() && !std::filesystem::exists(check_path, ec)) {
        if (check_path == check_path.parent_path()) break;
        check_path = check_path.parent_path();
    }
    auto sp = std::filesystem::space(check_path.empty() ? "/" : check_path, ec);
    if (!ec) {
        r.storage_free_bytes = sp.available;
    }

    r.kvm = probe_kvm(true);
    r.kernel_release = r.kvm.kernel_release;
    r.primary_gpu = probe_primary_gpu();
    return r;
}

std::vector<std::string> host_readiness_issues(const HostSystemReport& r) {
    std::vector<std::string> issues;
    if (!r.kvm.partition_create_verified) issues.push_back("KVM VM and vCPU creation could not be verified.");
    if (!r.kvm.kernel_supported) issues.push_back("WSML requires Linux kernel 7.2 or newer.");
    if (!r.kvm.udmabuf_accessible) issues.push_back("WSML needs read/write access to /dev/udmabuf.");
    const auto& gpu = r.primary_gpu;
    if (!gpu.vulkan_supported) {
        issues.push_back("No Vulkan device was found.");
    } else if (gpu.is_software) {
        issues.push_back("Only software Vulkan was found. Install or enable a hardware Vulkan driver.");
    } else {
        if (gpu.vulkan_api_major < 1 || (gpu.vulkan_api_major == 1 && gpu.vulkan_api_minor < 3)) {
            issues.push_back("The Vulkan device must support Vulkan 1.3 or newer.");
        }
        if (!gpu.ext_external_memory_fd) issues.push_back("The Vulkan device lacks VK_KHR_external_memory_fd.");
        if (!gpu.ext_wayland_surface) issues.push_back("The Vulkan driver lacks VK_KHR_wayland_surface.");
    }
    return issues;
}

std::string host_report_to_json(const HostSystemReport& r) {
    std::ostringstream oss;
    const auto issues = host_readiness_issues(r);
    oss << "{\n  \"hardware_ready\": " << (issues.empty() ? "true" : "false")
        << ",\n  \"hardware_issues\": [";
    for (size_t i = 0; i < issues.size(); ++i) {
        if (i != 0) oss << ", ";
        oss << '"' << json_escape(issues[i]) << '"';
    }
    oss << "],\n"
        << "  \"os_version\": \"" << json_escape(r.os_version) << "\",\n"
        << "  \"kernel_release\": \"" << json_escape(r.kernel_release) << "\",\n"
        << "  \"desktop_session\": \"" << json_escape(r.desktop_session) << "\",\n"
        << "  \"hyprland_active\": " << (r.hyprland_active ? "true" : "false") << ",\n"
        << "  \"cpu_name\": \"" << json_escape(r.cpu_name) << "\",\n"
        << "  \"logical_cpus\": " << r.logical_cpus << ",\n"
        << "  \"total_ram_mb\": " << (r.total_ram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "  \"avail_ram_mb\": " << (r.avail_ram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "  \"wsm_root\": \"" << json_escape(r.wsm_root) << "\",\n"
        << "  \"storage_free_gb\": " << (r.storage_free_bytes / (1024ULL * 1024ULL * 1024ULL)) << ",\n"
        << "  \"kvm\": {\n"
        << "    \"dev_kvm_present\": " << (r.kvm.dev_kvm_present ? "true" : "false") << ",\n"
        << "    \"hypervisor_present\": " << (r.kvm.hypervisor_present ? "true" : "false") << ",\n"
        << "    \"partition_create_verified\": " << (r.kvm.partition_create_verified ? "true" : "false") << ",\n"
        << "    \"udmabuf_accessible\": " << (r.kvm.udmabuf_accessible ? "true" : "false") << ",\n"
        << "    \"kernel_supported\": " << (r.kvm.kernel_supported ? "true" : "false") << ",\n"
        << "    \"vm_max_map_count\": " << r.kvm.vm_max_map_count << ",\n"
        << "    \"recommended_max_map_count\": " << r.kvm.recommended_max_map_count << ",\n"
        << "    \"error_detail\": \"" << json_escape(r.kvm.error_detail) << "\"\n"
        << "  },\n"
        << "  \"gpu\": {\n"
        << "    \"name\": \"" << json_escape(r.primary_gpu.name) << "\",\n"
        << "    \"vendor_id\": " << r.primary_gpu.vendor_id << ",\n"
        << "    \"device_id\": " << r.primary_gpu.device_id << ",\n"
        << "    \"dedicated_vram_mb\": " << (r.primary_gpu.dedicated_vram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "    \"is_discrete\": " << (r.primary_gpu.is_discrete ? "true" : "false") << ",\n"
        << "    \"is_software\": " << (r.primary_gpu.is_software ? "true" : "false") << ",\n"
        << "    \"vulkan_supported\": " << (r.primary_gpu.vulkan_supported ? "true" : "false") << ",\n"
        << "    \"vulkan_api\": \"" << r.primary_gpu.vulkan_api_major << "."
                                    << r.primary_gpu.vulkan_api_minor << "."
                                    << r.primary_gpu.vulkan_api_patch << "\",\n"
        << "    \"ext_external_memory_fd\": " << (r.primary_gpu.ext_external_memory_fd ? "true" : "false") << ",\n"
        << "    \"ext_external_memory_dmabuf\": " << (r.primary_gpu.ext_external_memory_dmabuf ? "true" : "false") << ",\n"
        << "    \"ext_external_semaphore_fd\": " << (r.primary_gpu.ext_external_semaphore_fd ? "true" : "false") << ",\n"
        << "    \"ext_wayland_surface\": " << (r.primary_gpu.ext_wayland_surface ? "true" : "false") << "\n"
        << "  }\n"
        << "}";
    return oss.str();
}

} // namespace wsm::core
