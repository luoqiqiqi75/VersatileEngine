// test_asset.cpp — unit tests for ve::Asset, unified VE bin format, mount table & Data::fromAsset
#include "ve_test.h"
#include "ve/core/asset.h"
#include "ve/core/data.h"
#include "ve/core/schema.h"

#include <atomic>
#include <cmath>
#include <filesystem>
#include <limits>
#include <thread>
#include <vector>

using namespace ve;

namespace {

std::string makeTempBinPath(const std::string& tag)
{
    auto p = std::filesystem::temp_directory_path() / ("ve_asset_test_" + tag + ".bin");
    std::error_code ec;
    std::filesystem::remove(p, ec);
    return p.u8string();
}

} // namespace

// ============================================================================
// 1. Compile-time layout, Node<Asset> mixin & AssetRef checks
// ============================================================================

VE_TEST(asset_layout_and_node_mixin)
{
    static_assert(ve::is_node_like_v<Asset>);
    static_assert(std::is_same_v<AssetRef, Asset::Ref>);
    static_assert(std::is_same_v<AssetRef, Node<Asset>::RefT>);
    static_assert(sizeof(Asset) == 40);
    static_assert(alignof(Asset) == 8);
    static_assert(std::is_standard_layout_v<Asset>);
    static_assert(!std::is_destructible_v<Asset>); // private ~Asset() forbids `delete ve::a(...)`
    static_assert(!std::is_default_constructible_v<Asset>);
    static_assert(!std::is_copy_constructible_v<Asset>);
    static_assert(!std::is_copy_assignable_v<Asset>);

    Data src("root");
    src.at("a/b/c")->set(42);
    src.at("a/b")->append("c")->set(99);
    src.at("a/x")->set("hello");

    auto pack = Asset::fromData(&src);
    VE_ASSERT(pack.valid());
    VE_ASSERT(static_cast<bool>(pack));
    VE_ASSERT(!pack.isMapped());
    VE_ASSERT_EQ(pack.nodeCount(), 6u);

    Asset* root = pack.root();
    VE_ASSERT(root != nullptr);
    VE_ASSERT_EQ(std::string(root->name()), std::string("root"));
    VE_ASSERT(root->parent() == nullptr);
    VE_ASSERT(root->root() == root);

    // Unified Node<Asset> navigation
    Asset* b = root->at("a/b");
    VE_ASSERT(b != nullptr);
    VE_ASSERT_EQ(b->parent(), root->at("a"));
    VE_ASSERT_EQ(b->parent(1), root->at("a"));
    VE_ASSERT_EQ(b->parent(2), root);
    VE_ASSERT(root->isAncestorOf(b));
    VE_ASSERT(!b->isAncestorOf(root));

    // Same-name siblings & key/path semantics
    Asset* c0 = root->at("a/b/c");
    Asset* c1 = root->at("a/b/c#1");
    VE_ASSERT(c0 != nullptr && c1 != nullptr);
    VE_ASSERT_EQ(c0->getInt(), 42);
    VE_ASSERT_EQ(c1->getInt(), 99);
    VE_ASSERT_EQ(c0->next(), c1);
    VE_ASSERT_EQ(c1->prev(), c0);
    VE_ASSERT_EQ(b->first(), c0);
    VE_ASSERT_EQ(b->last(), c1);
    VE_ASSERT_EQ(b->indexOf(c0), 0);
    VE_ASSERT_EQ(b->indexOf(c1), 1);
    VE_ASSERT_EQ(b->keyOf(c0), std::string("c#0"));
    VE_ASSERT_EQ(b->keyOf(c1), std::string("c#1"));
    VE_ASSERT_EQ(c1->path(root), std::string("a/b/c#1"));
    VE_ASSERT_EQ(c1->path(root, '.'), std::string("a.b.c#1"));
    VE_ASSERT_EQ(root->at("a.b.c:1", '.', ':'), c1);
    VE_ASSERT(root->at("a/missing") == nullptr);

    // Operator[] and AssetRef (= Node<Asset>::RefT, zero subclassing)
    VE_ASSERT_EQ((*root)["a"], root->child("a"));
    VE_ASSERT_EQ((*b)[1], c1);

    AssetRef ref(root, "a/b");
    VE_ASSERT(static_cast<bool>(ref));
    VE_ASSERT_EQ(ref.node(), b);
    VE_ASSERT_EQ(ref.node("c#1")->getInt(), 99);
    VE_ASSERT_EQ(ref.at("c")->getInt(), 42);
    VE_ASSERT_EQ(ref->count(), 2);
}

