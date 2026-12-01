// ----------------------------------------------------------------------------
// platform/posix/mmap.cpp — POSIX read-only memory-mapped file
// ----------------------------------------------------------------------------
#include "src/mmap.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <limits>

namespace ve::platform {

bool MappedFile::open(const std::string& filepath)
{
    reset();
    if (filepath.empty()) return false;

    const int fd = ::open(filepath.c_str(), O_RDONLY);
    if (fd < 0) return false;

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        ::close(fd);
        return false;
    }
    if (static_cast<uint64_t>(st.st_size) > std::numeric_limits<std::size_t>::max()) {
        ::close(fd);
        return false;
    }

    const std::size_t sz = static_cast<std::size_t>(st.st_size);
    void* view = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (view == MAP_FAILED) return false;

    _data = static_cast<const uint8_t*>(view);
    _size = sz;
    return true;
}

void MappedFile::reset() noexcept
{
    if (_data) {
        ::munmap(const_cast<uint8_t*>(_data), _size);
        _data = nullptr;
    }
    _size = 0;
}

} // namespace ve::platform
