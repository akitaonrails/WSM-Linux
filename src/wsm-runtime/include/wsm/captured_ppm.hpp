#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>

namespace wsm::runtime {

// Takes ownership of a completed, private QMP dump. Window crops can read the
// page cache directly, including when a single window fills the entire screen.
class CapturedPpm {
public:
    explicit CapturedPpm(const std::string& path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return;
        struct stat st{};
        // Detach the private file and exclude existing writers before taking
        // its size. A later dump at the same path then gets a different inode.
        const bool stable = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
                            ::unlink(path.c_str()) == 0 && ::fcntl(fd, F_SETLEASE, F_RDLCK) == 0;
        const char* data = nullptr;
        if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
            static_cast<uintmax_t>(st.st_size) <= std::numeric_limits<std::ptrdiff_t>::max()) {
            length_ = static_cast<size_t>(st.st_size);
            if (stable && st.st_nlink == 0)
                mapping_ = ::mmap(nullptr, length_, PROT_READ, MAP_PRIVATE, fd, 0);
            data = mapping_ == MAP_FAILED ? read_copy(fd) : static_cast<const char*>(mapping_);
        }
        ::close(fd);
        if (!data) return;
        std::string_view header(data, length_);
        if (!header.starts_with("P6")) return;
        header.remove_prefix(2);
        int max_value = 0;
        if (!number(header, width) || !number(header, height) || !number(header, max_value) ||
            max_value != 255 || header.empty() || !space(header.front())) return;
        header.remove_prefix(1); // The next byte is raster data, even when it is whitespace.
        if (header.size() / 3 / static_cast<size_t>(width) < static_cast<size_t>(height)) return;
        pixels = reinterpret_cast<const uint8_t*>(header.data());
    }

    CapturedPpm(const CapturedPpm&) = delete;
    CapturedPpm& operator=(const CapturedPpm&) = delete;
    ~CapturedPpm() {
        if (mapping_ != MAP_FAILED) ::munmap(mapping_, length_);
    }

    size_t byte_size() const { return length_; }
    int width = 0, height = 0;
    const uint8_t* pixels = nullptr;

private:
    // Filesystems without read leases and files with a writer still attached
    // use an owned buffer. A concurrent truncation is an ordinary short read.
    const char* read_copy(int fd) {
        copy_.reset(new (std::nothrow) char[length_]);
        if (!copy_) return nullptr;
        size_t used = 0;
        while (used < length_) {
            const ssize_t n = ::read(fd, copy_.get() + used, length_ - used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return nullptr;
            used += static_cast<size_t>(n);
        }
        return copy_.get();
    }

    static bool space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }
    static bool number(std::string_view& input, int& value) {
        if (input.empty() || !space(input.front())) return false;
        do { input.remove_prefix(1); } while (!input.empty() && space(input.front()));
        const auto [end, ec] = std::from_chars(input.data(), input.data() + input.size(), value);
        if (ec != std::errc{} || value <= 0) return false;
        input.remove_prefix(static_cast<size_t>(end - input.data()));
        return true;
    }
    void* mapping_ = MAP_FAILED;
    size_t length_ = 0;
    std::unique_ptr<char[]> copy_;
};

} // namespace wsm::runtime
