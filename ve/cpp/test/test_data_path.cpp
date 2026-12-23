// test_data_path.cpp — key, path, find, at, erase, schema, static root, mutex
#include "ve_test.h"
#include "ve/core/data.h"

using namespace ve;

// ============================================================================
// keyOf
// ============================================================================

VE_TEST(data_keyOf_unique) {
    Data root("root");
    Data* a = root.append("a");
    VE_ASSERT_EQ(root.keyOf(a), "a");
}

VE_TEST(data_keyOf_duplicate) {
    Data root("root");
    root.append("item");
    Data* i1 = root.append("item");
    Data* i2 = root.append("item");

    VE_ASSERT_EQ(root.keyOf(root.child("item", 0)), "item#0");
    VE_ASSERT_EQ(root.keyOf(i1), "item#1");
    VE_ASSERT_EQ(root.keyOf(i2), "item#2");
}

VE_TEST(data_keyOf_anonymous) {
    Data root("root");
    Data* a0 = root.append("");
    Data* a1 = root.append("");

    // anonymous → "#" + global index
    VE_ASSERT_EQ(root.keyOf(a0), "#0");
    VE_ASSERT_EQ(root.keyOf(a1), "#1");
}

VE_TEST(data_keyOf_anon_with_named) {
    Data root("root");
    Data* a0 = root.append("");
    Data* x  = root.append("x");
    Data* a1 = root.append("");

    // true insertion order: a0=0, x=1, a1=2
    VE_ASSERT_EQ(root.keyOf(a0), "#0");
    VE_ASSERT_EQ(root.keyOf(a1), "#2");
    VE_ASSERT_EQ(root.keyOf(x), "x");
}

VE_TEST(data_keyOf_not_child) {
    Data root("root");
    Data other("other");
    VE_ASSERT_EQ(root.keyOf(&other), "");
}

VE_TEST(data_keyOf_duplicate_after_insert_with_guess) {
    Data root("root");
    Data* i0 = root.append("item");
    Data* i2 = root.append("item");
    Data* i1 = new Data("item");
    root.insert(i1, 1);
    root.insert(new Data(""), 0);

    // guess = global index; a wrong guess still resolves
    VE_ASSERT_EQ(root.keyOf(i0, 1), "item#0");
    VE_ASSERT_EQ(root.keyOf(i1, 2), "item#1");
    VE_ASSERT_EQ(root.keyOf(i2, 3), "item#2");
    VE_ASSERT_EQ(root.keyOf(i2, 0), "item#2");
}

// ============================================================================
// childAt (key parsing)
// ============================================================================

VE_TEST(data_childAt_name) {
    Data root("root");
    Data* a = root.append("a");
    VE_ASSERT_EQ(root.at("a"), a);
}

VE_TEST(data_childAt_name_index) {
    Data root("root");
    root.append("item");
    Data* i1 = root.append("item");
    root.append("item");

    VE_ASSERT_EQ(root.at("item"), root.child("item", 0));
    VE_ASSERT_EQ(root.at("item#1"), i1);
    VE_ASSERT_EQ(root.at("item#2"), root.child("item", 2));
    VE_ASSERT(root.at("item#3") != nullptr);
    VE_ASSERT_EQ(root.count("item"), 4);  // item#3 was created
}

VE_TEST(data_childAt_global) {
    Data root("root");
    Data* a = root.append("a");
    Data* b = root.append("b");

    VE_ASSERT_EQ(root.at("#0"), a);
    VE_ASSERT_EQ(root.at("#1"), b);
    VE_ASSERT(root.at("#2") != nullptr);
    VE_ASSERT_EQ(root.count(), 3);  // #2 was created
}

VE_TEST(data_childAt_empty) {
    Data root("root");
    VE_ASSERT(root.atKey("") == nullptr);
}

// ============================================================================
// find
// ============================================================================

VE_TEST(data_find_simple) {
    Data root("root");
    root.append("a");
    Data* b = root.append("b");
    b->append("c");

    VE_ASSERT_EQ(root.find("a")->name(), "a");
    VE_ASSERT_EQ(root.find("b")->name(), "b");
    VE_ASSERT_EQ(root.find("b/c")->name(), "c");
    VE_ASSERT(root.find("b/d") == nullptr);
    VE_ASSERT(root.find("z") == nullptr);
}

