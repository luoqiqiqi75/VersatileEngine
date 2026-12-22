// ve/core/impl/bin.h — Binary serialization for Var and Data
// Internal API. Hand-rolled little-endian format, CBS-compatible semantics.
// Data tree: each node stores one Var (NONE encodes as TAG_NULL) then child count and children (name prefix + recurse).
#pragma once

#include "ve/core/var.h"

namespace ve {

class Data;

namespace impl::bin {

VE_API Bytes exportTree(const Data* d, bool auto_ignore = true, bool compress = false, bool checksum = false);
VE_API bool  importTree(Data* d, const uint8_t* data, size_t len);
VE_API bool  importTree(Data* d, const uint8_t* data, size_t len, int copy_flags);

VE_API void writeVar(const Var& v, Bytes& buf);
VE_API Var  readVar(const uint8_t*& ptr, const uint8_t* end);

} // namespace bin
} // namespace ve