// ============================================================================
// 2. All Var types round-trip (inline + TLV payload + UTF-8)
// ============================================================================

VE_TEST(asset_var_types_roundtrip)
{
    Data src("types");
    src.at("none");
    src.at("b_true")->set(true);
    src.at("b_false")->set(false);
    src.at("i_zero")->set(0);
    src.at("i_min")->set(std::numeric_limits<int64_t>::min());
    src.at("i_max")->set(std::numeric_limits<int64_t>::max());
    src.at("dbl")->set(-3.141592653589793);
    src.at("str_empty")->set("");
    src.at("str_utf8")->set("你好 VersatileEngine 🚀");
    src.at("bin")->set(Bytes{0x00, 0x01, 0xFE, 0xFF, 0x42});

    Var::ListV list;
    list.push_back(Var(1));
    list.push_back(Var("two"));
    list.push_back(Var(true));
    Var::DictV inner_dict;
    inner_dict["k"] = Var(2.5);
    list.push_back(Var(inner_dict));
    src.at("list")->set(list);

    Var::DictV dict;
    dict["a"] = Var(10);
    dict["b"] = Var(list);
    src.at("dict")->set(dict);

    auto pack = Asset::fromData(&src, /*with_checksum=*/true);
    VE_ASSERT(pack.valid());
    Asset* r = pack.root();

    VE_ASSERT(r->at("none")->isNull());
    VE_ASSERT_EQ(r->at("none")->type(), Var::NONE);
    VE_ASSERT_EQ(r->at("b_true")->getBool(), true);
    VE_ASSERT_EQ(r->at("b_false")->getBool(), false);
    VE_ASSERT_EQ(r->at("i_zero")->getInt64(), 0);
    VE_ASSERT_EQ(r->at("i_min")->getInt64(), std::numeric_limits<int64_t>::min());
    VE_ASSERT_EQ(r->at("i_max")->getInt64(), std::numeric_limits<int64_t>::max());
    VE_ASSERT(std::fabs(r->at("dbl")->getDouble() - (-3.141592653589793)) < 1e-15);
    VE_ASSERT_EQ(r->at("str_empty")->getStringView(), std::string_view(""));
    VE_ASSERT_EQ(r->at("str_utf8")->getStringView(), std::string_view("你好 VersatileEngine 🚀"));
    VE_ASSERT_EQ(r->at("str_utf8")->getString(), std::string("你好 VersatileEngine 🚀"));
    VE_ASSERT(r->at("bin")->getBin() == (Bytes{0x00, 0x01, 0xFE, 0xFF, 0x42}));

    Var got_list = r->at("list")->get();
    VE_ASSERT(got_list.isList());
    VE_ASSERT_EQ(got_list.toList().sizeAsInt(), 4);
    VE_ASSERT_EQ(got_list.toList()[0].toInt(), 1);
    VE_ASSERT_EQ(got_list.toList()[1].toString(), std::string("two"));
    VE_ASSERT_EQ(got_list.toList()[2].toBool(), true);
    VE_ASSERT(got_list.toList()[3].isDict());
    VE_ASSERT(std::fabs(got_list.toList()[3].toDict()["k"].toDouble() - 2.5) < 1e-12);

    Var got_dict = r->at("dict")->get();
    VE_ASSERT(got_dict.isDict());
    VE_ASSERT_EQ(got_dict.toDict()["a"].toInt(), 10);
    VE_ASSERT_EQ(got_dict.toDict()["b"].toList().sizeAsInt(), 4);
}

// ============================================================================
// 3. Large child set (>12 triggers O(1) hash table), duplicates, anonymous, iterators
// ============================================================================

