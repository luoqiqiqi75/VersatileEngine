// ----------------------------------------------------------------------------
// asset.h — ve::Asset (immutable flat read-only tree shard, unified VE bin format)
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// Licensed under the GNU Lesser General Public License v3.0 (LGPL-3.0).
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------
//
// Design:
//   - Asset inherits ve::Node<Asset> (zero-byte EBO) and shares all key/path
//     structure semantics (VE_NODE_PATH_SEP / VE_NODE_KEY_SEP / RefT) with Data.
//   - Every Asset is a fixed 40-byte standard-layout record living directly inside
//     a contiguous VE bin slab (mmap or aligned RAM buffer). Zero pointers are
//     stored on disk; any Asset* computes its header/root via `this - _self_id`.
//   - Read-only by construction: all public methods are const; ctors, copy,
//     assignment and destructor are private/deleted so callers cannot mutate
//     or delete individual nodes.
//   - Deterministic ownership: Asset::Pack is a move-only RAII owner (no
//     shared_ptr). Destroying a Pack or calling ve::asset::unmount() unmaps
//     and frees the shard deterministically.
//   - Independent of data.h / object.h: Asset -> Data conversion lives on Data
//     as Data::fromAsset(const Asset*, ...).
// ----------------------------------------------------------------------------
#pragma once

#include "var.h"

namespace ve {

class Data;

class VE_API VE_EMPTY_BASES Asset : public Node<Asset>
{
public:
    using NodeT  = Node<Asset>;
    using Ref    = NodeT::RefT;
    using Assets = Vector<Asset*>;

    struct ChildEntry {
        Asset*      asset = nullptr;
        std::string key;
    };
    using ChildEntries = Vector<ChildEntry>;

    // Deterministic move-only RAII owner of one VE bin shard (OS mmap or RAM buffer).
    class VE_API Pack
    {
    public:
        Pack();
        ~Pack();

        Pack(Pack&& other) noexcept;
        Pack& operator=(Pack&& other) noexcept;
        Pack(const Pack&) = delete;
        Pack& operator=(const Pack&) = delete;

        bool   valid() const;
        explicit operator bool() const { return valid(); }

        Asset* root() const;
        Asset* operator->() const { return root(); }

        uint32_t    nodeCount() const;
        std::size_t byteSize() const;
        bool        isMapped() const;   // true if backed by OS mmap, false if RAM buffer

        bool  save(const std::string& filepath, bool compress = false) const;
        Bytes toBytes(bool compress = false) const;

        void reset();                   // deterministically unmap / release now

    private:
        struct Impl;
        std::unique_ptr<Impl> _impl;
        friend class Asset;
    };

    // --- shard factories (return deterministic move-only Pack) ---
    static Pack open(const std::string& filepath, bool use_mmap = true);
    static Pack fromBytes(const void* bytes, std::size_t size);
    static Pack fromBytes(Bytes&& bytes);
    static Pack fromData(const Data* root, bool with_checksum = false, bool auto_ignore = false);

    // --- identity & value (all const, zero mutators) ---
    std::string_view name() const;

    Var::Type        type() const;
    bool             isNull() const { return type() == Var::NONE; }
    Var              get() const;

    template<typename T> T getAs(const T& def = T{}) const { return get().to<T>(def); }

    bool             getBool(bool def = false) const;
    int              getInt(int def = -1) const;
    int64_t          getInt64(int64_t def = -1) const;
    double           getDouble(double def = 0.0) const;
    std::string      getString(const std::string& def = "") const;
    std::string_view getStringView() const;   // zero-copy for STRING values; empty otherwise
    Bytes            getBin() const;

    // subpath value lookup (matching Data::get(...) const)
    Var get(int index) const { if (auto* c = child(index)) return c->get(); return Var{}; }
    Var get(std::string_view name, int overlap) const { if (auto* c = child(name, overlap)) return c->get(); return Var{}; }
    Var get(std::string_view path) const { if (auto* c = find(path)) return c->get(); return Var{}; }

