#include "ve_test.h"

#include "../src/service/node_commands.h"

#include <ve/core/data.h>
#include <ve/core/command.h>
#include <ve/core/factory.h>
#include <ve/core/schema.h>
#include <ve/core/pipeline.h>
#include <ve/core/res.h>
#include <ve/core/impl/json.h>

using namespace ve;

VE_SETUP(node_protocol) {
    auto& f = factory::at("service/op");
    schema::JsonS::toData(f.data(), std::string(res::read("ve/service/op.json")));
    service::registerNodeCommands(f);
}

static bool runEnvelope(service::Session* session, Pipeline& pipe)
{
    pipe.contextData()->set("_session", Var::ptr(session));

    Data* batch_d = pipe.contextData()->find("batch");
    if (batch_d) {
        Data* out = pipe.contextData()->at("data");
        for (auto* item : batch_d->children()) {
            auto ref = service::resolveCmd(item);
            if (!ref.factory) {
                pipe.contextData()->set("code", int64_t(service::ERR_NOT_FOUND));
                pipe.contextData()->set("message", "unknown: " + ref.key);
                return true;
            }
            Command* c = pipe.add(command::create(*ref.factory, ref.key));
            c->setContextDatas(pipe.contextData(), item->at("params"), out->append());
        }
    } else {
        auto ref = service::resolveCmd(pipe.contextData());
        if (!ref.factory) {
            pipe.contextData()->set("code", int64_t(ref.key.empty() ? service::ERR_INVALID : service::ERR_NOT_FOUND));
            pipe.contextData()->set("message", ref.key.empty() ? std::string("op or cmd required") : "unknown: " + ref.key);
            return true;
        }
        Command* c = pipe.add(command::create(*ref.factory, ref.key));
        c->setContextDatas(pipe.contextData(), pipe.contextData()->at("params"), pipe.contextData()->at("data"));
    }

    pipe.sync();
    return service::finalizeReply(pipe);
}

VE_TEST(data_async_batch_dispatches_registered_and_default_loops)
{
    AsioLoop connection("test.node.async.connection");
    AsioLoop worker("test.node.async");
    connection.start();
    worker.start();
    std::atomic<int> calls{0};
    std::atomic<bool> wrong_loop{false};
    auto bound = command::reg("_test.node.bound_async", [&](Data*, Data*, Data*) {
        if (loop::current() != &worker) wrong_loop = true;
        ++calls;
        return Result::ok();
    });
    bound->set("loop", Var::ptr(static_cast<Loop*>(&worker)));
    Data root;
    root.set("value", 123);
    auto session = std::make_shared<service::Session>(&root, &root);
    std::atomic<int> acknowledgements{0};
    std::promise<std::string> completed;
    auto finished = completed.get_future();
    connection.post([&] {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(), R"({"async":true,"batch":[
            {"cmd":"_test.node.bound_async"},{"op":"get","params":{"path":"value"}}
        ]})");
        service::executeNodeRequest(pipe, session, [&](const Data& reply) {
            if (reply.get("accepted").toBool(false)) {
                ++acknowledgements;
            } else {
                if (loop::current() != &connection) wrong_loop = true;
                completed.set_value(schema::fromData<schema::JsonS>(&reply, schema::JsonS::compact()));
            }
        });
    });
    Data reply;
    schema::JsonS::toData(&reply, finished.get());
    connection.stop();
    worker.stop();
    bound->remove("loop");
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    VE_ASSERT_EQ(reply.find("data")->child(1)->get("value").toInt(), 123);
    VE_ASSERT_EQ(acknowledgements.load(), 1);
    VE_ASSERT_EQ(calls.load(), 1);
    VE_ASSERT(!wrong_loop.load());
}

VE_TEST(data_async_option_is_separate_from_command_params)
{
    bool input_async = false;
    command::reg("_test.node.async_param", [&](Data*, Data* in, Data* out) {
        input_async = in->get("async").toBool(false);
        out->set("value", in->get("value"));
        return Result::ok();
    });
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    Pipeline pipe;
    schema::JsonS::toData(pipe.contextData(),
        R"({"cmd":"_test.node.async_param","async":false,"params":{"async":true,"value":123}})");
    int value = 0;
    service::executeNodeRequest(pipe, session, [&](const Data& reply) {
        value = reply.get("data/value").toInt();
    });
    VE_ASSERT(input_async);
    VE_ASSERT_EQ(value, 123);
}

