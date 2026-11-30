// test_data_serialize.cpp — Data copy vs schema Json/Bin import-export accuracy
#include "ve_test.h"
#include "ve/core/data.h"
#include "ve/core/var.h"
#include "ve/core/schema.h"
#include "ve/core/impl/json.h"
#include "ve/core/impl/xml.h"

#include <limits>

using namespace ve;

namespace {

bool nodeStructEqual(const Data* a, const Data* b)
{
    if (!a || !b) {
        return a == b;
    }
    if (a->get() != b->get()) {
        return false;
    }
    if (a->count() != b->count()) {
        return false;
    }
    for (int i = 0; i < a->count(); ++i) {
        if (a->child(i)->name() != b->child(i)->name()) {
            return false;
        }
        if (!nodeStructEqual(a->child(i), b->child(i))) {
            return false;
        }
    }
    return true;
}

void buildJsonTree(Data& root)
{
    root.set(7);
    root.append("alpha")->set(1);
    root.append("beta")->append("nested")->set("x");
    root.append("")->set(99);
}

void buildFullTree(Data& root)
{
    buildJsonTree(root);
    root.append("dup")->set(10);
    root.append("dup")->set(20);
}

} // namespace

// ============================================================================
// Json roundtrip
// ============================================================================

VE_TEST(data_serialize_json_double_shortest_roundtrip) {
    VE_ASSERT_EQ(impl::json::stringify(0.1), "0.1");
    VE_ASSERT_EQ(impl::json::stringify(12.34), "12.34");
    VE_ASSERT_EQ(impl::json::stringify(1e-20), "1e-20");
    VE_ASSERT_EQ(impl::json::stringify(0.1 + 0.2), "0.30000000000000004");

    for (double value : {0.1, -0.1, 0.1 + 0.2, 0.1 + 0.2 - 0.3,
                         std::numeric_limits<double>::max(), std::numeric_limits<double>::lowest(),
                         std::numeric_limits<double>::min(), std::numeric_limits<double>::denorm_min(),
                         std::nextafter(1.0, 2.0), std::nextafter(1.0, 0.0)}) {
        Data src("r"), dst("r");
        src.append("value")->set(value);
        auto json = schema::fromData<schema::JsonS>(&src, schema::JsonS::compact());
        VE_ASSERT(schema::toData<schema::JsonS>(&dst, json));
        VE_ASSERT_EQ(dst.get("value").toDouble(), value);
    }
}

VE_TEST(data_serialize_json_decimal_places) {
    auto options = schema::JsonS::compact();
    options.decimal_places = 2;
    for (auto sample : {std::pair<double, const char*>{12.340000000000002, "12.34"},
                       {12.339999999999998, "12.34"}, {1.236, "1.24"}, {-1.236, "-1.24"},
                       {0.1 + 0.2, "0.3"}, {100.0, "100"}, {0.0001, "0"}, {-0.0001, "0"}}) {
        Data src("r");
        src.set(sample.first);
        VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), sample.second);
        VE_ASSERT_EQ(src.get().toDouble(), sample.first);
    }
    Data src("r");
    src.set(1234.75);
    options.decimal_places = 0;
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "1235");
    src.set(-1234.25);
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "-1234");
    options.decimal_places = 1;
    src.set(1.25);
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "1.2");
    src.set(1.75);
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "1.8");
    src.set(std::numeric_limits<int64_t>::max());
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "9223372036854775807");
}

VE_TEST(data_serialize_json_numeric_options_recurse) {
    Data src("r"), dst("r");
    src.set(0.1 + 0.2);
    src.append("list")->set(Var::ListV{12.340000000000002, Var::DictV{{"tiny", -0.015}}});
    src.append("tree")->append()->set(12.339999999999998);
    auto options = schema::JsonS::compact();
    options.decimal_places = 2;
    options.zero_epsilon = 0.02;
    auto json = schema::fromData<schema::JsonS>(&src, options);
    VE_ASSERT(json.find("\"_value\": 0.3") != std::string::npos);
    VE_ASSERT(json.find("[12.34,{\"tiny\":0}]") != std::string::npos);
    VE_ASSERT(json.find("\"tree\": [12.34]") != std::string::npos);
    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json));
    VE_ASSERT_EQ(dst.get().toDouble(), 0.3);
    VE_ASSERT_EQ(src.get().toDouble(), 0.1 + 0.2);
    VE_ASSERT_EQ(src.get("list").toList()[1].toDict().value("tiny").toDouble(), -0.015);
}

