// test_data_management.cpp — insert, append, take, remove, clear, reserve, slices
#include "ve_test.h"
#include "ve/core/data.h"

#include <atomic>
#include <thread>
#include <vector>

using namespace ve;

// ============================================================================
// Name validation (isName: not empty, no path_sep, no key_sep)
// ============================================================================

VE_TEST(data_isName) {
    // valid names: plain identifiers (no '/' no '#')
    VE_ASSERT(Data::isName("hello"));
    VE_ASSERT(Data::isName("item_2"));
    VE_ASSERT(Data::isName("a.b"));

    // names containing key_sep '#' are not valid names
    VE_ASSERT(!Data::isName("item#0"));
    VE_ASSERT(!Data::isName("item#2"));
    VE_ASSERT(!Data::isName("tag#100"));
    VE_ASSERT(!Data::isName("#0"));
    VE_ASSERT(!Data::isName("#99"));
    VE_ASSERT(!Data::isName("#"));
    VE_ASSERT(!Data::isName("a#"));
    VE_ASSERT(!Data::isName("#abc"));
    VE_ASSERT(!Data::isName("a#b"));

    // names containing path_sep '/' are not valid names
    VE_ASSERT(!Data::isName("/"));
    VE_ASSERT(!Data::isName("a/b"));
    VE_ASSERT(!Data::isName("a#1/b"));

    // empty is not a valid name
    VE_ASSERT(!Data::isName(""));
}

VE_TEST(data_keyIndex) {
    // keys with explicit index
    VE_ASSERT_EQ(Data::keyIndex("#0"), 0);
    VE_ASSERT_EQ(Data::keyIndex("#5"), 5);
    VE_ASSERT_EQ(Data::keyIndex("#99"), 99);
    VE_ASSERT_EQ(Data::keyIndex("item#0"), 0);
    VE_ASSERT_EQ(Data::keyIndex("item#3"), 3);
    VE_ASSERT_EQ(Data::keyIndex("tag#100"), 100);

    // keys with implicit index 0
    VE_ASSERT_EQ(Data::keyIndex("hello"), 0);
    VE_ASSERT_EQ(Data::keyIndex("#"), 0);
    VE_ASSERT_EQ(Data::keyIndex("a#"), 0);

    // invalid keys
    VE_ASSERT_EQ(Data::keyIndex(""), -1);
    VE_ASSERT_EQ(Data::keyIndex("#abc"), -1);
}

VE_TEST(data_insert_null_rejected) {
    Data root("root");
    VE_ASSERT(!root.insert(nullptr));
    VE_ASSERT(!root.insert(nullptr, 0));
    VE_ASSERT_EQ(root.count(), 0);
}

// ============================================================================
// Insert
// ============================================================================

VE_TEST(data_insert_basic) {
    Data root("root");
    Data* a = new Data("a");
    Data* b = new Data("b");

    VE_ASSERT(root.insert(a));
    VE_ASSERT(root.insert(b));
    VE_ASSERT_EQ(root.count(), 2);
    VE_ASSERT_EQ(root.child("a"), a);
    VE_ASSERT_EQ(root.child("b"), b);
}

VE_TEST(data_insert_at_index) {
    Data root("root");
    auto* i0 = new Data("item");
    auto* i2 = new Data("item");
    auto* i1 = new Data("item");

    root.insert(i0);
    root.insert(i2);
    // insert i1 between i0 and i2
    VE_ASSERT(root.insert(i1, 1));
    VE_ASSERT_EQ(root.count("item"), 3);
    VE_ASSERT_EQ(root.child("item", 0), i0);
    VE_ASSERT_EQ(root.child("item", 1), i1);
    VE_ASSERT_EQ(root.child("item", 2), i2);
}

VE_TEST(data_insert_at_zero) {
    Data root("root");
    auto* a = new Data("x");
    auto* b = new Data("y");

    // insert(child) to create first, then insert(child, 0) to prepend
    root.insert(a);
    VE_ASSERT(root.insert(b, 0));
    VE_ASSERT_EQ(root.count(), 2);
    VE_ASSERT_EQ(root.child(0), b);
    VE_ASSERT_EQ(root.child(1), a);
}

VE_TEST(data_insert_out_of_range_rejected) {
    Data root("root");
    auto* c = new Data();

    // index 0 on empty root → valid (the only valid position)
    VE_ASSERT(root.insert(c, 0));
    VE_ASSERT_EQ(root.count(), 1);

    // index 5 > count()==1 → rejected
    auto* d = new Data();
    VE_ASSERT(!root.insert(d, 5));
    VE_ASSERT_EQ(root.count(), 1);

    // negative overflow: -3 + 1 + 1 = -1 → rejected
    VE_ASSERT(!root.insert(d, -3));
    VE_ASSERT_EQ(root.count(), 1);
    delete d;
}

