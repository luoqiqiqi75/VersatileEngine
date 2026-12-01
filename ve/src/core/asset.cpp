// ----------------------------------------------------------------------------
// asset.cpp — ve::Asset, VEA2 format encoder/reader, mount table, Data::fromAsset
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// Licensed under the GNU Lesser General Public License v3.0 (LGPL-3.0).
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#include "ve/core/asset.h"
#include "ve/core/data.h"
#include "src/mmap.h"

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <queue>
#include <shared_mutex>
#include <unordered_map>

namespace ve {

// ============================================================================
// VEA2 wire format definitions (little-endian, 8-byte aligned, zero pointers)
// ============================================================================

namespace {

constexpr char     VEA_MAGIC[4]       = {'V', 'E', 'A', '2'};
constexpr uint16_t VEA_VERSION        = 1;
constexpr uint8_t  VEA_ENDIAN_LE      = 1;
constexpr uint16_t VEA_FLAG_CHECKSUM  = 0x0001;
constexpr uint32_t VEA_INVALID_IDX    = 0xFFFFFFFFu;
constexpr uint32_t VEA_HASH_THRESHOLD = 12;
constexpr int      VEA_MAX_TLV_DEPTH  = 128;

enum VeaValType : uint8_t {
    VEA_NONE   = 0,
    VEA_BOOL   = 1,
    VEA_INT    = 2,
    VEA_DOUBLE = 3,
    VEA_STRING = 4,
    VEA_BIN    = 5,
    VEA_LIST   = 6,
    VEA_DICT   = 7,
};

struct VeaHeader {
    char     magic[4];           //   0..3  : "VEA2"
    uint16_t version;            //   4..5  : 1
    uint16_t header_size;        //   6..7  : 128
    uint8_t  endian;             //   8     : 1 = little-endian
    uint8_t  record_size;        //   9     : 40 (sizeof(Asset))
    uint16_t flags;              //  10..11 : bit 0 = has FNV-1a checksum over [128..file_size)
    uint32_t checksum;           //  12..15 : checksum or 0

    uint64_t file_size;          //  16..23 : total image size in bytes
    uint32_t node_count;         //  24..27 : total Asset records (>= 1; root is index 0)
    uint32_t hash_entry_count;   //  28..31 : total VeaHashEntry slots

    uint64_t hash_table_off;     //  32..39 : 8-byte aligned byte offset of hash_entries[]
    uint64_t string_pool_off;    //  40..47 : 8-byte aligned byte offset of string pool
    uint64_t string_pool_size;   //  48..55 : byte size of string pool
    uint64_t payload_pool_off;   //  56..63 : 8-byte aligned byte offset of payload pool
    uint64_t payload_pool_size;  //  64..71 : byte size of payload pool

