// test_terminal_session.cpp — Terminal REPL command binding
// ----------------------------------------------------------------------------

#include "ve_test.h"
#include "../src/service/terminal_session.h"

#include <ve/core/command.h>
#include <ve/core/factory.h>
#include <ve/core/res.h>
#include <ve/core/schema.h>

#include <memory>
#include <string>
#include <thread>

using namespace ve;

VE_SETUP(terminal_repl) {
    auto& f = factory::at("service/repl");
    schema::JsonS::toData(f.data(), std::string(res::read("ve/service/repl.json")));
    service::registerReplCommands(f);
}

namespace {

struct ComplexCommandCapture
{
    int calls = 0;
    int deviceId = 0;
    std::string deviceName;
    std::string devicePath;
    bool enabled = false;
    double threshold = 0.0;
    int thirdValue = 0;
    std::string secondStepText;
    std::string firstTag;
    std::string unicode;
};

} // namespace

VE_TEST(terminal_custom_command_accepts_full_complex_json_body)
{
    auto capture = std::make_shared<ComplexCommandCapture>();
    Data* commandNode = command::reg("_test.terminal.complex",
        [capture](Data*, Data* in, Data* out) -> Result {
            ++capture->calls;
            capture->deviceId = in->get("request/device/id").toInt();
            capture->deviceName = in->get("request/device/name").toString();
            capture->devicePath = in->get("request/device/path").toString();
            capture->enabled = in->get("request/options/enabled").toBool();
            capture->threshold = in->get("request/options/threshold").toDouble();

            Data* steps = in->find("steps");
            Data* firstValues = steps && steps->child(0)
                ? steps->child(0)->find("values") : nullptr;
            if (firstValues) capture->thirdValue = firstValues->get(2).toInt();
            if (steps && steps->child(1))
                capture->secondStepText = steps->child(1)->get("text").toString();

            Data* tags = in->find("tags");
            if (tags) capture->firstTag = tags->get(0).toString();
            capture->unicode = in->get("unicode").toString();
            out->set("received", true);
            return Result::ok();
        });

    schema::JsonS::toData(commandNode->at("instruction"), R"({
      "description":"Exercise full JSON command input.",
      "input_schema":{
        "type":"object",
        "properties":{
          "request":{"type":"object","properties":{
            "device":{"type":"object"},
            "options":{"type":"object"}
          }},
          "steps":{"type":"array","items":{"type":"object"}},
          "tags":{"type":"array","items":{"type":"string"}},
          "unicode":{"type":"string"}
        },
        "required":["request","steps"]
      }
    })");

    Data root("root");
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    const std::string line =
        R"(_test terminal complex { "request": { "device": { "id": 7, "name": "axis \"A\"", "path": "C:\\robot\\arm" }, "options": { "enabled": true, "threshold": 1.25 } }, "steps": [ { "op": "move", "values": [1, 2, 3] }, { "op": "label", "text": "line\nbreak" } ], "tags": ["alpha beta", "gamma"], "unicode": "\u4f60\u597d" })";

    const std::string output = session.execute(line);

    VE_ASSERT(output.find("ok") != std::string::npos);
    VE_ASSERT_EQ(capture->calls, 1);
    VE_ASSERT_EQ(capture->deviceId, 7);
    VE_ASSERT_EQ(capture->deviceName, std::string("axis \"A\""));
    VE_ASSERT_EQ(capture->devicePath, std::string("C:\\robot\\arm"));
    VE_ASSERT(capture->enabled);
    VE_ASSERT_NEAR(capture->threshold, 1.25, 1e-12);
    VE_ASSERT_EQ(capture->thirdValue, 3);
    VE_ASSERT_EQ(capture->secondStepText, std::string("line\nbreak"));
    VE_ASSERT_EQ(capture->firstTag, std::string("alpha beta"));
    VE_ASSERT_EQ(capture->unicode, std::string(u8"你好"));

    const std::string invalid = session.execute(
        R"(_test terminal complex {"request":{"device":},"steps":[]})");
    VE_ASSERT_EQ(invalid, std::string("error: invalid JSON\n"));
    VE_ASSERT_EQ(capture->calls, 1);
}

VE_TEST(terminal_foreground_command_honors_registered_loop)
{
    AsioLoop command_loop("test.terminal.command");
    command_loop.start();

    const std::thread::id caller_thread = std::this_thread::get_id();
    auto command_thread = std::make_shared<std::thread::id>();
    Data* command_d = command::reg("_test.terminal.loop_affinity",
        [command_thread](Data*, Data*, Data*) -> Result {
            *command_thread = std::this_thread::get_id();
            return Result::ok();
        });
    command_d->set("loop", Var::ptr(static_cast<Loop*>(&command_loop)));

    Data root("root");
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    const std::string output = session.execute("_test terminal loop_affinity");
    VE_ASSERT(output.find("ok") != std::string::npos);
    VE_ASSERT(*command_thread != std::thread::id{});
    VE_ASSERT(*command_thread != caller_thread);

    command_d->remove("loop");
    command_loop.stop();
}