VE_TEST(asset_hash_table_and_siblings)
{
    Data src("wide");
    src.reserve(80);
    for (int i = 0; i < 30; ++i) {
        src.append("k" + std::to_string(i))->set(i);
    }
    // Duplicate siblings interspersed with anonymous nodes
    src.append("dup")->set(100);
    src.append("")->set(200);      // anonymous #31
    src.append("dup")->set(101);
    src.append("")->set(201);      // anonymous #33
    src.append("dup")->set(102);

    auto pack = Asset::fromData(&src);
    VE_ASSERT(pack.valid());
    Asset* r = pack.root();
    VE_ASSERT_EQ(r->count(), 35);
    VE_ASSERT_EQ(r->count("dup"), 3);
    VE_ASSERT_EQ(r->count("k15"), 1);
    VE_ASSERT_EQ(r->count("absent"), 0);

    // Hash lookup preserves strict insertion order for duplicate names
    VE_ASSERT_EQ(r->child("dup", 0)->getInt(), 100);
    VE_ASSERT_EQ(r->child("dup", 1)->getInt(), 101);
    VE_ASSERT_EQ(r->child("dup", 2)->getInt(), 102);
    VE_ASSERT(r->child("dup", 3) == nullptr);

    auto dups = r->children("dup");
    VE_ASSERT_EQ(dups.sizeAsInt(), 3);
    VE_ASSERT_EQ(dups[0]->getInt(), 100);
    VE_ASSERT_EQ(dups[1]->getInt(), 101);
    VE_ASSERT_EQ(dups[2]->getInt(), 102);

    // Anonymous nodes accessible by #index
    VE_ASSERT_EQ(r->at("#31")->getInt(), 200);
    VE_ASSERT_EQ(r->at("#33")->getInt(), 201);
    VE_ASSERT_EQ(r->keyOf(r->child(31)), std::string("#31"));
    VE_ASSERT_EQ(r->keyOf(r->child("dup", 2)), std::string("dup#2"));
    VE_ASSERT_EQ(r->keyOf(r->child("k15")), std::string("k15"));

    // Paginated slices & childEntries
    auto slice = r->children(29, 3);
    VE_ASSERT_EQ(slice.sizeAsInt(), 3);
    VE_ASSERT_EQ(slice[0]->getInt(), 29);
    VE_ASSERT_EQ(slice[1]->getInt(), 100);
    VE_ASSERT_EQ(slice[2]->getInt(), 200);

    auto entries = r->childEntries(30, 3);
    VE_ASSERT_EQ(entries.sizeAsInt(), 3);
    VE_ASSERT_EQ(entries[0].key, std::string("dup#0"));
    VE_ASSERT_EQ(entries[1].key, std::string("#31"));
    VE_ASSERT_EQ(entries[2].key, std::string("dup#1"));

    // Contiguous forward & reverse range iteration
    int visited = 0;
    for (Asset* c : *r) {
        VE_ASSERT_EQ(r->indexOf(c), visited);
        ++visited;
    }
    VE_ASSERT_EQ(visited, 35);

    int rev_first = (*r->rbegin())->getInt();
    VE_ASSERT_EQ(rev_first, 102);

    // childNames deduplicates while preserving insertion order
    Strings names = r->childNames();
    VE_ASSERT_EQ(names.sizeAsInt(), 31); // k0..k29 + dup
    VE_ASSERT_EQ(names.back(), std::string("dup"));
}

// ============================================================================
// 4. Persistence (.bin file), OS mmap, deterministic unmap/delete on Windows
// ============================================================================

