// data.cpp — ve::Data
#include "ve/core/data.h"
#include "ve/core/log.h"

#include <algorithm>
#include <shared_mutex>

namespace ve {

// ============================================================================
// Data::Private
// ============================================================================

struct Data::Private
{
    using SharedLock = std::shared_lock<std::shared_mutex>;
    using UniqueLock = std::unique_lock<std::shared_mutex>;

    Data* parent = nullptr;

    struct Children {
        Hash<SmallVector<int>> indices;   // name → [global indices in datas]
        Vector<Data*>          datas;     // all children, true insertion order

        void reserve(int child_count, int unique_name_count)
        {
            if (child_count > 0) datas.reserve(static_cast<size_t>(child_count));
            const int hash_cap = unique_name_count >= 0 ? unique_name_count : child_count;
            if (hash_cap > 0) indices.reserve(static_cast<size_t>(hash_cap));
        }

        int indexOf(const Data* child_data, int guess) const
        {
            const int sz = datas.sizeAsInt();
            if (guess >= 0 && guess < sz && datas.at(guess) == child_data) return guess;

            if (!child_data->name().empty()) {
                if (const auto* iv = indices.ptr(child_data->name()); iv) {
                    for (const int i : *iv)
                        if (datas.value(i, nullptr) == child_data) return i;
                }
                return -1;
            }

            // anonymous: linear scan — use guess for bidirectional expansion
            if (guess >= 0 && guess < sz) {
                for (int d = 1; d < sz; ++d) {
                    const int lo = guess - d;
                    const int hi = guess + d;
                    if (lo >= 0 && datas.at(lo) == child_data) return lo;
                    if (hi < sz && datas.at(hi) == child_data) return hi;
                    if (lo < 0 && hi >= sz) break;
                }
            } else {
                for (int i = 0; i < sz; ++i)
                    if (datas.at(i) == child_data) return i;
            }
            return -1;
        }

        std::string keyOf(const Data* child_data, int guess) const
        {
            const int gi = indexOf(child_data, guess);
            if (gi < 0) return "";
            const auto& nm = child_data->name();
            if (nm.empty()) return Data::toKey("", gi);
            const auto* iv = indices.ptr(nm);
            if (!iv || iv->sizeAsInt() <= 1) return nm;
            auto it = std::lower_bound(iv->begin(), iv->end(), gi);
            return Data::toKey(nm, static_cast<int>(it - iv->begin()));
        }

        // shift every recorded index that is >= 'from' by 'delta'
        void shift(int from, int delta)
        {
            for (auto& [_, ivec] : indices)
                for (auto& idx : ivec)
                    if (idx >= from) idx += delta;
        }

        void rebuildIndices()
        {
            for (auto& [_, ivec] : indices) {
                ivec.clear();
            }
            const int sz = datas.sizeAsInt();
            for (int i = 0; i < sz; ++i) {
                const auto& nm = datas[i]->name();
                if (!nm.empty()) indices[nm].push_back(i);
            }
        }

        int resolveKeyIndex(std::string_view key, char key_sep) const
        {
            std::string_view nm;
            int idx = 0;
            if (!Data::parseKey(key, nm, idx, key_sep)) return -1;
            const int sz = datas.sizeAsInt();
            if (nm.empty()) {
                if (idx < 0) idx += sz;
                return (idx >= 0 && idx < sz) ? idx : -1;
            }
            if (idx < 0) return -1;
            const auto* iv = indices.ptr(std::string(nm));
            if (!iv || idx >= iv->sizeAsInt()) return -1;
            return (*iv)[idx];
        }

        bool applyOrder(const Ints& picked)
        {
            const int sz = datas.sizeAsInt();
            if (sz <= 1 || picked.empty()) return false;

            Vector<uint8_t> used(static_cast<size_t>(sz), 0);
            Datas next;
            next.reserve(static_cast<size_t>(sz));
            for (int idx : picked) {
                if (idx < 0) idx += sz;
                if (idx < 0 || idx >= sz || used[idx]) continue;
                used[idx] = 1;
                next.push_back(datas[idx]);
            }
            if (next.empty()) return false;
            for (int i = 0; i < sz; ++i) {
                if (!used[i]) next.push_back(datas[i]);
            }
            bool changed = false;
            for (int i = 0; i < sz; ++i) {
                if (next[i] != datas[i]) { changed = true; break; }
            }
            if (!changed) return false;
            datas = std::move(next);
            rebuildIndices();
            return true;
        }
    };

