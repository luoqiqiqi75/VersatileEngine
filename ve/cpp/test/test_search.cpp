#include "ve_test.h"

#include "../src/service/node_commands.h"
#include "../src/service/cmd_commands.h"

#include <ve/core/data.h>
#include <ve/core/command.h>
#include <ve/core/factory.h>
#include <ve/core/schema.h>
#include <ve/core/pipeline.h>
#include <ve/core/res.h>

using namespace ve;

VE_SETUP(service_commands) {
    auto& f = factory::at("cmd");
    schema::JsonS::toData(f.data(), std::string(res::read("ve/service/cmd.json")));
    service::registerCmdCommands(f);
}

// Envelope dispatch mirror of test_data_protocol runEnvelope, kept file-local
// so this test file compiles and runs independently.
static bool runEnvelope(service::Session* session, Pipeline& pipe)
{
    pipe.contextData()->set("_session", Var::ptr(session));
    auto ref = service::resolveCmd(pipe.contextData());
    if (!ref.factory) {
        pipe.contextData()->set("code", int64_t(ref.key.empty() ? service::ERR_INVALID : service::ERR_NOT_FOUND));
        pipe.contextData()->set("message", ref.key.empty() ? std::string("op or cmd required") : "unknown: " + ref.key);
        return true;
    }
    Command* c = pipe.add(command::create(*ref.factory, ref.key));
    c->setContextDatas(pipe.contextData(), pipe.contextData()->at("params"), pipe.contextData()->at("data"));
    pipe.sync();
    return service::finalizeReply(pipe);
}

VE_TEST(search_missing_pattern_returns_err_invalid) {
    Data root("root");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    runEnvelope(&session, pipe);

    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(0), int(service::ERR_INVALID));
}

VE_TEST(search_registered_and_empty_call_ok) {
    Data root("root");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "anything");
    runEnvelope(&session, pipe);

    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
}

static Data* mkTree(Data& root)
{
    root.at("config/port")->set(int64_t(8080));
    root.at("config/host")->set(std::string("localhost"));
    root.at("config/nested/config")->set(int64_t(1));
    root.at("logs/error")->set(std::string("boom"));
    root.at("logs/info")->set(std::string("hi"));
    return &root;
}

VE_TEST(search_contains_matches_by_name) {
    Data root("root");
    mkTree(root);
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "config");
    runEnvelope(&session, pipe);

    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    Data* matches = pipe.contextData()->find("data/matches");
    VE_ASSERT(matches != nullptr);
    // "config" (top-level) + "config/nested/config" (leaf)
    VE_ASSERT_EQ(matches->count(), 2);
    VE_ASSERT_EQ(matches->child(0)->getString(), std::string("config"));
    VE_ASSERT_EQ(matches->child(1)->getString(), std::string("config/nested/config"));
    VE_ASSERT_EQ(pipe.contextData()->get("data/count").toInt(-1), 2);
}

VE_TEST(search_paths_use_native_keys) {
    Data root("root");
    Data* list = root.at("list");
    list->append("item");
    list->append();
    Data* item1 = list->append("item");
    item1->append();
    item1->append()->at("hit")->set(1);
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "hit");
    pipe.contextData()->at("params")->set("mode", "exact");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
    VE_ASSERT_EQ(m->child(0)->getString(), std::string("list/item#1/#1/hit"));
    VE_ASSERT_EQ(m->child(0)->getString(), root.find("list/item#1/#1/hit")->path(&root));
}

VE_TEST(search_contains_case_insensitive_by_default) {
    Data root("root");
    root.at("Config")->set(int64_t(0));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "CONFIG");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
}

VE_TEST(search_root_narrowing) {
    Data root("root");
    mkTree(root);
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "config");
    pipe.contextData()->at("params")->set("root", "logs");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 0);
}

VE_TEST(search_root_not_found) {
    Data root("root");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "x");
    pipe.contextData()->at("params")->set("root", "nope");
    runEnvelope(&session, pipe);

    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(0), int(service::ERR_NOT_FOUND));
}

VE_TEST(search_top_limits_results) {
    Data root("root");
    for (int i = 0; i < 20; ++i) root.at("a" + std::to_string(i) + "_hit")->set(int64_t(i));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "hit");
    pipe.contextData()->at("params")->set("top", int64_t(3));
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 3);
}

VE_TEST(search_top_zero_returns_err_invalid) {
    Data root("root");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "x");
    pipe.contextData()->at("params")->set("top", int64_t(0));
    runEnvelope(&session, pipe);

    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(0), int(service::ERR_INVALID));
}

VE_TEST(search_glob_wildcards) {
    Data root("root");
    root.at("http_port")->set(int64_t(1));
    root.at("http_host")->set(std::string("x"));
    root.at("tcp_port")->set(int64_t(1));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "*_port");
    pipe.contextData()->at("params")->set("mode", "glob");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 2);
}

