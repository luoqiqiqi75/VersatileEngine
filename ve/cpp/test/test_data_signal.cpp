// test_data_signal.cpp — Data signal tests (DATA_ADDED, DATA_REMOVED, DATA_ACTIVATED, bubbling)
#include "ve_test.h"
#include "ve/core/data.h"

using namespace ve;

// ============================================================================
// NODE_CHILD_ADDED — single insert
// ============================================================================

VE_TEST(data_signal_insert_fires_added) {
    Data root("root");
    int fired = 0;
    std::string key;
    int overlap = -1;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string& k, int ov) {
        key = k; overlap = ov; ++fired;
    });
    root.append("child");
    VE_ASSERT_EQ(fired, 1);
    VE_ASSERT_EQ(key, "child");
    VE_ASSERT_EQ(overlap, 0);  // single insert → overlap 0
}

VE_TEST(data_signal_insert_anon_fires_added) {
    Data root("root");
    std::string key;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string& k, int) { key = k; });
    root.append("");
    VE_ASSERT_EQ(key, "#0");  // first anon child → global index 0
}

VE_TEST(data_signal_insert_at_fires_key) {
    Data root("root");
    root.append("a");
    root.append("b");

    std::string key;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string& k, int) { key = k; });
    root.insert(new Data("mid"), 1);  // insert at index 1

    VE_ASSERT_EQ(key, "mid");
}

VE_TEST(data_signal_insert_overlap_key) {
    Data root("root");
    root.append("item");

    std::string key;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string& k, int) { key = k; });
    root.append("item");  // second "item" → "item#1"

    VE_ASSERT_EQ(key, "item#1");
}

// ============================================================================
// NODE_CHILD_ADDED — batch insert
// ============================================================================

VE_TEST(data_signal_batch_insert_fires_once) {
    Data root("root");
    int fired = 0;
    std::string key;
    int overlap = -1;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string& k, int ov) {
        key = k; overlap = ov; ++fired;
    });

    Data::Datas batch;
    for (int i = 0; i < 5; ++i) batch.push_back(new Data("n" + std::to_string(i)));
    root.insert(batch);

    VE_ASSERT_EQ(fired, 1);       // fires once for the whole batch
    VE_ASSERT_EQ(key, "n0");      // key of first inserted child
    VE_ASSERT_EQ(overlap, 4);     // 5 children → overlap = 4
}

VE_TEST(data_signal_batch_insert_anon) {
    Data root("root");
    std::string key;
    int overlap = -1;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string& k, int ov) { key = k; overlap = ov; });

    Data::Datas batch;
    for (int i = 0; i < 3; ++i) batch.push_back(new Data(""));
    root.insert(batch);

    VE_ASSERT_EQ(key, "#0");
    VE_ASSERT_EQ(overlap, 2);  // 3 children → overlap = 2
}

// ============================================================================
// NODE_CHILD_REMOVED — take / remove
// ============================================================================

VE_TEST(data_signal_take_fires_removed) {
    Data root("root");
    auto* c = root.append("child");
    int fired = 0;
    std::string key;
    int overlap = -1;
    root.connect(Data::DATA_REMOVED, &root, [&](const std::string& k, int ov) {
        key = k; overlap = ov; ++fired;
    });
    auto* taken = root.take(c);
    VE_ASSERT_EQ(fired, 1);
    VE_ASSERT_EQ(key, "child");
    VE_ASSERT_EQ(overlap, 0);  // single remove → overlap 0
    VE_ASSERT(taken == c);
    delete taken;
}

VE_TEST(data_signal_remove_overlap_key) {
    Data root("root");
    root.append("item");
    auto* second = root.append("item");  // item#1
    root.append("item");                 // item#2

    std::string key;
    root.connect(Data::DATA_REMOVED, &root, [&](const std::string& k, int) { key = k; });
    root.take(second);

    VE_ASSERT_EQ(key, "item#1");
    delete second;
}

VE_TEST(data_signal_remove_anon) {
    Data root("root");
    root.append("");
    auto* c = root.append("");

    std::string key;
    root.connect(Data::DATA_REMOVED, &root, [&](const std::string& k, int) { key = k; });
    root.take(c);

    VE_ASSERT_EQ(key, "#1");
    delete c;
}

// ============================================================================
// NODE_CHILD_REMOVED — clear
// ============================================================================

VE_TEST(data_signal_clear_fires_removed) {
    Data root("root");
    for (int i = 0; i < 10; ++i) root.append("n" + std::to_string(i));

    int fired = 0;
    std::string key;
    int overlap = -1;
    root.connect(Data::DATA_REMOVED, &root, [&](const std::string& k, int ov) {
        key = k; overlap = ov; ++fired;
    });
    root.clear();

    VE_ASSERT_EQ(fired, 1);
    VE_ASSERT_EQ(key, "#0");      // clear reports from index 0
    VE_ASSERT_EQ(overlap, 9);     // 10 children → overlap = 9
}

