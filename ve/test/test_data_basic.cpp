// test_data_basic.cpp — creation, child query, count, iteration
#include "ve_test.h"
#include "ve/core/data.h"

using namespace ve;

// ============================================================================
// Creation
// ============================================================================

VE_TEST(data_create_default) {
    Data n;
    VE_ASSERT_EQ(n.name(), "");
    VE_ASSERT(n.parent() == nullptr);
    VE_ASSERT_EQ(n.count(), 0);
}

VE_TEST(data_create_named) {
    Data n("root");
    VE_ASSERT_EQ(n.name(), "root");
    VE_ASSERT_EQ(n.count(), 0);
}

// ============================================================================
// Named children
// ============================================================================

VE_TEST(data_append_named) {
    Data root("root");
    Data* a = root.append("a");
    Data* b = root.append("b");

    VE_ASSERT(a != nullptr);
    VE_ASSERT(b != nullptr);
    VE_ASSERT_EQ(root.count(), 2);
    VE_ASSERT_EQ(a->name(), "a");
    VE_ASSERT_EQ(b->name(), "b");
    VE_ASSERT(a->parent() == &root);
    VE_ASSERT(b->parent() == &root);
}

VE_TEST(data_child_by_name) {
    Data root("root");
    root.append("x");
    root.append("y");

    VE_ASSERT(root.child("x") != nullptr);
    VE_ASSERT(root.child("y") != nullptr);
    VE_ASSERT(root.child("z") == nullptr);
    VE_ASSERT_EQ(root.child("x")->name(), "x");
}

VE_TEST(data_insert_own_name) {
    Data root("root");
    Data* c = new Data("myname");
    root.insert(c);
    VE_ASSERT_EQ(root.child("myname"), c);
    VE_ASSERT_EQ(root.count(), 1);
}

VE_TEST(data_has) {
    Data root("root");
    root.append("foo");
    VE_ASSERT(root.has("foo"));
    VE_ASSERT(!root.has("bar"));
}

VE_TEST(data_has_ptr) {
    Data root("root");
    Data* a = root.append("a");
    Data other("other");
    VE_ASSERT(root.has(a));
    VE_ASSERT(!root.has(&other));
    VE_ASSERT(!root.has(nullptr));
}

VE_TEST(data_has_global_index) {
    Data root("root");
    root.append("a");
    root.append("b");
    VE_ASSERT(root.has(0));
    VE_ASSERT(root.has(1));
    VE_ASSERT(!root.has(2));

    // negative index: -1 = last element → has
    VE_ASSERT(root.has(-1));
    VE_ASSERT(root.has(-2));
    VE_ASSERT(!root.has(-3));
}

// ============================================================================
// Duplicate-named children (XML pattern)
// ============================================================================

VE_TEST(data_duplicate_names) {
    Data root("root");
    Data* i0 = root.append("item");
    Data* i1 = root.append("item");
    Data* i2 = root.append("item");

    VE_ASSERT_EQ(root.count(), 3);
    VE_ASSERT_EQ(root.count("item"), 3);
    VE_ASSERT_EQ(root.child("item", 0), i0);
    VE_ASSERT_EQ(root.child("item", 1), i1);
    VE_ASSERT_EQ(root.child("item", 2), i2);
    // Note: child(name, overlap) with out-of-range overlap has undefined behavior in Release mode
    // VE_ASSERT(root.child("item", 3) == nullptr);
    VE_ASSERT_EQ(root.child("item"), i0);  // default index=0
}

VE_TEST(data_children_by_name) {
    Data root("root");
    root.append("item");
    root.append("other");
    root.append("item");

    auto items = root.children("item");
    VE_ASSERT_EQ(items.sizeAsInt(), 2);
    auto others = root.children("other");
    VE_ASSERT_EQ(others.sizeAsInt(), 1);
}

// ============================================================================
// Anonymous children (list pattern)
// ============================================================================

VE_TEST(data_anonymous_children) {
    Data root("root");
    Data* c0 = root.append("");
    Data* c1 = root.append("");
    Data* c2 = root.append("");

    VE_ASSERT_EQ(root.count(), 3);
    VE_ASSERT_EQ(root.count(""), 3);   // count("") = count() = 3
    VE_ASSERT_EQ(c0->name(), "");

    // child("", n) = child(n) — global index
    VE_ASSERT_EQ(root.child("", 0), c0);
    VE_ASSERT_EQ(root.child("", 1), c1);
    VE_ASSERT_EQ(root.child("", 2), c2);
}

// ============================================================================
// Global index: child(int)
// ============================================================================