VE_TEST(asset_save_open_mmap_and_deterministic_unmap)
{
    Data src("shard");
    for (int i = 0; i < 50; ++i) {
        src.at("items/item_" + std::to_string(i) + "/val")->set(i * 10);
        src.at("items/item_" + std::to_string(i) + "/label")->set("lbl_" + std::to_string(i));
    }

    const std::string filepath = makeTempBinPath("mmap_中文");
    {
        auto built = Asset::fromData(&src, /*with_checksum=*/true);
        VE_ASSERT(built.valid());
        VE_ASSERT(built.save(filepath));
    }

    // Open with OS mmap
    {
        auto mapped = Asset::open(filepath, /*use_mmap=*/true);
        VE_ASSERT(mapped.valid());
        VE_ASSERT(mapped.isMapped());
        VE_ASSERT_EQ(mapped->at("items/item_42/val")->getInt(), 420);
        VE_ASSERT_EQ(mapped->at("items/item_42/label")->getStringView(), std::string_view("lbl_42"));

        // Explicit deterministic reset unmaps immediately
        mapped.reset();
        VE_ASSERT(!mapped.valid());
    }

    // Open into RAM buffer (use_mmap=false)
    {
        auto ram = Asset::open(filepath, /*use_mmap=*/false);
        VE_ASSERT(ram.valid());
        VE_ASSERT(!ram.isMapped());
        VE_ASSERT_EQ(ram->at("items/item_7/val")->getInt(), 70);
    }

    // On Windows, deleting a mapped file fails if ANY mapping/handle leaked.
    // Succeeding right here proves deterministic OS unmap & handle release!
    std::error_code ec;
    VE_ASSERT(std::filesystem::remove(std::filesystem::u8path(filepath), ec));
    VE_ASSERT(!ec);
}

// ============================================================================
// 5. Corruption & cross-platform header rejection
// ============================================================================

VE_TEST(asset_rejects_corrupted_images)
{
    Data src("check");
    src.at("v")->set(12345);
    auto pack = Asset::fromData(&src, /*with_checksum=*/true);
    VE_ASSERT(pack.valid());
    const Bytes good = pack.toBytes();
    VE_ASSERT(good.size() >= 128);

    // 1. Truncated
    VE_ASSERT(!Asset::fromBytes(good.data(), 64).valid());
    VE_ASSERT(!Asset::fromBytes(good.data(), good.size() - 1).valid());

    // 2. Bad magic
    {
        Bytes bad = good;
        bad[0] = 'X';
        VE_ASSERT(!Asset::fromBytes(std::move(bad)).valid());
    }
    // 3. Wrong endian flag (e.g. big-endian byte = 2)
    {
        Bytes bad = good;
        bad[8] = 2;
        VE_ASSERT(!Asset::fromBytes(std::move(bad)).valid());
    }
    // 4. Wrong record_size
    {
        Bytes bad = good;
        bad[9] = 32;
        VE_ASSERT(!Asset::fromBytes(std::move(bad)).valid());
    }
    // 5. Corrupted payload byte breaks FNV-1a checksum
    {
        Bytes bad = good;
        bad.back() ^= 0xFF;
        VE_ASSERT(!Asset::fromBytes(std::move(bad)).valid());
    }
}

// ============================================================================
// 6. Multi-shard mount table, longest-prefix routing, concurrent with()+unmount
// ============================================================================

