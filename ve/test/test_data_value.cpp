// test_data_value.cpp — Data value operations + ve::d() global accessor
#include "ve_test.h"
#include "ve/core/data.h"
#include "ve/core/convert.h"

using namespace ve;

namespace {
struct ReentrantStringValue { Data* data; };
}

template<> struct ve::Convert<ReentrantStringValue> {
    static std::string toString(const ReentrantStringValue& value) {
        value.data->set("converted");
        return "custom";
    }
    static Bytes toBin(const ReentrantStringValue&) { return {}; }
};

// ============================================================================
// Data value / set / get (non-null means has value)
// ============================================================================

VE_TEST(data_value_default_no_value) {
    Data n("test");
    VE_ASSERT(n.get().isNull());
}

VE_TEST(data_value_set_int) {
    Data n("test");
    n.set(Var(42));
    VE_ASSERT_EQ(n.get().toInt(), 42);
}

VE_TEST(data_value_set_string) {
    Data n("test");
    n.set(Var("hello"));
    VE_ASSERT_EQ(n.get().toString(), "hello");
}

VE_TEST(data_value_set_double) {
    Data n("test");
    n.set(Var(3.14));
    VE_ASSERT_NEAR(n.get().toDouble(), 3.14, 0.001);
}

VE_TEST(data_value_set_overwrites) {
    Data n("test");
    n.set(Var(1));
    VE_ASSERT_EQ(n.get().toInt(), 1);
    n.set(Var(2));
    VE_ASSERT_EQ(n.get().toInt(), 2);
}

VE_TEST(data_value_set_rvalue) {
    Data n("test");
    Var v(99);
    n.set(std::move(v));
    VE_ASSERT_EQ(n.get().toInt(), 99);
}

VE_TEST(data_value_get_typed) {
    Data n("test");
    n.set(Var(42));
    VE_ASSERT_EQ(n.getInt(), 42);
    VE_ASSERT_NEAR(n.getDouble(), 42.0, 0.001);
    VE_ASSERT_EQ(n.getString(), "42");
}

VE_TEST(data_value_get_default) {
    Data n("test");
    VE_ASSERT_EQ(n.getInt(99), 99);
    VE_ASSERT_NEAR(n.getDouble(1.5), 1.5, 0.001);
    VE_ASSERT_EQ(n.getString(), "");
}

VE_TEST(data_value_get_typed_container) {
    Data n("test");
    n.set(Var(Var::ListV{1, 2, 3}));
    VE_ASSERT_EQ(n.getInt(7), 7);
    VE_ASSERT_EQ(n.getInt64(8), 8);
    VE_ASSERT_NEAR(n.getDouble(1.5), 1.5, 0.001);
    VE_ASSERT_EQ(n.getBool(true), true);
    VE_ASSERT_EQ(n.getString(), "[1, 2, 3]");
    n.set(Var("5"));
    VE_ASSERT_EQ(n.getInt(), 5);
}

VE_TEST(data_value_getAs_template) {
    Data n("test");
    n.set(Var(42));
    VE_ASSERT_EQ(n.getAs<int>(), 42);
    VE_ASSERT_EQ(n.getAs<std::string>(), "42");
}

VE_TEST(data_value_get_child_path) {
    Data root("root");
    auto* child = root.append("x");
    child->set(Var(7));
    VE_ASSERT_EQ(root.find("x")->getInt(), 7);
    VE_ASSERT(root.find("nonexistent") == nullptr);
}

// ============================================================================
// Data::update — conditional set
// ============================================================================

VE_TEST(data_value_update_changes) {
    Data n("test");
    bool changed = n.update(Var(1));
    VE_ASSERT(changed);
    VE_ASSERT_EQ(n.get().toInt(), 1);

    changed = n.update(Var(2));
    VE_ASSERT(changed);
    VE_ASSERT_EQ(n.get().toInt(), 2);
}

VE_TEST(data_value_update_no_change) {
    Data n("test");
    n.set(Var(42));
    bool changed = n.update(Var(42));
    VE_ASSERT(!changed);
}

// ============================================================================
// NODE_DATA_CHANGED signal
// ============================================================================

VE_TEST(data_signal_data_changed_fires) {
    Data n("test");
    int fired = 0;
    Var new_val, old_val;
    n.connect(Data::DATA_CHANGED, &n, [&](const Var& nv, const Var& ov) {
        new_val = nv; old_val = ov; ++fired;
    });

    n.set(Var(42));
    VE_ASSERT_EQ(fired, 1);
    VE_ASSERT_EQ(new_val.toInt(), 42);
    VE_ASSERT(old_val.isNull());
}