VE_TEST(data_serialize_json_zero_epsilon) {
    auto options = schema::JsonS::compact();
    options.zero_epsilon = 1e-12;
    for (double value : {0.1 + 0.2 - 0.3, 1e-12, -1e-12}) {
        Data src("r");
        src.set(value);
        VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "0");
        VE_ASSERT_EQ(src.get().toDouble(), value);
    }
    Data src("r");
    src.set(2e-12);
    VE_ASSERT_NE(schema::fromData<schema::JsonS>(&src, options), "0");
    src.set(1e-20);
    for (double epsilon : {0.0, -1.0, std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN()}) {
        options.zero_epsilon = epsilon;
        VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "1e-20");
    }
}

VE_TEST(data_serialize_json_decimal_places_extremes) {
    auto options = schema::JsonS::compact();
    options.decimal_places = std::numeric_limits<int>::max();
    for (double value : {std::numeric_limits<double>::max(), std::numeric_limits<double>::lowest(),
                         std::numeric_limits<double>::denorm_min()}) {
        Data src("r");
        src.set(value);
        auto json = schema::fromData<schema::JsonS>(&src, options);
        double parsed = 0.0;
        auto result = std::from_chars(json.data(), json.data() + json.size(), parsed);
        VE_ASSERT(result.ec == std::errc{});
        VE_ASSERT(result.ptr == json.data() + json.size());
        VE_ASSERT_EQ(parsed, value);
    }
}

VE_TEST(data_serialize_json_decimal_places_large_values) {
    auto options = schema::JsonS::compact();
    options.decimal_places = 3;
    Data src("r");
    src.set(1e300);
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "1e+300");
    src.set(-1e20);
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "-1e+20");
    src.set(123456789012.3456);
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "123456789012.346");
}

VE_TEST(data_serialize_json_nonfinite_and_negative_zero) {
    auto options = schema::JsonS::compact();
    options.decimal_places = 2;
    options.zero_epsilon = 1.0;
    for (double value : {std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                         std::numeric_limits<double>::quiet_NaN()}) {
        Data src("r");
        src.set(value);
        VE_ASSERT_EQ(impl::json::stringify(value), "null");
        VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "null");
    }
    VE_ASSERT_EQ(impl::json::stringify(-0.0), "-0");
    Data src("r");
    src.set(-0.0);
    options.zero_epsilon = 0.0;
    VE_ASSERT_EQ(schema::fromData<schema::JsonS>(&src, options), "0");
}

VE_TEST(data_serialize_json_roundtrip_default) {
    Data src("r");
    buildJsonTree(src);

    schema::JsonS::ExportOptions ex;
    ex.indent = 2;
    std::string json = schema::fromData<schema::JsonS>(&src, ex);

    Data dst("r");
    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json, Data::COPY_DEFAULT));
    VE_ASSERT(nodeStructEqual(&src, &dst));
}

VE_TEST(data_serialize_json_merge_preserves_extra_child) {
    Data src("r");
    src.set(1);
    src.append("a")->set(2);

    std::string json = schema::fromData<schema::JsonS>(&src, schema::JsonS::ExportOptions{});

    Data dst("r");
    dst.append("extra")->set(42);

    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json, Data::COPY_DEFAULT));
    VE_ASSERT(dst.has("extra"));
    VE_ASSERT_EQ(dst.child("a")->getInt(), 2);
    VE_ASSERT_EQ(dst.getInt(), 1);
}

VE_TEST(data_serialize_json_ignores_duplicate_named_children) {
    Data src("r");
    src.append("a")->set(1);
    src.append("a")->set(2);
    src.append("b")->set(3);

    std::string json = schema::fromData<schema::JsonS>(&src, schema::JsonS::ExportOptions{});

    Data dst("r");
    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json, Data::COPY_DEFAULT));
    VE_ASSERT_EQ(dst.count("a"), 1);
    VE_ASSERT_EQ(dst.child("a")->getInt(), 1);
    VE_ASSERT_EQ(dst.child("b")->getInt(), 3);
}

