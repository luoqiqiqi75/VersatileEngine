// test_command.cpp - current command / pipeline refactor tests

#include "ve_test.h"

#include <ve/core/command.h>
#include <ve/core/loop.h>
#include <ve/core/pipeline.h>
#include <ve/core/data.h>
#include <ve/core/schema.h>

#include <atomic>
#include <chrono>
#include <thread>

using namespace ve;

VE_TEST(result_code_segments)
{
    Result ok = Result::ok();
    VE_ASSERT(ok.isSuccess());
    VE_ASSERT(!ok.isError());
    VE_ASSERT(!ok.isAccepted());
    VE_ASSERT_EQ(ok.code(), 0);

    Result fail = Result::fail(-7, "bad");
    VE_ASSERT(fail.isError());
    VE_ASSERT_EQ(fail.code(), -7);
    VE_ASSERT_EQ(fail.message(), std::string("bad"));

    Result accepted = Result::accept(9, "queued");
    VE_ASSERT(accepted.isAccepted());
    VE_ASSERT_EQ(accepted.code(), 9);
    VE_ASSERT_EQ(accepted.message(), std::string("queued"));
}

VE_TEST(factory_reg_proc_and_command_run)
{
    command::reg(command::factory(), "_test_cmd_add",
        [](Data*, Data* in, Data* out) -> Result {
            out->set(in->get().toInt() + 5);
            return Result::ok();
        },
        "add five");

    Data ctx("ctx");
    Data* in = ctx.at("in");
    Data* out = ctx.at("out");
    in->set(7);

    Command cmd = command::create("_test_cmd_add", &ctx, in, out);
    VE_ASSERT(cmd.valid());
    VE_ASSERT_EQ(command::description("_test_cmd_add"), std::string("add five"));

    Result r = cmd.run().result();   // run() is chainable, result() reads back
    VE_ASSERT(r.isSuccess());
    VE_ASSERT_EQ(out->get().toInt(), 12);
}

VE_TEST(command_single_step_run_with_internal_context)
{
    // The /health idiom: a single-step sync command needs no pipeline and no
    // external ctx — Command(fn) defaults ctx to its internal node, in/out to
    // ctx/in and ctx/out, and run() chains straight into output().
    auto* fn = command::reg(command::factory(), "_test_single_inc",
        [](Data*, Data* in, Data* out) -> Result {
            out->set(in->get().toInt(0) + 1);
            return Result::ok();
        });

    Command cmd(fn);
    VE_ASSERT(cmd.valid());
    VE_ASSERT(cmd.contextData() != nullptr);
    VE_ASSERT_EQ(cmd.inputData(), cmd.contextData()->at("in"));
    VE_ASSERT_EQ(cmd.outputData(), cmd.contextData()->at("out"));

    cmd.inputData()->set(41);
    VE_ASSERT_EQ(cmd.run().outputData()->getInt(), 42);
    VE_ASSERT(cmd.result().isSuccess());
}

VE_TEST(convert_parse_selects_callable_overload)
{
    // The FnTraits overload must actually be selected: an unmatched
    // convert::parse falls back to the primary template and leaves the Proc empty.
    Proc p0;
    VE_ASSERT(convert::parse([] {}, p0));
    VE_ASSERT(p0 != nullptr);

    Proc p1;
    VE_ASSERT(convert::parse([]() -> int64_t { return 1; }, p1));   // any Var-able return
    VE_ASSERT(p1 != nullptr);

    Proc p2;
    VE_ASSERT(convert::parse([](const Var& v) -> Var { return v; }, p2));
    VE_ASSERT(p2 != nullptr);
}