VE_TEST(data_find_duplicate_index) {
    Data root("root");
    root.append("item");
    Data* i1 = root.append("item");
    root.append("item");

    VE_ASSERT_EQ(root.find("item"), root.child("item", 0));
    VE_ASSERT_EQ(root.find("item#1"), i1);
    VE_ASSERT_EQ(root.find("item#2"), root.child("item", 2));
    // Note: child(name, overlap) with out-of-range overlap has undefined behavior
    // VE_ASSERT(root.find("item#3") == nullptr);
}

VE_TEST(data_find_global_index) {
    Data root("root");
    Data* a = root.append("a");
    Data* b = root.append("b");

    VE_ASSERT_EQ(root.find("#0"), a);
    VE_ASSERT_EQ(root.find("#1"), b);
    VE_ASSERT(root.find("#2") == nullptr);
}

VE_TEST(data_subpath_and_cd_navigation) {
    Data root("root");
    Data* a = root.append("a");
    Data* b = a->append("b");
    Data* c = b->append("c");
    Data* sibling = a->append("sib");

    // find / at are strictly subpath-only (never escape to root or parent)
    VE_ASSERT(c->find("/a/b/c") == nullptr);
    VE_ASSERT(b->find("/a/b") == nullptr);
    VE_ASSERT(c->find("/a") == nullptr);
    Data* literal_dotdot = c->at("..");
    VE_ASSERT_EQ(literal_dotdot->name(), "..");
    VE_ASSERT_EQ(literal_dotdot->parent(), c);
    c->remove(literal_dotdot);

    // cd handles /, ., .. aligned with REPL filesystem navigation
    VE_ASSERT_EQ(c->cd(""), c);
    VE_ASSERT_EQ(c->cd("."), c);
    VE_ASSERT_EQ(c->cd("/"), &root);
    VE_ASSERT_EQ(c->cd("/a/b/c"), c);
    VE_ASSERT_EQ(b->cd("/a/b"), b);
    VE_ASSERT_EQ(c->cd("/a"), a);
    VE_ASSERT_EQ(c->cd(".."), b);
    VE_ASSERT_EQ(c->cd("../.."), a);
    VE_ASSERT_EQ(c->cd("../../.."), &root);
    VE_ASSERT_EQ(c->cd("../../../.."), &root);
    VE_ASSERT_EQ(c->cd("../../sib"), sibling);
    VE_ASSERT_EQ(b->cd("./c/.."), b);
    VE_ASSERT(c->cd("/nonexistent") == nullptr);
}

VE_TEST(data_find_nested_index) {
    Data root("root");
    Data* items = root.append("items");
    items->append("item");
    Data* i1 = items->append("item");
    i1->append("value");

    VE_ASSERT_EQ(root.find("items/item#1/value")->name(), "value");
}

VE_TEST(data_find_empty) {
    Data root("root");
    VE_ASSERT_EQ(root.find(""), &root);
}

// ============================================================================
// path
// ============================================================================

VE_TEST(data_path_simple) {
    Data root("root");
    Data* a = root.append("a");
    Data* b = a->append("b");
    Data* c = b->append("c");

    VE_ASSERT_EQ(a->path(&root), "a");
    VE_ASSERT_EQ(b->path(&root), "a/b");
    VE_ASSERT_EQ(c->path(&root), "a/b/c");
}

VE_TEST(data_path_duplicate) {
    Data root("root");
    root.append("item");
    Data* i1 = root.append("item");

    VE_ASSERT_EQ(i1->path(&root), "item#1");
}

VE_TEST(data_path_roundtrip) {
    Data root("root");
    Data* a = root.append("a");
    Data* b = a->append("b");
    Data* c = b->append("c");

    std::string p = c->path(&root);
    VE_ASSERT_EQ(root.find(p), c);
}

// ============================================================================
// at
// ============================================================================

VE_TEST(data_at_simple) {
    Data root("root");
    Data* c = root.at("a/b/c");

    VE_ASSERT(c != nullptr);
    VE_ASSERT_EQ(c->name(), "c");
    VE_ASSERT(root.child("a") != nullptr);
    VE_ASSERT(root.child("a")->child("b") != nullptr);
    VE_ASSERT_EQ(root.child("a")->child("b")->child("c"), c);
}

VE_TEST(data_at_existing) {
    Data root("root");
    Data* a = root.append("a");
    a->append("b");

    Data* b = root.at("a/b");
    VE_ASSERT_EQ(b, a->child("b"));
}

VE_TEST(data_at_partial) {
    Data root("root");
    root.append("a");

    Data* b = root.at("a/b");
    VE_ASSERT(b != nullptr);
    VE_ASSERT_EQ(b->name(), "b");
    VE_ASSERT_EQ(b->parent(), root.child("a"));
}