VE_TEST(asset_mount_table_and_concurrent_unmount)
{
    asset::unmountAll();

    Data d_ab("ab");
    d_ab.at("c/d")->set("from_ab");

    Data d_ae("ae");
    d_ae.at("x")->set(777);

    Data d_a("a");
    d_a.at("fallback")->set("from_a");
    d_a.at("b/c/d")->set("shadowed");

    VE_ASSERT(asset::mount("a", Asset::fromData(&d_a)));
    VE_ASSERT(asset::mount("a/b", Asset::fromData(&d_ab)));
    VE_ASSERT(asset::mount("a/e", Asset::fromData(&d_ae)));
    VE_ASSERT(asset::mounted("a/b"));
    VE_ASSERT_EQ(asset::mounts().sizeAsInt(), 3);

    // Longest-prefix match: "a/b/c/d" hits "a/b" (shadowing "a"), "a/fallback" hits "a"
    Asset* ptr_cd = ve::a("a/b/c/d");
    VE_ASSERT(ptr_cd != nullptr);
    VE_ASSERT_EQ(ptr_cd->getStringView(), std::string_view("from_ab"));
    VE_ASSERT_EQ(ve::a("a/fallback")->getStringView(), std::string_view("from_a"));
    VE_ASSERT_EQ(ve::a("a/e/x")->getInt(), 777);
    VE_ASSERT_EQ(ve::a("a.b.c.d", '.')->getStringView(), std::string_view("from_ab"));

    // AssetRef global path ctor routes through Asset::globalAt -> ve::a(...)
    AssetRef global_ref("a/b/c/d");
    VE_ASSERT(static_cast<bool>(global_ref));
    VE_ASSERT_EQ(global_ref->getStringView(), std::string_view("from_ab"));

    // Unmounting shard "a/e" frees shard 2 deterministically while ptr_cd in shard "a/b" stays valid!
    VE_ASSERT(asset::unmount("a/e"));
    VE_ASSERT(!asset::mounted("a/e"));
    VE_ASSERT(ve::a("a/e/x") == nullptr);
    VE_ASSERT_EQ(ptr_cd->getStringView(), std::string_view("from_ab"));

    // Concurrent scoped reads via asset::with(...) while another thread unmounts & remounts
    std::atomic<bool> stop{false};
    std::atomic<bool> ok{true};
    std::atomic<int>  ready{0};
    std::atomic<int>  hits{0};

    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire)) {
                asset::with("a/b/c/d", [&](Asset* node) {
                    const auto sv = node->getStringView();
                    // "a/b" is cycling mount/unmount over fallback mount "a"
                    if (sv != "from_ab" && sv != "shadowed") {
                        ok.store(false, std::memory_order_release);
                    }
                    hits.fetch_add(1, std::memory_order_relaxed);
                });
            }
        });
    }

    while (ready.load(std::memory_order_acquire) < 4 || hits.load(std::memory_order_relaxed) < 100) {
        std::this_thread::yield();
    }
    for (int i = 0; i < 50; ++i) {
        asset::unmount("a/b");
        std::this_thread::yield();
        asset::mount("a/b", Asset::fromData(&d_ab));
        std::this_thread::yield();
    }
    stop.store(true, std::memory_order_release);
    for (auto& th : readers) th.join();

    VE_ASSERT(ok.load());
    VE_ASSERT(hits.load() >= 100);

    asset::unmountAll();
    VE_ASSERT(asset::mounts().empty());
}

// ============================================================================
// 7. Data::fromAsset (dependency direction: Data -> Asset, not Asset::toData)
// ============================================================================

VE_TEST(asset_data_from_asset)
{
    Data src("world");
    src.at("player/hp")->set(100);
    src.at("player/name")->set("hero");
    src.at("items")->append("potion")->set(3);
    src.at("items")->append("potion")->set(5);
    src.at("items")->append("")->set(9);

    auto pack = Asset::fromData(&src);
    VE_ASSERT(pack.valid());

    // Full copy into empty Data
    Data dst("dst");
    dst.fromAsset(pack.root());
    VE_ASSERT_EQ(dst.at("player/hp")->getInt(), 100);
    VE_ASSERT_EQ(dst.at("player/name")->getString(), std::string("hero"));
    VE_ASSERT_EQ(dst.at("items/potion#0")->getInt(), 3);
    VE_ASSERT_EQ(dst.at("items/potion#1")->getInt(), 5);
    VE_ASSERT_EQ(dst.at("items/#2")->getInt(), 9);

    // COPY_STRICT removes extra keys not present in Asset
    dst.at("extra_branch/v")->set(999);
    dst.fromAsset(pack.root(), Data::COPY_STRICT);
    VE_ASSERT(dst.find("extra_branch") == nullptr);
    VE_ASSERT_EQ(dst.at("player/hp")->getInt(), 100);

    // Depth-limited copy (depth = 1 copies direct children only)
    Data shallow("shallow");
    shallow.fromAsset(pack.root(), Data::COPY_DEFAULT, /*depth=*/1);
    VE_ASSERT(shallow.find("player") != nullptr);
    VE_ASSERT(shallow.find("player/hp") == nullptr);
}

// ============================================================================
// 8. Unified BinS <-> Asset interop & GZIP compression auto-detection
// ============================================================================