    mutable std::shared_mutex children_mtx;
    std::atomic<int>          child_count{0};
    Children*                 children = nullptr;
    Var                       value;

    Children* ensureChildren()
    {
        return children ? children : (children = new Children());
    }

    static void destroyChildren(Children* ch, bool auto_delete)
    {
        if (!ch) return;
        for (const auto* c : ch->datas)
            if (c) { c->_p->parent = nullptr; if (auto_delete) delete c; }
        delete ch;
    }

    void clearChildren(bool auto_delete)
    {
        Children* ch = nullptr;
        {
            UniqueLock lk(children_mtx);
            ch = children;
            children = nullptr;
            child_count.store(0, std::memory_order_release);
        }
        destroyChildren(ch, auto_delete);
    }
};

// Verify Node<Data> CRTP mixin adds zero bytes via EBO.
static_assert(sizeof(Data) == sizeof(Object) + sizeof(std::unique_ptr<void*>),
              "ve::Node<Data> must have zero-byte EBO overhead");

// ============================================================================
// Data — construction / static
// ============================================================================

Data::Data(const std::string& name) : Object(name), _p(std::make_unique<Private>()) {}
Data::~Data() { _p->clearChildren(true); }

// ============================================================================
// Data — tree navigation
// ============================================================================

Data* Data::parent() const { return _p->parent; }

// ============================================================================
// Data — child access
// ============================================================================

Data* Data::child(int index) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return nullptr;
    const int sz = _p->children->datas.sizeAsInt();
    if (index < 0) index += sz;
    if (index < 0 || index >= sz) return nullptr;
    return _p->children->datas.at(index);
}

Data* Data::child(const std::string& name, int overlap) const
{
    if (name.empty()) return child(overlap);
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children || overlap < 0) return nullptr;
    if (const auto* iv = _p->children->indices.ptr(name); iv) {
        return _p->children->datas.value((*iv).value(overlap, -1), nullptr);
    }
    return nullptr;
}

int Data::indexOf(const Data* child_d, int guess) const
{
    if (!child_d) return -1;
    Private::SharedLock lk(_p->children_mtx);
    return _p->children ? _p->children->indexOf(child_d, guess) : -1;
}

int Data::count() const
{
    return _p->child_count.load(std::memory_order_acquire);
}

int Data::count(const std::string& name) const
{
    if (name.empty()) return count();
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return 0;
    if (const auto* iv = _p->children->indices.ptr(name)) return iv->sizeAsInt();
    return 0;
}

Vector<Data*> Data::children() const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return {};
    return _p->children->datas;
}

Vector<Data*> Data::children(int offset, int limit) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children || limit == 0) return {};
    const auto& datas = _p->children->datas;
    const int total = datas.sizeAsInt();
    if (offset < 0) offset += total;
    if (offset < 0 || offset >= total) return {};
    const int end = (limit < 0 || limit > total - offset) ? total : offset + limit;
    Vector<Data*> out;
    out.reserve(static_cast<size_t>(end - offset));
    for (int i = offset; i < end; ++i) out.push_back(datas.at(i));
    return out;
}

Vector<Data*> Data::children(const std::string& name) const
{
    if (name.empty()) return children();
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return {};
    Vector<Data*> out;
    if (const auto* iv = _p->children->indices.ptr(name); iv) {
        out.reserve(iv->size());
        for (const int i : *iv)
            out.push_back(_p->children->datas.value(i, nullptr));
    }
    return out;
}

Data::ChildEntries Data::childEntries(int offset, int limit) const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children || limit == 0) return {};
    const auto& ch = *_p->children;
    const int total = ch.datas.sizeAsInt();
    if (offset < 0) offset += total;
    if (offset < 0 || offset >= total) return {};
    const int end = (limit < 0 || limit > total - offset) ? total : offset + limit;
    ChildEntries out;
    out.reserve(static_cast<size_t>(end - offset));
    for (int i = offset; i < end; ++i) {
        Data* c = ch.datas.at(i);
        out.push_back({c, c ? ch.keyOf(c, i) : std::string()});
    }
    return out;
}