VE_TEST(data_child_global_pure_list) {
    Data root("root");
    for (int i = 0; i < 100; ++i) root.append("");

    VE_ASSERT_EQ(root.count(), 100);
    VE_ASSERT(root.child(0) != nullptr);
    VE_ASSERT(root.child(50) != nullptr);
    VE_ASSERT(root.child(99) != nullptr);
    VE_ASSERT(root.child(100) == nullptr);

    // negative index: -1 = last, -100 = first, -101 = OOB
    VE_ASSERT_EQ(root.child(-1), root.child(99));
    VE_ASSERT_EQ(root.child(-100), root.child(0));
    VE_ASSERT(root.child(-101) == nullptr);
}

VE_TEST(data_child_global_named) {
    Data root("root");
    Data* a = root.append("a");
    Data* b = root.append("b");
    Data* c = root.append("c");

    // insertion order: a, b, c
    VE_ASSERT_EQ(root.child(0), a);
    VE_ASSERT_EQ(root.child(1), b);
    VE_ASSERT_EQ(root.child(2), c);
}

VE_TEST(data_child_global_mixed) {
    Data root("root");
    Data* a0 = root.append("");
    Data* a1 = root.append("");
    Data* x  = root.append("x");
    Data* a2 = root.append("");
    Data* y  = root.append("y");

    VE_ASSERT_EQ(root.count(), 5);

    // true insertion order: a0, a1, x, a2, y
    VE_ASSERT_EQ(root.child(0), a0);
    VE_ASSERT_EQ(root.child(1), a1);
    VE_ASSERT_EQ(root.child(2), x);
    VE_ASSERT_EQ(root.child(3), a2);
    VE_ASSERT_EQ(root.child(4), y);

    // child("", n) = child(n) — global index, NOT anon-only
    VE_ASSERT_EQ(root.child("", 0), a0);
    VE_ASSERT_EQ(root.child("", 2), x);   // global index 2 = x
    VE_ASSERT_EQ(root.child("", 3), a2);  // global index 3 = a2

    // named access via indices
    VE_ASSERT_EQ(root.child("x", 0), x);
    VE_ASSERT_EQ(root.child("y", 0), y);
}

// ============================================================================
// Iteration
// ============================================================================

VE_TEST(data_children_order) {
    Data root("root");
    root.append("b");
    root.append("a");
    root.append("c");

    auto kids = root.children();
    VE_ASSERT_EQ(kids.sizeAsInt(), 3);
    VE_ASSERT_EQ(kids[0]->name(), "b");
    VE_ASSERT_EQ(kids[1]->name(), "a");
    VE_ASSERT_EQ(kids[2]->name(), "c");
}

VE_TEST(data_child_names) {
    Data root("root");
    root.append("x");
    root.append("y");
    root.append("x");  // dup, same group

    auto names = root.childNames();
    VE_ASSERT_EQ(names.sizeAsInt(), 2);
    VE_ASSERT_EQ(names[0], "x");
    VE_ASSERT_EQ(names[1], "y");
}

VE_TEST(data_count) {
    Data root("root");
    VE_ASSERT_EQ(root.count(), 0);
    VE_ASSERT_EQ(root.count("x"), 0);

    root.append("x");
    root.append("x");
    root.append("y");
    VE_ASSERT_EQ(root.count(), 3);
    VE_ASSERT_EQ(root.count("x"), 2);
    VE_ASSERT_EQ(root.count("y"), 1);
    VE_ASSERT_EQ(root.count("z"), 0);
}

// ============================================================================
// Container interface: operator[], iterator
// ============================================================================

VE_TEST(data_operator_index_int) {
    Data root("root");
    auto* a = root.append("a");
    auto* b = root.append("b");
    VE_ASSERT_EQ(root[0], a);
    VE_ASSERT_EQ(root[1], b);
    VE_ASSERT(root[2] == nullptr);
    VE_ASSERT_EQ(root[-1], b);   // negative index: -1 = last
    VE_ASSERT_EQ(root[-2], a);
}

VE_TEST(data_operator_index_name) {
    Data root("root");
    auto* x = root.append("x");
    auto* y = root.append("y");
    VE_ASSERT_EQ(root["x"], x);
    VE_ASSERT_EQ(root["y"], y);
    VE_ASSERT(root["z"] == nullptr);
}

VE_TEST(data_range_for_empty) {
    Data root("root");
    int cnt = 0;
    for (auto* c : root) { (void)c; ++cnt; }
    VE_ASSERT_EQ(cnt, 0);
}

VE_TEST(data_range_for_named) {
    Data root("root");
    root.append("b");
    root.append("a");
    root.append("c");

    Vector<std::string> names;
    for (auto* c : root) names.push_back(c->name());

    VE_ASSERT_EQ(names.sizeAsInt(), 3);
    VE_ASSERT_EQ(names[0], "b");
    VE_ASSERT_EQ(names[1], "a");
    VE_ASSERT_EQ(names[2], "c");
}