VE_TEST(data_insert_negative_index) {
    Data root("root");
    auto* a = new Data("a");
    auto* b = new Data("b");
    auto* c = new Data("c");
    auto* d = new Data("d");

    root.insert(a);         // [a]
    root.insert(b);         // [a, b]
    root.insert(c, -1);    // -1 → append → [a, b, c]
    VE_ASSERT_EQ(root.count(), 3);
    VE_ASSERT_EQ(root.child(2), c);

    root.insert(d, -2);    // -2 + 3+1 = 2 → insert before c → [a, b, d, c]
    VE_ASSERT_EQ(root.count(), 4);
    VE_ASSERT_EQ(root.child(0), a);
    VE_ASSERT_EQ(root.child(1), b);
    VE_ASSERT_EQ(root.child(2), d);
    VE_ASSERT_EQ(root.child(3), c);
}

VE_TEST(data_insert_batch) {
    Data root("root");
    root.append("x");   // [x]

    Data::Datas batch;
    batch.push_back(new Data("a"));
    batch.push_back(new Data("b"));
    batch.push_back(new Data("c"));

    // batch insert at position 0 (prepend)
    VE_ASSERT(root.insert(batch, 0));
    VE_ASSERT_EQ(root.count(), 4);
    VE_ASSERT_EQ(root.child(0)->name(), "a");
    VE_ASSERT_EQ(root.child(1)->name(), "b");
    VE_ASSERT_EQ(root.child(2)->name(), "c");
    VE_ASSERT_EQ(root.child(3)->name(), "x");
}

VE_TEST(data_insert_batch_append) {
    Data root("root");
    root.append("x");   // [x]

    Data::Datas batch;
    batch.push_back(new Data("a"));
    batch.push_back(new Data("b"));

    // batch insert at -1 (append)
    VE_ASSERT(root.insert(batch));
    VE_ASSERT_EQ(root.count(), 3);
    VE_ASSERT_EQ(root.child(0)->name(), "x");
    VE_ASSERT_EQ(root.child(1)->name(), "a");
    VE_ASSERT_EQ(root.child(2)->name(), "b");
}

VE_TEST(data_insert_batch_middle) {
    Data root("root");
    root.append("x");
    root.append("y");   // [x, y]

    Data::Datas batch;
    batch.push_back(new Data("a"));
    batch.push_back(new Data("a"));

    // batch insert at position 1 (between x and y)
    VE_ASSERT(root.insert(batch, 1));
    VE_ASSERT_EQ(root.count(), 4);
    VE_ASSERT_EQ(root.child(0)->name(), "x");
    VE_ASSERT_EQ(root.child(1)->name(), "a");
    VE_ASSERT_EQ(root.child(2)->name(), "a");
    VE_ASSERT_EQ(root.child(3)->name(), "y");

    // same-name indices should be correct
    VE_ASSERT_EQ(root.count("a"), 2);
    VE_ASSERT_EQ(root.child("a", 0), root.child(1));
    VE_ASSERT_EQ(root.child("a", 1), root.child(2));
}

VE_TEST(data_insert_prepend) {
    Data root("root");
    auto* a = new Data();
    auto* b = new Data();
    root.insert(a);
    root.insert(b, 0);  // prepend

    VE_ASSERT_EQ(root.count(), 2);
    VE_ASSERT_EQ(root.child("", 0), b);
    VE_ASSERT_EQ(root.child("", 1), a);
}

VE_TEST(data_insert_reparent) {
    Data r1("r1");
    Data r2("r2");

    Data* c = r1.append("c");
    VE_ASSERT(c->parent() == &r1);
    VE_ASSERT_EQ(r1.count(), 1);

    r2.insert(c);  // auto-reparents from r1
    VE_ASSERT(c->parent() == &r2);
    VE_ASSERT_EQ(r1.count(), 0);
    VE_ASSERT_EQ(r2.count(), 1);
}

// ============================================================================
// Append (convenience wrappers)
// ============================================================================

VE_TEST(data_append_basic) {
    Data root("root");
    Data* x = root.append("x");
    VE_ASSERT(x != nullptr);
    VE_ASSERT_EQ(x->name(), "x");
    VE_ASSERT(x->parent() == &root);
}

VE_TEST(data_append_any_name) {
    // insert no longer rejects names with # or / — validation is in key/path methods
    Data root("root");
    VE_ASSERT(root.append("has#hash") != nullptr);
    VE_ASSERT(root.append("has/slash") != nullptr);
    VE_ASSERT_EQ(root.count(), 2);
}