VE_TEST(asset_and_bins_unified_with_compression)
{
    Data src("unified");
    src.set("root-val");
    for (int i = 0; i < 64; ++i) {
        auto* n = src.append("node_" + std::to_string(i));
        n->at("score")->set(i * 3.5);
        n->at("title")->set("item_" + std::to_string(i));
    }
    src.append("dup")->set(100);
    src.append("dup")->set(200);

    // 1. BinS::fromData (uncompressed) -> Asset::fromBytes directly
    schema::BinS::ExportOptions opts_raw;
    opts_raw.compress = false;
    opts_raw.checksum = true;
    const Bytes raw_bin = schema::fromData<schema::BinS>(&src, opts_raw);
    VE_ASSERT(raw_bin.size() > 128);
    VE_ASSERT(raw_bin[0] == 'V' && raw_bin[1] == 'E' && raw_bin[2] == 'B' && raw_bin[3] == 'N');

    auto pack_from_bins = Asset::fromBytes(raw_bin.data(), raw_bin.size());
    VE_ASSERT(pack_from_bins.valid());
    VE_ASSERT_EQ(pack_from_bins->getStringView(), std::string_view("root-val"));
    VE_ASSERT_EQ(pack_from_bins->at("node_42/score")->getDouble(), 42 * 3.5);
    VE_ASSERT_EQ(pack_from_bins->at("dup#1")->getInt(), 200);

    // 2. BinS::fromData (compressed = true) -> GZIP magic (1F 8B) + smaller size
    schema::BinS::ExportOptions opts_gz;
    opts_gz.compress = true;
    opts_gz.checksum = true;
    const Bytes gz_bin = schema::fromData<schema::BinS>(&src, opts_gz);
    VE_ASSERT(gz_bin.size() > 18);
    VE_ASSERT(gz_bin[0] == 0x1Fu && gz_bin[1] == 0x8Bu);
    VE_ASSERT(gz_bin.size() < raw_bin.size());

    // Both Asset::fromBytes and BinS::toData auto-detect GZIP transparently!
    auto pack_from_gz = Asset::fromBytes(gz_bin.data(), gz_bin.size());
    VE_ASSERT(pack_from_gz.valid());
    VE_ASSERT_EQ(pack_from_gz->at("node_63/title")->getStringView(), std::string_view("item_63"));

    Data dst("dst");
    VE_ASSERT(schema::toData<schema::BinS>(&dst, gz_bin.data(), gz_bin.size(), Data::COPY_STRICT));
    VE_ASSERT_EQ(dst.getString(), std::string("root-val"));
    VE_ASSERT_EQ(dst.get("node_10/score").toDouble(), 35.0);
    VE_ASSERT_EQ(dst.get("dup#1").toInt(), 200);

    // 3. Asset::Pack::save(..., compress=true) -> Asset::open auto-decompresses
    const std::string gz_file = makeTempBinPath("compressed_bin");
    VE_ASSERT(pack_from_bins.save(gz_file, /*compress=*/true));
    auto opened_gz = Asset::open(gz_file);
    VE_ASSERT(opened_gz.valid());
    VE_ASSERT(!opened_gz.isMapped());
    VE_ASSERT_EQ(opened_gz->at("node_5/title")->getStringView(), std::string_view("item_5"));
    std::error_code ec;
    std::filesystem::remove(std::filesystem::u8path(gz_file), ec);
}

VE_TEST(asset_subpath_and_cd_navigation)
{
    Data src("root");
    src.at("a/b/c")->set(42);
    src.at("a/sib")->set(7);
    auto pack = Asset::fromData(&src);
    VE_ASSERT(pack.valid());

    Asset* r = pack.root();
    Asset* c = r->at("a/b/c");
    Asset* sib = r->at("a/sib");
    VE_ASSERT(c && sib);

    // at / find on Asset are strictly subpath-only
    VE_ASSERT(c->find("/a/b/c") == nullptr);
    VE_ASSERT(c->at("/a") == nullptr);
    VE_ASSERT(c->find("..") == nullptr);

    // cd supports /, ., ..
    VE_ASSERT_EQ(c->cd("/"), r);
    VE_ASSERT_EQ(c->cd("/a/b/c"), c);
    VE_ASSERT_EQ(c->cd(".."), r->at("a/b"));
    VE_ASSERT_EQ(c->cd("../../sib"), sib);
    VE_ASSERT_EQ(r->cd(".."), r);
}