VE_TEST(data_signal_data_changed_old_value) {
    Data n("test");
    n.set(Var(1));

    Var new_val, old_val;
    n.connect(Data::DATA_CHANGED, &n, [&](const Var& nv, const Var& ov) {
        new_val = nv; old_val = ov;
    });

    n.set(Var(2));
    VE_ASSERT_EQ(new_val.toInt(), 2);
    VE_ASSERT_EQ(old_val.toInt(), 1);
}

VE_TEST(data_signal_data_changed_update_no_fire) {
    Data n("test");
    n.set(Var(42));

    int fired = 0;
    n.connect(Data::DATA_CHANGED, &n, [&](const Var&, const Var&) { ++fired; });

    n.update(Var(42));
    VE_ASSERT_EQ(fired, 0);

    n.update(Var(99));
    VE_ASSERT_EQ(fired, 1);
}

VE_TEST(data_signal_data_changed_bubbles) {
    Data root("root");
    root.watch(true);
    auto* child = root.append("child");
    // ve does not inherit watch on append (unlike imol ModuleObject). activate() from set()
    // is only invoked when the node whose value changes is watching.
    child->watch(true);

    int64_t sig = -1;
    void* src = nullptr;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int64_t s, void* p) {
        sig = s; src = p;
    });

    child->set(Var(10));
    VE_ASSERT_EQ(sig, Data::DATA_CHANGED);
    VE_ASSERT(src == child);
}

VE_TEST(data_signal_data_changed_silent) {
    Data n("test");
    int fired = 0;
    n.connect(Data::DATA_CHANGED, &n, [&](const Var&, const Var&) { ++fired; });

    n.silent(true);
    n.set(Var(1));
    VE_ASSERT_EQ(fired, 0);

    n.silent(false);
    n.set(Var(2));
    VE_ASSERT_EQ(fired, 1);
}

// ============================================================================
// dump() with value
// ============================================================================

VE_TEST(data_dump_shows_value) {
    Data n("item");
    n.set(Var(42));
    std::string d = n.dump();
    VE_ASSERT(d.find("42") != std::string::npos);
}

// ============================================================================
// ve::d() global accessor + ve::data::root()
// ============================================================================

VE_TEST(data_global_data_root) {
    auto* dr = ve::data::root();
    VE_ASSERT(dr != nullptr);
    VE_ASSERT(dr == ve::data::root());
}

VE_TEST(data_global_n_create_and_get) {
    ve::d("test_global/a/b")->set(Var(42));
    VE_ASSERT_EQ(ve::d("test_global/a/b")->getInt(), 42);
}

VE_TEST(data_global_n_path_hierarchy) {
    ve::d("test_hier/x/y")->set(Var(1));
    ve::d("test_hier/x/z")->set(Var(2));

    auto* x = ve::data::root()->find("test_hier/x");
    VE_ASSERT(x != nullptr);
    VE_ASSERT_EQ(x->count(), 2);
}

VE_TEST(data_global_n_slash_path) {
    ve::d("test_d/a/b")->set(Var(99));
    VE_ASSERT_EQ(ve::d("test_d/a/b")->getInt(), 99);
    VE_ASSERT(ve::data::root()->find("test_d/a/b") != nullptr);
}

VE_TEST(data_global_n_find_without_create) {
    VE_ASSERT(ve::data::root()->find("test_n_no_create/missing") == nullptr);
    VE_ASSERT(ve::d("test_n_no_create/missing", false) == nullptr);
    VE_ASSERT(ve::data::root()->find("test_n_no_create/missing") == nullptr);
}

VE_TEST(data_value_concurrent_reads)
{
    Data data;
    const std::string text(8192, 'x');
    const Var value(text);
    data.set(value);
    std::atomic<bool> start{false};
    std::atomic<int> ready{0};
    std::atomic<int> errors{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t] {
            ready.fetch_add(1);
            while (!start.load()) { std::this_thread::yield(); }
            for (int i = 0; i < 10000; ++i) {
                const Var snapshot = data.get();
                if (snapshot != value) ++errors;
                const auto result = t & 1 ? data.getString() : data.getAs<std::string>();
                if (result != text || data.getInt() != -1) ++errors;
            }
        });
    }
    while (ready.load() != 6) { std::this_thread::yield(); }
    start.store(true);
    for (auto& thread : threads) { thread.join(); }
    VE_ASSERT_EQ(errors.load(), 0);
}