VE_TEST(data_append_overlap) {
    Data root("root");
    Data* target = root.append("item", 2);  // creates 3 nodes (1 + 2 overlap)

    VE_ASSERT(target != nullptr);
    VE_ASSERT_EQ(root.count(), 3);
    VE_ASSERT_EQ(root.count("item"), 3);
    VE_ASSERT_EQ(root.child("item", 0), target);  // returns first
}

VE_TEST(data_append_anon_overlap) {
    Data root("root");
    Data* c = root.append(3);  // append("", 3) → creates 4 anon nodes

    VE_ASSERT(c != nullptr);
    VE_ASSERT_EQ(root.count(), 4);
    VE_ASSERT_EQ(root.child(0), c);  // returns first
}

// ============================================================================
// Take
// ============================================================================

VE_TEST(data_take_by_ptr) {
    Data root("root");
    Data* a = root.append("a");
    root.append("b");

    Data* taken = root.take(a);
    VE_ASSERT_EQ(taken, a);
    VE_ASSERT(a->parent() == nullptr);
    VE_ASSERT_EQ(root.count(), 1);
    VE_ASSERT(root.child("a") == nullptr);

    delete a;
}

VE_TEST(data_take_by_name) {
    Data root("root");
    Data* x = root.append("x");
    root.append("y");

    Data* taken = root.take("x");
    VE_ASSERT_EQ(taken, x);
    VE_ASSERT_EQ(root.count(), 1);

    delete x;
}

VE_TEST(data_take_null) {
    Data root("root");
    VE_ASSERT(root.take(nullptr) == nullptr);
}

VE_TEST(data_take_nonexistent) {
    Data root("root");
    VE_ASSERT(root.take("nope") == nullptr);
}

// ============================================================================
// Remove
// ============================================================================

VE_TEST(data_remove_by_ptr) {
    Data root("root");
    Data* a = root.append("a");
    root.append("b");

    VE_ASSERT(root.remove(a));
    VE_ASSERT_EQ(root.count(), 1);
    VE_ASSERT(root.child("a") == nullptr);
    VE_ASSERT(root.child("b") != nullptr);
}

VE_TEST(data_remove_by_name_index) {
    Data root("root");
    root.append("item");
    root.append("item");
    root.append("item");

    VE_ASSERT(root.remove("item", 1));
    VE_ASSERT_EQ(root.count("item"), 2);
    VE_ASSERT_EQ(root.count(), 2);
}

VE_TEST(data_remove_all_by_name) {
    Data root("root");
    root.append("x");
    root.append("y");
    root.append("x");

    VE_ASSERT(root.remove("x"));
    VE_ASSERT_EQ(root.count("x"), 0);
    VE_ASSERT_EQ(root.count(), 1);
}

VE_TEST(data_remove_nonexistent) {
    Data root("root");
    VE_ASSERT(!root.remove("nope"));
}

// ============================================================================
// Clear
// ============================================================================

VE_TEST(data_clear) {
    Data root("root");
    root.append("a");
    root.append("b");
    root.append("c");
    VE_ASSERT_EQ(root.count(), 3);

    root.clear();
    VE_ASSERT_EQ(root.count(), 0);
}

VE_TEST(data_clear_no_delete) {
    Data root("root");
    Data* a = root.append("a");

    root.clear(false);  // don't delete children
    VE_ASSERT_EQ(root.count(), 0);
    VE_ASSERT(a->parent() == nullptr);

    delete a;  // manual cleanup
}

// ============================================================================
// Copy
// ============================================================================

VE_TEST(data_copy_into_empty_tree) {
    Data src("src");
    src.set(42);
    src.append("config")->set("fast");
    src.append("item")->set(10);
    src.append("item")->set(20);
    src.append("")->set(30);

    Data dst("dst");
    dst.copy(&src);

    VE_ASSERT_EQ(dst.getInt(), 42);
    VE_ASSERT_EQ(dst.count(), 4);
    VE_ASSERT_EQ(dst.child("config")->getString(), "fast");
    VE_ASSERT_EQ(dst.child("item", 0)->getInt(), 10);
    VE_ASSERT_EQ(dst.child("item", 1)->getInt(), 20);
    VE_ASSERT_EQ(dst.child(3)->getInt(), 30);
    VE_ASSERT(dst.child("config") != src.child("config"));
    VE_ASSERT(dst.child("item", 0) != src.child("item", 0));
}

