// ----------------------------------------------------------------------------
// platform/win/mmap.cpp — Win32 read-only memory-mapped file
// ----------------------------------------------------------------------------
#include "src/mmap.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <limits>
#include <string>

namespace ve::platform {

namespace {

std::wstring utf8ToWide(const std::string& s)
{
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

} // namespace

bool MappedFile::open(const std::string& filepath)
{
    reset();
    if (filepath.empty()) return false;

    const std::wstring wpath = utf8ToWide(filepath);
    if (wpath.empty()) return false;

    HANDLE file = CreateFileW(
        wpath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER file_size{};
    if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart <= 0) {
        CloseHandle(file);
        return false;
    }
    if (static_cast<uint64_t>(file_size.QuadPart) > (std::numeric_limits<std::size_t>::max)()) {
        CloseHandle(file);
        return false;
    }

    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(file);
    if (!mapping) return false;

    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    if (!view) return false;

    _data = static_cast<const uint8_t*>(view);
    _size = static_cast<std::size_t>(file_size.QuadPart);
    return true;
}

void MappedFile::reset() noexcept
{
    if (_data) {
        UnmapViewOfFile(const_cast<uint8_t*>(_data));
        _data = nullptr;
    }
    _size = 0;
}

} // namespace ve::platform