Strings Data::childNames() const
{
    Private::SharedLock lk(_p->children_mtx);
    if (!_p->children) return {};
    Strings out;
    Hash<char> seen;
    seen.reserve(_p->children->indices.size());
    for (const auto* n : _p->children->datas) {
        auto& nm = n->name();
        if (!nm.empty() && !seen.count(nm)) {
            seen[nm] = 0;
            out.push_back(nm);
        }
    }
    return out;
}

void Data::reserve(int child_count, int unique_name_count)
{
    if (child_count <= 0 && unique_name_count <= 0) return;
    Private::UniqueLock lk(_p->children_mtx);
    _p->ensureChildren()->reserve(child_count, unique_name_count);
}

// ============================================================================
// Data — child management
// ============================================================================

bool Data::insert(Data* child, int index)
{
    if (!child) {
        veLogE << "<ve.data> insert null child to " << path();
        return false;
    }
    if (child->parent()) {
        veLogW << "<ve.data> insert child with parent " << child->path() << " to " << path();
        child->parent()->take(child);
    }

    std::string key;
    {
        Private::UniqueLock lk(_p->children_mtx);
        auto* ch = _p->ensureChildren();
        int sz = ch->datas.sizeAsInt();

        // resolve negative index: -1 → append, -2 → before last, ...
        if (index < 0) index += sz + 1;
        if (index < 0 || index > sz) {
            veLogE << "<ve.data> insert index " << index << " out of range [0," << sz << "] on " << path();
            return false;
        }

        auto& nm = child->name();
        int oi = -1; // overlap index within same-name group (-1 = sole)

        if (index == sz) {
            // append — fast path, no shift needed
            ch->datas.push_back(child);
            if (!nm.empty()) {
                auto& iv = ch->indices[nm];
                iv.push_back(sz);
                if (iv.sizeAsInt() > 1) oi = iv.sizeAsInt() - 1;
            }
        } else {
            // insert at position — shift existing indices
            ch->shift(index, +1);
            ch->datas.insert(ch->datas.begin() + index, child);
            if (!nm.empty()) {
                auto& iv = ch->indices[nm];
                auto it = std::lower_bound(iv.begin(), iv.end(), index);
                oi = static_cast<int>(it - iv.begin());
                iv.insert(it, index);
                if (iv.sizeAsInt() <= 1) oi = -1;
            }
        }
        child->_p->parent = this;
        _p->child_count.store(ch->datas.sizeAsInt(), std::memory_order_release);

        // build key (index already known — no indexOf needed)
        key = toKey(nm, nm.empty() ? index : oi);
    }

    trigger<DATA_ADDED>(key, 0);
    if (isWatching()) activate(DATA_ADDED, this);
    return true;
}

bool Data::insert(const Datas& children, int index)
{
    if (children.empty()) return true;

    for (auto* c : children) {
        if (!c) {
            veLogE << "<ve.data> batch insert contains null child to " << path();
            return false;
        }
    }

    // detach from existing parents (before locking, take() will lock)
    for (auto* c : children) {
        if (c->parent()) {
            veLogW << "<ve.data> batch insert child with parent " << c->path() << " to " << path();
            c->parent()->take(c);
        }
    }

    std::string firstKey;
    int batch = 0;
    {
        Private::UniqueLock lk(_p->children_mtx);
        auto* ch = _p->ensureChildren();
        int sz    = ch->datas.sizeAsInt();
        batch = static_cast<int>(children.size());

        // resolve negative index
        if (index < 0) index += sz + 1;
        if (index < 0 || index > sz) {
            veLogE << "<ve.data> batch insert index " << index << " out of range [0," << sz << "] on " << path();
            return false;
        }

        // shift existing indices >= pos by batch size (once!)
        if (index < sz) ch->shift(index, +batch);

        // bulk-insert into flat vector
        ch->datas.insert(ch->datas.begin() + index, children.begin(), children.end());

        // update indices + parent for each child in the batch
        int firstOI = -1; // overlap index for first child
        for (int i = 0; i < batch; ++i) {
            auto* c  = children[i];
            int   gi = index + i;
            c->_p->parent = this;
            if (!c->name().empty()) {
                auto& iv = ch->indices[c->name()];
                auto  it = std::lower_bound(iv.begin(), iv.end(), gi);
                if (i == 0) firstOI = static_cast<int>(it - iv.begin());
                iv.insert(it, gi);
                if (i == 0 && iv.sizeAsInt() <= 1) firstOI = -1;
            }
        }
        _p->child_count.store(ch->datas.sizeAsInt(), std::memory_order_release);

        // build firstKey (index already known)
        auto& nm = children[0]->name();
        firstKey = toKey(nm, nm.empty() ? index : firstOI);
    }

    trigger<DATA_ADDED>(firstKey, batch - 1);
    if (isWatching()) activate(DATA_ADDED, this);
    return true;
}