    uint8_t  reserved[56];       //  72..127: zero-filled for future extensions
};

struct VeaNodeRecord {
    uint32_t self_id;
    uint32_t parent_id;
    uint32_t name_off;
    uint32_t name_len;
    uint32_t child_start;
    uint32_t child_count;
    uint32_t hash_off;
    uint8_t  val_type;
    uint8_t  flags;
    uint16_t hash_pow2;
    uint64_t val_payload;
};

struct VeaHashEntry {
    uint32_t hash;       // non-zero FNV-1a 32-bit hash; 0 = empty slot
    uint32_t child_idx;  // index into nodes[]
};

static_assert(sizeof(VeaHeader) == 128, "VeaHeader must be 128 bytes");
static_assert(alignof(VeaHeader) == 8, "VeaHeader must be 8-byte aligned");
static_assert(sizeof(VeaNodeRecord) == 40, "VeaNodeRecord must be 40 bytes");
static_assert(alignof(VeaNodeRecord) == 8, "VeaNodeRecord must be 8-byte aligned");
static_assert(sizeof(VeaHashEntry) == 8, "VeaHashEntry must be 8 bytes");
static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == 8,
              "VEA2 requires IEEE-754 64-bit double");

inline bool isHostLittleEndian() noexcept
{
    const uint16_t v = 1;
    return *reinterpret_cast<const uint8_t*>(&v) == 1;
}

inline uint32_t fnv1a32(const uint8_t* data, std::size_t len) noexcept
{
    uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

inline uint32_t hashNameNonZero(std::string_view sv) noexcept
{
    uint32_t h = fnv1a32(reinterpret_cast<const uint8_t*>(sv.data()), sv.size());
    return h == 0 ? 1u : h;
}

inline uint64_t alignUp8(uint64_t v) noexcept
{
    return (v + 7u) & ~uint64_t(7u);
}

inline void appendU8(Bytes& out, uint8_t v) { out.push_back(v); }

inline void appendU32(Bytes& out, uint32_t v)
{
    const std::size_t off = out.size();
    out.resize(off + 4);
    std::memcpy(out.data() + off, &v, 4);
}

inline void appendI64(Bytes& out, int64_t v)
{
    const std::size_t off = out.size();
    out.resize(off + 8);
    std::memcpy(out.data() + off, &v, 8);
}

inline void appendF64(Bytes& out, double v)
{
    const std::size_t off = out.size();
    out.resize(off + 8);
    std::memcpy(out.data() + off, &v, 8);
}

inline void appendBytes(Bytes& out, const void* src, std::size_t len)
{
    if (len == 0) return;
    const std::size_t off = out.size();
    out.resize(off + len);
    std::memcpy(out.data() + off, src, len);
}

inline bool readU8(const uint8_t* buf, std::size_t size, std::size_t& pos, uint8_t& out) noexcept
{
    if (pos >= size) return false;
    out = buf[pos++];
    return true;
}

inline bool readU32(const uint8_t* buf, std::size_t size, std::size_t& pos, uint32_t& out) noexcept
{
    if (pos > size || size - pos < 4) return false;
    std::memcpy(&out, buf + pos, 4);
    pos += 4;
    return true;
}

inline bool readI64(const uint8_t* buf, std::size_t size, std::size_t& pos, int64_t& out) noexcept
{
    if (pos > size || size - pos < 8) return false;
    std::memcpy(&out, buf + pos, 8);
    pos += 8;
    return true;
}

inline bool readF64(const uint8_t* buf, std::size_t size, std::size_t& pos, double& out) noexcept
{
    if (pos > size || size - pos < 8) return false;
    std::memcpy(&out, buf + pos, 8);
    pos += 8;
    return true;
}

// ============================================================================
// Payload TLV codec (little-endian, bounds-checked, zero third-party deps)
// ============================================================================

void encodeTlvVar(const Var& v, Bytes& out, int depth)
{
    if (depth > VEA_MAX_TLV_DEPTH) {
        appendU8(out, VEA_NONE);
        return;
    }
    switch (v.type()) {
        case Var::NONE:
            appendU8(out, VEA_NONE);
            break;
        case Var::BOOL:
            appendU8(out, VEA_BOOL);
            appendU8(out, v.toBool() ? 1 : 0);
            break;
        case Var::INT:
            appendU8(out, VEA_INT);
            appendI64(out, v.toInt64());
            break;
        case Var::DOUBLE:
            appendU8(out, VEA_DOUBLE);
            appendF64(out, v.toDouble());
            break;
        case Var::STRING: {
            const auto& s = v.toString();
            appendU8(out, VEA_STRING);
            appendU32(out, static_cast<uint32_t>(s.size()));
            appendBytes(out, s.data(), s.size());
            break;
        }
        case Var::BIN: {
            const auto& b = v.toBin();
            appendU8(out, VEA_BIN);
            appendU32(out, static_cast<uint32_t>(b.size()));
            appendBytes(out, b.data(), b.size());
            break;
        }
        case Var::LIST: {
            const auto& list = v.toList();
            appendU8(out, VEA_LIST);
            appendU32(out, static_cast<uint32_t>(list.size()));
            for (const auto& item : list) encodeTlvVar(item, out, depth + 1);
            break;
        }
        case Var::DICT: {
            const auto& dict = v.toDict();
            appendU8(out, VEA_DICT);
            appendU32(out, static_cast<uint32_t>(dict.size()));
            for (const auto& kv : dict) {
                appendU32(out, static_cast<uint32_t>(kv.first.size()));
                appendBytes(out, kv.first.data(), kv.first.size());
                encodeTlvVar(kv.second, out, depth + 1);
            }
            break;
        }
        default: {
            // Runtime-only types (POINTER/CALLABLE/CUSTOM) fall back to string (matching BinS)
            const std::string s = v.toString();
            appendU8(out, VEA_STRING);
            appendU32(out, static_cast<uint32_t>(s.size()));
            appendBytes(out, s.data(), s.size());
            break;
        }
    }
}

bool decodeTlvVar(const uint8_t* buf, std::size_t size, std::size_t& pos, Var& out, int depth)
{
    if (depth > VEA_MAX_TLV_DEPTH) return false;
    uint8_t tag = 0;
    if (!readU8(buf, size, pos, tag)) return false;

    switch (tag) {
        case VEA_NONE:
            out = Var();
            return true;
        case VEA_BOOL: {
            uint8_t b = 0;
            if (!readU8(buf, size, pos, b)) return false;
            out = Var(b != 0);
            return true;
        }
        case VEA_INT: {
            int64_t v = 0;
            if (!readI64(buf, size, pos, v)) return false;
            out = Var(v);
            return true;
        }
        case VEA_DOUBLE: {
            double v = 0.0;
            if (!readF64(buf, size, pos, v)) return false;
            out = Var(v);
            return true;
        }
        case VEA_STRING: {
            uint32_t len = 0;
            if (!readU32(buf, size, pos, len)) return false;
            if (len > size - pos) return false;
            out = Var(std::string(reinterpret_cast<const char*>(buf + pos), len));
            pos += len;
            return true;
        }
        case VEA_BIN: {
            uint32_t len = 0;
            if (!readU32(buf, size, pos, len)) return false;
            if (len > size - pos) return false;
            Bytes b(buf + pos, buf + pos + len);
            pos += len;
            out = Var(std::move(b));
            return true;
        }
        case VEA_LIST: {
            uint32_t cnt = 0;
            if (!readU32(buf, size, pos, cnt)) return false;
            if (cnt > size - pos) return false; // each item needs >= 1 byte
            Var::ListV list;
            list.reserve(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                Var item;
                if (!decodeTlvVar(buf, size, pos, item, depth + 1)) return false;
                list.push_back(std::move(item));
            }
            out = Var(std::move(list));
            return true;
        }
        case VEA_DICT: {
            uint32_t cnt = 0;
            if (!readU32(buf, size, pos, cnt)) return false;
            if (cnt > (size - pos) / 5) return false; // each pair needs >= 5 bytes
            Var::DictV dict;
            for (uint32_t i = 0; i < cnt; ++i) {
                uint32_t klen = 0;
                if (!readU32(buf, size, pos, klen)) return false;
                if (klen > size - pos) return false;
                std::string k(reinterpret_cast<const char*>(buf + pos), klen);
                pos += klen;
                Var val;
                if (!decodeTlvVar(buf, size, pos, val, depth + 1)) return false;
                dict[std::move(k)] = std::move(val);
            }
            out = Var(std::move(dict));
            return true;
        }
        default:
            return false;
    }
}

// ============================================================================
// VEA2 image validator (O(1) header + root check; optional checksum check)
// ============================================================================

bool validateVeaImage(const uint8_t* buf, std::size_t size) noexcept
{
    if (!buf || size < sizeof(VeaHeader)) return false;
    if (!isHostLittleEndian()) return false;
    if ((reinterpret_cast<std::uintptr_t>(buf) & 7u) != 0) return false;

    const auto* hdr = reinterpret_cast<const VeaHeader*>(buf);
    if (std::memcmp(hdr->magic, VEA_MAGIC, 4) != 0) return false;
    if (hdr->version != VEA_VERSION) return false;
    if (hdr->header_size != sizeof(VeaHeader)) return false;
    if (hdr->endian != VEA_ENDIAN_LE) return false;
    if (hdr->record_size != sizeof(Asset)) return false;
    if (hdr->file_size != static_cast<uint64_t>(size)) return false;
    if (hdr->node_count == 0) return false;

    // Overflow-safe section layout bounds
    const uint64_t nodes_bytes = static_cast<uint64_t>(hdr->node_count) * sizeof(Asset);
    if (nodes_bytes / sizeof(Asset) != hdr->node_count) return false;
    if (nodes_bytes > hdr->file_size - sizeof(VeaHeader)) return false;
    const uint64_t nodes_end = sizeof(VeaHeader) + nodes_bytes;

    if ((hdr->hash_table_off & 7u) != 0 || hdr->hash_table_off < nodes_end || hdr->hash_table_off > hdr->file_size)
        return false;
    const uint64_t hash_bytes = static_cast<uint64_t>(hdr->hash_entry_count) * sizeof(VeaHashEntry);
    if (hash_bytes / sizeof(VeaHashEntry) != hdr->hash_entry_count) return false;
    if (hash_bytes > hdr->file_size - hdr->hash_table_off) return false;
    const uint64_t hash_end = hdr->hash_table_off + hash_bytes;

    if ((hdr->string_pool_off & 7u) != 0 || hdr->string_pool_off < hash_end || hdr->string_pool_off > hdr->file_size)
        return false;
    if (hdr->string_pool_size > hdr->file_size - hdr->string_pool_off) return false;
    const uint64_t str_end = hdr->string_pool_off + hdr->string_pool_size;

    if ((hdr->payload_pool_off & 7u) != 0 || hdr->payload_pool_off < str_end || hdr->payload_pool_off > hdr->file_size)
        return false;
    if (hdr->payload_pool_size > hdr->file_size - hdr->payload_pool_off) return false;

    // Optional integrity checksum
    if (hdr->flags & VEA_FLAG_CHECKSUM) {
        const uint32_t actual = fnv1a32(buf + sizeof(VeaHeader), size - sizeof(VeaHeader));
        if (actual != hdr->checksum) return false;
    }

    // Validate root node (index 0)
    const auto* root = reinterpret_cast<const VeaNodeRecord*>(buf + sizeof(VeaHeader));
    if (root->self_id != 0) return false;
    if (root->parent_id != VEA_INVALID_IDX) return false;
    if (root->child_count > 0) {
        if (root->child_start >= hdr->node_count) return false;
        if (root->child_count > hdr->node_count - root->child_start) return false;
    }
    if (root->name_len > 0) {
        if (root->name_off > hdr->string_pool_size || root->name_len > hdr->string_pool_size - root->name_off)
            return false;
    }
    if (root->hash_pow2 != 0) {
        if (root->hash_pow2 > 30) return false;
        const uint64_t cap = uint64_t(1u) << root->hash_pow2;
        if (root->hash_off > hdr->hash_entry_count || cap > hdr->hash_entry_count - root->hash_off)
            return false;
    }

    return true;
}

} // namespace

// ============================================================================
// Compile-time binary layout verification of Asset vs VeaNodeRecord
// ============================================================================

struct VeaLayoutCheck {
    static_assert(sizeof(Asset) == 40, "ve::Asset must be exactly 40 bytes (Node<Asset> EBO = 0)");
    static_assert(alignof(Asset) == 8, "ve::Asset must be 8-byte aligned");
    static_assert(std::is_standard_layout_v<Asset>, "ve::Asset must be standard-layout");
    static_assert(!std::is_destructible_v<Asset>, "ve::Asset destructor must remain private (forbid delete Asset*)");
    static_assert(offsetof(Asset, _self_id)     == offsetof(VeaNodeRecord, self_id));
    static_assert(offsetof(Asset, _parent_id)   == offsetof(VeaNodeRecord, parent_id));
    static_assert(offsetof(Asset, _name_off)    == offsetof(VeaNodeRecord, name_off));
    static_assert(offsetof(Asset, _name_len)    == offsetof(VeaNodeRecord, name_len));
    static_assert(offsetof(Asset, _child_start) == offsetof(VeaNodeRecord, child_start));
    static_assert(offsetof(Asset, _child_count) == offsetof(VeaNodeRecord, child_count));
    static_assert(offsetof(Asset, _hash_off)    == offsetof(VeaNodeRecord, hash_off));
    static_assert(offsetof(Asset, _val_type)    == offsetof(VeaNodeRecord, val_type));
    static_assert(offsetof(Asset, _flags)       == offsetof(VeaNodeRecord, flags));
    static_assert(offsetof(Asset, _hash_pow2)   == offsetof(VeaNodeRecord, hash_pow2));
    static_assert(offsetof(Asset, _val_payload) == offsetof(VeaNodeRecord, val_payload));
};

// ============================================================================
// Internal helpers for Asset self-relative addressing
// ============================================================================

namespace {

inline const Asset* assetRoot(const Asset* a, uint32_t self_id) noexcept
{
    return a - self_id;
}

inline const uint8_t* assetBase(const Asset* a, uint32_t self_id) noexcept
{
    return reinterpret_cast<const uint8_t*>(a - self_id) - sizeof(VeaHeader);
}

inline const VeaHeader* assetHeader(const Asset* a, uint32_t self_id) noexcept
{
    return reinterpret_cast<const VeaHeader*>(assetBase(a, self_id));
}

} // namespace

// ============================================================================
// Asset::Pack::Impl (deterministic ownership: either OS mmap or aligned RAM)
// ============================================================================

struct Asset::Pack::Impl
{
    platform::MappedFile       mapped;
    Bytes                      owned_bytes;
    std::unique_ptr<uint64_t[]> aligned_fallback; // used only if moved Bytes was not 8-byte aligned
    const uint8_t*             data = nullptr;
    std::size_t                size = 0;
    bool                       is_mapped = false;