VE_TEST(data_range_for_anon) {
    Data root("root");
    for (int i = 0; i < 5; ++i) root.append("");

    int cnt = 0;
    for (auto* c : root) { VE_ASSERT(c != nullptr); ++cnt; }
    VE_ASSERT_EQ(cnt, 5);
}

VE_TEST(data_range_for_mixed) {
    Data root("root");
    auto* a0 = root.append("");
    auto* a1 = root.append("");
    auto* x  = root.append("x");
    auto* a2 = root.append("");
    auto* y  = root.append("y");

    Vector<Data*> got;
    for (auto* c : root) got.push_back(c);

    // true insertion order: a0, a1, x, a2, y
    VE_ASSERT_EQ(got.sizeAsInt(), 5);
    VE_ASSERT_EQ(got[0], a0);
    VE_ASSERT_EQ(got[1], a1);
    VE_ASSERT_EQ(got[2], x);
    VE_ASSERT_EQ(got[3], a2);
    VE_ASSERT_EQ(got[4], y);
}

VE_TEST(data_iterator_matches_children) {
    Data root("root");
    for (int i = 0; i < 3; ++i) root.append("");
    root.append("x");
    root.append("y");
    for (int i = 0; i < 2; ++i) root.append("x");

    auto kids = root.children();
    Vector<Data*> via_iter;
    for (auto* c : root) via_iter.push_back(c);

    VE_ASSERT_EQ(kids.sizeAsInt(), via_iter.sizeAsInt());
    for (int i = 0; i < kids.sizeAsInt(); ++i)
        VE_ASSERT_EQ(kids[i], via_iter[i]);
}

VE_TEST(data_iterator_postincrement) {
    Data root("root");
    root.append("a");
    root.append("b");

    auto it = root.begin();
    auto* first = *it++;
    auto* second = *it;
    VE_ASSERT_EQ(first->name(), "a");
    VE_ASSERT_EQ(second->name(), "b");
}

VE_TEST(data_rbegin_rend_empty) {
    Data root("root");
    VE_ASSERT(root.rbegin() == root.rend());
}

VE_TEST(data_reverse_named) {
    Data root("root");
    root.append("a");
    root.append("b");
    root.append("c");

    Vector<std::string> names;
    for (auto it = root.rbegin(); it != root.rend(); ++it)
        names.push_back((*it)->name());

    VE_ASSERT_EQ(names.sizeAsInt(), 3);
    VE_ASSERT_EQ(names[0], "c");
    VE_ASSERT_EQ(names[1], "b");
    VE_ASSERT_EQ(names[2], "a");
}

VE_TEST(data_reverse_anon) {
    Data root("root");
    for (int i = 0; i < 5; ++i) root.append();

    int cnt = 0;
    for (auto it = root.rbegin(); it != root.rend(); ++it) {
        VE_ASSERT(*it != nullptr);
        ++cnt;
    }
    VE_ASSERT_EQ(cnt, 5);
}

VE_TEST(data_reverse_mixed) {
    Data root("root");
    auto* a0 = root.append();
    auto* a1 = root.append();
    auto* x  = root.append("x");
    auto* a2 = root.append();
    auto* y  = root.append("y");

    // forward insertion order: a0, a1, x, a2, y
    // reverse:                 y, a2, x, a1, a0
    Vector<Data*> got;
    for (auto it = root.rbegin(); it != root.rend(); ++it)
        got.push_back(*it);

    VE_ASSERT_EQ(got.sizeAsInt(), 5);
    VE_ASSERT_EQ(got[0], y);
    VE_ASSERT_EQ(got[1], a2);
    VE_ASSERT_EQ(got[2], x);
    VE_ASSERT_EQ(got[3], a1);
    VE_ASSERT_EQ(got[4], a0);
}

VE_TEST(data_reverse_matches_forward) {
    Data root("root");
    for (int i = 0; i < 3; ++i) root.append();
    root.append("x");
    root.append("y");
    for (int i = 0; i < 2; ++i) root.append("x");

    Vector<Data*> fwd;
    for (auto* c : root) fwd.push_back(c);

    Vector<Data*> rev;
    for (auto it = root.rbegin(); it != root.rend(); ++it)
        rev.push_back(*it);

    VE_ASSERT_EQ(fwd.sizeAsInt(), rev.sizeAsInt());
    int n = fwd.sizeAsInt();
    for (int i = 0; i < n; ++i)
        VE_ASSERT_EQ(fwd[i], rev[(uint32_t)(n - 1 - i)]);
}

VE_TEST(data_reverse_postincrement) {
    Data root("root");
    root.append("a");
    root.append("b");

    auto it = root.rbegin();
    auto* first = *it++;
    auto* second = *it;
    VE_ASSERT_EQ(first->name(), "b");
    VE_ASSERT_EQ(second->name(), "a");
}
