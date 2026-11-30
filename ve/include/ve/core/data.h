// data.h — ve::Data
#pragma once

#include "object.h"
#include "schema.h"

#ifndef VE_DATA_KEY_SEP
#define VE_DATA_KEY_SEP '#'
#endif
#ifndef VE_DATA_PATH_SEP
#define VE_DATA_PATH_SEP '/'
#endif

namespace ve {

// --- Data ------------------------------------------------------------------
//
// children : Vector<Data*>            flat array, true insertion order
//            Hash<SmallVector<int>>   name → [indices into vector]
//
// name  = real child name (no # no /)
// key   = name | name#N | #N
// path  = key/key/...  (separator /)

class VE_API Data : public Object
{
public:
    using Datas = Vector<Data*>;

    struct ChildEntry {
        Data*       data = nullptr;
        std::string key;
    };
    using ChildEntries = Vector<ChildEntry>;

public:
    explicit Data(const std::string& name = "");
    ~Data();

    // --- signals ---
    // Slot parameter count can be ≤ trigger parameter count (Qt-like).
    //   connect<S>(obs, [](string key, int count) { ... })  — full args
    //   connect<S>(obs, [](string key) { ... })             — partial args OK
    //   connect<S>(obs, []() { ... })                       — just notification
    enum DataSignal : SignalT {
        DATA_CHANGED    = 0xFFFF'0010,  // (Var new_val, Var old_val) — value changed via set()/update()
        DATA_ADDED      = 0xFFFF'0011,  // (string key, int overlap) — key of first added, overlap count (0 = single)
        DATA_REMOVED    = 0xFFFF'0012,  // (string key, int overlap) — key of removed, overlap count; clear: ("#0", count-1)
        DATA_ACTIVATED  = 0xFFFF'001F,  // (SignalT signal, Data* source) — bubbles up the ancestor chain
    };

    // --- value ---
    Var get() const { return value(); }

    Data* set(const Var& v);
    Data* set(Var&& v);

    bool update(const Var& v);

    // --- tree navigation ---
    Data* parent() const;
    Data* parent(int level) const;

    bool isAncestorOf(const Data* descendant_d) const;

    // --- child ---
    Data* child(int index) const;
    Data* child(const std::string& name, int overlap = 0) const;

    int indexOf(const Data* child_d, int guess = -1) const;

    bool has(int index) const { return child(index) != nullptr; }
    bool has(const std::string& name, int overlap = 0) const { return child(name, overlap) != nullptr; }
    bool has(const Data* child_d) const { return indexOf(child_d) >= 0; }

    int count() const;
    int count(const std::string& name) const;

    bool empty() const { return count() == 0; }
    std::size_t size() const { return count(); }

    Datas        children() const;
    Datas        children(int offset, int limit) const;
    Datas        children(const std::string& name) const;
    ChildEntries childEntries(int offset = 0, int limit = -1) const;

    Strings childNames() const; // unique non-empty names, insertion order

    // Pre-allocate child storage (used by schema importers and batch builders).
    void reserve(int child_count, int unique_name_count = -1);

    // --- child management (by name, no # no /) ---
    // index: 0 = prepend, -1 = append, negative wraps via (index + count + 1)
    bool  insert(Data* child, int index = -1);
    bool  insert(const Datas& children, int index = -1);

    Data* append(const std::string& name, int overlap = 0);
    Data* append(int overlap = 0) { return append("", overlap); }

    Data* take(Data* child);
    Data* take(int index) { return take(child(index)); }
    Data* take(const std::string& name, int overlap = 0) { return take(child(name, overlap)); }

    bool  remove(Data* child);
    bool  remove(int index) { return remove(child(index)); }
    bool  remove(const std::string& name, int overlap) { return remove(child(name, overlap)); }
    bool  remove(const std::string& name);

    void  clear(bool auto_delete = true);

    // --- copy flags ---
    enum CopyFlag : int {
        COPY_INSERT  = 0x01,  // append children for keys missing here
        COPY_REMOVE  = 0x02,  // remove children whose key does not exist in other
        COPY_UPDATE  = 0x04,  // write value via update() (suppress unchanged signal) instead of set()
        COPY_REPLACE = 0x08,  // overwrite non-null values; without it only null values are written