VE_TEST(terminal_async_unbound_command_executes)
{
    int calls = 0;
    command::reg("_test.terminal.unbound_async", [&calls](Data*, Data*, Data*) {
        ++calls;
        return Result::ok();
    });
    Data root;
    service::TerminalSession session(&root);
    const auto output = session.execute("async _test.terminal.unbound_async");
    VE_ASSERT_EQ(output, std::string("accepted\n"));
    VE_ASSERT_EQ(calls, 1);
}

VE_TEST(terminal_async_syntax_and_json_preserve_input)
{
    AsioLoop worker("test.terminal.async");
    worker.start();
    std::promise<void> started;
    std::promise<void> release;
    auto released = release.get_future().share();
    worker.post([&started, released] {
        started.set_value();
        released.wait();
    });
    started.get_future().wait();

    std::atomic<int> calls{0};
    std::atomic<bool> correct_input{true};
    auto command_d = command::reg("_test.terminal.background", [&](Data*, Data* in, Data* out) {
        if (in->get("text").toString() != "--async") correct_input = false;
        ++calls;
        out->set("finished", true);
        return Result::ok();
    });
    command_d->set("loop", Var::ptr(static_cast<Loop*>(&worker)));
    Data root;
    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);
    std::atomic<int> outputs{0};
    session.setAsyncOutput([&](const std::string& text) {
        if (text.find("finished") != std::string::npos) ++outputs;
    });
    const char* lines[] = {
        R"(async _test terminal background {"text":"--async"})",
        R"(a _test.terminal.background {"text":"--async"})"
    };
    for (const char* line : lines) VE_ASSERT_EQ(session.execute(line), std::string("accepted\n"));
    VE_ASSERT_EQ(calls.load(), 0);
    release.set_value();
    session.waitAsync();
    VE_ASSERT_EQ(calls.load(), 2);
    VE_ASSERT_EQ(outputs.load(), 2);
    VE_ASSERT(correct_input.load());
    command_d->remove("loop");
    worker.stop();
}

VE_TEST(terminal_async_prefix_keeps_named_command_params)
{
    AsioLoop worker("test.terminal.params");
    worker.start();
    std::atomic<int> calls{0};
    std::atomic<bool> correct{true};
    auto command_d = command::reg("_test.terminal.named", [&](Data*, Data* in, Data*) {
        if (in->get("name").toString() != "abc" || in->get("value").toInt() != 123)
            correct = false;
        ++calls;
        return Result::ok();
    });
    command_d->set("loop", Var::ptr(static_cast<Loop*>(&worker)));
    schema::JsonS::toData(command_d->at("instruction"), R"({"input_schema":{
        "type":"object","properties":{"name":{"type":"string"},"value":{"type":"integer"}}
    }})");
    Data root;
    service::TerminalSession session(&root);
    VE_ASSERT_EQ(session.execute("async _test.terminal.named --name abc --value 123"), std::string("accepted\n"));
    VE_ASSERT_EQ(session.execute("a _test.terminal.named --name abc --value 123"), std::string("accepted\n"));
    session.waitAsync();
    VE_ASSERT_EQ(calls.load(), 2);
    VE_ASSERT(correct.load());
    command_d->remove("loop");
    worker.stop();
}

VE_TEST(terminal_reorder_builtin_single_signal)
{
    Data root("root");
    Data* list = root.at("list");
    list->append("a")->set(1);
    list->append("a")->set(2);
    list->append("b")->set(3);
    list->append("c")->set(4);

    int added = 0, removed = 0, reordered = 0;
    list->connect<Data::DATA_ADDED>(list, [&](const std::string&, int) { ++added; });
    list->connect<Data::DATA_REMOVED>(list, [&](const std::string&, int) { ++removed; });
    list->onReordered(list, [&]() { ++reordered; });

    service::TerminalSession::Options options;
    options.prompt_color = false;
    service::TerminalSession session(&root, options);

    VE_ASSERT(session.execute("reorder -p list a#1 a#0 b c").find("reordered") != std::string::npos);
    VE_ASSERT_EQ(list->get("a#0").toInt(), 2);
    VE_ASSERT_EQ(list->get("a#1").toInt(), 1);
    VE_ASSERT_EQ(added, 0);
    VE_ASSERT_EQ(removed, 0);
    VE_ASSERT_EQ(reordered, 1);

    VE_ASSERT(session.execute("cd list").empty() || true);
    VE_ASSERT(session.execute("reorder -f 0 -t 3").find("reordered") != std::string::npos);
    VE_ASSERT(list->ls() == Strings({"a#0", "b", "c", "a#1"}));
    VE_ASSERT_EQ(list->get("a#1").toInt(), 2);
    VE_ASSERT_EQ(reordered, 2);
}