VE_TEST(data_foreground_batch_preserves_each_command_loop)
{
    AsioLoop connection("test.node.connection");
    AsioLoop worker("test.node.worker");
    connection.start();
    worker.start();
    std::atomic<bool> wrong_loop{false};
    auto bound = command::reg("_test.node.batch_bound", [&](Data*, Data*, Data* out) {
        if (loop::current() != &worker) wrong_loop = true;
        out->set("value", 1);
        return Result::ok();
    });
    bound->set("loop", Var::ptr(static_cast<Loop*>(&worker)));
    command::reg("_test.node.batch_unbound", [&](Data*, Data*, Data* out) {
        if (loop::current() != &connection) wrong_loop = true;
        out->set("value", 2);
        return Result::ok();
    });
    Data root;
    auto session = std::make_shared<service::Session>(&root, &root);
    std::promise<std::string> completed;
    auto finished = completed.get_future();
    connection.post([&] {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(), R"({"batch":[
            {"cmd":"_test.node.batch_bound"},{"cmd":"_test.node.batch_unbound"},
            {"cmd":"_test.node.batch_bound"}
        ]})");
        service::executeNodeRequest(pipe, session, [&](const Data& reply) {
            completed.set_value(schema::fromData<schema::JsonS>(&reply, schema::JsonS::compact()));
        });
    });
    Data reply;
    schema::JsonS::toData(&reply, finished.get());
    connection.stop();
    worker.stop();
    bound->remove("loop");
    VE_ASSERT(!wrong_loop.load());
    VE_ASSERT_EQ(reply.get("code").toInt(-1), 0);
    VE_ASSERT_EQ(reply.find("data")->count(), 3);
    VE_ASSERT_EQ(reply.find("data")->child(1)->get("value").toInt(), 2);
}

VE_TEST(data_dispatch_get_set_and_children) {
    Data root("root");
    service::Session session(&root, &root);

    // set
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "set");
        pipe.contextData()->at("params")->set("path", "a/value");
        pipe.contextData()->at("params")->at("value")->set(Var(42));
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
        VE_ASSERT_EQ(root.find("a/value")->getInt(), 42);
    }

    // get
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "get");
        pipe.contextData()->at("params")->set("path", "a/value");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
        VE_ASSERT_EQ(pipe.contextData()->get("data/value").toInt(), 42);
    }

    // children
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "children");
        pipe.contextData()->at("params")->set("path", "a");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
        Data* children = pipe.contextData()->find("data/children");
        VE_ASSERT(children != nullptr);
        VE_ASSERT_EQ(children->count(), 1);
        VE_ASSERT_EQ(children->child(0)->count(), 1); // key only by default
        VE_ASSERT_EQ(children->child(0)->get("key").toString(), "value");
    }
}

VE_TEST(data_dispatch_meta) {
    Data root;
    root.at("items")->set(7);
    root.at("items")->append("a");
    root.at("items")->append();
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "meta");
    pipe.contextData()->at("params")->set("path", "items");
    runEnvelope(&session, pipe);
    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    Data* data = pipe.contextData()->find("data");
    VE_ASSERT_EQ(data->count(), 2);
    VE_ASSERT_EQ(data->get("type").toString(), "Int");
    VE_ASSERT_EQ(data->get("count").toInt(), 2);
}

VE_TEST(data_dispatch_children_value_meta_match_get_meta) {
    Data root;
    Data* parent = root.append("items");
    parent->append("item")->set(10);
    parent->append()->set("anonymous");
    parent->append("item");
    parent->child(2)->append("nested");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "children");
    Data* params = pipe.contextData()->at("params");
    params->set("path", "items");
    params->set("value", true);
    params->set("meta", true);
    runEnvelope(&session, pipe);

    Data* list = pipe.contextData()->find("data/children");
    VE_ASSERT_EQ(list->count(), 3);
    const char* keys[] = {"item#0", "#1", "item#1"};
    for (int i = 0; i < 3; ++i) {
        Data* e = list->child(i);
        VE_ASSERT_EQ(e->count(), 4);
        VE_ASSERT_EQ(e->get("key").toString(), keys[i]);
        Data* child = parent->child(i);
        VE_ASSERT(e->get("value") == child->get());
        VE_ASSERT_EQ(e->get("type").toString(), Var::typeName(child->get().type()));
        VE_ASSERT_EQ(e->get("count").toInt(), child->count());
    }
    VE_ASSERT(list->child(2)->find("value") != nullptr); // null value still present when requested
}