VE_TEST(data_serialize_json_duplicate_key_last_wins) {
    Data dst("r");
    VE_ASSERT(schema::toData<schema::JsonS>(&dst, "{\"a\":1,\"a\":2}", Data::COPY_DEFAULT));
    VE_ASSERT_EQ(dst.count("a"), 1);
    VE_ASSERT_EQ(dst.child("a")->getInt(), 2);
}

VE_TEST(data_serialize_json_auto_remove_prunes_extra_duplicates) {
    Data dst("r");
    dst.append("a")->set(1);
    dst.append("a")->set(2);
    dst.append("extra")->set(3);

    VE_ASSERT(schema::toData<schema::JsonS>(&dst, "{\"a\":5}", Data::COPY_STRICT));
    VE_ASSERT_EQ(dst.count("a"), 1);
    VE_ASSERT_EQ(dst.child("a")->getInt(), 5);
    VE_ASSERT(!dst.has("extra"));
}

// ============================================================================
// auto_ignore on export
// ============================================================================

VE_TEST(data_serialize_json_export_auto_ignore_roundtrip) {
    Data src("r");
    src.append("pub")->set(1);
    src.append("_hid")->set(2);

    schema::JsonS::ExportOptions ex;
    ex.auto_ignore = true;
    std::string json = schema::fromData<schema::JsonS>(&src, ex);

    Data dst("r");
    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json, Data::COPY_DEFAULT));
    VE_ASSERT(dst.has("pub"));
    VE_ASSERT(!dst.has("_hid"));
}

VE_TEST(data_serialize_json_export_no_ignore_includes_underscore_child) {
    Data src("r");
    src.append("pub")->set(1);
    src.append("_hid")->set(2);

    schema::JsonS::ExportOptions ex;
    ex.auto_ignore = false;
    std::string json = schema::fromData<schema::JsonS>(&src, ex);

    Data dst("r");
    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json, Data::COPY_DEFAULT));
    VE_ASSERT(dst.has("pub"));
    VE_ASSERT(dst.has("_hid"));
    VE_ASSERT_EQ(dst.child("_hid")->getInt(), 2);
}

// ============================================================================
// Bin roundtrip + Json vs Bin equivalence
// ============================================================================

VE_TEST(data_serialize_bin_roundtrip_default) {
    Data src("r");
    buildFullTree(src);

    auto bytes = schema::fromData<schema::BinS>(&src, schema::BinS::ExportOptions{});

    Data dst("r");
    VE_ASSERT(schema::toData<schema::BinS>(&dst, bytes.data(), bytes.size(), Data::COPY_DEFAULT));
    VE_ASSERT(nodeStructEqual(&src, &dst));
}

VE_TEST(data_serialize_json_bin_import_equivalent) {
    Data src("r");
    buildJsonTree(src);

    std::string json = schema::fromData<schema::JsonS>(&src, schema::JsonS::ExportOptions{2, false});
    auto        bin  = schema::fromData<schema::BinS>(&src, schema::BinS::ExportOptions{false});

    Data fromJson("r");
    Data fromBin("r");
    int im = Data::COPY_STRICT | Data::COPY_UPDATE;
    VE_ASSERT(schema::toData<schema::JsonS>(&fromJson, json, im));
    VE_ASSERT(schema::toData<schema::BinS>(&fromBin, bin.data(), bin.size(), im));
    VE_ASSERT(nodeStructEqual(&fromJson, &fromBin));
}

VE_TEST(data_serialize_json_bin_duplicate_named_children_differ) {
    Data src("r");
    buildFullTree(src);

    std::string json = schema::fromData<schema::JsonS>(&src, schema::JsonS::ExportOptions{});
    auto        bin  = schema::fromData<schema::BinS>(&src, schema::BinS::ExportOptions{});

    Data fromJson("r");
    Data fromBin("r");
    VE_ASSERT(schema::toData<schema::JsonS>(&fromJson, json, Data::COPY_DEFAULT));
    VE_ASSERT(schema::toData<schema::BinS>(&fromBin, bin.data(), bin.size(), Data::COPY_DEFAULT));

    VE_ASSERT_EQ(fromJson.count("dup"), 1);
    VE_ASSERT_EQ(fromBin.count("dup"), 2);
    VE_ASSERT(!nodeStructEqual(&fromJson, &fromBin));
}