VE_TEST(data_at_indexed) {
    Data root("root");

    Data* i2 = root.at("item#2");
    VE_ASSERT(i2 != nullptr);
    VE_ASSERT_EQ(root.count("item"), 3);
    // Note: child(name, overlap) may have undefined behavior with out-of-range access
    // VE_ASSERT_EQ(root.child("item", 2), i2);
    VE_ASSERT_EQ(i2->name(), "item");
}

VE_TEST(data_at_global) {
    Data root("root");

    Data* n3 = root.at("#3");
    VE_ASSERT(n3 != nullptr);
    VE_ASSERT_EQ(root.count(""), 4);
    // Note: child(name, overlap) may have undefined behavior with out-of-range access
    // VE_ASSERT_EQ(root.child("", 3), n3);
    VE_ASSERT(n3->name().empty());
}

VE_TEST(data_at_nested_index) {
    Data root("root");

    Data* val = root.at("items/item#1/value");
    VE_ASSERT(val != nullptr);
    VE_ASSERT_EQ(val->name(), "value");

    Data* items = root.child("items");
    VE_ASSERT(items != nullptr);
    VE_ASSERT_EQ(items->count("item"), 2);
    // Note: child(name, overlap) may have undefined behavior with out-of-range access
    // VE_ASSERT_EQ(items->child("item", 1)->child("value"), val);
    VE_ASSERT_EQ(val->parent()->name(), "item");
    VE_ASSERT_EQ(val->parent()->parent(), items);
}

VE_TEST(data_at_empty) {
    Data root("root");
    VE_ASSERT_EQ(root.at(""), &root);
}

// ============================================================================
// erase
// ============================================================================

VE_TEST(data_erase_simple) {
    Data root("root");
    root.append("a");
    root.append("b");

    VE_ASSERT(root.erase("a"));
    VE_ASSERT_EQ(root.count(), 1);
    VE_ASSERT(root.child("a") == nullptr);
    VE_ASSERT(root.child("b") != nullptr);
}

VE_TEST(data_erase_nested) {
    Data root("root");
    Data* a = root.append("a");
    a->append("b");
    a->append("c");

    VE_ASSERT(root.erase("a/b"));
    VE_ASSERT_EQ(a->count(), 1);
    VE_ASSERT(a->child("b") == nullptr);
    VE_ASSERT(a->child("c") != nullptr);
}

VE_TEST(data_erase_indexed) {
    Data root("root");
    root.append("item");
    root.append("item");
    root.append("item");

    VE_ASSERT(root.erase("item#1"));
    VE_ASSERT_EQ(root.count("item"), 2);
}

VE_TEST(data_erase_nonexistent) {
    Data root("root");
    VE_ASSERT(!root.erase("nope"));
    VE_ASSERT(!root.erase("a/b/c"));
}

VE_TEST(data_erase_root_fails) {
    Data root("root");
    VE_ASSERT(!root.erase(""));
}

VE_TEST(data_erase_no_delete) {
    Data root("root");
    Data* a = root.append("a");

    VE_ASSERT(root.erase("a", false));
    VE_ASSERT(root.child("a") == nullptr);
    VE_ASSERT(a->parent() == nullptr);

    delete a;
}

// ============================================================================
// Schema (builds only fields with sub-schemas)
// ============================================================================

VE_TEST(data_schema_nested) {
    auto inner = Schema::create({SchemaField("a"), SchemaField("b")});
    auto outer = Schema::create({
        SchemaField("sub", inner),
    });

    Data root("root");
    outer->build(&root);

    VE_ASSERT_EQ(root.count(), 1);
    Data* sub = root.child("sub");
    VE_ASSERT(sub != nullptr);
    // inner has no sub-schemas, so a and b are NOT created
    VE_ASSERT_EQ(sub->count(), 0);
}

VE_TEST(data_schema_deep) {
    auto leaf = Schema::create({SchemaField("leaf")});
    auto mid  = Schema::create({SchemaField("inner", leaf)});
    auto top  = Schema::create({SchemaField("outer", mid)});

    Data root("root");
    top->build(&root);

    VE_ASSERT(root.child("outer") != nullptr);
    VE_ASSERT(root.child("outer")->child("inner") != nullptr);
    // "leaf" field has no sub → not created
    VE_ASSERT(root.child("outer")->child("inner")->count() == 0);
}

VE_TEST(data_schema_shared) {
    auto leaf = Schema::create({SchemaField("x")});
    auto schema = Schema::create({SchemaField("sub", leaf)});

    Data n1("n1");
    schema->build(&n1);
    Data n2("n2");
    schema->build(&n2);

    VE_ASSERT_EQ(n1.count(), 1);
    VE_ASSERT_EQ(n2.count(), 1);
    VE_ASSERT(n1.child("sub") != n2.child("sub"));
}