VE_TEST(data_copy_appends_unmatched_named_children) {
    Data src("src");
    src.append("head")->set(1);
    src.append("tail")->set(2);

    Data dst("dst");
    Data* tail = dst.append("tail");
    tail->set(-1);

    dst.copy(&src);

    VE_ASSERT_EQ(dst.count(), 2);
    VE_ASSERT_EQ(dst.child(0), tail);
    VE_ASSERT_EQ(tail->getInt(), 2);
    VE_ASSERT_EQ(dst.child(1)->name(), "head");
    VE_ASSERT_EQ(dst.child(1)->getInt(), 1);
}

VE_TEST(data_copy_anonymous_keys_land_on_named_children) {
    // schema import: {a:1,b:2,c:3} <- [4,5,6] fills by position, #i = i-th child
    Data src("src");
    src.append("")->set(4);
    src.append("")->set(5);
    src.append("")->set(6);

    Data dst("dst");
    Data* a = dst.append("a"); a->set(1);
    Data* b = dst.append("b"); b->set(2);
    Data* c = dst.append("c"); c->set(3);

    dst.copy(&src);

    VE_ASSERT_EQ(dst.count(), 3);
    VE_ASSERT_EQ(dst.child(0), a);
    VE_ASSERT_EQ(a->getInt(), 4);
    VE_ASSERT_EQ(b->getInt(), 5);
    VE_ASSERT_EQ(c->getInt(), 6);
}

VE_TEST(data_copy_named_keys_insert_alongside_anonymous) {
    // [4,5,6] <- {a:1,b:2,c:3}: keys a/b/c don't exist here, so they are
    // inserted; anonymous children are untouched and stay findable by #i
    Data src("src");
    src.append("a")->set(1);
    src.append("b")->set(2);
    src.append("c")->set(3);

    Data dst("dst");
    Data* n0 = dst.append(""); n0->set(4);
    Data* n1 = dst.append(""); n1->set(5);
    Data* n2 = dst.append(""); n2->set(6);

    dst.copy(&src);

    VE_ASSERT_EQ(dst.count(), 6);
    VE_ASSERT_EQ(n0->getInt(), 4);
    VE_ASSERT_EQ(n1->getInt(), 5);
    VE_ASSERT_EQ(n2->getInt(), 6);
    VE_ASSERT_EQ(dst.child("a")->getInt(), 1);
    VE_ASSERT_EQ(dst.child("b")->getInt(), 2);
    VE_ASSERT_EQ(dst.child("c")->getInt(), 3);
}

VE_TEST(data_copy_auto_remove_judges_keys_strictly) {
    // auto_remove drops children whose key has no strict match in src: named
    // children are not saved by anonymous source nodes at the same position
    Data src("src");
    src.append("")->set(4);
    src.append("")->set(5);

    Data dst("dst");
    dst.append("a")->set(1);
    dst.append("b")->set(2);

    dst.copy(&src, Data::COPY_STRICT);

    VE_ASSERT_EQ(dst.count(), 2);
    VE_ASSERT(dst.child(0)->name().empty());
    VE_ASSERT(dst.child(1)->name().empty());
    VE_ASSERT_EQ(dst.child(0)->getInt(), 4);
    VE_ASSERT_EQ(dst.child(1)->getInt(), 5);
}

VE_TEST(data_copy_preserves_extra_children_when_auto_remove_false) {
    Data src("src");
    src.append("keep")->set(7);

    Data dst("dst");
    Data* extra = dst.append("extra");
    Data* keep  = dst.append("keep");
    keep->set(-1);

    dst.copy(&src, Data::COPY_DEFAULT);

    VE_ASSERT_EQ(dst.count(), 2);
    VE_ASSERT_EQ(dst.child("keep"), keep);
    VE_ASSERT_EQ(keep->getInt(), 7);
    VE_ASSERT(dst.has(extra));
}

VE_TEST(data_copy_auto_insert_false_does_not_add_missing_children) {
    Data src("src");
    src.append("keep")->set(7);
    src.append("add")->set(3);

    Data dst("dst");
    Data* keep = dst.append("keep");
    keep->set(-1);

    dst.copy(&src, Data::COPY_REPLACE);

    VE_ASSERT_EQ(dst.count(), 1);
    VE_ASSERT_EQ(dst.child("keep"), keep);
    VE_ASSERT_EQ(keep->getInt(), 7);
    VE_ASSERT(!dst.has("add"));
}

VE_TEST(data_copy_removes_extra_children_when_auto_remove_true) {
    Data src("src");
    src.append("keep")->set(7);

    Data dst("dst");
    dst.append("extra")->set(99);
    Data* keep = dst.append("keep");
    keep->set(-1);

    dst.copy(&src, Data::COPY_STRICT);

    VE_ASSERT_EQ(dst.count(), 1);
    VE_ASSERT_EQ(dst.child("keep"), keep);
    VE_ASSERT_EQ(keep->getInt(), 7);
    VE_ASSERT(!dst.has("extra"));
}

