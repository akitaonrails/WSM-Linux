#include "wsm/vm_manager.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

int main() {
    std::string pattern = (fs::temp_directory_path() / "wsml-log-tail.XXXXXX").string();
    if (!::mkdtemp(pattern.data())) return 1;
    const fs::path root(pattern);
    const fs::path log = root / "runtime/reims-ctl/vms/wsm-default/logs/qemu.log";
    fs::create_directories(log.parent_path());
    if (::setenv("WSML_ROOT", root.c_str(), 1) != 0) return 1;

    wsm::core::VmManager vm;
    bool ok = vm.read_qemu_log_tail(5).empty();
    auto check = [&](std::string_view contents, size_t count, std::string_view expected) {
        std::ofstream(log, std::ios::binary) << contents;
        if (vm.read_qemu_log_tail(count) == expected) return;
        std::cerr << "Wrong log tail for " << contents.size() << " bytes and " << count << " lines\n";
        ok = false;
    };

    check("", 5, "");
    check("one\ntwo\nthree\n", 2, "two\nthree");
    check("one\ntwo\nthree", 2, "two\nthree");
    check("one\r\ntwo\r\n\r\n", 2, "two\n");
    check("one\n\n", 1, "");
    check("one\n\n", 4, "one\n");
    check("one\ntwo\n", 0, "");
    const std::string long_line(17000, 'x');
    check("start\n" + long_line + "\nend", 2, long_line + "\nend");
    check("start\n" + std::string(8191, 'x') + "\n", 1, std::string(8191, 'x'));
    check(long_line, 1, long_line);

    fs::remove_all(root);
    return ok ? 0 : 1;
}