    void reset() noexcept
    {
        data = nullptr;
        size = 0;
        is_mapped = false;
        mapped.reset();
        owned_bytes.clear();
        owned_bytes.shrink_to_fit();
        aligned_fallback.reset();
    }
};

Asset::Pack::Pack() = default;
Asset::Pack::~Pack() = default;
Asset::Pack::Pack(Pack&& other) noexcept = default;
Asset::Pack& Asset::Pack::operator=(Pack&& other) noexcept = default;

bool Asset::Pack::valid() const
{
    return _impl && _impl->data != nullptr && _impl->size >= sizeof(VeaHeader);
}

Asset* Asset::Pack::root() const
{
    if (!valid()) return nullptr;
    return reinterpret_cast<Asset*>(const_cast<uint8_t*>(_impl->data + sizeof(VeaHeader)));
}

uint32_t Asset::Pack::nodeCount() const
{
    if (!valid()) return 0;
    return reinterpret_cast<const VeaHeader*>(_impl->data)->node_count;
}

std::size_t Asset::Pack::byteSize() const
{
    return valid() ? _impl->size : 0;
}

bool Asset::Pack::isMapped() const
{
    return valid() && _impl->is_mapped;
}

bool Asset::Pack::save(const std::string& filepath) const
{
    if (!valid() || filepath.empty()) return false;
    std::ofstream ofs(std::filesystem::u8path(filepath), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(reinterpret_cast<const char*>(_impl->data),
              static_cast<std::streamsize>(_impl->size));
    return ofs.good();
}

Bytes Asset::Pack::toBytes() const
{
    if (!valid()) return {};
    return Bytes(_impl->data, _impl->data + _impl->size);
}

void Asset::Pack::reset()
{
    if (_impl) _impl->reset();
    _impl.reset();
}

// ============================================================================
// Asset factories: open / fromBytes / fromData
// ============================================================================

Asset::Pack Asset::fromBytes(Bytes&& bytes)
{
    Pack pack;
    if (bytes.size() < sizeof(VeaHeader)) return pack;

    auto impl = std::make_unique<Pack::Impl>();
    const std::size_t sz = bytes.size();
    if ((reinterpret_cast<std::uintptr_t>(bytes.data()) & 7u) == 0) {
        impl->owned_bytes = std::move(bytes);
        impl->data = impl->owned_bytes.data();
        impl->size = sz;
    } else {
        const std::size_t words = (sz + 7u) / 8u;
        impl->aligned_fallback = std::make_unique<uint64_t[]>(words);
        std::memcpy(impl->aligned_fallback.get(), bytes.data(), sz);
        impl->data = reinterpret_cast<const uint8_t*>(impl->aligned_fallback.get());
        impl->size = sz;
    }
    impl->is_mapped = false;

    if (!validateVeaImage(impl->data, impl->size)) return pack;
    pack._impl = std::move(impl);
    return pack;
}

Asset::Pack Asset::fromBytes(const void* bytes, std::size_t size)
{
    Pack pack;
    if (!bytes || size < sizeof(VeaHeader)) return pack;

    auto impl = std::make_unique<Pack::Impl>();
    const std::size_t words = (size + 7u) / 8u;
    impl->aligned_fallback = std::make_unique<uint64_t[]>(words);
    std::memcpy(impl->aligned_fallback.get(), bytes, size);
    impl->data = reinterpret_cast<const uint8_t*>(impl->aligned_fallback.get());
    impl->size = size;
    impl->is_mapped = false;

    if (!validateVeaImage(impl->data, impl->size)) return pack;
    pack._impl = std::move(impl);
    return pack;
}

Asset::Pack Asset::open(const std::string& filepath, bool use_mmap)
{
    Pack pack;
    if (filepath.empty()) return pack;

    if (use_mmap) {
        auto impl = std::make_unique<Pack::Impl>();
        if (impl->mapped.open(filepath)) {
            impl->data = impl->mapped.data();
            impl->size = impl->mapped.size();
            impl->is_mapped = true;
            if (validateVeaImage(impl->data, impl->size)) {
                pack._impl = std::move(impl);
                return pack;
            }
            // Mapped file exists but is invalid VEA2 -> fail immediately (do not re-read)
            return pack;
        }
    }

    // Fallback (or explicit use_mmap=false): read file into aligned RAM buffer
    std::ifstream ifs(std::filesystem::u8path(filepath), std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return pack;
    const auto end_pos = ifs.tellg();
    if (end_pos < static_cast<std::streamoff>(sizeof(VeaHeader))) return pack;
    const std::size_t sz = static_cast<std::size_t>(end_pos);
    ifs.seekg(0, std::ios::beg);

    auto impl = std::make_unique<Pack::Impl>();
    const std::size_t words = (sz + 7u) / 8u;
    impl->aligned_fallback = std::make_unique<uint64_t[]>(words);
    if (!ifs.read(reinterpret_cast<char*>(impl->aligned_fallback.get()),
                  static_cast<std::streamsize>(sz))) {
        return pack;
    }
    impl->data = reinterpret_cast<const uint8_t*>(impl->aligned_fallback.get());
    impl->size = sz;
    impl->is_mapped = false;

    if (!validateVeaImage(impl->data, impl->size)) return pack;
    pack._impl = std::move(impl);
    return pack;
}

Asset::Pack Asset::fromData(const Data* root, bool with_checksum)
{
    Pack pack;
    if (!root || !isHostLittleEndian()) return pack;

    // 1. BFS traversal: guarantees every parent's direct children are contiguous in nodes[]
    struct BfsItem {
        const Data* data;
        uint32_t    id;
        uint32_t    parent_id;
    };

    std::vector<VeaNodeRecord> records;
    std::vector<VeaHashEntry>  hash_entries;
    Bytes                      string_pool;
    Bytes                      payload_pool;

    // Deduplicate node names in string_pool (huge savings on repeated field keys)
    std::unordered_map<std::string, uint32_t> name_dedup;
    auto internName = [&](const std::string& nm, uint32_t& out_off, uint32_t& out_len) {
        if (nm.empty()) {
            out_off = 0;
            out_len = 0;
            return;
        }
        auto it = name_dedup.find(nm);
        if (it != name_dedup.end()) {
            out_off = it->second;
            out_len = static_cast<uint32_t>(nm.size());
            return;
        }
        const uint32_t off = static_cast<uint32_t>(string_pool.size());
        appendBytes(string_pool, nm.data(), nm.size());
        name_dedup.emplace(nm, off);
        out_off = off;
        out_len = static_cast<uint32_t>(nm.size());
    };

    auto encodeNodeValue = [&](const Var& v, uint8_t& out_type, uint64_t& out_payload) {
        out_payload = 0;
        switch (v.type()) {
            case Var::NONE:
                out_type = VEA_NONE;
                break;
            case Var::BOOL:
                out_type = VEA_BOOL;
                out_payload = v.toBool() ? 1u : 0u;
                break;
            case Var::INT: {
                out_type = VEA_INT;
                const int64_t iv = v.toInt64();
                std::memcpy(&out_payload, &iv, 8);
                break;
            }
            case Var::DOUBLE: {
                out_type = VEA_DOUBLE;
                const double dv = v.toDouble();
                std::memcpy(&out_payload, &dv, 8);
                break;
            }
            case Var::STRING: {
                out_type = VEA_STRING;
                out_payload = static_cast<uint64_t>(payload_pool.size());
                const auto& s = v.toString();
                appendU32(payload_pool, static_cast<uint32_t>(s.size()));
                appendBytes(payload_pool, s.data(), s.size());
                break;
            }
            case Var::BIN: {
                out_type = VEA_BIN;
                out_payload = static_cast<uint64_t>(payload_pool.size());
                const auto& b = v.toBin();
                appendU32(payload_pool, static_cast<uint32_t>(b.size()));
                appendBytes(payload_pool, b.data(), b.size());
                break;
            }
            case Var::LIST: {
                out_type = VEA_LIST;
                out_payload = static_cast<uint64_t>(payload_pool.size());
                const auto& list = v.toList();
                appendU32(payload_pool, static_cast<uint32_t>(list.size()));
                for (const auto& item : list) encodeTlvVar(item, payload_pool, 0);
                break;
            }
            case Var::DICT: {
                out_type = VEA_DICT;
                out_payload = static_cast<uint64_t>(payload_pool.size());
                const auto& dict = v.toDict();
                appendU32(payload_pool, static_cast<uint32_t>(dict.size()));
                for (const auto& kv : dict) {
                    appendU32(payload_pool, static_cast<uint32_t>(kv.first.size()));
                    appendBytes(payload_pool, kv.first.data(), kv.first.size());
                    encodeTlvVar(kv.second, payload_pool, 0);
                }
                break;
            }
            default: {
                out_type = VEA_STRING;
                out_payload = static_cast<uint64_t>(payload_pool.size());
                const std::string s = v.toString();
                appendU32(payload_pool, static_cast<uint32_t>(s.size()));
                appendBytes(payload_pool, s.data(), s.size());
                break;
            }
        }
    };

    std::queue<BfsItem> q;
    records.emplace_back();
    q.push({root, 0u, VEA_INVALID_IDX});

    while (!q.empty()) {
        const BfsItem cur = q.front();
        q.pop();

        // Snapshot children once per node
        const auto ch = cur.data->children();
        const uint32_t ch_count = static_cast<uint32_t>(ch.size());
        const uint32_t ch_start = ch_count > 0 ? static_cast<uint32_t>(records.size()) : 0u;

        VeaNodeRecord rec{};
        rec.self_id     = cur.id;
        rec.parent_id   = cur.parent_id;
        rec.child_start = ch_start;
        rec.child_count = ch_count;
        rec.hash_off    = VEA_INVALID_IDX;
        rec.hash_pow2   = 0;
        internName(cur.data->name(), rec.name_off, rec.name_len);
        encodeNodeValue(cur.data->get(), rec.val_type, rec.val_payload);

        // Build per-node open-addressing child hash table when child_count > VEA_HASH_THRESHOLD
        if (ch_count > VEA_HASH_THRESHOLD) {
            uint32_t named_count = 0;
            for (const Data* c : ch) {
                if (c && !c->name().empty()) ++named_count;
            }
            if (named_count > 0) {
                uint16_t pow2 = 5; // min 32 slots
                while (pow2 < 30 && (uint64_t(1u) << pow2) < uint64_t(named_count) * 2u) {
                    ++pow2;
                }
                const uint32_t cap = 1u << pow2;
                const uint32_t mask = cap - 1u;
                const uint32_t table_off = static_cast<uint32_t>(hash_entries.size());
                hash_entries.resize(static_cast<std::size_t>(table_off) + cap, VeaHashEntry{0u, 0u});

                // Insert in exact child order -> linear probing preserves strict insertion order
                for (uint32_t i = 0; i < ch_count; ++i) {
                    const Data* c = ch[i];
                    if (!c || c->name().empty()) continue;
                    const uint32_t h = hashNameNonZero(c->name());
                    uint32_t slot = h & mask;
                    while (hash_entries[table_off + slot].hash != 0u) {
                        slot = (slot + 1u) & mask;
                    }
                    hash_entries[table_off + slot] = VeaHashEntry{h, ch_start + i};
                }
                rec.hash_off  = table_off;
                rec.hash_pow2 = pow2;
            }
        }

        records[cur.id] = rec;

        if (ch_count > 0) {
            records.resize(static_cast<std::size_t>(ch_start) + ch_count);
            for (uint32_t i = 0; i < ch_count; ++i) {
                if (ch[i]) {
                    q.push({ch[i], ch_start + i, cur.id});
                } else {
                    // Defensive empty child record
                    VeaNodeRecord empty_rec{};
                    empty_rec.self_id   = ch_start + i;
                    empty_rec.parent_id = cur.id;
                    empty_rec.hash_off  = VEA_INVALID_IDX;
                    records[ch_start + i] = empty_rec;
                }
            }
        }
    }

    // 2. Assemble 8-byte aligned VEA2 image
    const uint64_t nodes_bytes   = static_cast<uint64_t>(records.size()) * sizeof(VeaNodeRecord);
    const uint64_t hash_off      = alignUp8(sizeof(VeaHeader) + nodes_bytes);
    const uint64_t hash_bytes    = static_cast<uint64_t>(hash_entries.size()) * sizeof(VeaHashEntry);
    const uint64_t str_off       = alignUp8(hash_off + hash_bytes);
    const uint64_t str_size      = static_cast<uint64_t>(string_pool.size());
    const uint64_t pay_off       = alignUp8(str_off + str_size);
    const uint64_t pay_size      = static_cast<uint64_t>(payload_pool.size());
    const uint64_t total_size    = alignUp8(pay_off + pay_size);

    if (total_size > (std::numeric_limits<std::size_t>::max)()) return pack;
    const std::size_t words = static_cast<std::size_t>((total_size + 7u) / 8u);

    auto impl = std::make_unique<Pack::Impl>();
    impl->aligned_fallback = std::make_unique<uint64_t[]>(words);
    uint8_t* dst = reinterpret_cast<uint8_t*>(impl->aligned_fallback.get());
    std::memset(dst, 0, static_cast<std::size_t>(total_size));

    VeaHeader hdr{};
    std::memcpy(hdr.magic, VEA_MAGIC, 4);
    hdr.version           = VEA_VERSION;
    hdr.header_size       = sizeof(VeaHeader);
    hdr.endian            = VEA_ENDIAN_LE;
    hdr.record_size       = sizeof(Asset);
    hdr.flags             = with_checksum ? VEA_FLAG_CHECKSUM : 0;
    hdr.checksum          = 0;
    hdr.file_size         = total_size;
    hdr.node_count        = static_cast<uint32_t>(records.size());
    hdr.hash_entry_count  = static_cast<uint32_t>(hash_entries.size());
    hdr.hash_table_off    = hash_off;
    hdr.string_pool_off   = str_off;
    hdr.string_pool_size  = str_size;
    hdr.payload_pool_off  = pay_off;
    hdr.payload_pool_size = pay_size;

    std::memcpy(dst + sizeof(VeaHeader), records.data(), static_cast<std::size_t>(nodes_bytes));
    if (!hash_entries.empty()) {
        std::memcpy(dst + hash_off, hash_entries.data(), static_cast<std::size_t>(hash_bytes));
    }
    if (!string_pool.empty()) {
        std::memcpy(dst + str_off, string_pool.data(), static_cast<std::size_t>(str_size));
    }
    if (!payload_pool.empty()) {
        std::memcpy(dst + pay_off, payload_pool.data(), static_cast<std::size_t>(pay_size));
    }

    if (with_checksum) {
        hdr.checksum = fnv1a32(dst + sizeof(VeaHeader),
                               static_cast<std::size_t>(total_size - sizeof(VeaHeader)));
    }
    std::memcpy(dst, &hdr, sizeof(VeaHeader));

    impl->data = dst;
    impl->size = static_cast<std::size_t>(total_size);
    impl->is_mapped = false;
    pack._impl = std::move(impl);
    return pack;
}

// ============================================================================
// Asset — identity & value accessors (all const, bounds-checked)
// ============================================================================

std::string_view Asset::name() const
{
    if (_name_len == 0) return {};
    const uint8_t* base = assetBase(this, _self_id);
    const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
    if (_name_off > hdr->string_pool_size || _name_len > hdr->string_pool_size - _name_off)
        return {};
    return std::string_view(
        reinterpret_cast<const char*>(base + hdr->string_pool_off + _name_off),
        _name_len);
}

Var::Type Asset::type() const
{
    switch (_val_type) {
        case VEA_NONE:   return Var::NONE;
        case VEA_BOOL:   return Var::BOOL;
        case VEA_INT:    return Var::INT;
        case VEA_DOUBLE: return Var::DOUBLE;
        case VEA_STRING: return Var::STRING;
        case VEA_BIN:    return Var::BIN;
        case VEA_LIST:   return Var::LIST;
        case VEA_DICT:   return Var::DICT;
        default:         return Var::NONE;
    }
}

std::string_view Asset::getStringView() const
{
    if (_val_type != VEA_STRING) return {};
    const uint8_t* base = assetBase(this, _self_id);
    const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
    const uint64_t pool_sz = hdr->payload_pool_size;
    if (_val_payload > pool_sz || pool_sz - _val_payload < 4) return {};
    const uint8_t* p = base + hdr->payload_pool_off + _val_payload;
    uint32_t len = 0;
    std::memcpy(&len, p, 4);
    if (len > pool_sz - _val_payload - 4) return {};
    return std::string_view(reinterpret_cast<const char*>(p + 4), len);
}

Bytes Asset::getBin() const
{
    if (_val_type != VEA_BIN) return get().toBin();
    const uint8_t* base = assetBase(this, _self_id);
    const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
    const uint64_t pool_sz = hdr->payload_pool_size;
    if (_val_payload > pool_sz || pool_sz - _val_payload < 4) return {};
    const uint8_t* p = base + hdr->payload_pool_off + _val_payload;
    uint32_t len = 0;
    std::memcpy(&len, p, 4);
    if (len > pool_sz - _val_payload - 4) return {};
    return Bytes(p + 4, p + 4 + len);
}

Var Asset::get() const
{
    switch (_val_type) {
        case VEA_NONE:
            return Var();
        case VEA_BOOL:
            return Var(_val_payload != 0);
        case VEA_INT: {
            int64_t iv = 0;
            std::memcpy(&iv, &_val_payload, 8);
            return Var(iv);
        }
        case VEA_DOUBLE: {
            double dv = 0.0;
            std::memcpy(&dv, &_val_payload, 8);
            return Var(dv);
        }
        case VEA_STRING: {
            const auto sv = getStringView();
            return Var(std::string(sv));
        }
        case VEA_BIN:
            return Var(getBin());
        case VEA_LIST: {
            const uint8_t* base = assetBase(this, _self_id);
            const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
            const std::size_t pool_sz = static_cast<std::size_t>(hdr->payload_pool_size);
            if (_val_payload > pool_sz) return Var();
            const uint8_t* pool = base + hdr->payload_pool_off;
            std::size_t pos = static_cast<std::size_t>(_val_payload);
            uint32_t cnt = 0;
            if (!readU32(pool, pool_sz, pos, cnt) || cnt > pool_sz - pos) return Var();
            Var::ListV list;
            list.reserve(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                Var item;
                if (!decodeTlvVar(pool, pool_sz, pos, item, 0)) return Var();
                list.push_back(std::move(item));
            }
            return Var(std::move(list));
        }
        case VEA_DICT: {
            const uint8_t* base = assetBase(this, _self_id);
            const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
            const std::size_t pool_sz = static_cast<std::size_t>(hdr->payload_pool_size);
            if (_val_payload > pool_sz) return Var();
            const uint8_t* pool = base + hdr->payload_pool_off;
            std::size_t pos = static_cast<std::size_t>(_val_payload);
            uint32_t cnt = 0;
            if (!readU32(pool, pool_sz, pos, cnt) || cnt > (pool_sz - pos) / 5) return Var();
            Var::DictV dict;
            for (uint32_t i = 0; i < cnt; ++i) {
                uint32_t klen = 0;
                if (!readU32(pool, pool_sz, pos, klen) || klen > pool_sz - pos) return Var();
                std::string k(reinterpret_cast<const char*>(pool + pos), klen);
                pos += klen;
                Var val;
                if (!decodeTlvVar(pool, pool_sz, pos, val, 0)) return Var();
                dict[std::move(k)] = std::move(val);
            }
            return Var(std::move(dict));
        }
        default:
            return Var();
    }
}

bool Asset::getBool(bool def) const
{
    if (_val_type == VEA_BOOL) return _val_payload != 0;
    if (_val_type == VEA_NONE) return def;
    return get().toBool(def);
}

int Asset::getInt(int def) const
{
    if (_val_type == VEA_INT) {
        int64_t iv = 0;
        std::memcpy(&iv, &_val_payload, 8);
        return static_cast<int>(iv);
    }
    if (_val_type == VEA_NONE) return def;
    return get().toInt(def);
}

int64_t Asset::getInt64(int64_t def) const
{
    if (_val_type == VEA_INT) {
        int64_t iv = 0;
        std::memcpy(&iv, &_val_payload, 8);
        return iv;
    }
    if (_val_type == VEA_NONE) return def;
    return get().toInt64(def);
}

double Asset::getDouble(double def) const
{
    if (_val_type == VEA_DOUBLE) {
        double dv = 0.0;
        std::memcpy(&dv, &_val_payload, 8);
        return dv;
    }
    if (_val_type == VEA_NONE) return def;
    return get().toDouble(def);
}

std::string Asset::getString(const std::string& def) const
{
    if (_val_type == VEA_STRING) return std::string(getStringView());
    if (_val_type == VEA_NONE) return def;
    return get().toString(def);
}

// ============================================================================
// Asset — tree navigation & child access (O(1) self-relative arithmetic)
// ============================================================================

Asset* Asset::parent() const
{
    if (_parent_id == VEA_INVALID_IDX) return nullptr;
    const auto* hdr = assetHeader(this, _self_id);
    if (_parent_id >= hdr->node_count) return nullptr;
    return const_cast<Asset*>(assetRoot(this, _self_id) + _parent_id);
}

Asset* Asset::child(int index) const
{
    const int sz = static_cast<int>(_child_count);
    if (sz == 0) return nullptr;
    if (index < 0) index += sz;
    if (index < 0 || index >= sz) return nullptr;
    const auto* hdr = assetHeader(this, _self_id);
    const uint64_t target = static_cast<uint64_t>(_child_start) + static_cast<uint32_t>(index);
    if (target >= hdr->node_count) return nullptr;
    return const_cast<Asset*>(assetRoot(this, _self_id) + target);
}

Asset* Asset::child(std::string_view name, int overlap) const
{
    if (name.empty()) return child(overlap);
    if (_child_count == 0 || overlap < 0) return nullptr;

    const uint8_t* base = assetBase(this, _self_id);
    const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
    const Asset* nodes = assetRoot(this, _self_id);

    // O(1) open-addressing hash lookup (strict insertion order guaranteed)
    if (_hash_pow2 != 0 && _hash_pow2 <= 30 && _hash_off != VEA_INVALID_IDX) {
        const uint32_t cap = 1u << _hash_pow2;
        if (_hash_off <= hdr->hash_entry_count && cap <= hdr->hash_entry_count - _hash_off) {
            const auto* table = reinterpret_cast<const VeaHashEntry*>(base + hdr->hash_table_off) + _hash_off;
            const uint32_t mask = cap - 1u;
            const uint32_t h = hashNameNonZero(name);
            uint32_t slot = h & mask;
            int seen = 0;
            for (uint32_t probe = 0; probe < cap; ++probe) {
                const VeaHashEntry& e = table[slot];
                if (e.hash == 0u) return nullptr;
                if (e.hash == h && e.child_idx < hdr->node_count) {
                    const Asset* c = nodes + e.child_idx;
                    if (c->name() == name) {
                        if (seen == overlap) return const_cast<Asset*>(c);
                        ++seen;
                    }
                }
                slot = (slot + 1u) & mask;
            }
            return nullptr;
        }
    }

    // Small-node linear scan over contiguous children
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return nullptr;
    const Asset* first = nodes + _child_start;
    int seen = 0;
    for (uint32_t i = 0; i < _child_count; ++i) {
        if (first[i].name() == name) {
            if (seen == overlap) return const_cast<Asset*>(first + i);
            ++seen;
        }
    }
    return nullptr;
}

int Asset::indexOf(const Asset* child_a, int /*guess*/) const
{
    if (!child_a || _child_count == 0) return -1;
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return -1;
    const Asset* first = assetRoot(this, _self_id) + _child_start;
    const Asset* last  = first + _child_count;
    // Compare addresses safely via uintptr_t before pointer subtraction
    const auto addr = reinterpret_cast<std::uintptr_t>(child_a);
    const auto lo   = reinterpret_cast<std::uintptr_t>(first);
    const auto hi   = reinterpret_cast<std::uintptr_t>(last);
    if (addr < lo || addr >= hi) return -1;
    if ((addr - lo) % sizeof(Asset) != 0) return -1;
    return static_cast<int>((addr - lo) / sizeof(Asset));
}

std::string Asset::keyOf(const Asset* child_a, int guess) const
{
    const int gi = indexOf(child_a, guess);
    if (gi < 0) return "";
    const std::string_view nm = child_a->name();
    if (nm.empty()) return toKey("", gi);

    const uint8_t* base = assetBase(this, _self_id);
    const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
    const Asset* nodes = assetRoot(this, _self_id);
    const uint32_t target_idx = _child_start + static_cast<uint32_t>(gi);

    int total_same = 0;
    int rank = 0;

    if (_hash_pow2 != 0 && _hash_pow2 <= 30 && _hash_off != VEA_INVALID_IDX) {
        const uint32_t cap = 1u << _hash_pow2;
        if (_hash_off <= hdr->hash_entry_count && cap <= hdr->hash_entry_count - _hash_off) {
            const auto* table = reinterpret_cast<const VeaHashEntry*>(base + hdr->hash_table_off) + _hash_off;
            const uint32_t mask = cap - 1u;
            const uint32_t h = hashNameNonZero(nm);
            uint32_t slot = h & mask;
            for (uint32_t probe = 0; probe < cap; ++probe) {
                const VeaHashEntry& e = table[slot];
                if (e.hash == 0u) break;
                if (e.hash == h && e.child_idx < hdr->node_count && nodes[e.child_idx].name() == nm) {
                    if (e.child_idx == target_idx) rank = total_same;
                    ++total_same;
                }
                slot = (slot + 1u) & mask;
            }
            return total_same <= 1 ? std::string(nm) : toKey(nm, rank);
        }
    }

    const Asset* first = nodes + _child_start;
    for (uint32_t i = 0; i < _child_count; ++i) {
        if (first[i].name() == nm) {
            if (static_cast<int>(i) == gi) rank = total_same;
            ++total_same;
        }
    }
    return total_same <= 1 ? std::string(nm) : toKey(nm, rank);
}

int Asset::count() const
{
    return static_cast<int>(_child_count);
}

int Asset::count(std::string_view name) const
{
    if (name.empty()) return count();
    if (_child_count == 0) return 0;

    const uint8_t* base = assetBase(this, _self_id);
    const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
    const Asset* nodes = assetRoot(this, _self_id);

    if (_hash_pow2 != 0 && _hash_pow2 <= 30 && _hash_off != VEA_INVALID_IDX) {
        const uint32_t cap = 1u << _hash_pow2;
        if (_hash_off <= hdr->hash_entry_count && cap <= hdr->hash_entry_count - _hash_off) {
            const auto* table = reinterpret_cast<const VeaHashEntry*>(base + hdr->hash_table_off) + _hash_off;
            const uint32_t mask = cap - 1u;
            const uint32_t h = hashNameNonZero(name);
            uint32_t slot = h & mask;
            int cnt = 0;
            for (uint32_t probe = 0; probe < cap; ++probe) {
                const VeaHashEntry& e = table[slot];
                if (e.hash == 0u) break;
                if (e.hash == h && e.child_idx < hdr->node_count && nodes[e.child_idx].name() == name) {
                    ++cnt;
                }
                slot = (slot + 1u) & mask;
            }
            return cnt;
        }
    }

    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return 0;
    const Asset* first = nodes + _child_start;
    int cnt = 0;
    for (uint32_t i = 0; i < _child_count; ++i) {
        if (first[i].name() == name) ++cnt;
    }
    return cnt;
}

Asset::Assets Asset::children() const
{
    return children(0, -1);
}

Asset::Assets Asset::children(int offset, int limit) const
{
    if (_child_count == 0 || limit == 0) return {};
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return {};
    const int total = static_cast<int>(_child_count);
    if (offset < 0) offset += total;
    if (offset < 0 || offset >= total) return {};
    const int end = (limit < 0 || limit > total - offset) ? total : offset + limit;
    Asset* first = const_cast<Asset*>(assetRoot(this, _self_id) + _child_start);
    Assets out;
    out.reserve(static_cast<std::size_t>(end - offset));
    for (int i = offset; i < end; ++i) out.push_back(first + i);
    return out;
}

Asset::Assets Asset::children(std::string_view name) const
{
    if (name.empty()) return children();
    if (_child_count == 0) return {};

    const uint8_t* base = assetBase(this, _self_id);
    const auto* hdr = reinterpret_cast<const VeaHeader*>(base);
    const Asset* nodes = assetRoot(this, _self_id);
    Assets out;

    if (_hash_pow2 != 0 && _hash_pow2 <= 30 && _hash_off != VEA_INVALID_IDX) {
        const uint32_t cap = 1u << _hash_pow2;
        if (_hash_off <= hdr->hash_entry_count && cap <= hdr->hash_entry_count - _hash_off) {
            const auto* table = reinterpret_cast<const VeaHashEntry*>(base + hdr->hash_table_off) + _hash_off;
            const uint32_t mask = cap - 1u;
            const uint32_t h = hashNameNonZero(name);
            uint32_t slot = h & mask;
            for (uint32_t probe = 0; probe < cap; ++probe) {
                const VeaHashEntry& e = table[slot];
                if (e.hash == 0u) break;
                if (e.hash == h && e.child_idx < hdr->node_count && nodes[e.child_idx].name() == name) {
                    out.push_back(const_cast<Asset*>(nodes + e.child_idx));
                }
                slot = (slot + 1u) & mask;
            }
            return out;
        }
    }

    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return out;
    const Asset* first = nodes + _child_start;
    for (uint32_t i = 0; i < _child_count; ++i) {
        if (first[i].name() == name) out.push_back(const_cast<Asset*>(first + i));
    }
    return out;
}

Asset::ChildEntries Asset::childEntries(int offset, int limit) const
{
    if (_child_count == 0 || limit == 0) return {};
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return {};
    const int total = static_cast<int>(_child_count);
    if (offset < 0) offset += total;
    if (offset < 0 || offset >= total) return {};
    const int end = (limit < 0 || limit > total - offset) ? total : offset + limit;
    Asset* first = const_cast<Asset*>(assetRoot(this, _self_id) + _child_start);
    ChildEntries out;
    out.reserve(static_cast<std::size_t>(end - offset));
    for (int i = offset; i < end; ++i) {
        Asset* c = first + i;
        out.push_back({c, keyOf(c, i)});
    }
    return out;
}

Strings Asset::childNames() const
{
    if (_child_count == 0) return {};
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return {};
    const Asset* first = assetRoot(this, _self_id) + _child_start;
    Strings out;
    std::unordered_set<std::string_view> seen;
    seen.reserve(_child_count);
    for (uint32_t i = 0; i < _child_count; ++i) {
        const std::string_view nm = first[i].name();
        if (!nm.empty() && seen.insert(nm).second) {
            out.emplace_back(nm);
        }
    }
    return out;
}

// ============================================================================
// Asset — contiguous iterators
// ============================================================================

Asset::ChildIterator Asset::begin() const
{
    if (_child_count == 0) return ChildIterator(nullptr);
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return ChildIterator(nullptr);
    return ChildIterator(const_cast<Asset*>(assetRoot(this, _self_id) + _child_start));
}

Asset::ChildIterator Asset::end() const
{
    if (_child_count == 0) return ChildIterator(nullptr);
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return ChildIterator(nullptr);
    return ChildIterator(const_cast<Asset*>(assetRoot(this, _self_id) + _child_start + _child_count));
}

Asset::ReverseChildIterator Asset::rbegin() const
{
    if (_child_count == 0) return ReverseChildIterator(nullptr);
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return ReverseChildIterator(nullptr);
    return ReverseChildIterator(const_cast<Asset*>(assetRoot(this, _self_id) + _child_start + _child_count));
}

Asset::ReverseChildIterator Asset::rend() const
{
    if (_child_count == 0) return ReverseChildIterator(nullptr);
    const auto* hdr = assetHeader(this, _self_id);
    if (_child_start >= hdr->node_count || _child_count > hdr->node_count - _child_start)
        return ReverseChildIterator(nullptr);
    return ReverseChildIterator(const_cast<Asset*>(assetRoot(this, _self_id) + _child_start));
}

// ============================================================================
// Asset — debug dump (matches Data::dump formatting)
// ============================================================================

namespace {

std::string dumpAssetImpl(const Asset* a, bool color, int depth, int indent, int tree)
{
    const char* dim   = color ? "\x1b[2m"  : "";
    const char* cyan  = color ? "\x1b[36m" : "";
    const char* green = color ? "\x1b[32m" : "";
    const char* reset = color ? "\x1b[0m"  : "";

    std::string out;
    const Var v = a->get();
    if (!v.isNull())
        out += "= " + std::string(green) + v.toString() + reset + "\n";
    else
        out += std::string(dim) + "(none)" + reset + "\n";

    if (depth == 0) return out;

    const auto entries = a->childEntries();
    const int total = entries.sizeAsInt();
    if (total == 0) return out;

    std::string pad(static_cast<std::size_t>(indent), ' ');
    std::string bar;
    for (int t = 1; t < tree; ++t) bar += "\xe2\x94\x80";
    std::string connMid  = pad + "\xe2\x94\x9c" + bar;
    std::string connLast = pad + "\xe2\x94\x94" + bar;
    std::string contMid  = pad + "\xe2\x94\x82" + std::string(static_cast<std::size_t>(tree - 1), ' ');
    std::string contLast(static_cast<std::size_t>(indent + tree), ' ');

    const int next = depth > 0 ? depth - 1 : depth;
    for (int i = 0; i < total; ++i) {
        const Asset* ch = entries[i].asset;
        if (!ch) continue;
        const bool is_last = (i == total - 1);
        std::string key = entries[i].key;
        if (key.empty()) key = "(anon)";

        const std::string& conn = is_last ? connLast : connMid;
        const std::string& cont = is_last ? contLast : contMid;

        const std::string sub = dumpAssetImpl(ch, color, next, indent, tree);
        const std::size_t nl = sub.find('\n');

        out += std::string(dim) + conn + reset
             + std::string(cyan) + key + reset + " "
             + sub.substr(0, nl + 1);

        std::size_t pos = nl + 1;
        while (pos < sub.size()) {
            const std::size_t end = sub.find('\n', pos);
            if (end == std::string::npos) break;
            out += std::string(dim) + cont + reset + sub.substr(pos, end - pos + 1);
            pos = end + 1;
        }
    }
    return out;
}

} // namespace

std::string Asset::dump(int depth, int indent, int tree, bool color) const
{
    return dumpAssetImpl(this, color, depth, indent, tree);
}

// ============================================================================
// Global multi-shard mount table (ve::asset & ve::a)
// ============================================================================

namespace {

struct SegSpan {
    std::size_t off;
    std::size_t len;
};

void splitPathSpans(std::string_view path, char path_sep, SmallVector<SegSpan, 8>& out)
{
    std::size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == path_sep) ++pos;
        if (pos >= path.size()) break;
        std::size_t end = path.find(path_sep, pos);
        if (end == std::string_view::npos) end = path.size();
        out.push_back(SegSpan{pos, end - pos});
        pos = end;
    }
}

std::string normalizeMountPath(std::string_view mount_path, char path_sep)
{
    SmallVector<SegSpan, 8> spans;
    splitPathSpans(mount_path, path_sep, spans);
    std::string key;
    for (std::size_t i = 0; i < spans.size(); ++i) {
        if (i > 0) key.push_back('/');
        key.append(mount_path.data() + spans[i].off, spans[i].len);
    }
    return key;
}

struct MountRegistry {
    mutable std::shared_mutex        mtx;
    std::map<std::string, Asset::Pack> mounts;
};

MountRegistry& mountRegistry()
{
    static auto* reg = new MountRegistry();
    return *reg;
}

Asset* resolveMountedLocked(const MountRegistry& reg,
                            std::string_view path,
                            char path_sep,
                            char key_sep)
{
    if (reg.mounts.empty()) return nullptr;

    SmallVector<SegSpan, 8> spans;
    splitPathSpans(path, path_sep, spans);

    // Build canonical prefix string incrementally, then shrink from longest to shortest
    std::string prefix;
    SmallVector<std::size_t, 8> prefix_lens;
    prefix_lens.push_back(0);
    for (std::size_t i = 0; i < spans.size(); ++i) {
        if (i > 0) prefix.push_back('/');
        prefix.append(path.data() + spans[i].off, spans[i].len);
        prefix_lens.push_back(prefix.size());
    }

    for (std::size_t k = spans.size() + 1; k-- > 0;) {
        prefix.resize(prefix_lens[k]);
        auto it = reg.mounts.find(prefix);
        if (it != reg.mounts.end() && it->second.valid()) {
            Asset* root = it->second.root();
            if (k == spans.size()) return root;
            const std::size_t rem_off = spans[k].off;
            return root->atPath(path.substr(rem_off), path_sep, key_sep);
        }
    }
    return nullptr;
}

} // namespace

Asset* Asset::globalAt(std::string_view path, char path_sep, char key_sep)
{
    return asset::find(path, path_sep, key_sep);
}

namespace asset {

bool mount(std::string_view mount_path, Asset::Pack&& pack, char path_sep)
{
    if (!pack.valid()) return false;
    const std::string key = normalizeMountPath(mount_path, path_sep);
    auto& reg = mountRegistry();
    std::unique_lock<std::shared_mutex> lk(reg.mtx);
    reg.mounts.insert_or_assign(key, std::move(pack));
    return true;
}

bool unmount(std::string_view mount_path, char path_sep)
{
    const std::string key = normalizeMountPath(mount_path, path_sep);
    auto& reg = mountRegistry();
    std::unique_lock<std::shared_mutex> lk(reg.mtx);
    auto it = reg.mounts.find(key);
    if (it == reg.mounts.end()) return false;
    // Destroy under unique_lock so return guarantees immediate deterministic unmap/free
    reg.mounts.erase(it);
    return true;
}

void unmountAll()
{
    auto& reg = mountRegistry();
    std::unique_lock<std::shared_mutex> lk(reg.mtx);
    reg.mounts.clear();
}

bool mounted(std::string_view mount_path, char path_sep)
{
    const std::string key = normalizeMountPath(mount_path, path_sep);
    auto& reg = mountRegistry();
    std::shared_lock<std::shared_mutex> lk(reg.mtx);
    return reg.mounts.find(key) != reg.mounts.end();
}

Strings mounts()
{
    auto& reg = mountRegistry();
    std::shared_lock<std::shared_mutex> lk(reg.mtx);
    Strings out;
    out.reserve(reg.mounts.size());
    for (const auto& kv : reg.mounts) out.push_back(kv.first);
    return out;
}

Asset* find(std::string_view path, char path_sep, char key_sep)
{
    auto& reg = mountRegistry();
    std::shared_lock<std::shared_mutex> lk(reg.mtx);
    return resolveMountedLocked(reg, path, path_sep, key_sep);
}

bool with(std::string_view path,
          const std::function<void(Asset*)>& fn,
          char path_sep,
          char key_sep)
{
    if (!fn) return false;
    auto& reg = mountRegistry();
    std::shared_lock<std::shared_mutex> lk(reg.mtx);
    Asset* target = resolveMountedLocked(reg, path, path_sep, key_sep);
    if (!target) return false;
    fn(target);
    return true;
}

} // namespace asset

Asset* a(std::string_view path, char path_sep, char key_sep)
{
    return asset::find(path, path_sep, key_sep);
}

// ============================================================================
// Data::fromAsset — populate/sync mutable Data from read-only Asset subtree
// ============================================================================

Data* Data::fromAsset(const Asset* src, int copy_flags, int depth)
{
    if (!src) return this;

    if (depth != 0) {
        // 1. COPY_REMOVE: remove children here whose key does not exist in src
        if (flags::get(copy_flags, COPY_REMOVE)) {
            Hash<int> seen;
            const auto cur_children = children();
            for (int i = 0; i < cur_children.sizeAsInt(); ++i) {
                Data* c = cur_children[i];
                if (!c) continue;
                const auto& nm = c->name();
                const int overlap = nm.empty() ? 0 : seen[nm]++;
                const Asset* match = nm.empty() ? src->child(i) : src->child(nm, overlap);
                if (!match) remove(c);
            }
        }

        // 2. Sync each child of src in insertion order
        const int src_cnt = src->count();
        if (flags::get(copy_flags, COPY_INSERT) && src_cnt > count()) {
            reserve(src_cnt);
        }
        const int next_depth = depth > 0 ? depth - 1 : -1;
        Hash<int> seen;
        int idx = 0;
        for (Asset* sc : *src) {
            const std::string_view nm = sc->name();
            const std::string nm_str(nm);
            const int overlap = nm.empty() ? 0 : seen[nm_str]++;
            Data* dst = nm.empty() ? child(idx) : child(nm_str, overlap);
            if (!dst) {
                if (!flags::get(copy_flags, COPY_INSERT)) {
                    ++idx;
                    continue;
                }
                dst = append(nm_str);
                if (!dst) {
                    ++idx;
                    continue;
                }
            }
            dst->fromAsset(sc, copy_flags, next_depth);
            ++idx;
        }
    }

    // 3. Own value
    if (flags::get(copy_flags, COPY_REPLACE) || get().isNull()) {
        if (flags::get(copy_flags, COPY_UPDATE)) {
            update(src->get());
        } else {
            set(src->get());
        }
    }
    return this;
}

} // namespace ve