VE_TEST(data_serialize_bin_auto_ignore_matches_json) {
    Data src("r");
    src.append("a")->set(1);
    src.append("_b")->set(2);

    std::string json = schema::fromData<schema::JsonS>(&src, schema::JsonS::ExportOptions{2, true});
    auto        bin  = schema::fromData<schema::BinS>(&src, schema::BinS::ExportOptions{true});

    Data j("r");
    Data b("r");
    VE_ASSERT(schema::toData<schema::JsonS>(&j, json, Data::COPY_STRICT));
    VE_ASSERT(schema::toData<schema::BinS>(&b, bin.data(), bin.size(), Data::COPY_STRICT));
    VE_ASSERT(nodeStructEqual(&j, &b));
}

// ============================================================================
// copy vs export-import (serializable subtree)
// ============================================================================

VE_TEST(data_serialize_copy_matches_bin_import_full_tree) {
    Data src("r");
    buildFullTree(src);

    Data byCopy("r");
    byCopy.copy(&src, Data::COPY_STRICT | Data::COPY_UPDATE);

    auto bytes = schema::fromData<schema::BinS>(&src, schema::BinS::ExportOptions{});
    Data byBin("r");
    VE_ASSERT(schema::toData<schema::BinS>(&byBin, bytes.data(), bytes.size(), Data::COPY_STRICT | Data::COPY_UPDATE));

    VE_ASSERT(nodeStructEqual(&byCopy, &byBin));
}

// ============================================================================
// Invalid input — merge import must not modify dst on failure
// ============================================================================

VE_TEST(data_serialize_json_invalid_preserves_dst) {
    Data dst("dst");
    dst.append("marker")->set(123);
    Data* marker = dst.child("marker");

    VE_ASSERT(!schema::toData<schema::JsonS>(&dst, "{ not json", Data::COPY_DEFAULT));
    VE_ASSERT(dst.has("marker"));
    VE_ASSERT_EQ(dst.child("marker"), marker);
    VE_ASSERT_EQ(marker->getInt(), 123);
}

VE_TEST(data_serialize_json_invalid_unclosed_preserves_dst) {
    Data dst("dst");
    dst.set(1);
    VE_ASSERT(!schema::toData<schema::JsonS>(&dst, "{\"a\":", Data::COPY_DEFAULT));
    VE_ASSERT_EQ(dst.count(), 0);
    VE_ASSERT_EQ(dst.getInt(), 1);
}

VE_TEST(data_serialize_bin_truncated_merge_preserves_dst) {
    Data src("s");
    src.append("x")->set(5);
    auto full = schema::fromData<schema::BinS>(&src, schema::BinS::ExportOptions{});

    Data dst("dst");
    dst.append("marker")->set(7);
    if (full.size() < 4) {
        VE_ASSERT(true);
        return;
    }
    Bytes truncated(full.begin(), full.begin() + full.size() / 2);

    VE_ASSERT(!schema::toData<schema::BinS>(&dst, truncated.data(), truncated.size(), Data::COPY_DEFAULT));
    VE_ASSERT(dst.has("marker"));
    VE_ASSERT_EQ(dst.child("marker")->getInt(), 7);
}

// ============================================================================
// Repeated merge — stable identities where names match
// ============================================================================

VE_TEST(data_serialize_json_double_import_preserves_named_child_identity) {
    Data dst("r");
    Data* a = dst.append("a");
    a->set(0);

    std::string json = "{\"a\": 1}";

    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json, Data::COPY_DEFAULT));
    VE_ASSERT_EQ(dst.child("a"), a);
    VE_ASSERT_EQ(a->getInt(), 1);

    VE_ASSERT(schema::toData<schema::JsonS>(&dst, json, Data::COPY_DEFAULT));
    VE_ASSERT_EQ(dst.child("a"), a);
    VE_ASSERT_EQ(a->getInt(), 1);
}

// ============================================================================
// Signals — merge import with auto_remove
// ============================================================================