VE_TEST(data_signal_clear_empty_no_fire) {
    Data root("root");
    int fired = 0;
    root.connect(Data::DATA_REMOVED, &root, [&](const std::string&, int) { ++fired; });
    root.clear();
    VE_ASSERT_EQ(fired, 0);  // no children → no signal
}

// ============================================================================
// SILENT flag — suppress signals
// ============================================================================

VE_TEST(data_signal_silent_suppresses_added) {
    Data root("root");
    int fired = 0;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string&, int) { ++fired; });
    root.silent(true);
    root.append("x");
    VE_ASSERT_EQ(fired, 0);  // signal suppressed

    root.silent(false);
    root.append("y");
    VE_ASSERT_EQ(fired, 1);  // signal fires again
}

VE_TEST(data_signal_silent_suppresses_removed) {
    Data root("root");
    auto* c = root.append("x");
    int fired = 0;
    root.connect(Data::DATA_REMOVED, &root, [&](const std::string&, int) { ++fired; });
    root.silent(true);
    root.remove(c);
    VE_ASSERT_EQ(fired, 0);

    auto* c2 = root.append("y");
    root.silent(false);
    root.remove(c2);
    VE_ASSERT_EQ(fired, 1);
}

// ============================================================================
// DATA_ACTIVATED — signal bubbling
// ============================================================================

VE_TEST(data_signal_activate_fires_locally) {
    Data root("root");
    int64_t sig = -1;
    void* src_ptr = nullptr;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int64_t s, void* p) {
        sig = s; src_ptr = p;
    });
    root.activate(42, &root);

    VE_ASSERT_EQ(sig, 42);
    VE_ASSERT(src_ptr == &root);
}

VE_TEST(data_signal_activate_bubbles_up) {
    Data root("root");
    root.watch(true);
    auto* child = root.append("child");

    int64_t root_sig = -1;
    void* root_src = nullptr;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int64_t s, void* p) {
        root_sig = s; root_src = p;
    });

    child->activate(99, child);

    VE_ASSERT_EQ(root_sig, 99);       // bubbled to root
    VE_ASSERT(root_src == child);       // source is child
}

VE_TEST(data_signal_activate_not_watching_stops_bubble) {
    Data root("root");
    // NOT watching → bubble should stop
    auto* child = root.append("child");

    int fired = 0;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int, void*) { ++fired; });
    child->activate(1, child);

    VE_ASSERT_EQ(fired, 0);  // root not watching → no bubble received
}

VE_TEST(data_signal_activate_silent_stops_bubble) {
    Data root("root");
    root.watch(true);
    auto* child = root.append("child");
    child->silent(true);

    int fired = 0;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int, void*) { ++fired; });
    child->activate(1, child);

    VE_ASSERT_EQ(fired, 0);  // child is silent → stops emission + bubbling
}

VE_TEST(data_signal_activate_deep_chain) {
    Data root("root");
    root.watch(true);
    auto* a = root.append("a");
    a->watch(true);
    auto* b = a->append("b");
    b->watch(true);
    auto* c = b->append("c");

    int root_count = 0;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int, void*) { ++root_count; });
    int a_count = 0;
    a->connect(Data::DATA_ACTIVATED, a, [&](int, void*) { ++a_count; });
    int b_count = 0;
    b->connect(Data::DATA_ACTIVATED, b, [&](int, void*) { ++b_count; });

    c->activate(7, c);  // c → b → a → root

    VE_ASSERT_EQ(b_count, 1);
    VE_ASSERT_EQ(a_count, 1);
    VE_ASSERT_EQ(root_count, 1);
}

VE_TEST(data_signal_watchAll_depth_bounds_bubbling) {
    Data root("root");
    auto* a = root.append("a");
    auto* b = a->append("b");
    auto* c = b->append("c");

    // watchAll with depth=1 watches root (0) and direct children a (1), NOT b (2) or c (3)
    root.watchAll(true, 1);
    VE_ASSERT(root.isWatching());
    VE_ASSERT(a->isWatching());
    VE_ASSERT(!b->isWatching());
    VE_ASSERT(!c->isWatching());

    int root_count = 0;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int64_t, void*) { ++root_count; });

    b->set(Var(1));
    c->set(Var(2));
    VE_ASSERT_EQ(root_count, 0);

    a->set(Var(3));
    VE_ASSERT_EQ(root_count, 1);
}

// ============================================================================
// DATA_ACTIVATED — triggered by insert/remove
// ============================================================================

VE_TEST(data_signal_insert_triggers_activate) {
    Data root("root");
    root.watch(true);

    int activated = 0;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int64_t sig, void*) {
        if (sig == Data::DATA_ADDED) ++activated;
    });

    root.append("test");
    VE_ASSERT_EQ(activated, 1);
}