VE_TEST(command_reg_wraps_plain_callables)
{
    auto& f = command::factory();

    // void(): pure side effect, always ok
    int hits = 0;
    Command cVoid(command::reg(f, "_test_wrap_void", [&] { ++hits; }));
    VE_ASSERT(cVoid.run().result().isSuccess());
    VE_ASSERT_EQ(hits, 1);

    // R(): produced value lands on the out node (the /health timestamp shape)
    Command cVal(command::reg(f, "_test_wrap_val", [] { return int64_t(7); }));
    VE_ASSERT_EQ(cVal.run().outputData()->getInt(), 7);

    // plain typed args: in is the argument list, arg I = in/I
    Command cSum(command::reg(f, "_test_wrap_sum", [](int a, int b) { return a + b; }));
    cSum.inputData()->append()->set(40);
    cSum.inputData()->append()->set(2);
    VE_ASSERT_EQ(cSum.run().outputData()->getInt(), 42);

    // void(const Var&): consumes args[0]
    Var seen;
    Command cSink(command::reg(f, "_test_wrap_sink", [&](const Var& v) { seen = v; }));
    cSink.inputData()->append()->set(5);
    VE_ASSERT(cSink.run().result().isSuccess());
    VE_ASSERT_EQ(seen.toInt(), 5);

    // Var in, Var out: the echo shape — return value replaces out
    Command cEcho(command::reg(f, "_test_wrap_echo", [](const Var& v) { return v; }));
    cEcho.inputData()->append()->set(7);
    VE_ASSERT(cEcho.run().result().isSuccess());
    VE_ASSERT_EQ(cEcho.outputData()->getInt(), 7);
}

VE_TEST(command_reg_result_returns_pass_through)
{
    auto& f = command::factory();

    // Result return passes through verbatim — nothing is written to out
    Command cCheck(command::reg(f, "_test_wrap_check",
        [](int v) -> Result {
            return v == 1 ? Result::ok() : Result::fail(-42, "refused");
        }));
    Data* arg = cCheck.inputData()->append();
    arg->set(1);
    VE_ASSERT(cCheck.run().result().isSuccess());
    arg->set(2);
    VE_ASSERT_EQ(cCheck.run().result().code(), -42);
    VE_ASSERT_EQ(cCheck.result().message(), std::string("refused"));

    // Result(Data* in, Data* out): Proc without ctx, the ros-module shape
    Command cNode(command::reg(f, "_test_wrap_node",
        [](Data* in, Data* out) -> Result {
            out->set(in->get(0).toInt() + 1);
            return Result::ok();
        }));
    cNode.inputData()->append()->set(41);
    VE_ASSERT_EQ(cNode.run().outputData()->getInt(), 42);
    VE_ASSERT(cNode.result().isSuccess());
}

VE_TEST(command_call_uses_bound_loop)
{
    Loop loop("cmd.loop");
    std::atomic<int> called{0};

    command::reg(command::factory(), "_test_cmd_loop",
        [&](Data*, Data* in, Data* out) -> Result {
            called.fetch_add(1);
            out->set(in->get().toInt() * 2);
            return Result::ok();
        },
        {}, &loop);

    Data ctx("ctx");
    Data* in = ctx.at("in");
    Data* out = ctx.at("out");
    in->set(11);

    Command cmd = command::create("_test_cmd_loop", &ctx, in, out);
    bool finished = false;
    cmd.call([&](Command& done) {
        finished = true;
        VE_ASSERT(done.result().isSuccess());
    });

    VE_ASSERT(finished);
    VE_ASSERT_EQ(called.load(), 1);
    VE_ASSERT_EQ(out->get().toInt(), 22);
}

VE_TEST(var_invoke_packs_pointer_args)
{
    Var callable = Var::callable([](Data* ctx, Data* in, Data* out) -> Result {
        VE_ASSERT(ctx);
        out->set(in->get().toInt() + 1);
        return Result::ok();
    });

    Data ctx("ctx");
    Data* in = ctx.at("in");
    Data* out = ctx.at("out");
    in->set(3);

    Result r = callable.invoke(&ctx, in, out).as<Result>();
    VE_ASSERT(r.isSuccess());
    VE_ASSERT_EQ(out->get().toInt(), 4);
}

VE_TEST(pipeline_linear_proc_chain)
{
    Pipeline p;
    p.inputData()->set(1);
    Data mid;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 2);
        return Result::ok();
    });
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);

    auto* c2 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() * 3);
        return Result::ok();
    });
    c2->setContextDatas(p.contextData(), &mid, p.outputData());

    bool finished = false;
    p.onFinished(nullptr, [&](Pipeline& pipe) {
        finished = true;
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 9);
    });
    p.sync();

    VE_ASSERT(finished);
    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 9);
}