VE_TEST(data_dispatch_children_bounds) {
    Data root;
    root.append("first")->set(1);
    root.append("second")->set(2);
    root.append("third")->set(3);
    service::Session session(&root, &root);
    struct Range { int offset, limit, count; const char* key; };
    for (auto range : {Range{0, -1, 3, "first"}, {-1, 1, 1, "third"}, {1, 9, 2, "second"},
                       {0, 0, 0, nullptr}, {3, 1, 0, nullptr}, {-4, 1, 0, nullptr}}) {
        Pipeline pipe;
        pipe.contextData()->set("op", "children");
        pipe.contextData()->at("params")->set("offset", range.offset);
        pipe.contextData()->at("params")->set("limit", range.limit);
        runEnvelope(&session, pipe);
        Data* list = pipe.contextData()->find("data/children");
        VE_ASSERT_EQ(list ? list->count() : 0, range.count);
        if (range.key) VE_ASSERT_EQ(list->child(0)->get("key").toString(), range.key);
    }
}

VE_TEST(data_dispatch_children_same_name_window) {
    Data root;
    Data* parent = root.append("items");
    for (int i = 0; i < 1000; ++i) parent->append(i % 2 ? "" : "item")->set(i);
    service::Session session(&root, &root);
    struct Range { int offset, limit, count; const char* key; };
    for (auto range : {Range{-2, 2, 2, "item#499"}, {501, 1, 1, "#501"}, {0, 0, 0, nullptr}, {-1001, 1, 0, nullptr}}) {
        Pipeline pipe;
        pipe.contextData()->set("op", "children");
        Data* params = pipe.contextData()->at("params");
        params->set("path", "items");
        params->set("offset", range.offset);
        params->set("limit", range.limit);
        runEnvelope(&session, pipe);
        Data* list = pipe.contextData()->find("data/children");
        VE_ASSERT_EQ(list ? list->count() : 0, range.count);
        if (!range.key) continue;
        VE_ASSERT_EQ(list->child(0)->get("key").toString(), range.key);
        const int index = range.offset < 0 ? range.offset + 1000 : range.offset;
        VE_ASSERT(parent->find(range.key) == parent->child(index));
    }
}

VE_TEST(data_dispatch_read_options_do_not_create_missing_paths) {
    Data root;
    service::Session session(&root, &root);
    for (const char* op : {"meta", "children", "export"}) {
        Pipeline pipe;
        pipe.contextData()->set("op", op);
        pipe.contextData()->at("params")->set("path", "missing/#5");
        pipe.contextData()->at("params")->set("format", "xml");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(), service::ERR_NOT_FOUND);
        VE_ASSERT_EQ(root.count(), 0);
    }
}

VE_TEST(data_dispatch_batch) {
    Data root("root");
    root.set("one", 1);
    root.set("two", 2);
    service::Session session(&root, &root);

    Pipeline pipe;
    Data* batch = pipe.contextData()->at("batch");

    Data* item1 = batch->append();
    item1->set("op", "get");
    item1->at("params")->set("path", "one");

    Data* item2 = batch->append();
    item2->set("op", "get");
    item2->at("params")->set("path", "two");

    runEnvelope(&session, pipe);
    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    Data* data = pipe.contextData()->find("data");
    VE_ASSERT(data != nullptr);
    VE_ASSERT_EQ(data->count(), 2);
    VE_ASSERT_EQ(data->child(0)->get("value").toInt(), 1);
    VE_ASSERT_EQ(data->child(1)->get("value").toInt(), 2);
}

VE_TEST(data_dispatch_subscribe_unsupported_without_send) {
    Data root("root");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "subscribe");
    pipe.contextData()->at("params")->set("path", "a");
    runEnvelope(&session, pipe);
    VE_ASSERT(pipe.contextData()->get("code").toInt(0) < 0);
}

VE_TEST(data_dispatch_export_full) {
    Data root("root");
    root.set("a/x", 1);
    root.set("a/y", 2);
    root.set("a/deep/z", 3);
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "export");
    pipe.contextData()->at("params")->set("path", "a");
    runEnvelope(&session, pipe);
    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    Data* tree = pipe.contextData()->find("data/tree");
    VE_ASSERT(tree != nullptr);
    VE_ASSERT_EQ(tree->get("x").toInt(), 1);
    VE_ASSERT_EQ(tree->get("y").toInt(), 2);
    VE_ASSERT_EQ(tree->get("deep/z").toInt(), 3);
}