    // --- tree navigation (parent(level)/isAncestorOf/sibling/first/last/prev/next inherited from Node<Asset>) ---
    using NodeT::parent;
    Asset* parent() const;

    // --- child access (has/empty/size/atKey/atPath/at/find/path/operator[] inherited from Node<Asset>) ---
    Asset* child(int index) const;
    Asset* child(std::string_view name, int overlap = 0) const;

    int         indexOf(const Asset* child_a, int guess = -1) const;
    std::string keyOf(const Asset* child_a, int guess = -1) const;

    int count() const;
    int count(std::string_view name) const;

    Assets       children() const;
    Assets       children(int offset, int limit) const;
    Assets       children(std::string_view name) const;
    ChildEntries childEntries(int offset = 0, int limit = -1) const;
    Strings      childNames() const;  // unique non-empty names, insertion order

    // --- container iterators (zero allocation, contiguous 40B stride walk) ---
    class ChildIterator
    {
        Asset* _p = nullptr;
        friend class Asset;
        explicit ChildIterator(Asset* p) : _p(p) {}

    public:
        ChildIterator() = default;
        Asset*         operator*() const { return _p; }
        ChildIterator& operator++() { ++_p; return *this; }
        ChildIterator  operator++(int) { auto t = *this; ++_p; return t; }
        bool operator==(const ChildIterator& o) const { return _p == o._p; }
        bool operator!=(const ChildIterator& o) const { return _p != o._p; }
    };

    class ReverseChildIterator
    {
        Asset* _p = nullptr;
        friend class Asset;
        explicit ReverseChildIterator(Asset* p) : _p(p) {}

    public:
        ReverseChildIterator() = default;
        Asset*                operator*() const { return _p - 1; }
        ReverseChildIterator& operator++() { --_p; return *this; }
        ReverseChildIterator  operator++(int) { auto t = *this; --_p; return t; }
        bool operator==(const ReverseChildIterator& o) const { return _p == o._p; }
        bool operator!=(const ReverseChildIterator& o) const { return _p != o._p; }
    };

    ChildIterator        begin()  const;
    ChildIterator        end()    const;
    ReverseChildIterator rbegin() const;
    ReverseChildIterator rend()   const;

    // --- container conversion (matching Data) ---
    Var::ListV toList() const
    {
        Var::ListV v;
        v.reserve(static_cast<std::size_t>(count()));
        for (auto* c : *this) {
            v.push_back(c->get());
        }
        return v;
    }

    template<typename ListT> void toList(ListT& l) const
    {
        Var::ListV v = toList();
        l.reserve(v.size());
        for (const auto& item : v) {
            l.push_back(item.to<typename ListT::value_type>());
        }
    }

    Ints    toInts() const    { Ints is;    toList(is); return is; }
    Doubles toDoubles() const { Doubles ds; toList(ds); return ds; }
    Strings toStrings() const { Strings ss; toList(ss); return ss; }
    Values  toValues() const  { Values vs;  toList(vs); return vs; }

    Var::DictV toDict() const
    {
        Var::DictV v;
        for (auto* c : *this) {
            v[std::string(c->name())] = c->get();
        }
        return v;
    }

    template<typename DictT> void toDict(DictT& d) const
    {
        Var::DictV v = toDict();
        d.clear();
        for (const auto& kv : v) {
            d[kv.first] = kv.second.to<typename DictT::mapped_type>();
        }
    }

    // --- debug ---
    std::string dump(int depth = -1, int indent = 2, int tree = 2, bool color = false) const;

public:
    // repl & convenience aliases (read-only)
    Strings ls(int offset = 0, int limit = -1) const
    {
        Strings out;
        auto entries = childEntries(offset, limit);
        out.reserve(entries.size());
        for (const auto& e : entries) out.push_back(e.key);
        return out;
    }
    Strings keys(int offset = 0, int limit = -1) const { return ls(offset, limit); }
    Strings childrenNames() const { return childNames(); }