Data* Data::append(const std::string& name, int overlap)
{
    if (overlap < 0) return nullptr;
    if (overlap == 0) {
        auto* c = new Data(name);
        insert(c);          // insert(child, -1) → append
        return c;
    }
    // batch: create 1 + overlap nodes, single batch insert
    Datas batch;
    batch.reserve(1 + overlap);
    for (int i = 0; i <= overlap; ++i)
        batch.push_back(new Data(name));
    insert(batch);            // batch insert at end (-1)
    return batch.front();
}

Data* Data::take(Data* child)
{
    if (!child) return nullptr;

    std::string key;
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children) return nullptr;

        auto& nm = child->name();
        int pos = -1;
        int oi  = -1; // overlap index (-1 = sole)

        if (nm.empty()) {
            // anonymous: linear scan (only way without extra indexing)
            for (int i = 0; i < _p->children->datas.sizeAsInt(); ++i) {
                if (_p->children->datas.at(i) == child) { pos = i; break; }
            }
        } else {
            // named: one-pass → find pos + overlap index + erase from indices
            auto it = _p->children->indices.find(nm);
            if (it != _p->children->indices.end()) {
                auto& ivec = it->second;
                for (uint32_t j = 0; j < ivec.size(); ++j) {
                    if (_p->children->datas.value(ivec[j], nullptr) == child) {
                        pos = ivec[j];
                        if (ivec.sizeAsInt() > 1) oi = static_cast<int>(j);
                        ivec.erase(j);
                        break;
                    }
                }
                if (ivec.empty()) _p->children->indices.erase(it);
            }
        }

        if (pos < 0) return nullptr;

        // build key before removal (pos/oi already known)
        key = nm.empty() ? toKey("", pos) : toKey(nm, oi);

        // remove from flat vector + shift remaining indices
        _p->children->datas.erase(_p->children->datas.begin() + pos);
        _p->children->shift(pos, -1);

        child->_p->parent = nullptr;
        _p->child_count.store(_p->children->datas.sizeAsInt(), std::memory_order_release);
    }

    trigger<DATA_REMOVED>(key, 0);
    if (isWatching()) activate(DATA_REMOVED, this);
    return child;
}

bool Data::remove(Data* child)
{
    if (auto* n = take(child)) { delete n; return true; }
    return false;
}

bool Data::remove(const std::string& name)
{
    if (name.empty()) return remove(last());
    bool removed = false;
    while (const auto* n = take(name)) {
        delete n;
        removed = true;
    }
    return removed;
}

bool Data::reorder(int from, int to)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children) return false;
        auto& ch = *_p->children;
        const int sz = ch.datas.sizeAsInt();
        if (sz <= 1) return false;
        if (from < 0) from += sz;
        if (to < 0) to += sz;
        if (from < 0 || from >= sz || to < 0 || to >= sz || from == to) return false;

        auto& v = ch.datas;
        if (from < to) {
            std::rotate(v.begin() + from, v.begin() + from + 1, v.begin() + to + 1);
        } else {
            std::rotate(v.begin() + to, v.begin() + from, v.begin() + from + 1);
        }
        ch.rebuildIndices();
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