VE_TEST(data_dispatch_export_depth) {
    Data root("root");
    root.set("a/x", 1);
    root.set("a/deep/z", 3);
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "export");
    pipe.contextData()->at("params")->set("path", "a");
    pipe.contextData()->at("params")->set("depth", int64_t(1));
    runEnvelope(&session, pipe);
    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    Data* tree = pipe.contextData()->find("data/tree");
    VE_ASSERT(tree != nullptr);
    VE_ASSERT_EQ(tree->get("x").toInt(), 1);
    // depth=1: "deep" child exists but "deep/z" not exported
    VE_ASSERT(tree->find("deep") != nullptr);
    VE_ASSERT(tree->find("deep/z") == nullptr);
}

VE_TEST(data_dispatch_export_native_text) {
    Data root;
    Data* doc = root.append("doc");
    doc->append("item")->set("first");
    doc->child(0)->append("nested")->set(42);
    service::Session session(&root, &root);
    Pipeline pipe;
    pipe.contextData()->set("op", "export");
    Data* params = pipe.contextData()->at("params");
    params->set("path", "doc");
    params->set("format", "xml");
    params->set("depth", 1);
    runEnvelope(&session, pipe);
    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(), 0);
    VE_ASSERT_EQ(pipe.contextData()->get("data/format").toString(), "xml");
    const std::string text = pipe.contextData()->get("data/text").toString();
    VE_ASSERT(text.find("<item>first</item>") != std::string::npos);
    VE_ASSERT(text.find("nested") == std::string::npos);
    VE_ASSERT(pipe.contextData()->find("data/tree") == nullptr);
}

VE_TEST(data_dispatch_export_unknown_and_binary_text_format) {
    Data root;
    service::Session session(&root, &root);
    for (const char* format : {"missing", "bin"}) {
        Pipeline pipe;
        pipe.contextData()->set("op", "export");
        pipe.contextData()->at("params")->set("format", format);
        runEnvelope(&session, pipe);
        VE_ASSERT(pipe.contextData()->get("code").toInt() < 0);
    }
}

VE_TEST(data_dispatch_import) {
    Data root("root");
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "import");
    pipe.contextData()->at("params")->set("path", "b");
    pipe.contextData()->at("params")->at("tree")->set("x", 10);
    pipe.contextData()->at("params")->at("tree")->set("y", 20);
    runEnvelope(&session, pipe);
    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    VE_ASSERT_EQ(root.get("b/x").toInt(), 10);
    VE_ASSERT_EQ(root.get("b/y").toInt(), 20);
}

VE_TEST(data_dispatch_import_flags) {
    for (int flags = 0; flags < 16; ++flags) {
        Data root("root");
        root.set("b/existing", 1);
        root.set("b/stale", 2);
        Data* target = root.find("b");
        target->set(7);
        int changes = 0;
        target->onChanged(&root, [&] { ++changes; });
        service::Session session(&root, &root);

        Pipeline pipe;
        pipe.contextData()->set("op", "import");
        Data* params = pipe.contextData()->at("params");
        params->set("path", "b");
        params->set("flags", flags);
        params->set("insert", !(flags & Data::COPY_INSERT));
        params->set("replace", !(flags & Data::COPY_REPLACE));
        params->set("remove", !(flags & Data::COPY_REMOVE));
        params->set("update", !(flags & Data::COPY_UPDATE));
        Data* tree = params->at("tree");
        tree->set(7);
        tree->set("existing", 10);
        tree->set("added", 20);
        runEnvelope(&session, pipe);

        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
        VE_ASSERT_EQ(root.get("b/existing").toInt(), (flags & Data::COPY_REPLACE) ? 10 : 1);
        VE_ASSERT_EQ(root.find("b/added") != nullptr, (flags & Data::COPY_INSERT) != 0);
        VE_ASSERT_EQ(root.find("b/stale") == nullptr, (flags & Data::COPY_REMOVE) != 0);
        VE_ASSERT_EQ(changes, (flags & Data::COPY_REPLACE) && !(flags & Data::COPY_UPDATE) ? 1 : 0);
    }
}