VE_TEST(data_copy_matches_duplicate_names_by_overlap) {
    Data src("src");
    src.append("item")->set(10);
    src.append("item")->set(20);

    Data dst("dst");
    Data* first  = dst.append("item");
    Data* second = dst.append("item");
    dst.append("item")->set(99);

    dst.copy(&src, Data::COPY_STRICT);

    VE_ASSERT_EQ(dst.count("item"), 2);
    VE_ASSERT_EQ(dst.child("item", 0), first);
    VE_ASSERT_EQ(dst.child("item", 1), second);
    VE_ASSERT_EQ(first->getInt(), 10);
    VE_ASSERT_EQ(second->getInt(), 20);
}

VE_TEST(data_copy_matches_anonymous_children_by_occurrence) {
    Data src("src");
    src.append("")->set(1);
    src.append("named")->set(2);
    src.append("")->set(3);

    Data dst("dst");
    Data* anon0 = dst.append("");
    dst.append("named")->set(-1);
    Data* anon1 = dst.append("");
    dst.append("")->set(99);

    dst.copy(&src, Data::COPY_STRICT);

    VE_ASSERT_EQ(dst.count(), 3);
    VE_ASSERT_EQ(dst.child(0), anon0);
    VE_ASSERT_EQ(dst.child(2), anon1);
    VE_ASSERT_EQ(anon0->getInt(), 1);
    VE_ASSERT_EQ(dst.child("named")->getInt(), 2);
    VE_ASSERT_EQ(anon1->getInt(), 3);
}

VE_TEST(data_copy_reuses_nested_anonymous_children_in_place) {
    Data src("src");
    src.at("config/joint_types")->at(0)->set(10);
    src.at("config/joint_types")->at(1)->set(20);

    Data dst("dst");
    Data* joint_types = dst.at("config/joint_types");
    Data* first = joint_types->at(0);
    Data* second = joint_types->at(1);
    Data* extra = joint_types->at(2);
    first->set(-1);
    second->set(-2);
    extra->set(99);

    dst.copy(&src, Data::COPY_DEFAULT);

    VE_ASSERT_EQ(joint_types->count(), 3);
    VE_ASSERT_EQ(joint_types->child(0), first);
    VE_ASSERT_EQ(joint_types->child(1), second);
    VE_ASSERT_EQ(joint_types->child(2), extra);
    VE_ASSERT_EQ(first->getInt(), 10);
    VE_ASSERT_EQ(second->getInt(), 20);
    VE_ASSERT_EQ(extra->getInt(), 99);
}

VE_TEST(data_copy_reuses_nested_duplicate_named_children_by_overlap) {
    Data src("src");
    Data* src_cfg = src.at("config");
    src_cfg->append("joint")->set(1);
    src_cfg->append("joint")->set(2);

    Data dst("dst");
    Data* dst_cfg = dst.at("config");
    Data* first = dst_cfg->append("joint");
    Data* second = dst_cfg->append("joint");
    Data* extra = dst_cfg->append("joint");
    first->set(-1);
    second->set(-2);
    extra->set(99);

    dst.copy(&src, Data::COPY_DEFAULT);

    VE_ASSERT_EQ(dst_cfg->count("joint"), 3);
    VE_ASSERT_EQ(dst_cfg->child("joint", 0), first);
    VE_ASSERT_EQ(dst_cfg->child("joint", 1), second);
    VE_ASSERT_EQ(dst_cfg->child("joint", 2), extra);
    VE_ASSERT_EQ(first->getInt(), 1);
    VE_ASSERT_EQ(second->getInt(), 2);
    VE_ASSERT_EQ(extra->getInt(), 99);
}

VE_TEST(data_copy_nested_auto_remove_clears_extra_children) {
    Data src("src");
    src.at("value")->append("joint")->set(1);
    src.at("value")->append("joint")->set(2);

    Data dst("dst");
    Data* value = dst.at("value");
    Data* first = value->append("joint");
    Data* second = value->append("joint");
    value->append("joint")->set(99);
    first->set(-1);
    second->set(-2);

    value->copy(src.at("value"), Data::COPY_STRICT);

    VE_ASSERT_EQ(value->count("joint"), 2);
    VE_ASSERT_EQ(value->child("joint", 0), first);
    VE_ASSERT_EQ(value->child("joint", 1), second);
    VE_ASSERT_EQ(first->getInt(), 1);
    VE_ASSERT_EQ(second->getInt(), 2);
}