VE_TEST(pipeline_connects_command_inputs_and_outputs)
{
    command::reg("_test_pipe_double",
        [](Data*, Data* in, Data* out) -> Result {
            out->set(in->get().toInt() * 2);
            return Result::ok();
        });

    Pipeline p;
    Data mid1, mid2;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 4);
        return Result::ok();
    });
    c1->setContextDatas(p.contextData(), p.inputData(), &mid1);

    auto* c2 = p.add(command::create("_test_pipe_double"));
    c2->setContextDatas(p.contextData(), &mid1, &mid2);

    auto* c3 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 1);
        return Result::ok();
    });
    c3->setContextDatas(p.contextData(), &mid2, p.outputData());

    p.inputData()->set(6);
    p.sync();

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 21);   // (6 + 4) * 2 + 1
}

VE_TEST(pipeline_aborts_on_error)
{
    Pipeline p;
    p.inputData()->set(1);
    Data mid;

    int third_ran = 0;
    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 1);
        return Result::ok();
    });
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);
    p.addProc([](Data*, Data*, Data*) -> Result {
        return Result::fail(-9, "stop");
    });
    p.addProc([&](Data*, Data*, Data* out) -> Result {
        ++third_ran;
        out->set(999);
        return Result::ok();
    });

    bool finished = false;
    p.onFinished(nullptr, [&](Pipeline&) { finished = true; });
    p.sync();

    VE_ASSERT(finished);                            // FINISHED fires on error too; result carries it
    VE_ASSERT(p.result().isError());
    VE_ASSERT_EQ(p.result().code(), -9);
    VE_ASSERT_EQ(p.result().message(), std::string("stop"));
    VE_ASSERT_EQ(third_ran, 0);                     // chain stopped at the failing step
}

VE_TEST(pipeline_async_inline_completes)
{
    bool finished = false;
    Pipeline p;
    auto* c = p.addProc([](Data*, Data*, Data* out) -> Result {
        out->set(42);
        return Result::ok();
    });
    c->setContextDatas(p.contextData(), p.inputData(), p.outputData());
    p.onFinished(nullptr, [&](Pipeline& pipe) {
        finished = true;
        VE_ASSERT(pipe.result().isSuccess());
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 42);
    });
    p.async();

    VE_ASSERT(finished);
}

VE_TEST(pipeline_cross_loop_proc_chain)
{
    AsioLoop a("pipe.loopA");
    AsioLoop b("pipe.loopB");
    a.start();
    b.start();

    Pipeline p;
    p.inputData()->set(1);
    Data mid;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 2);
        return Result::ok();
    }, &a);
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);

    auto* c2 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() * 10);
        return Result::ok();
    }, &b);
    c2->setContextDatas(p.contextData(), &mid, p.outputData());

    p.sync();

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 30);  // (1 + 2) * 10

    a.stop();
    b.stop();
}

VE_TEST(pipeline_cross_loop_async)
{
    AsioLoop a("pipe.async.loopA");
    AsioLoop b("pipe.async.loopB");
    a.start();
    b.start();

    std::atomic<bool> finished{false};
    Pipeline p;
    p.inputData()->set(3);
    Data mid;

    auto* c1 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() + 4);
        return Result::ok();
    }, &a);
    c1->setContextDatas(p.contextData(), p.inputData(), &mid);

    auto* c2 = p.addProc([](Data*, Data* in, Data* out) -> Result {
        out->set(in->get().toInt() * 2);
        return Result::ok();
    }, &b);
    c2->setContextDatas(p.contextData(), &mid, p.outputData());

    p.onFinished(nullptr, [&](Pipeline& pipe) {
        VE_ASSERT(pipe.result().isSuccess());
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 14);  // (3 + 4) * 2
        finished.store(true);
    });
    p.async();

    while (!finished.load()) std::this_thread::yield();
    a.stop();
    b.stop();

    VE_ASSERT(finished.load());
}

// A registered command that takes real wall-clock time, bound to a worker loop
// so it never runs on the calling thread.
static Data* regSlowCommand()
{
    return command::reg("_test_slow",
        [](Data*, Data* in, Data* out) -> Result {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            out->set(in->get().toInt() + 100);
            return Result::ok();
        });
}