VE_TEST(data_dispatch_import_boolean_options) {
    Data root("root");
    root.set("b/existing", 1);
    root.set("b/stale", 2);
    service::Session session(&root, &root);

    Pipeline pipe;
    pipe.contextData()->set("op", "import");
    Data* params = pipe.contextData()->at("params");
    params->set("path", "b");
    params->set("insert", false);
    params->set("replace", false);
    params->set("remove", true);
    params->set("update", true);
    params->at("tree")->set("existing", 10);
    params->at("tree")->set("added", 20);
    runEnvelope(&session, pipe);

    VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    VE_ASSERT_EQ(root.get("b/existing").toInt(), 1);
    VE_ASSERT(root.find("b/added") == nullptr);
    VE_ASSERT(root.find("b/stale") == nullptr);
}

VE_TEST(data_dispatch_watch_with_session_pushes) {
    Data root("root");
    root.set("watch/me", 1);

    std::string lastPush;
    service::Session session(&root, &root, [&](std::string msg) {
        lastPush = std::move(msg);
    });

    // subscribe
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    }

    // trigger change
    root.find("watch/me")->set(7);
    VE_ASSERT(!lastPush.empty());

    // verify event JSON contains the data
    Data event;
    schema::toData<schema::JsonS>(&event, lastPush);
    VE_ASSERT_EQ(event.get("event").toString(), std::string("data.changed"));
    VE_ASSERT_EQ(event.find("data")->getInt(), 7);

    // unsubscribe
    lastPush.clear();
    {
        Pipeline pipe;
        pipe.contextData()->set("op", "unsubscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    }

    root.find("watch/me")->set(9);
    VE_ASSERT(lastPush.empty());
}

VE_TEST(data_subscribe_uses_signal_value_for_shallow_or_leaf) {
    for (int depth : {-1, 0, 1}) {
        for (bool has_children : {false, true}) {
            for (bool once : {false, true}) {
                Data root("root");
                Data* target = root.at("watched");
                if (has_children) target->set("child", 42);

                // Change the live value before the subscriber receives this set's payload.
                target->onChanged(&root, [target]() {
                    target->silent(true);
                    target->set("later");
                    target->silent(false);
                });

                std::vector<std::string> pushes;
                service::Session session(&root, &root, [&](std::string msg) {
                    pushes.push_back(std::move(msg));
                });
                Pipeline pipe;
                pipe.contextData()->set("op", "subscribe");
                Data* params = pipe.contextData()->at("params");
                params->set("path", "watched");
                params->set("depth", depth);
                params->set("once", once);
                runEnvelope(&session, pipe);
                VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);

                target->set("snapshot");
                VE_ASSERT_EQ(target->getString(), std::string("later"));
                VE_ASSERT_EQ(pushes.size(), size_t(1));
                Data event;
                schema::toData<schema::JsonS>(&event, pushes.at(0));
                VE_ASSERT_EQ(event.get("event").toString(), std::string("data.changed"));
                VE_ASSERT_EQ(event.get("path").toString(), std::string("watched"));
                Data* data = event.find("data");
                VE_ASSERT(data != nullptr);
                if (!data) continue;
                const bool value_only = depth == 0 || !has_children;
                VE_ASSERT_EQ(data->getString(), std::string(value_only ? "snapshot" : "later"));
                VE_ASSERT_EQ(data->count(), value_only ? 0 : 1);
                if (!value_only) VE_ASSERT_EQ(data->get("child").toInt(), 42);

                target->set("next");
                VE_ASSERT_EQ(pushes.size(), once ? size_t(1) : size_t(2));
            }
        }
    }
}

VE_TEST(data_subscribe_preserves_signal_value_types) {
    for (const Var& value : {Var{}, Var(Var::ListV{1, "item"}),
                             Var(Var::DictV{{"key", "value"}})}) {
        Data root("root");
        Data* target = root.at("watched");
        target->set("initial");
        target->onChanged(&root, [target]() {
            target->silent(true);
            target->set("later");
            target->silent(false);
        });
        std::string push;
        service::Session session(&root, &root, [&](std::string msg) {
            push = std::move(msg);
        });
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watched");
        runEnvelope(&session, pipe);

        target->set(value);
        Var event = impl::json::parse(push);
        VE_ASSERT(event.isDict());
        VE_ASSERT(event.toDict().has("data"));
        VE_ASSERT(event.toDict()["data"] == value);
    }
}

