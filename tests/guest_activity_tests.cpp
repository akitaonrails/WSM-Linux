#include "wsm/window_streamer.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

int main() {
    char tmp[] = "/tmp/wsml-guest-activity-XXXXXX";
    if (!::mkdtemp(tmp)) return 1;
    struct Cleanup {
        fs::path root;
        ~Cleanup() { std::error_code ec; fs::remove_all(root, ec); }
    } scratch{tmp};

    auto ssh = scratch.root / "ssh";
    std::ofstream(ssh) << "#!/bin/sh\n"
                         "while IFS= read -r line; do\n"
                         "  case \"$line\" in\n"
                         "    false*) printf '__WSM_RC__ 1\\n'; exit;;\n"
                         "    *) printf '__WSM_RC__ 0\\n';;\n"
                         "  esac\n"
                         "done\n";
    fs::permissions(ssh, fs::perms::owner_all, fs::perm_options::replace);
    const char* old_path = std::getenv("PATH");
    const auto path = scratch.root.string() + ":" + (old_path ? old_path : "/usr/bin:/bin");
    if (::setenv("PATH", path.c_str(), 1) != 0 || ::setenv("XDG_RUNTIME_DIR", tmp, 1) != 0) return 1;

    wsm::compositor::RootlessCompositor compositor;
    wsm::runtime::WindowStreamer streamer(compositor, tmp);
    using Activity = wsm::runtime::WindowStreamer::Activity;
    const auto initial = streamer.last_activity_ms();
    if (streamer.quick("true", nullptr, 1000, Activity::Background) != 0 ||
        streamer.last_activity_ms() != initial) {
        std::cerr << "A successful background command must not record activity\n";
        return 1;
    }
    if (streamer.quick("true", nullptr, 1000) != 0 || streamer.last_activity_ms() <= initial) {
        std::cerr << "Interactive commands must still record activity\n";
        return 1;
    }
    const auto interactive = streamer.last_activity_ms();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (streamer.quick("false", nullptr, 1000, Activity::Background) != 1 ||
        streamer.last_activity_ms() != interactive) {
        std::cerr << "A failed background command must not record activity\n";
        return 1;
    }
    return 0;
}