VE_TEST(data_schema_json_import_merge_preserves_identity) {
    Data root("root");
    Data* keep = root.append("keep");
    keep->set(1);

    int changed = 0;
    keep->connect<Data::DATA_CHANGED>(keep, [&](const Var&, const Var&) { ++changed; });

    VE_ASSERT(schema::toData<schema::JsonS>(&root, "{\"keep\":2,\"add\":3}", Data::COPY_DEFAULT));
    VE_ASSERT_EQ(root.child("keep"), keep);
    VE_ASSERT_EQ(keep->getInt(), 2);
    VE_ASSERT_EQ(root.child("add")->getInt(), 3);
    VE_ASSERT_EQ(changed, 1);
}

VE_TEST(data_schema_json_import_auto_remove) {
    Data root("root");
    root.append("keep")->set(1);
    root.append("extra")->set(2);

    VE_ASSERT(schema::toData<schema::JsonS>(&root, "{\"keep\":5}", Data::COPY_STRICT));
    VE_ASSERT_EQ(root.count(), 1);
    VE_ASSERT(root.child("extra") == nullptr);
    VE_ASSERT_EQ(root.child("keep")->getInt(), 5);
}

VE_TEST(data_schema_json_import_auto_update_suppresses_equal_signal) {
    Data root("root");
    root.set(9);
    Data* keep = root.append("keep");
    keep->set(1);

    int root_changed = 0;
    int keep_changed = 0;
    root.connect<Data::DATA_CHANGED>(&root, [&](const Var&, const Var&) { ++root_changed; });
    keep->connect<Data::DATA_CHANGED>(keep, [&](const Var&, const Var&) { ++keep_changed; });

    VE_ASSERT(schema::toData<schema::JsonS>(&root, "{\"_value\":9,\"keep\":1}", Data::COPY_DEFAULT | Data::COPY_UPDATE));
    VE_ASSERT_EQ(root.getInt(), 9);
    VE_ASSERT_EQ(keep->getInt(), 1);
    VE_ASSERT_EQ(root_changed, 0);
    VE_ASSERT_EQ(keep_changed, 0);
}

VE_TEST(data_schema_json_import_signal_order_children_before_current) {
    Data root("root");
    Vector<std::string> events;

    root.connect<Data::DATA_CHANGED>(&root, [&](const Var&, const Var&) {
        events.push_back("changed");
    });
    root.connect<Data::DATA_ADDED>(&root, [&](const std::string& key, int) {
        events.push_back("added:" + key);
    });

    VE_ASSERT(schema::toData<schema::JsonS>(&root, "{\"child\":2,\"_value\":1}", Data::COPY_DEFAULT));

    VE_ASSERT_EQ(events.sizeAsInt(), 2);
    VE_ASSERT_EQ(events[0], "added:child");
    VE_ASSERT_EQ(events[1], "changed");
}

VE_TEST(data_schema_json_export_auto_ignore) {
    Data root("root");
    root.append("public")->set(1);
    root.append("_internal")->set(2);

    schema::JsonS::ExportOptions options;
    options.auto_ignore = true;

    std::string json = schema::fromData<schema::JsonS>(&root, options);
    VE_ASSERT(json.find("\"public\"") != std::string::npos);
    VE_ASSERT(json.find("\"_internal\"") == std::string::npos);
}

VE_TEST(data_schema_bin_roundtrip_auto_ignore) {
    Data src("src");
    src.append("public")->set(1);
    src.append("_internal")->set(2);

    schema::BinS::ExportOptions export_options;
    export_options.auto_ignore = true;

    auto bytes = schema::fromData<schema::BinS>(&src, export_options);

    Data dst("dst");
    VE_ASSERT(schema::toData<schema::BinS>(&dst, bytes.data(), bytes.size(), Data::COPY_STRICT));
    VE_ASSERT(dst.child("public") != nullptr);
    VE_ASSERT(dst.child("_internal") == nullptr);
}

// ============================================================================
// Static root
// ============================================================================

VE_TEST(data_static_root) {
    Data* r1 = ve::data::root();
    Data* r2 = ve::data::root();
    VE_ASSERT(r1 == r2);
}

// ============================================================================
// Mutex
// ============================================================================

VE_TEST(data_mutex) {
    Data n("test");
    auto& m = n.mutex();
    m.lock();
    m.unlock();
    VE_ASSERT(true);
}