        COPY_DEFAULT = COPY_INSERT | COPY_REPLACE,
        COPY_STRICT  = COPY_DEFAULT | COPY_REMOVE,  // dest becomes an exact copy of other
    };

    // Sync this node from another node using key semantics (name#overlap | #index).
    // Key resolution: named n#k → the k-th child named n; anonymous #i → the
    // i-th child, whatever its name.
    // Steps:
    //   1. COPY_REMOVE: children here whose key does not exist in other are
    //      removed (keys judged on the pre-remove layout).
    //   2. one pass over other's children: each lands on the node here at its
    //      key and is copied recursively; an unresolved key is appended first
    //      (COPY_INSERT) or skipped. Lookups are live, so children appended
    //      during the pass can resolve later #i keys.
    //   3. own value: written only when COPY_REPLACE is set or the current
    //      value is null; COPY_UPDATE ? update() : set() (set always emits
    //      DATA_CHANGED).
    // For Dict attributes in Var (XML/JSON attrs), CRUD only emits DATA_CHANGED
    // (no DATA_ADDED/DATA_REMOVED to avoid polluting parent signals).
    void  copy(const Data* other, int copy_flags = COPY_DEFAULT, int depth = -1);

    // -- key (key = name | name#N | #N) ---
    //  parseKey: "name" → (name,-1)  "name#N" → (name,N)  "#N" → ("",N)
    //  toKey:    inverse of parseKey
    static bool parseKey(std::string_view key, std::string_view& name, int& index,
                         char key_sep = VE_DATA_KEY_SEP);
    static std::string toKey(std::string_view name, int index,
                             char key_sep = VE_DATA_KEY_SEP);
    static int  keyIndex(const std::string& key, char key_sep = VE_DATA_KEY_SEP);

    std::string keyOf(const Data* child, int guess = -1) const;

    // Single-level key access: "name" | "name#N" | "#N"
    Data* atKey(int index) const;
    Data* atKey(const std::string& name, int overlap) const;
    Data* atKey(std::string_view key,
                char key_sep = VE_DATA_KEY_SEP) const;

    Data* atKey(int index);
    Data* atKey(const std::string& name, int overlap);
    Data* atKey(std::string_view key,
                char key_sep = VE_DATA_KEY_SEP);        // ensure exists, creates if not found


    // --- path (path = key/key/...) ---
    std::string path(Data* ancestor = nullptr) const;

    // Validate a string as a usable child name (no path_sep, no key_sep, not empty).
    static bool isName(std::string_view name,
                       char path_sep = VE_DATA_PATH_SEP,
                       char key_sep  = VE_DATA_KEY_SEP);

    // Multi-level path access: "a/b/c"
    Data*       atPath(std::string_view path,
                       char path_sep = VE_DATA_PATH_SEP,
                       char key_sep  = VE_DATA_KEY_SEP) const;  // find only
    Data*       atPath(std::string_view path,
                       char path_sep = VE_DATA_PATH_SEP,
                       char key_sep  = VE_DATA_KEY_SEP);        // ensure exists

    bool        erase(const std::string& path, bool auto_delete = true);

    // --- container interface ---
    Data* operator[](int index) const { return child(index); }
    Data* operator[](const std::string& key) const { return atKey(key); }

    class ChildIterator {
        Data* const* _p = nullptr;
        friend class Data;
        ChildIterator(Data* const* p) : _p(p) {}
    public:
        ChildIterator() = default;
        Data*          operator*() const { return *_p; }
        ChildIterator& operator++() { ++_p; return *this; }
        ChildIterator  operator++(int) { auto t = *this; ++_p; return t; }
        bool operator==(const ChildIterator& o) const { return _p == o._p; }
        bool operator!=(const ChildIterator& o) const { return _p != o._p; }
    };