VE_TEST(data_value_concurrent_get_set_mixed_types)
{
    Data data;
    const std::string text(256, 'x');
    const Var values[] = {Var(42), Var(text), Var(1.5), Var(Bytes{1, 2, 3, 4}),
        Var(true), Var(Var::ListV{Var("item"), Var(2)}), Var{}};
    constexpr int count = sizeof(values) / sizeof(values[0]);
    data.set(values[0]);
    std::atomic<bool> start{false};
    std::atomic<int> ready{0};
    std::atomic<int> errors{0};
    constexpr int readers = 4, writers = 2;
    std::vector<std::thread> threads;
    for (int t = 0; t < readers + writers; ++t) {
        threads.emplace_back([&, t] {
            ready.fetch_add(1);
            while (!start.load()) { std::this_thread::yield(); }
            for (int i = 0; i < 20000; ++i) {
                if (t >= readers) {
                    const Var& v = values[(i + t) % count];
                    if (i & 1) data.set(v); else data.set(Var(v));
                    continue;
                }
                const Var snapshot = data.get();
                bool known = false;
                for (const auto& v : values) { known |= snapshot == v; }
                if (!known) ++errors;
            }
        });
    }
    while (ready.load() != readers + writers) { std::this_thread::yield(); }
    start.store(true);
    for (auto& thread : threads) { thread.join(); }
    VE_ASSERT_EQ(errors.load(), 0);
}

VE_TEST(data_value_concurrent_update_fires_once)
{
    // Persistent threads released together each round, so updates really race.
    constexpr int threads_d = 6, rounds = 2000;
    const std::string text(64, 'u');
    Data data;
    std::atomic<int> fired{0}, changed{0}, go{0}, done{0}, bad{0};
    data.connect(Data::DATA_CHANGED, &data, [&](const Var&, const Var&) { fired.fetch_add(1); });
    std::vector<std::thread> threads;
    for (int t = 0; t < threads_d; ++t) {
        threads.emplace_back([&, t] {
            for (int r = 1; r <= rounds; ++r) {
                while (go.load() < r) { std::this_thread::yield(); }
                if (data.update(t & 1 ? Var(text) : Var(std::string(text)))) changed.fetch_add(1);
                done.fetch_add(1);
            }
        });
    }
    for (int r = 1; r <= rounds; ++r) {
        data.set(Var());
        fired.store(0); changed.store(0); done.store(0);
        go.store(r);
        while (done.load() < threads_d) { std::this_thread::yield(); }
        if (changed.load() != 1 || fired.load() != 1 || data.getString() != text) bad.fetch_add(1);
    }
    for (auto& thread : threads) { thread.join(); }
    VE_ASSERT_EQ(bad.load(), 0);
}

VE_TEST(data_value_scalar_and_heap_roundtrip)
{
    Data data;
    int pointee = 42;
    const Var values[] = {Var{}, Var(true), Var(false),
        Var(INT64_C(9007199254740993)), Var(INT64_C(-9007199254740993)),
        Var(1.25), Var(-2.5), Var("text"), Var(Bytes{1, 2, 3}),
        Var(Var::ListV{Var("item")}), Var(static_cast<void*>(&pointee))};
    for (int repeat = 0; repeat < 3; ++repeat) {
        for (const auto& value : values) {
            data.set(value);
            VE_ASSERT(data.get() == value);
            data.set(Var(value));
            VE_ASSERT(data.get() == value);
        }
    }
}

VE_TEST(data_value_signal_reentrant_read_and_write) {
    Data data;
    int signals = 0;
    data.onChanged(&data, [&](const Var& next, const Var& old) {
        ++signals;
        VE_ASSERT(data.get() == next);
        if (next == Var("first")) {
            VE_ASSERT(old.isNull());
            VE_ASSERT(data.update("second"));
            VE_ASSERT_EQ(next.toString(), "first");
        } else {
            VE_ASSERT_EQ(next.toString(), "second");
            VE_ASSERT_EQ(old.toString(), "first");
        }
    });
    data.set(Var("first"));
    VE_ASSERT_EQ(signals, 2);
    VE_ASSERT_EQ(data.getString(), "second");
}

VE_TEST(data_value_update_missing_null_does_not_create) {
    Data root;
    VE_ASSERT(!root.update(0, Var{}));
    VE_ASSERT(!root.update("value", 0, Var{}));
    VE_ASSERT(!root.update("path/value", Var{}));
    VE_ASSERT_EQ(root.count(), 0);
}

VE_TEST(data_value_string_conversion_reentrant) {
    Data data;
    const Var custom = Var::custom(ReentrantStringValue{&data});
    data.set(custom);
    VE_ASSERT_EQ(data.getString(), "custom");
    VE_ASSERT_EQ(data.getString(), "converted");
    data.set(Var::ListV{custom});
    VE_ASSERT_EQ(data.getAs<std::string>(), "[custom]");
    VE_ASSERT_EQ(data.getString(), "converted");
}

VE_TEST(data_global_n_update) {
    auto* data = ve::d("test_upd/val");
    data->set(Var(0));
    VE_ASSERT(!data->update(Var(0)));
    VE_ASSERT(data->update(Var(1)));
    VE_ASSERT_EQ(data->getInt(), 1);
}