    std::string pwd() const { return path(); }
    std::string tree(int depth = -1, int indent = 2, int tr = 2, bool color = false) const
    {
        return dump(depth, indent, tr, color);
    }

    Asset* cd(std::string_view p,
              char path_sep = VE_NODE_PATH_SEP,
              char key_sep  = VE_NODE_KEY_SEP) const { return Node<Asset>::cd(p, path_sep, key_sep); }
    Asset* up(int levels = 1) const { return levels <= 0 ? const_cast<Asset*>(this) : parent(levels); }

    // Global mount-table lookup hook for Node<Asset>::RefT(path, path_sep, key_sep)
    static Asset* globalAt(std::string_view path,
                           char path_sep = VE_NODE_PATH_SEP,
                           char key_sep  = VE_NODE_KEY_SEP);

private:
    // Non-constructible, non-copyable, non-deletable from outside.
    // Asset instances exist solely inside a VE bin slab owned by Asset::Pack.
    Asset() = delete;
    Asset(const Asset&) = delete;
    Asset& operator=(const Asset&) = delete;
    ~Asset() = default;
    friend class Pack;
    friend struct BinLayoutCheck;

    // Fixed 40-byte little-endian on-disk / in-memory layout (zero pointers).
    uint32_t _self_id;      // index in nodes[0..N-1]; root = this - _self_id
    uint32_t _parent_id;    // parent index, or 0xFFFFFFFFu for root
    uint32_t _name_off;     // byte offset in string pool
    uint32_t _name_len;     // byte length of UTF-8 name
    uint32_t _child_start;  // first direct child index in nodes[] (contiguous)
    uint32_t _child_count;  // number of direct children
    uint32_t _hash_off;     // start index in hash_entries[], or 0xFFFFFFFFu
    uint8_t  _val_type;     // VE bin wire value type
    uint8_t  _flags;        // reserved (0)
    uint16_t _hash_pow2;    // log2(hash slot count), 0 if linear scan
    uint64_t _val_payload;  // inline bool/int64/double bits, or byte offset into payload pool
};

using AssetRef = Asset::Ref;

namespace asset {

using node::KeyPair;
using node::key;
using node::path;

// Mount an Asset::Pack at a logical mount point (e.g. "a/b" or "wiki/en").
// Replaces any existing shard mounted at the exact same mount point.
VE_API bool mount(std::string_view mount_path, Asset::Pack&& pack,
                  char path_sep = VE_NODE_PATH_SEP);

// Deterministically unmount & destroy the shard at mount_path.
// Waits only for active `with(...)` scoped readers, then immediately unmaps/frees.
VE_API bool unmount(std::string_view mount_path, char path_sep = VE_NODE_PATH_SEP);
VE_API void unmountAll();

VE_API bool    mounted(std::string_view mount_path, char path_sep = VE_NODE_PATH_SEP);
VE_API Strings mounts();

// Longest-prefix mount match + relative atPath lookup (returns nullptr if missing).
VE_API Asset* find(std::string_view path,
                   char path_sep = VE_NODE_PATH_SEP,
                   char key_sep  = VE_NODE_KEY_SEP);

// Thread-safe scoped read: holds shared_lock during fn(Asset*) so concurrent
// unmount() waits for active readers and then unmaps deterministically without shared_ptr.
VE_API bool with(std::string_view path,
                 const std::function<void(Asset*)>& fn,
                 char path_sep = VE_NODE_PATH_SEP,
                 char key_sep  = VE_NODE_KEY_SEP);

} // namespace asset

// Global read-only asset lookup (longest-prefix mount match, symmetric with ve::d(...)).
VE_API Asset* a(std::string_view path,
                char path_sep = VE_NODE_PATH_SEP,
                char key_sep  = VE_NODE_KEY_SEP);

} // namespace ve