    class ReverseChildIterator {
        Data* const* _p = nullptr;
        friend class Data;
        ReverseChildIterator(Data* const* p) : _p(p) {}
    public:
        ReverseChildIterator() = default;
        Data*                 operator*() const { return *(_p - 1); }
        ReverseChildIterator& operator++() { --_p; return *this; }
        ReverseChildIterator  operator++(int) { auto t = *this; --_p; return t; }
        bool operator==(const ReverseChildIterator& o) const { return _p == o._p; }
        bool operator!=(const ReverseChildIterator& o) const { return _p != o._p; }
    };

    ChildIterator        begin()  const;
    ChildIterator        end()    const;
    ReverseChildIterator rbegin() const;
    ReverseChildIterator rend()   const;

    // --- flags (reuses Entity::_flags, higher bits) ---
    enum DataFlag : int {
        WATCHING = 0x02,  // participate in signal bubbling (receive DATA_ACTIVATED from descendants)
    };

    bool isWatching() const { return flags::get(_flags, WATCHING); }
    void watch(bool on) { flags::set(_flags, WATCHING, on); }

    void watchAll(bool on);
    void silentAll(bool on);

    // --- activate (signal bubbling) ---
    // Emits DATA_ACTIVATED on this node, then bubbles to parent while parent->isWatching().
    // Insert/remove/clear/set call activate only when this node isWatching()
    // Value change bubbling to ancestors therefore requires watch on the node that changed unless
    // you call activate() explicitly.
    // SILENT stops emission + bubbling at that node.
    void activate(SignalT signal, Data* source = nullptr);

    // --- debug ---
    std::string dump(int depth = -1, int indent = 2, int tree = 2, bool color = false) const;

public:
    // get usage
    template<typename T> T getAs(const T& def = T{}) const { return value().to<T>(def); }

    bool        getBool(bool def = false) const;
    int         getInt(int def = -1) const;
    int64_t     getInt64(int64_t def = -1) const;
    double      getDouble(double def = 0.0) const;
    std::string getString(const std::string& def = "") const;

    // sibling usage
    Data* sibling(int offset) const { auto* p = parent(); if (!p) return nullptr; int i = p->indexOf(this) + offset; return (i >= 0) ? p->child(i) : nullptr; }

    Data* first() const { return child(0); }
    Data* last() const { return child(-1); }

    Data* prev() const { return sibling(-1); }
    Data* next() const { return sibling(1); }

    // path usage
    Data* find(std::string_view path) const { return atPath(path); }

    Data* at(int index) { return atKey(index); }
    Data* at(const std::string& name, int overlap) { return atKey(name, overlap); }
    Data* at(const std::string& path) { return atPath(path); }

    // subpath usage
    Var get(int index) const { if (auto n = child(index)) return n->value(); return Var {}; }
    Var get(const std::string& name, int overlap) const { if (auto n = child(name, overlap)) return n->value(); return Var {}; }
    Var get(const std::string& path) const { if (auto n = find(path)) return n->value(); return Var {}; }

    template<typename T> Data* set(int index, T&& t) { at(index)->set(std::forward<T>(t)); return this; }
    template<typename T> Data* set(const std::string& name, int overlap, T&& t) { at(name, overlap)->set(std::forward<T>(t)); return this; }
    template<typename T> Data* set(const std::string& path, T&& t) { at(path)->set(std::forward<T>(t)); return this; }

    template<typename T> bool update(int index, T&& t)
    {
        if (get(index) == t) return false;
        set(index, std::forward<T>(t));
        return true;
    }
    template<typename T> bool update(const std::string& name, int overlap, T&& t)
    {
        if (get(name, overlap) == t) return false;
        set(name, overlap, std::forward<T>(t));
        return true;
    }
    template<typename T> bool update(const std::string& path, T&& t)
    {
        if (get(path) == t) return false;
        set(path, std::forward<T>(t));
        return true;
    }