VE_TEST(pipeline_slow_command_sync)
{
    auto* slow_d = regSlowCommand();

    AsioLoop worker("slow.sync.worker");
    worker.start();

    Pipeline p;
    p.inputData()->set(5);
    Command cmd(slow_d);
    cmd.setLoop(&worker);
    auto* c = p.add(cmd);
    c->setContextDatas(p.contextData(), p.inputData(), p.outputData());

    p.sync();

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 105);

    worker.stop();
}

// Counts how often sync() pumps it; an idle wait must not spin.
struct CountingLoop : Loop
{
    std::atomic<size_t> calls{0};
    size_t processEvents() override { calls.fetch_add(1); return 0; }
};

VE_TEST(pipeline_sync_idle_does_not_spin)
{
    auto* slow_d = regSlowCommand();

    AsioLoop worker("slow.idle.worker");
    worker.start();
    CountingLoop cur;

    Pipeline p;
    p.inputData()->set(1);
    Command cmd(slow_d);
    cmd.setLoop(&worker);
    p.add(cmd)->setContextDatas(p.contextData(), p.inputData(), p.outputData());

    p.sync(&cur);   // 50 ms step: ~1 pump per ms when idle, not a busy loop

    VE_ASSERT(p.result().isSuccess());
    VE_ASSERT_EQ(p.outputData()->getInt(), 101);
    VE_ASSERT(cur.calls.load() < 1000);
    worker.stop();
}

VE_TEST(pipeline_sync_cancel_waits_inflight_step)
{
    AsioLoop worker("cancel.inflight.worker");
    worker.start();

    std::atomic<bool> step_done{false};
    Pipeline p;
    p.addProc([&](Data*, Data*, Data*) -> Result {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        step_done.store(true);
        return Result::ok();
    }, &worker);

    std::thread canceller([p] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        p.cancel();
    });
    p.sync();
    canceller.join();

    VE_ASSERT(step_done.load());                    // sync returned only after the step finished
    VE_ASSERT_EQ(p.result().code(), (int)Pipeline::CANCELED);
    worker.stop();
}

VE_TEST(pipeline_slow_command_async)
{
    auto* slow_d = regSlowCommand();

    AsioLoop worker("slow.async.worker");
    worker.start();

    std::atomic<bool> done{false};
    Pipeline p;
    p.inputData()->set(7);
    Command cmd(slow_d);
    cmd.setLoop(&worker);
    auto* c = p.add(cmd);
    c->setContextDatas(p.contextData(), p.inputData(), p.outputData());

    p.onFinished(nullptr, [&](Pipeline& pipe) {
        VE_ASSERT(pipe.result().isSuccess());
        VE_ASSERT_EQ(pipe.outputData()->getInt(), 107);  // 7 + 100
        done.store(true);
    });
    p.async();

    VE_ASSERT(!done.load());

    while (!done.load()) std::this_thread::yield();
    worker.stop();

    VE_ASSERT(done.load());
}

VE_TEST(factory_bind_from_instruction)
{
    // The instruction-driven arg binder: CLI tokens -> named input fields, coerced
    // by the input_schema. This is the terminal analog of cmd.input<JsonS>(body).
    auto& f = command::factory();
    Data* n = f.reg("_test_bind",
        Var::callable([](Data*, Data*, Data*) -> Result { return Result::ok(); }));
    schema::JsonS::toData(n->at("instruction"),
        R"({"usage":"_test_bind <path> [count]",
            "input_schema":{"type":"object",
              "properties":{
                "path":{"type":"string"},
                "count":{"type":"integer"},
                "flag":{"type":"boolean"}},
              "required":["path"]}})");

    // positional path + integer + boolean flag
    {
        Data in;
        std::string err;
        VE_ASSERT(command::bind(f, "_test_bind", ve::Strings{"a/b", "5", "--flag"}, &in, &err));
        VE_ASSERT_EQ(in.get("path").toString(), std::string("a/b"));
        VE_ASSERT_EQ(in.get("count").toInt(), 5);
        VE_ASSERT(in.get("flag").toBool());
    }

    // named flag fills path; positionals then skip it
    {
        Data in;
        VE_ASSERT(command::bind(f, "_test_bind", ve::Strings{"--path", "x"}, &in, nullptr));
        VE_ASSERT_EQ(in.get("path").toString(), std::string("x"));
    }

    // missing required -> fail with message
    {
        Data in;
        std::string err;
        VE_ASSERT(!command::bind(f, "_test_bind", ve::Strings{}, &in, &err));
        VE_ASSERT(!err.empty());
    }

    VE_ASSERT_EQ(command::usage(f, "_test_bind"), std::string("_test_bind <path> [count]"));
}