VE_TEST(data_signal_remove_triggers_activate) {
    Data root("root");
    root.watch(true);
    auto* c = root.append("test");

    int activated = 0;
    root.connect(Data::DATA_ACTIVATED, &root, [&](int64_t sig, void*) {
        if (sig == Data::DATA_REMOVED) ++activated;
    });

    root.remove(c);
    VE_ASSERT_EQ(activated, 1);
}

// ============================================================================
// Multiple signals — connect count tracking
// ============================================================================

VE_TEST(data_signal_copy_triggers_added_and_removed) {
    Data src("src");
    src.append("head");
    src.append("tail");

    Data dst("dst");
    dst.append("tail");
    dst.append("extra");

    int added = 0;
    int removed = 0;
    std::string added_key;
    std::string removed_key;
    int added_overlap = -1;
    int removed_overlap = -1;
    Vector<std::string> events;

    dst.connect(Data::DATA_ADDED, &dst, [&](const std::string& key, int overlap) {
        ++added;
        added_key = key;
        added_overlap = overlap;
        events.push_back("added:" + key);
    });
    dst.connect(Data::DATA_REMOVED, &dst, [&](const std::string& key, int overlap) {
        ++removed;
        removed_key = key;
        removed_overlap = overlap;
        events.push_back("removed:" + key);
    });

    dst.copy(&src, Data::COPY_STRICT);

    VE_ASSERT_EQ(added, 1);
    VE_ASSERT_EQ(added_key, "head");
    VE_ASSERT_EQ(added_overlap, 0);
    VE_ASSERT_EQ(removed, 1);
    VE_ASSERT_EQ(removed_key, "extra");
    VE_ASSERT_EQ(removed_overlap, 0);
    VE_ASSERT_EQ(events.sizeAsInt(), 2);
    VE_ASSERT_EQ(events[0], "removed:extra");
    VE_ASSERT_EQ(events[1], "added:head");
}

VE_TEST(data_signal_multiple_inserts_fires) {
    Data root("root");
    int fires = 0;
    int last_overlap = -1;
    root.connect(Data::DATA_ADDED, &root, [&](const std::string&, int ov) {
        last_overlap = ov; ++fires;
    });

    root.append("a");
    VE_ASSERT_EQ(last_overlap, 0);  // single → overlap 0
    root.append("b");
    root.append("c");

    VE_ASSERT_EQ(fires, 3);         // fires once per insert
    VE_ASSERT_EQ(last_overlap, 0);  // each single insert → overlap 0
}

VE_TEST(data_signal_disconnect_stops_delivery) {
    Data root("root");
    Object obs("obs");
    int fired = 0;
    root.connect(Data::DATA_ADDED, &obs, [&](const std::string&, int) { ++fired; });

    root.append("a");
    VE_ASSERT_EQ(fired, 1);

    root.disconnect(Data::DATA_ADDED, &obs);
    root.append("b");
    VE_ASSERT_EQ(fired, 1);  // disconnected, no more signals
}

// ============================================================================
// DATA_REORDERED — single signal only (no DATA_ADDED / DATA_REMOVED)
// ============================================================================

VE_TEST(data_signal_reorder_fires_single_signal_and_bubbles) {
    Data root("root");
    Data* list = root.append("list");
    list->append("a")->set(1);
    list->append("b")->set(2);
    list->append("c")->set(3);

    int added = 0, removed = 0, reordered = 0, activated = 0;
    list->connect<Data::DATA_ADDED>(list, [&](const std::string&, int) { ++added; });
    list->connect<Data::DATA_REMOVED>(list, [&](const std::string&, int) { ++removed; });
    list->onReordered(list, [&]() { ++reordered; });

    root.watchAll(true);
    root.connect(Data::DATA_ACTIVATED, &root, [&](int64_t sig, void* src) {
        if (sig == Data::DATA_REORDERED && src == list) ++activated;
    });

    VE_ASSERT(list->reorder(0, 2));
    VE_ASSERT_EQ(added, 0);
    VE_ASSERT_EQ(removed, 0);
    VE_ASSERT_EQ(reordered, 1);
    VE_ASSERT_EQ(activated, 1);

    // No-op reorder emits nothing
    VE_ASSERT(!list->reorder(1, 1));
    VE_ASSERT(!list->reorder(Strings{"b", "c", "a"}));
    VE_ASSERT_EQ(reordered, 1);
    VE_ASSERT_EQ(activated, 1);

    // Silent suppresses signal and bubbling
    list->silent(true);
    VE_ASSERT(list->reorder(2, 0));
    VE_ASSERT_EQ(reordered, 1);
    VE_ASSERT_EQ(activated, 1);
}