bool Data::reorder(const Ints& indices)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children || !_p->children->applyOrder(indices)) return false;
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

bool Data::reorder(const Strings& keys, char key_sep)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children || keys.empty()) return false;
        auto& ch = *_p->children;
        if (ch.datas.sizeAsInt() <= 1) return false;
        Ints picked;
        picked.reserve(keys.size());
        for (const auto& k : keys) {
            const int idx = ch.resolveKeyIndex(k, key_sep);
            if (idx >= 0) picked.push_back(idx);
        }
        if (!ch.applyOrder(picked)) return false;
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

bool Data::reorder(const Datas& children)
{
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children || children.empty()) return false;
        auto& ch = *_p->children;
        if (ch.datas.sizeAsInt() <= 1) return false;
        Ints picked;
        picked.reserve(children.size());
        for (const auto* c : children) {
            if (!c) continue;
            const int idx = ch.indexOf(c, -1);
            if (idx >= 0) picked.push_back(idx);
        }
        if (!ch.applyOrder(picked)) return false;
    }

    trigger<DATA_REORDERED>();
    if (isWatching()) activate(DATA_REORDERED, this);
    return true;
}

void Data::clear(bool auto_delete)
{
    Private::Children* ch = nullptr;
    int cnt = 0;
    {
        Private::UniqueLock lk(_p->children_mtx);
        if (!_p->children) return;
        ch = _p->children;
        cnt = ch->datas.sizeAsInt();
        _p->children = nullptr;
        _p->child_count.store(0, std::memory_order_release);
    }
    Private::destroyChildren(ch, auto_delete);
    if (cnt > 0) {
        trigger<DATA_REMOVED>(std::string("#0"), cnt - 1);
        if (isWatching()) activate(DATA_REMOVED, this);
    }
}

namespace {

// Walk children, calling fn(child, name, overlap, index) with each child's key parts
// (key = name#overlap for named children, #index for anonymous ones).
template <typename Fn>
void forEachKeyed(const Data::Datas& children, Fn fn)
{
    Hash<int> seen;
    for (int i = 0; i < children.sizeAsInt(); ++i) {
        auto* c = children[i];
        if (!c) continue;
        const int overlap = c->name().empty() ? 0 : seen[c->name()]++;
        fn(c, c->name(), overlap, i);
    }
}

} // namespace

void Data::copy(const Data* other, int copy_flags, int depth)
{
    if (!other || other == this) return;

    if (depth != 0) {
        // 1. remove children whose key does not exist in other
        if (flags::get(copy_flags, COPY_REMOVE))
            forEachKeyed(children(), [&](Data* d, const std::string& name, int overlap, int index) {
                if (!(name.empty() ? other->child(index) : other->child(name, overlap))) remove(d);
            });

        // 2. each child of other lands on the data at its key — named n#k → the k-th
        //    child named n, anonymous #i → the i-th child whatever its name — and is
        //    copied recursively; an unresolved key is appended first (COPY_INSERT)
        const auto other_children = other->children();
        if (flags::get(copy_flags, COPY_INSERT) && other_children.sizeAsInt() > count()) {
            reserve(other_children.sizeAsInt());
        }
        forEachKeyed(other_children, [&, next = depth > 0 ? depth - 1 : -1] (Data* s, const std::string& name, int overlap, int index) {
            auto* d = name.empty() ? child(index) : child(name, overlap);
            if (!d) {
                if (!flags::get(copy_flags, COPY_INSERT)) return;
                d = append(name);
                if (!d) return;
            }
            d->copy(s, copy_flags, next);
        });
    }

    // 3. own value — COPY_REPLACE overwrites anything, otherwise only fill null
    if (flags::get(copy_flags, COPY_REPLACE) || get().isNull()) {
        if (flags::get(copy_flags, COPY_UPDATE)) {
            update(other->get());
        } else {
            set(other->get());
        }
    }
}

// ============================================================================
// Data — key (parseKey/toKey/keyIndex/isName inherited from Node<Data>)
// ============================================================================

std::string Data::keyOf(const Data* child, int guess) const
{
    if (!child) return "";
    Private::SharedLock lk(_p->children_mtx);
    return _p->children ? _p->children->keyOf(child, guess) : "";
}