VE_TEST(factory_bind_resolves_local_ref)
{
    // instruction authors may keep JSON Schema $ref to #/definitions/*;
    // terminal bind/usage must follow them against the factory root.
    auto& f = command::factory();
    Data* n = f.reg("_test_bind_ref",
        Var::callable([](Data*, Data*, Data*) -> Result { return Result::ok(); }));
    schema::JsonS::toData(n->at("instruction"),
        R"({"usage":"_test_bind_ref <name>",
            "input_schema":{"$ref":"#/definitions/device_selector"}})");
    schema::JsonS::toData(f.data()->at("definitions/device_selector"),
        R"({"type":"object",
            "properties":{"name":{"type":"string"}},
            "required":["name"],
            "additionalProperties":false})");

    {
        Data in;
        std::string err;
        VE_ASSERT(command::bind(f, "_test_bind_ref", ve::Strings{"body"}, &in, &err));
        VE_ASSERT_EQ(in.get("name").toString(), std::string("body"));
    }
    {
        Data in;
        VE_ASSERT(command::bind(f, "_test_bind_ref", ve::Strings{"--name", "body"}, &in, nullptr));
        VE_ASSERT_EQ(in.get("name").toString(), std::string("body"));
    }
    {
        Data in;
        std::string err;
        VE_ASSERT(!command::bind(f, "_test_bind_ref", ve::Strings{}, &in, &err));
        VE_ASSERT(!err.empty());
    }

    Data* schema = command::inputSchema(f, "_test_bind_ref");
    VE_ASSERT(schema != nullptr);
    VE_ASSERT(schema->find("properties/name") != nullptr);

    // resolveSchemas expands a describe-style copy in place
    Data copy;
    copy.copy(n->find("instruction"));
    VE_ASSERT(copy.find("input_schema/$ref") != nullptr);
    command::resolveSchemas(&copy, f.data());
    VE_ASSERT(copy.find("input_schema/properties/name") != nullptr);
    VE_ASSERT(copy.find("input_schema/$ref") == nullptr);
}

VE_TEST(result_convert_to_node)
{
    Result source = Result::fail(-7, "bad request");
    Data target("result");

    VE_ASSERT(convert::parse(source, target));
    VE_ASSERT_EQ(target.get("code").toInt(), -7);
    VE_ASSERT_EQ(target.get("message").toString(), std::string("bad request"));

    Data pointer_target("result_ptr");
    VE_ASSERT(convert::parse(source, &pointer_target));
    VE_ASSERT_EQ(pointer_target.get("code").toInt(), -7);
    VE_ASSERT_EQ(pointer_target.get("message").toString(), std::string("bad request"));
    VE_ASSERT(!convert::parse(source, static_cast<Data*>(nullptr)));
}

VE_TEST(result_convert_from_node)
{
    Data source("result");
    source.set("code", 9);
    source.set("message", "queued");

    Result from_reference;
    VE_ASSERT(convert::parse(source, from_reference));
    VE_ASSERT_EQ(from_reference.code(), 9);
    VE_ASSERT_EQ(from_reference.message(), std::string("queued"));

    Result from_pointer;
    VE_ASSERT(convert::parse(&source, from_pointer));
    VE_ASSERT_EQ(from_pointer.code(), 9);
    VE_ASSERT_EQ(from_pointer.message(), std::string("queued"));

    const Data* null_source = nullptr;
    VE_ASSERT(!convert::parse(null_source, from_pointer));
}

VE_TEST(result_convert_from_node_defaults_missing_fields)
{
    Data source("result");
    Result target = Result::ok();

    VE_ASSERT(convert::parse(source, target));
    VE_ASSERT_EQ(target.code(), Result::FAILED);
    VE_ASSERT_EQ(target.message(), std::string());
}