VE_TEST(data_copy_default_set_emits_changed_even_if_equal) {
    Data src("src");
    src.set(9);
    src.append("keep")->set(7);

    Data dst("dst");
    dst.set(9);
    Data* keep = dst.append("keep");
    keep->set(7);

    int root_changed = 0;
    int keep_changed = 0;
    dst.connect<Data::DATA_CHANGED>(&dst, [&](const Var&, const Var&) { ++root_changed; });
    keep->connect<Data::DATA_CHANGED>(keep, [&](const Var&, const Var&) { ++keep_changed; });

    dst.copy(&src);

    VE_ASSERT_EQ(root_changed, 1);
    VE_ASSERT_EQ(keep_changed, 1);
    VE_ASSERT_EQ(dst.getInt(), 9);
    VE_ASSERT_EQ(keep->getInt(), 7);
}

VE_TEST(data_copy_auto_update_suppresses_equal_value_signal) {
    Data src("src");
    src.set(9);
    src.append("keep")->set(7);

    Data dst("dst");
    dst.set(9);
    Data* keep = dst.append("keep");
    keep->set(7);

    int root_changed = 0;
    int keep_changed = 0;
    dst.connect<Data::DATA_CHANGED>(&dst, [&](const Var&, const Var&) { ++root_changed; });
    keep->connect<Data::DATA_CHANGED>(keep, [&](const Var&, const Var&) { ++keep_changed; });

    dst.copy(&src, Data::COPY_DEFAULT | Data::COPY_UPDATE);

    VE_ASSERT_EQ(root_changed, 0);
    VE_ASSERT_EQ(keep_changed, 0);
    VE_ASSERT_EQ(dst.getInt(), 9);
    VE_ASSERT_EQ(keep->getInt(), 7);
}

VE_TEST(data_copy_without_replace_only_fills_null_values) {
    Data src("src");
    src.set(100);
    src.append("filled")->set(1);
    src.append("blank")->set(2);
    src.append("added")->set(3);

    Data dst("dst");
    dst.set(9);                     // non-null, survives
    dst.append("filled")->set(-1);  // non-null, survives
    dst.append("blank");            // null, gets filled

    dst.copy(&src, Data::COPY_INSERT);

    VE_ASSERT_EQ(dst.getInt(), 9);
    VE_ASSERT_EQ(dst.child("filled")->getInt(), -1);
    VE_ASSERT_EQ(dst.child("blank")->getInt(), 2);
    VE_ASSERT_EQ(dst.child("added")->getInt(), 3);  // inserted nodes start null, get filled
}

// ============================================================================
// Destructor
// ============================================================================

VE_TEST(data_destructor_deletes_children) {
    auto* root = new Data("root");
    root->append("a");
    root->append("b");
    root->append("c");
    delete root;
    VE_ASSERT(true);  // no crash = pass
}

// ============================================================================
// Reserve, Bounded Slicing, Concurrent Reads, and Legacy Compatibility Buffer
// ============================================================================

VE_TEST(data_reserve_and_bounded_slices) {
    Data root("root");
    root.reserve(256, 200);

    for (int i = 0; i < 200; ++i) root.append("item_" + std::to_string(i))->set(i);
    for (int i = 0; i < 30; ++i)  root.append("dup")->set(1000 + i);
    for (int i = 0; i < 26; ++i)  root.append("")->set(2000 + i);

    VE_ASSERT_EQ(root.count(), 256);
    VE_ASSERT_EQ(root.count("dup"), 30);
    VE_ASSERT_EQ(root.count(""), 256);

    auto head = root.children(0, 5);
    VE_ASSERT_EQ(head.size(), 5u);
    VE_ASSERT_EQ(head[0]->name(), std::string("item_0"));
    VE_ASSERT_EQ(head[4]->getInt(), 4);

    auto tail = root.children(-4, 4);
    VE_ASSERT_EQ(tail.size(), 4u);
    VE_ASSERT_EQ(tail[0]->getInt(), 2022);
    VE_ASSERT_EQ(tail[3]->getInt(), 2025);

    auto entries = root.childEntries(199, 5);
    VE_ASSERT_EQ(entries.size(), 5u);
    VE_ASSERT_EQ(entries[0].key, std::string("item_199"));
    VE_ASSERT_EQ(entries[0].data->getInt(), 199);
    VE_ASSERT_EQ(entries[1].key, std::string("dup#0"));
    VE_ASSERT_EQ(entries[1].data->getInt(), 1000);
    VE_ASSERT_EQ(entries[4].key, std::string("dup#3"));
    VE_ASSERT_EQ(entries[4].data->getInt(), 1003);

    auto anon = root.childEntries(230, 3);
    VE_ASSERT_EQ(anon.size(), 3u);
    VE_ASSERT_EQ(anon[0].key, std::string("#230"));
    VE_ASSERT_EQ(anon[0].data->getInt(), 2000);
    VE_ASSERT_EQ(anon[2].key, std::string("#232"));
    VE_ASSERT_EQ(anon[2].data->getInt(), 2002);

    VE_ASSERT_EQ(root.children(300, 10).size(), 0u);
    VE_ASSERT_EQ(root.children(0, 0).size(), 0u);
    VE_ASSERT_EQ(root.childEntries(-999, 5).size(), 0u);
}