    // container usage
    Var::ListV toList() const
    {
        Var::ListV v;
        v.reserve(count());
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

    Ints toInts() const { Ints is; toList(is); return is; }
    Doubles toDoubles() const { Doubles ds; toList(ds); return ds; }
    Strings toStrings() const { Strings ss; toList(ss); return ss; }
    Values toValues() const { Values vs; toList(vs); return vs; }

    Var::DictV toDict() const
    {
        Var::DictV v;
        for (auto* c : *this) {
            v[c->name()] = c->get();
        }
        return v;
    }

    template<typename DictT> void toDict(DictT& d)
    {
        Var::DictV v = toDict();
        d.clear();
        for (const auto& kv : v) {
            d[kv.first] = kv.second.to<typename DictT::mapped_type>();
        }
    }

    template<typename ListT> Data* fromList(const ListT& l)
    {
        for (std::size_t i = 0; i < l.size(); i++) {
            set(l.size() - i - 1, l[l.size() - i - 1]);
        }
        return set(get());
    }
    template<typename ListT> Data* fromList(const std::string& path, const ListT& l) { return at(path)->fromList(l); }

    template<typename DictT> Data* fromDict(const DictT& d)
    {
        for (const auto& kv : d) {
            set(kv.first, kv.second);
        }
        return set(get());
    }
    template<typename DictT> Data* fromDict(const std::string& path, const DictT& d) { return at(path)->fromDict(d); }

    // signal usage
    template<typename... Args> void onChanged(Args&&... args) { connect<DATA_CHANGED>(std::forward<Args>(args)...); }

    template<typename... Args> void then(Args&&... args) { once<DATA_CHANGED>(std::forward<Args>(args)...); }

protected:
    [[nodiscard]] Var value() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

namespace data {

VE_API Data* root(); // --- global data tree accessor ---

using KeyPair = std::pair<std::string, int>;

inline std::string key(int index) { return Data::toKey("", index); }
inline std::string key(const std::string& name, int overlap = 0) { return Data::toKey(name, overlap); }
inline std::string key(const KeyPair& k) { return Data::toKey(k.first, k.second); }

template<typename T> std::string path(const T& t) { return key(t); }
template<typename T1, typename T2, typename... Ts> std::string path(const T1& t1, const T2& t2, const Ts&... ts) { return key(t1) + "/" + path(t2, ts...); }

}

// Returns non-null when auto_create is true (default); null only with auto_create=false and path not found.
VE_API Data* d(const std::string& path, bool auto_create = true);

// ============================================================================
// DataRef — base wrapper for "this object is bound to a Data*"
// ============================================================================
//
// Reusable mixin for Factory / Module and similar node-bound objects. Stores
// a single Data* with derived-class access (protected). Provides data()
// accessor and operator bool() to check validity.
//
// Path ctor uses ensure-exists semantics (non-const atPath). Callers wanting
// find-only should construct from an existing Data* (e.g. via
// const_cast<const Data*>(root)->atPath(...)).

struct VE_API DataRef
{
protected:
    Data* _d = nullptr;

public:
    DataRef() = default;
    DataRef(Data* n) : _d(n) {}
    explicit DataRef(const std::string& path,
                     char path_sep = VE_DATA_PATH_SEP,
                     char key_sep  = VE_DATA_KEY_SEP)
        : _d(data::root()->atPath(path, path_sep, key_sep))
    {}

    Data* data() const { return _d; }
    explicit operator bool() const { return _d != nullptr; }

    // Path-based child lookup under this DataRef.
    // const version: find-only (nullptr if missing)
    // non-const version: ensure-exists (creates the path)
    Data* data(const std::string& key,
               char path_sep = VE_DATA_PATH_SEP,
               char key_sep  = VE_DATA_KEY_SEP) const
    {
        return _d ? const_cast<const Data*>(_d)->atPath(key, path_sep, key_sep) : nullptr;
    }
    Data* data(const std::string& key,
               char path_sep = VE_DATA_PATH_SEP,
               char key_sep  = VE_DATA_KEY_SEP)
    {
        return _d ? _d->atPath(key, path_sep, key_sep) : nullptr;
    }
};


// Legacy compatibility buffer for external callers migrating from Node -> Data.
// Not used anywhere inside VersatileEngine itself.
using Node    = Data;
using Nodes   = Data::Datas;
using NodeRef = DataRef;
inline Data* n(const std::string& path, bool auto_create = true) { return d(path, auto_create); }

} // namespace ve