VE_TEST(data_serialize_json_import_signals_auto_remove) {
    Data root("r");
    root.append("stay")->set(1);
    root.append("gone")->set(2);

    Vector<std::string> events;

    root.connect<Data::DATA_REMOVED>(&root, [&](const std::string& key, int) {
        events.push_back("removed:" + key);
    });

    VE_ASSERT(schema::toData<schema::JsonS>(&root, "{\"stay\":3}", Data::COPY_STRICT));

    VE_ASSERT_EQ(root.count(), 1);
    VE_ASSERT_EQ(root.child("stay")->getInt(), 3);
    VE_ASSERT_EQ(events.sizeAsInt(), 1);
    VE_ASSERT_EQ(events[0], "removed:gone");
}

// ============================================================================
// XML support (pugixml + Dict attrs only DATA_CHANGED)
// ============================================================================

VE_TEST(data_serialize_xml_basic) {
    Data src("root");
    src.set(42);
    src.append("child")->set("value");
    auto xml = schema::fromData<schema::XmlS>(&src);
    VE_ASSERT(!xml.empty());

    Data dst("dst");
    VE_ASSERT(schema::toData<schema::XmlS>(&dst, xml));
    VE_ASSERT_EQ(dst.getInt(), 42);
    VE_ASSERT_EQ(dst.count(), 1);
}

// ============================================================================
// Var support
// ============================================================================

VE_TEST(data_serialize_var_roundtrip_default) {
    Data src("r");
    buildJsonTree(src);

    schema::VarS::ExportOptions ex;
    auto var = schema::fromData<schema::VarS>(&src, ex);

    Data dst("r");
    VE_ASSERT(schema::toData<schema::VarS>(&dst, var, Data::COPY_DEFAULT));
    VE_ASSERT(nodeStructEqual(&src, &dst));
}

// ============================================================================
// Runtime format registry
// ============================================================================

VE_TEST(data_serialize_registry_roundtrip) {
    Data src("r");
    buildJsonTree(src);

    for (const char* fmt : {"json", "bin"}) {
        auto data = schema::schemaFromData(fmt, &src);
        VE_ASSERT(!data.empty());
        Data dst("r");
        VE_ASSERT(schema::schemaToData(fmt, &dst, data));
        VE_ASSERT(nodeStructEqual(&src, &dst));
    }

    auto bytes = schema::fromData<schema::BinS>(&src);
    VE_ASSERT_EQ(schema::schemaFromData("bin", &src), std::string(bytes.begin(), bytes.end()));
}

VE_TEST(data_serialize_registry_opts_depth) {
    Data src("catalog");
    src.set("root body");
    src.append("@id")->set("c1");
    src.append("item")->set("first");
    src.child("item")->append("deep")->set("nested body");

    Data opts;
    opts.set("depth", 1);
    const auto xml = schema::schemaFromData("xml", &src, &opts);
    VE_ASSERT(xml.find("first") != std::string::npos);
    VE_ASSERT(xml.find("nested body") == std::string::npos);
    const auto md = schema::schemaFromData("md", &src, &opts);
    VE_ASSERT(md.find("first") != std::string::npos);
    VE_ASSERT(md.find("nested body") == std::string::npos);
    VE_ASSERT_EQ(schema::schemaFromData("json", &src, &opts), schema::JsonS::fromData(&src, schema::JsonS::ExportOptions::fromData(&opts)));
    // json boundary keeps the branch's own value, like tree export
    Data json_opts;
    json_opts.set("depth", 1);
    json_opts.set("newline", "");
    json_opts.set("tail", "");
    VE_ASSERT_EQ(schema::schemaFromData("json", &src, &json_opts), "{\"_value\": \"root body\",\"@id\": \"c1\",\"item\": \"first\"}");
    json_opts.set("depth", 0);
    VE_ASSERT_EQ(schema::schemaFromData("json", &src, &json_opts), "\"root body\"");
    VE_ASSERT_EQ(schema::schemaFromData("json", src.child("item"), &json_opts), "\"first\"");

    opts.set("depth", 0);
    VE_ASSERT_EQ(schema::schemaFromData("xml", &src, &opts), "<?xml version=\"1.0\"?>\n<catalog id=\"c1\">root body</catalog>\n");
    VE_ASSERT_EQ(schema::schemaFromData("dump", &src, &opts), "= root body\n");
    VE_ASSERT(!schema::schemaToData("dump", &src, "ignored"));
}