VE_TEST(data_subscribe_manual_trigger_keeps_current_value) {
    Data root("root");
    root.set("watched", 42);
    Var new_v, old_v;
    root.find("watched")->onChanged(&root, [&](const Var& nv, const Var& ov) {
        new_v = nv;
        old_v = ov;
    });
    std::string push;
    service::Session session(&root, &root, [&](std::string msg) {
        push = std::move(msg);
    });
    Pipeline subscribe;
    subscribe.contextData()->set("op", "subscribe");
    subscribe.contextData()->at("params")->set("path", "watched");
    runEnvelope(&session, subscribe);

    Pipeline trigger;
    trigger.contextData()->set("op", "trigger");
    trigger.contextData()->at("params")->set("path", "watched");
    runEnvelope(&session, trigger);
    VE_ASSERT_EQ(trigger.contextData()->get("code").toInt(-1), 0);
    Data event;
    schema::toData<schema::JsonS>(&event, push);
    VE_ASSERT_EQ(event.get("data").toInt(), 42);
    VE_ASSERT_EQ(new_v.toInt(), 42);
    VE_ASSERT_EQ(old_v.toInt(), 42);
}

VE_TEST(data_session_disconnect_isolated_from_subscriber) {
    Data root("root");
    root.set("watch/me", 1);

    std::string subscriberPush;
    service::Session subscriber(&root, &root, [&](std::string msg) {
        subscriberPush = std::move(msg);
    });

    {
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        runEnvelope(&subscriber, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    }

    std::string disconnectedPush;
    {
        service::Session disconnectedClient(&root, &root, [&](std::string msg) {
            disconnectedPush = std::move(msg);
        });
        Pipeline pipe;
        pipe.contextData()->set("op", "subscribe");
        pipe.contextData()->at("params")->set("path", "watch/me");
        runEnvelope(&disconnectedClient, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
    }

    root.find("watch/me")->set(7);
    VE_ASSERT(!subscriberPush.empty());
    VE_ASSERT(disconnectedPush.empty());

    Data event;
    schema::toData<schema::JsonS>(&event, subscriberPush);
    VE_ASSERT_EQ(event.get("event").toString(), std::string("data.changed"));
    VE_ASSERT_EQ(event.find("data")->getInt(), 7);
}

VE_TEST(data_protocol_reorder_op) {
    Data root("root");
    Data* lst = root.at("list");
    lst->append("a")->set(1);
    lst->append("a")->set(2);
    lst->append("b")->set(3);
    lst->append("c")->set(4);

    int added = 0, removed = 0, reordered = 0;
    lst->connect<Data::DATA_ADDED>(lst, [&](const std::string&, int) { ++added; });
    lst->connect<Data::DATA_REMOVED>(lst, [&](const std::string&, int) { ++removed; });
    lst->onReordered(lst, [&]() { ++reordered; });

    service::Session session(&root, &root);

    // 1. Reorder by keys array (including duplicate keys a#1, a#0)
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","order":["a#1","a#0","b","c"]}})");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
        VE_ASSERT_EQ(pipe.contextData()->get("data/path").toString(), std::string("list"));
        VE_ASSERT(pipe.contextData()->get("data/changed").toBool(false));
        VE_ASSERT_EQ(lst->get("a#0").toInt(), 2);
        VE_ASSERT_EQ(lst->get("a#1").toInt(), 1);
        VE_ASSERT_EQ(added, 0);
        VE_ASSERT_EQ(removed, 0);
        VE_ASSERT_EQ(reordered, 1);
    }

    // 2. Reorder by from/to with negative index
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","from":0,"to":-1}})");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
        VE_ASSERT(pipe.contextData()->get("data/changed").toBool(false));
        VE_ASSERT(lst->ls() == Strings({"a#0", "b", "c", "a#1"}));
        VE_ASSERT_EQ(lst->get("a#1").toInt(), 2);
        VE_ASSERT_EQ(reordered, 2);
    }

    // 3. No-op returns code 0, changed: false, no signal
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","from":1,"to":1}})");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(-1), 0);
        VE_ASSERT(!pipe.contextData()->get("data/changed").toBool(true));
        VE_ASSERT_EQ(reordered, 2);
    }

    // 4. Error cases: out of bounds, missing params, not found
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"list","from":0,"to":99}})");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(0), service::ERR_INVALID);
    }
    {
        Pipeline pipe;
        schema::JsonS::toData(pipe.contextData(),
            R"({"op":"reorder","params":{"path":"nope","from":0,"to":1}})");
        runEnvelope(&session, pipe);
        VE_ASSERT_EQ(pipe.contextData()->get("code").toInt(0), service::ERR_NOT_FOUND);
    }
}