VE_TEST(search_glob_single_char) {
    Data root("root");
    root.at("cat")->set(int64_t(0));
    root.at("cot")->set(int64_t(0));
    root.at("coat")->set(int64_t(0));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "c?t");
    pipe.contextData()->at("params")->set("mode", "glob");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 2); // cat, cot; coat 长度不符
}

VE_TEST(search_exact_matches_full_name) {
    Data root("root");
    root.at("port")->set(int64_t(1));
    root.at("porting")->set(int64_t(1));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "port");
    pipe.contextData()->at("params")->set("mode", "exact");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
    VE_ASSERT_EQ(m->child(0)->getString(), std::string("port"));
}

VE_TEST(search_unknown_mode_err_invalid) {
    Data root("root");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "x");
    pipe.contextData()->at("params")->set("mode", "regex");
    runEnvelope(&session, pipe);

    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(0), int(service::ERR_INVALID));
}

VE_TEST(search_value_matches_string_values) {
    Data root("root");
    root.at("host")->set(std::string("localhost"));
    root.at("backup_host")->set(std::string("localhost.mirror"));
    root.at("port")->set(int64_t(8080));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "localhost");
    pipe.contextData()->at("params")->set("target", "value");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 2);
}

VE_TEST(search_value_skips_null_values) {
    Data root("root");
    root.at("plain");            // no set → Null
    root.at("real")->set(std::string("hello"));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "hello");
    pipe.contextData()->at("params")->set("target", "value");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
    VE_ASSERT_EQ(m->child(0)->getString(), std::string("real"));
}

VE_TEST(search_value_matches_numeric_toString) {
    Data root("root");
    root.at("port")->set(int64_t(8080));
    root.at("other")->set(int64_t(9090));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    pipe.contextData()->at("params")->set("pattern", "8080");
    pipe.contextData()->at("params")->set("target", "value");
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
}

VE_TEST(search_positional_pattern_only) {
    Data root("root");
    root.at("configA")->set(int64_t(0));
    root.at("configB")->set(int64_t(0));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    Data* argv = pipe.contextData()->at("params")->at("args");
    argv->append()->set(std::string("config"));
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 2);
}

VE_TEST(search_positional_with_root_and_flags) {
    Data root("root");
    root.at("logs/error_port")->set(std::string("localhost"));
    root.at("logs/error_other")->set(int64_t(1));
    root.at("other/x")->set(int64_t(1));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    Data* argv = pipe.contextData()->at("params")->at("args");
    argv->append()->set(std::string("*_port"));
    argv->append()->set(std::string("logs"));
    argv->append()->set(std::string("--mode"));
    argv->append()->set(std::string("glob"));
    argv->append()->set(std::string("--top"));
    argv->append()->set(std::string("5"));
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
    VE_ASSERT_EQ(m->child(0)->getString(), std::string("error_port"));
}

VE_TEST(search_positional_case_sensitive_flag) {
    Data root("root");
    root.at("Config")->set(int64_t(0));
    root.at("config")->set(int64_t(0));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    Data* argv = pipe.contextData()->at("params")->at("args");
    argv->append()->set(std::string("Config"));
    argv->append()->set(std::string("")); // root 占位 = 用 session root
    argv->append()->set(std::string("--case_sensitive"));
    argv->append()->set(std::string("--mode"));
    argv->append()->set(std::string("exact"));
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
    VE_ASSERT_EQ(m->child(0)->getString(), std::string("Config"));
}

// command::bind fills what tokens provide; named fields left untouched by
// tokens survive. Here `top` is set on named and args carry only pattern,
// so top stays at 5.
VE_TEST(search_named_and_positional_compose) {
    Data root("root");
    for (int i = 0; i < 20; ++i) root.at("hit_" + std::to_string(i))->set(int64_t(i));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    Data* args_d = pipe.contextData()->at("params");
    Data* argv = args_d->at("args");
    argv->append()->set(std::string("hit"));    // positional pattern
    args_d->set("top", int64_t(5));             // named top; args don't touch it

    runEnvelope(&session, pipe);
    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 5);
}

VE_TEST(search_target_value_via_named_flag) {
    Data root("root");
    root.at("host")->set(std::string("localhost"));
    root.at("port")->set(int64_t(8080));
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("cmd", "search");
    Data* argv = pipe.contextData()->at("params")->at("args");
    argv->append()->set(std::string("localhost"));
    argv->append()->set(std::string("")); // root 占位
    argv->append()->set(std::string("--target"));
    argv->append()->set(std::string("value"));
    runEnvelope(&session, pipe);

    Data* m = pipe.contextData()->find("data/matches");
    VE_ASSERT(m && m->count() == 1);
    VE_ASSERT_EQ(m->child(0)->getString(), std::string("host"));
}