// ============================================================================
// Data — container interface (iterators)
// ============================================================================

Data::ChildIterator Data::begin() const
{
    if (!_p->children || _p->children->datas.empty()) return ChildIterator(nullptr);
    return ChildIterator(_p->children->datas.data());
}

Data::ChildIterator Data::end() const
{
    if (!_p->children || _p->children->datas.empty()) return ChildIterator(nullptr);
    auto& v = _p->children->datas;
    return ChildIterator(v.data() + v.size());
}

Data::ReverseChildIterator Data::rbegin() const
{
    if (!_p->children || _p->children->datas.empty()) return ReverseChildIterator(nullptr);
    auto& v = _p->children->datas;
    return ReverseChildIterator(v.data() + v.size());
}

Data::ReverseChildIterator Data::rend() const
{
    if (!_p->children || _p->children->datas.empty()) return ReverseChildIterator(nullptr);
    return ReverseChildIterator(_p->children->datas.data());
}

// ============================================================================
// Data — mutable atKey / atPath (const find-only inherited from Node<Data>)
// ============================================================================

Data* Data::atKey(int index)
{
    if (Data* c = const_cast<const Data*>(this)->atKey(index)) return c;

    if (index < 0) return nullptr;
    if (!append(index - count())) {
        veLogE << "<ve.data> at index failed append to " << path() << ", index = " << index << ", count = " << count();
        return nullptr;
    }
    Data* c = child(index); // rematch
    if (!c) veLogE << "<ve.data> at index failed on " << path() << " with index " << index;
    return c;
}

Data* Data::atKey(std::string_view name, int overlap)
{
    if (Data* c = const_cast<const Data*>(this)->atKey(name, overlap)) return c;

    if (overlap < 0) return nullptr;
    const std::string name_str(name);
    if (!append(name_str, overlap - count(name_str))) {
        veLogE << "<ve.data> at index failed append to " << path() << ", key = " << toKey(name, overlap) << ", count = " << count(name_str);
        return nullptr;
    }
    Data* c = child(name_str, overlap); // rematch
    if (!c) veLogE << "<ve.data> at index failed on " << path() << " with key " << toKey(name, overlap);
    return c;
}

Data* Data::atKey(std::string_view key, char key_sep)
{
    std::string_view nm; int idx;
    if (!parseKey(key, nm, idx, key_sep)) return nullptr;
    return (nm.empty() && idx >= 0) ? at(idx) : at(nm, idx);
}

