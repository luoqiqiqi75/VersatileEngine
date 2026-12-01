// ----------------------------------------------------------------------------
// mmap.h — platform read-only memory-mapped file (internal to libve)
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// Licensed under the GNU Lesser General Public License v3.0 (LGPL-3.0).
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ve::platform {

// Deterministic, move-only RAII read-only file mapping.
// Destroying or calling reset() immediately unmaps the file and releases all OS handles.
class MappedFile
{
public:
    MappedFile() = default;
    ~MappedFile() { reset(); }

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    MappedFile(MappedFile&& other) noexcept
        : _data(other._data), _size(other._size)
    {
        other._data = nullptr;
        other._size = 0;
    }

    MappedFile& operator=(MappedFile&& other) noexcept
    {
        if (this != &other) {
            reset();
            _data = other._data;
            _size = other._size;
            other._data = nullptr;
            other._size = 0;
        }
        return *this;
    }

    bool open(const std::string& filepath);
    void reset() noexcept;

    bool           valid() const noexcept { return _data != nullptr && _size > 0; }
    const uint8_t* data()  const noexcept { return _data; }
    std::size_t    size()  const noexcept { return _size; }

private:
    const uint8_t* _data = nullptr;
    std::size_t    _size = 0;
};

} // namespace ve::platform
