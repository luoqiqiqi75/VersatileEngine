// ----------------------------------------------------------------------------
// bin.cpp — Binary serialization for Var (MessagePack) and Data tree (VEBN)
// ----------------------------------------------------------------------------
// Tree format ("bin") and ve::Asset share the exact same flat indexed VEBN v1
// layout (with optional transparent RFC 1952 GZIP outer compression).
// ----------------------------------------------------------------------------
#include "ve/core/impl/bin.h"
#include "ve/core/asset.h"
#include "ve/core/data.h"

#define MSGPACK_NO_BOOST
#include <msgpack.hpp>
#include <cstring>

namespace ve::impl::bin {

// ============================================================================
// Var → MessagePack
// ============================================================================

static void packVar(const Var& v, msgpack::packer<msgpack::sbuffer>& pk)
{
    switch (v.type()) {
        case Var::NONE:
            pk.pack_nil();
            break;
        case Var::BOOL:
            pk.pack(v.toBool());
            break;
        case Var::INT:
            pk.pack(v.toInt64());
            break;
        case Var::DOUBLE:
            pk.pack(v.toDouble());
            break;
        case Var::STRING: {
            const auto& s = v.toString();
            pk.pack_str(static_cast<uint32_t>(s.size()));
            pk.pack_str_body(s.data(), s.size());
            break;
        }
        case Var::BIN: {
            const auto& b = v.toBin();
            pk.pack_bin(static_cast<uint32_t>(b.size()));
            pk.pack_bin_body(reinterpret_cast<const char*>(b.data()), b.size());
            break;
        }
        case Var::LIST: {
            const auto& list = v.toList();
            pk.pack_array(static_cast<uint32_t>(list.size()));
            for (const auto& item : list) {
                packVar(item, pk);
            }
            break;
        }
        case Var::DICT: {
            const auto& dict = v.toDict();
            pk.pack_map(static_cast<uint32_t>(dict.size()));
            for (const auto& kv : dict) {
                pk.pack_str(static_cast<uint32_t>(kv.first.size()));
                pk.pack_str_body(kv.first.data(), kv.first.size());
                packVar(kv.second, pk);
            }
            break;
        }
        case Var::POINTER:
        case Var::CUSTOM:
        default: {
            const auto& s = v.toString();
            pk.pack_str(static_cast<uint32_t>(s.size()));
            pk.pack_str_body(s.data(), s.size());
            break;
        }
    }
}

// ============================================================================
// MessagePack → Var
// ============================================================================

static Var unpackVar(const msgpack::object& obj)
{
    switch (obj.type) {
        case msgpack::type::NIL:
            return Var();
        case msgpack::type::BOOLEAN:
            return Var(obj.as<bool>());
        case msgpack::type::POSITIVE_INTEGER:
            return Var(static_cast<int64_t>(obj.as<uint64_t>()));
        case msgpack::type::NEGATIVE_INTEGER:
            return Var(obj.as<int64_t>());
        case msgpack::type::FLOAT32:
        case msgpack::type::FLOAT64:
            return Var(obj.as<double>());
        case msgpack::type::STR: {
            msgpack::object_str str = obj.via.str;
            return Var(std::string(str.ptr, str.size));
        }
        case msgpack::type::BIN: {
            msgpack::object_bin bin = obj.via.bin;
            Bytes bytes(reinterpret_cast<const uint8_t*>(bin.ptr),
                        reinterpret_cast<const uint8_t*>(bin.ptr) + bin.size);
            return Var(std::move(bytes));
        }
        case msgpack::type::ARRAY: {
            msgpack::object_array arr = obj.via.array;
            Var::ListV list;
            list.reserve(arr.size);
            for (uint32_t i = 0; i < arr.size; ++i) {
                list.push_back(unpackVar(arr.ptr[i]));
            }
            return Var(std::move(list));
        }
        case msgpack::type::MAP: {
            msgpack::object_map map = obj.via.map;
            Var::DictV dict;
            for (uint32_t i = 0; i < map.size; ++i) {
                const msgpack::object_kv& kv = map.ptr[i];
                if (kv.key.type == msgpack::type::STR) {
                    msgpack::object_str key_str = kv.key.via.str;
                    std::string key(key_str.ptr, key_str.size);
                    dict[key] = unpackVar(kv.val);
                }
            }
            return Var(std::move(dict));
        }
        default:
            return Var();
    }
}

// ============================================================================
// Public Var & Unified Tree API
// ============================================================================

void writeVar(const Var& v, Bytes& buf)
{
    msgpack::sbuffer sbuf;
    msgpack::packer<msgpack::sbuffer> pk(&sbuf);
    packVar(v, pk);
    buf.insert(buf.end(), sbuf.data(), sbuf.data() + sbuf.size());
}

Var readVar(const uint8_t*& ptr, const uint8_t* end)
{
    if (!ptr || ptr >= end) {
        return Var();
    }
    try {
        size_t offset = 0;
        msgpack::object_handle oh = msgpack::unpack(reinterpret_cast<const char*>(ptr), end - ptr, offset);
        const msgpack::object& obj = oh.get();
        ptr += offset;
        return unpackVar(obj);
    } catch (...) {
        ptr = nullptr;
        return Var();
    }
}

Bytes exportTree(const Data* d, bool auto_ignore, bool compress, bool checksum)
{
    if (!d) return {};
    auto pack = Asset::fromData(d, checksum, auto_ignore);
    if (!pack.valid()) return {};
    return pack.toBytes(compress);
}

bool importTree(Data* d, const uint8_t* data, size_t len)
{
    return importTree(d, data, len, Data::COPY_DEFAULT);
}

bool importTree(Data* d, const uint8_t* data, size_t len, int copy_flags)
{
    if (!d || !data || len == 0) return false;
    auto pack = Asset::fromBytes(data, len);
    if (!pack.valid()) return false;
    d->fromAsset(pack.root(), copy_flags);
    return true;
}

} // namespace ve::impl::bin
