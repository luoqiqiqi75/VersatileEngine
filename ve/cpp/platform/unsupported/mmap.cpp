// ----------------------------------------------------------------------------
// platform/unsupported/mmap.cpp — fallback stub (no OS mmap)
// ----------------------------------------------------------------------------
#include "src/mmap.h"

namespace ve::platform {

bool MappedFile::open(const std::string&) { return false; }

void MappedFile::reset() noexcept
{
    _data = nullptr;
    _size = 0;
}

} // namespace ve::platform