Data* Data::atPath(std::string_view path, char path_sep, char key_sep)
{
    if (path.empty()) return this;
    Data* cur = this;

    while (!path.empty() && cur) {
        auto slash = path.find(path_sep);
        auto seg = (slash == std::string_view::npos) ? path : path.substr(0, slash);
        path = (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
        if (seg.empty()) continue;

        cur = cur->atKey(seg, key_sep);
    }
    return cur;
}

Data* Data::globalAt(std::string_view path, char path_sep, char key_sep)
{
    return data::root()->atPath(path, path_sep, key_sep);
}

bool Data::erase(const std::string& path, bool auto_delete)
{
    auto* t = find(path);
    if (!t || !t->_p->parent) return false;
    if (auto_delete) return t->_p->parent->remove(t);
    return t->_p->parent->take(t) != nullptr;
}

// ============================================================================
// Data — signal bubbling (activate)
// ============================================================================

void Data::activate(SignalT signal, Data* source)
{
    if (isSilent()) return;  // silent: suppress emission + stop bubbling

    // Trigger DATA_ACTIVATED on this node with (signal, source)
    trigger<DATA_ACTIVATED>(Var::ListV{signal, static_cast<void*>(source)});

    // Bubble up to parent only if parent is watching
    if (auto* p = parent()) {
        if (p->isWatching())
            p->activate(signal, source);
    }
}

void Data::watchAll(bool on, int depth)
{
    watch(on);
    if (depth == 0) return;
    const int next = depth < 0 ? -1 : depth - 1;
    for (auto* c : *this) c->watchAll(on, next);
}

void Data::silentAll(bool on, int depth)
{
    silent(on);
    if (depth == 0) return;
    const int next = depth < 0 ? -1 : depth - 1;
    for (auto* c : *this) c->silentAll(on, next);
}

// ============================================================================
// Data — value operations
// ============================================================================

Var Data::value() const { return _p->value.loadConcurrent(); }

bool Data::getBool(bool def) const { return _p->value.loadConcurrent(def); }
int Data::getInt(int def) const { return _p->value.loadConcurrent(def); }
int64_t Data::getInt64(int64_t def) const { return _p->value.loadConcurrent(def); }
double Data::getDouble(double def) const { return _p->value.loadConcurrent(def); }
std::string Data::getString(const std::string& def) const  { return value().toString(def); }

Data* Data::set(const Var& v)
{
    Var old = _p->value.exchangeConcurrent(Var(v));
    trigger<DATA_CHANGED>(v, std::move(old));
    if (isWatching()) activate(DATA_CHANGED, this);
    return this;
}

Data* Data::set(Var&& v)
{
    const bool notify = !isSilent() && hasConnection(DATA_CHANGED);
    Var cur;
    if (notify) cur = v;
    Var old = _p->value.exchangeConcurrent(std::move(v));
    if (notify) trigger(DATA_CHANGED, Var(Var::ListV{std::move(cur), std::move(old)}));
    if (isWatching()) activate(DATA_CHANGED, this);
    return this;
}

bool Data::update(const Var& v)
{
    Var old(v);
    if (!_p->value.updateConcurrent(old)) return false;
    trigger<DATA_CHANGED>(v, std::move(old));
    if (isWatching()) activate(DATA_CHANGED, this);
    return true;
}

// ============================================================================
// Data — global data tree
// ============================================================================

namespace data {

Data* root() { static auto* s = new Data(); return s; }

}

Data* d(const std::string& path, bool auto_create)
{
    return auto_create ? data::root()->at(path) : data::root()->find(path);
}

// ============================================================================
// Data — debug
// ============================================================================

static std::string dumpImpl(const Data* n, bool color, int depth, int indent, int tree)
{
    const char* dim   = color ? "\x1b[2m"  : "";
    const char* cyan  = color ? "\x1b[36m" : "";
    const char* green = color ? "\x1b[32m" : "";
    const char* reset = color ? "\x1b[0m"  : "";

    std::string out;
    if (!n->get().isNull())
        out += "= " + std::string(green) + n->get().toString() + reset + "\n";
    else
        out += std::string(dim) + "(none)" + reset + "\n";

    if (depth == 0) return out;

    auto entries = n->childEntries();
    int total = entries.sizeAsInt();
    if (total == 0) return out;

    std::string pad(indent, ' ');
    std::string bar;
    for (int t = 1; t < tree; ++t) bar += "\xe2\x94\x80";
    std::string connMid  = pad + "\xe2\x94\x9c" + bar;
    std::string connLast = pad + "\xe2\x94\x94" + bar;
    std::string contMid  = pad + "\xe2\x94\x82" + std::string(tree - 1, ' ');
    std::string contLast(indent + tree, ' ');

    int next = depth > 0 ? depth - 1 : depth;
    for (int i = 0; i < total; ++i) {
        auto* ch = entries[i].data;
        if (!ch) continue;
        bool last = (i == total - 1);
        std::string key = entries[i].key;
        if (key.empty()) key = "(anon)";

        const std::string& conn = last ? connLast : connMid;
        const std::string& cont = last ? contLast : contMid;

        std::string sub = dumpImpl(ch, color, next, indent, tree);
        size_t nl = sub.find('\n');

        out += std::string(dim) + conn + reset
             + std::string(cyan) + key + reset + " "
             + sub.substr(0, nl + 1);

        size_t pos = nl + 1;
        while (pos < sub.size()) {
            size_t end = sub.find('\n', pos);
            if (end == std::string::npos) break;
            out += std::string(dim) + cont + reset + sub.substr(pos, end - pos + 1);
            pos = end + 1;
        }
    }
    return out;
}

std::string Data::dump(int depth, int indent, int tree, bool color) const
{
    return dumpImpl(this, color, depth, indent, tree);
}

} // namespace ve