VE_TEST(data_concurrent_shared_reads) {
    Data root("root");
    root.reserve(512);
    for (int i = 0; i < 512; ++i) root.append("k" + std::to_string(i))->set(i * 3);

    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 500; ++iter) {
                int idx = (iter * 13 + t * 7) % 512;
                Data* c = root.child(idx);
                if (!c || c->getInt() != idx * 3) {
                    ok.store(false);
                    return;
                }
                auto slice = root.childEntries(idx, 4);
                if (slice.empty() || slice[0].data != c) {
                    ok.store(false);
                    return;
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    VE_ASSERT(ok.load());
}

VE_TEST(data_node_mixin_and_ref) {
    static_assert(ve::is_node_like_v<ve::Data>);
    static_assert(!ve::is_node_like_v<int>);
    static_assert(std::is_same_v<ve::DataRef, ve::Data::Ref>);
    static_assert(std::is_same_v<ve::DataRef, ve::Node<ve::Data>::RefT>);

    Data root("root");
    root.at("a/b")->set(42);
    root.at("a")->append("b")->set(99);

    // const Data::at() is find-only (inherited from Node<Data>)
    const Data* croot = &root;
    VE_ASSERT_EQ(croot->at("a/b")->getInt(), 42);
    VE_ASSERT_EQ(croot->at("a/b#1")->getInt(), 99);
    VE_ASSERT(croot->at("a/missing") == nullptr);
    VE_ASSERT(croot->at("a.b:1", '.', ':')->getInt() == 99);
    VE_ASSERT_EQ(croot->at("a/b#1")->path(&root, '.'), std::string("a.b#1"));

    // DataRef = Node<Data>::RefT (direct alias, no subclass)
    DataRef r1(&root, "a");
    VE_ASSERT(static_cast<bool>(r1));
    VE_ASSERT_EQ(r1.node("b")->getInt(), 42);
    VE_ASSERT_EQ(r1->child("b", 1)->getInt(), 99);

    const DataRef cr1(&root);
    VE_ASSERT(cr1.at("a/missing") == nullptr);
    VE_ASSERT_EQ(cr1.find("a/b")->getInt(), 42);

    DataRef r2(&root, "a/created");
    r2->set(77);
    VE_ASSERT_EQ(croot->find("a/created")->getInt(), 77);

    // Global path ctor via Data::globalAt
    DataRef global_r("node_ref_test/val");
    global_r->set(123);
    VE_ASSERT_EQ(ve::d("node_ref_test/val", false)->getInt(), 123);
    ve::d("node_ref_test")->parent()->remove("node_ref_test");
}

// ============================================================================
// Reorder
// ============================================================================

VE_TEST(data_reorder_from_to_and_negative_indices) {
    Data root("root");
    Data* a = root.append("a"); a->set(1);
    Data* b = root.append("b"); b->set(2);
    Data* c = root.append("c"); c->set(3);
    Data* d = root.append("d"); d->set(4);

    // Move forward: 0 -> 2 => [b, c, a, d]
    VE_ASSERT(root.reorder(0, 2));
    VE_ASSERT_EQ(root.child(0), b);
    VE_ASSERT_EQ(root.child(1), c);
    VE_ASSERT_EQ(root.child(2), a);
    VE_ASSERT_EQ(root.child(3), d);
    VE_ASSERT_EQ(a->parent(), &root);
    VE_ASSERT_EQ(root.indexOf(a), 2);
    VE_ASSERT_EQ(root.child("a"), a);

    // Move backward with negative index: -1 -> 0 => [d, b, c, a]
    VE_ASSERT(root.reorder(-1, 0));
    VE_ASSERT(root.ls() == Strings({"d", "b", "c", "a"}));

    // No-op & out of range return false
    VE_ASSERT(!root.reorder(1, 1));
    VE_ASSERT(!root.reorder(-1, 3));
    VE_ASSERT(!root.reorder(0, 4));
    VE_ASSERT(!root.reorder(-5, 0));
}

VE_TEST(data_reorder_by_indices_keys_and_ptrs) {
    Data root("root");
    Data* a0 = root.append("a"); a0->set(10);
    Data* a1 = root.append("a"); a1->set(20);
    Data* b  = root.append("b"); b->set(30);
    Data* c  = root.append("c"); c->set(40);

    // Reorder by keys with duplicate overlap ("a#1", "a#0", "b", "c")
    VE_ASSERT(root.reorder(Strings{"a#1", "a#0", "b", "c"}));
    VE_ASSERT_EQ(root.child(0), a1);
    VE_ASSERT_EQ(root.child(1), a0);
    VE_ASSERT_EQ(root.child("a", 0), a1);
    VE_ASSERT_EQ(root.child("a", 1), a0);
    VE_ASSERT_EQ(root.keyOf(a1), std::string("a#0"));
    VE_ASSERT_EQ(root.keyOf(a0), std::string("a#1"));

    // Partial prefix by indices (negative allowed; remaining stay in relative order)
    VE_ASSERT(root.reorder(Ints{-1, 2}));  // [c, b, a1, a0]
    VE_ASSERT_EQ(root.child(0), c);
    VE_ASSERT_EQ(root.child(1), b);
    VE_ASSERT_EQ(root.child(2), a1);
    VE_ASSERT_EQ(root.child(3), a0);

    // Reorder by Data* pointers (duplicates & foreign nodes ignored)
    Data foreign("foreign");
    VE_ASSERT(root.reorder(Data::Datas{a0, &foreign, a0, b}));  // [a0, b, c, a1]
    VE_ASSERT_EQ(root.child(0), a0);
    VE_ASSERT_EQ(root.child(1), b);
    VE_ASSERT_EQ(root.child(2), c);
    VE_ASSERT_EQ(root.child(3), a1);

    // Identical order is a no-op
    VE_ASSERT(!root.reorder(Ints{0, 1, 2, 3}));
    VE_ASSERT(!root.reorder(Strings{"missing"}));
}

VE_TEST(data_reorder_then_copy_stays_pure_key_based) {
    // 1. Named unique keys: abc vs cba keeps dst order
    Data src1("src1");
    src1.append("c")->set(3);
    src1.append("b")->set(2);
    src1.append("a")->set(1);

    Data dst1("dst1");
    dst1.append("a")->set(10);
    dst1.append("b")->set(20);
    dst1.append("c")->set(30);
    dst1.copy(&src1, Data::COPY_STRICT);
    VE_ASSERT(dst1.ls() == Strings({"a", "b", "c"}));
    VE_ASSERT_EQ(dst1.get("a").toInt(), 1);
    VE_ASSERT_EQ(dst1.get("b").toInt(), 2);
    VE_ASSERT_EQ(dst1.get("c").toInt(), 3);

    // 2. Anonymous children reordered: #0 #2 #1 copies cleanly by key
    Data src2("src2");
    src2.append("")->set("x");
    src2.append("")->set("y");
    src2.append("")->set("z");
    VE_ASSERT(src2.reorder(Strings{"#0", "#2", "#1"}));

    Data dst2("dst2");
    dst2.append("")->set("0");
    dst2.append("")->set("1");
    dst2.append("")->set("2");
    dst2.copy(&src2, Data::COPY_STRICT);
    VE_ASSERT_EQ(dst2.get("#0").toString(), std::string("x"));
    VE_ASSERT_EQ(dst2.get("#1").toString(), std::string("z"));
    VE_ASSERT_EQ(dst2.get("#2").toString(), std::string("y"));

    // 3. Same-name overlap reordered: a#1 a#0 b c copies cleanly by key
    Data src3("src3");
    src3.append("a")->set(100);
    src3.append("a")->set(200);
    src3.append("b")->set(300);
    src3.append("c")->set(400);
    VE_ASSERT(src3.reorder(Strings{"a#1", "a#0", "b", "c"}));

    Data dst3("dst3");
    dst3.append("a")->set(1);
    dst3.append("a")->set(2);
    dst3.append("b")->set(3);
    dst3.append("c")->set(4);
    dst3.copy(&src3, Data::COPY_STRICT);
    VE_ASSERT_EQ(dst3.get("a#0").toInt(), 200);
    VE_ASSERT_EQ(dst3.get("a#1").toInt(), 100);
    VE_ASSERT_EQ(dst3.get("b").toInt(), 300);
    VE_ASSERT_EQ(dst3.get("c").toInt(), 400);
}
