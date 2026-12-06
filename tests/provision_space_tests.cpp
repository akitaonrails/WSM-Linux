#include "wsm/provisioner.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

int main() {
    char tmp[] = "/tmp/wsml-provision-space-XXXXXX";
    if (!::mkdtemp(tmp)) return 1;
    struct Cleanup {
        fs::path root;
        ~Cleanup() { std::error_code ec; fs::remove_all(root, ec); }
    } scratch{tmp};

    wsm::runtime::Provisioner provisioner(tmp);
    constexpr uint64_t download = 19700000000ull;
    constexpr uint64_t install = 40000000000ull;
    constexpr uint64_t resume = 21700000000ull;
    auto expect = [&](const char* description, bool partial, bool cached, uint64_t needed) {
        const auto plan = provisioner.plan();
        if (plan.resume_installer == partial && plan.reuse_installer == cached &&
            plan.download_bytes == (cached ? 0 : download) && plan.disk_needed_bytes == needed) return true;
        std::cerr << description << ": unexpected setup plan\n";
        return false;
    };

    if (!expect("no installer", false, false, download + install)) return 1;
    const auto installers = scratch.root / "runtime/reims-ctl/installers";
    fs::create_directories(installers);
    const auto image = installers / "macOS-Tahoe-26.7.3-25G342-offline-installer.img";
    const fs::path partial = image.string() + ".part";
    fs::create_directory(partial);
    if (!expect("directory with partial name", false, false, download + install)) return 1;
    fs::remove(partial);
    std::ofstream(partial).put('x');
    fs::resize_file(partial, download);  // The downloader sets the final logical size immediately.
    if (!expect("sparse partial file", true, false, resume)) return 1;

    std::ofstream(image).put('x');
    fs::resize_file(image, download);
    if (!expect("completed image takes precedence", false, true, install)) return 1;
    return 0;
}
