// Real transports exercise connection isolation, ordering and command affinity.
#include <ve/entry.h>
#include <ve/core/command.h>
#include <ve/core/pipeline.h>
#include <ve/core/schema.h>
#include <ve/service/bin_service.h>
#include <ve/service/node_service.h>
#include <asio2/asio2.hpp>

#include "../../src/service/node_server_util.h"
#include "../../src/service/terminal_session.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace ve;
using namespace std::chrono_literals;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    bool open = true;
    int started = 0;
    int finished = 0;
    std::set<Loop*> loops;

    void reset()
    {
        std::lock_guard<std::mutex> lock(mutex);
        open = false;
        started = 0;
        finished = 0;
        loops.clear();
    }

    void release()
    {
        std::lock_guard<std::mutex> lock(mutex);
        open = true;
        changed.notify_all();
    }

    void enter()
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++started;
        loops.insert(loop::current());
        changed.notify_all();
        changed.wait(lock, [this] { return open; });
        ++finished;
        changed.notify_all();
    }

    void waitStarted(int count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(changed.wait_for(lock, 3s, [=] { return started >= count; }),
                "commands did not start on independent execution loops");
        require(loops.size() >= static_cast<std::size_t>(count),
                "foreground connections shared an execution loop");
    }

    void waitFinished(int count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(changed.wait_for(lock, 3s, [=] { return finished >= count; }),
                "commands did not finish");
    }
};

struct ReleaseGate {
    Gate& gate;
    ~ReleaseGate() { gate.release(); }
};

enum class Wire { Json, Binary, Repl };

template<typename Client, Wire Format = Wire::Json>
class Peer
{
    Client _client;
    std::mutex _mutex;
    std::condition_variable _changed;
    std::string _received;
    Bytes _frames;

    void receive(std::string_view data)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if constexpr (Format == Wire::Binary) {
            _frames.insert(_frames.end(), data.begin(), data.end());
            uint8_t flag;
            Var value;
            while (service::bin::tryPopFrame(_frames, flag, value)) {
                Node node;
                schema::toNode<schema::VarS>(&node, value);
                _received += schema::fromNode<schema::JsonS>(&node, schema::JsonS::compact()) + "\n";
            }
        } else {
            _received.append(data);
        }
        _changed.notify_all();
    }

public:
    explicit Peer(uint16_t port)
    {
        _client.set_connect_timeout(2s);
        _client.set_disconnect_timeout(200ms);
        if constexpr (std::is_same_v<Client, asio2::http_client>) {
            _client.bind_recv([this](http::web_request&, http::web_response& response) {
                receive(response.body().text());
            });
        } else {
            _client.bind_recv([this](std::string_view data) { receive(data); });
        }
        require(_client.start("127.0.0.1", port), "client failed to connect");
    }

    ~Peer() { _client.stop(); }

    void send(const std::string& json)
    {
        if constexpr (std::is_same_v<Client, asio2::http_client>) {
            http::web_request request;
            request.method(http::verb::post);
            request.target("/ve");
            request.set(http::field::host, "localhost");
            request.keep_alive(true);
            request.body() = json;
            request.prepare_payload();
            _client.async_send(std::move(request));
        } else if constexpr (Format == Wire::Binary) {
            Node node;
            schema::toNode<schema::JsonS>(&node, json);
            auto frame = service::bin::encodeFrame(service::bin::FLAG_REQUEST,
                                                   schema::fromNode<schema::VarS>(&node));
            _client.async_send(std::string(frame.begin(), frame.end()));
        } else if constexpr (Format == Wire::Repl) {
            Node node;
            schema::toNode<schema::JsonS>(&node, json);
            auto command = node.get("cmd").toString();
            if (command.empty()) command = "get /probe";
            if (node.get("async").toBool(false)) command = "async " + command;
            _client.async_send(command + "\n");
        } else {
            _client.async_send(json + "\n");
        }
    }

    void expect(const std::string& text)
    {
        std::unique_lock<std::mutex> lock(_mutex);
        if (!_changed.wait_for(lock, 2s, [&] { return _received.find(text) != std::string::npos; }))
            throw std::runtime_error("missing response '" + text + "': " + _received);
        _received.erase(0, _received.find(text) + text.size());
    }

    std::string received()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _received;
    }

    template<typename T = Client>
    std::enable_if_t<std::is_same_v<T, asio2::http_client>> request(
        const std::string& target, const std::string& body = "{}", http::verb method = http::verb::post)
    {
        http::web_request request;
        request.method(method);
        request.target(target);
        request.set(http::field::host, "localhost");
        request.keep_alive(true);
        request.body() = body;
        request.prepare_payload();
        _client.async_send(std::move(request));
    }
};

const std::string slow = R"({"cmd":"_test.service.slow","id":1})";
const std::string get = R"({"op":"get","params":{"path":"probe"},"id":2})";
const std::string background = R"({"cmd":"_test.service.bound","async":true,"id":3})";

void checkAsyncBatchShutdown(bool push_result)
{
    Gate registration;
    Gate execution;
    registration.reset();
    execution.reset();
    AsioLoop worker("test.shutdown.worker");
    worker.start();
    Node root;
    service::ConnectionLoops<service::NodeConnection> connections("test.shutdown.connection");
    auto state = std::make_shared<service::NodeConnection>();
    state->session = std::make_shared<service::Session>(&root, &root);
    require(connections.add(1, state), "connection loop failed to start");
    std::weak_ptr<service::NodeConnection> weak_state = state;
    std::atomic<int> completed{0};
    std::atomic<int> replies{0};
    std::atomic<bool> wrong_loop{false};
    const std::string prefix = push_result ? "_test.shutdown.reply" : "_test.shutdown.http";
    auto bound = command::reg(prefix + ".bound", [&](Node*, Node*, Node*) {
        execution.enter();
        return Result::ok();
    });
    bound->set("loop", Var::ptr(static_cast<Loop*>(&worker)));
    command::reg(prefix + ".default", [&](Node* ctx, Node*, Node*) {
        if (loop::current() != state->loop.get()
            || ctx->get("_session").as<service::Session*>() != state->session.get()) wrong_loop = true;
        ++completed;
        return Result::ok();
    });
    // Keep the public handle alive after completion; it must not delay shutdown.
    Pipeline pipe;
    pipe.contextNode()->set("async", true);
    auto batch = pipe.contextNode()->at("batch");
    batch->append()->set("cmd", prefix + ".bound");
    batch->append()->set("cmd", prefix + ".default");
    ReleaseGate release_registration{registration};
    ReleaseGate release_execution{execution};
    state->loop->post([&] {
        // Disconnect while the current request has not registered its async work.
        registration.enter();
        service::executeNodeRequest(pipe, state->session, [&](const Node&) { ++replies; }, push_result);
    });
    registration.waitStarted(1);
    connections.remove(1);
    registration.release();
    execution.waitStarted(1);
    auto responsive = std::make_shared<std::promise<void>>();
    auto response = responsive->get_future();
    state->loop->post([responsive] { responsive->set_value(); });
    require(response.wait_for(3s) == std::future_status::ready,
            "connection loop stopped before the async batch finished");
    execution.release();
    connections.stop(true);
    worker.stop();
    bound->remove("loop");
    state.reset();
    require(completed.load() == 1, "remaining batch command did not finish");
    require(replies.load() == (push_result ? 2 : 1), "async reply count changed");
    require(!wrong_loop.load(), "remaining command lost its connection loop or session");
    require(weak_state.expired(), "connection remained alive after async completion");
    std::cout << "PASS async batch shutdown " << (push_result ? "with reply" : "HTTP acknowledgement") << std::endl;
}

void checkReplAsyncShutdown()
{
    struct ReplConnection : service::ExecutionConnection {
        std::unique_ptr<service::TerminalSession> session;
        void waitAsync() { session->waitAsync(); }
    };
    Gate registration;
    registration.reset();
    Node root;
    service::ConnectionLoops<ReplConnection> connections("test.shutdown.repl");
    auto state = std::make_shared<ReplConnection>();
    state->session = std::make_unique<service::TerminalSession>(&root);
    require(connections.add(1, state), "REPL connection loop failed to start");
    std::weak_ptr<ReplConnection> weak_state = state;
    std::atomic<int> completed{0};
    std::atomic<int> outputs{0};
    command::reg("_test.shutdown.repl", [&](Node*, Node*, Node*) {
        ++completed;
        return Result::ok();
    });
    state->session->setAsyncOutput([&](const std::string&) { ++outputs; });
    ReleaseGate release_registration{registration};
    state->loop->post([&] {
        state->session->execute("async _test.shutdown.repl");
        state->session->execute("a _test.shutdown.repl");
        // Both async commands are queued behind this request handler.
        registration.enter();
    });
    registration.waitStarted(1);
    connections.remove(1);
    registration.release();
    connections.stop(true);
    state.reset();
    require(completed.load() == 2, "queued REPL async commands were discarded");
    require(outputs.load() == 2, "REPL completion callbacks did not finish");
    require(weak_state.expired(), "REPL connection remained alive after completion");
    std::cout << "PASS queued REPL async shutdown" << std::endl;
}

template<typename Client, Wire Format = Wire::Json>
void checkTransport(const char* name, uint16_t port, Gate& gate)
{
    std::cout << "CHECK " << name << std::endl;
    {
        Peer<Client, Format> reader(port);
        if constexpr (Format == Wire::Repl) {
            reader.send(R"({"cmd":"schema xml /read_probe -d 1"})");
        } else {
            reader.send(R"({"op":"children","params":{"path":"read_probe","offset":1,"limit":1}})");
            reader.expect("item#1");
            reader.send(R"({"op":"meta","params":{"path":"read_probe"}})");
            reader.expect("\"count\": 3");
            reader.send(R"({"op":"export","params":{"path":"read_probe","format":"xml","depth":1}})");
        }
        reader.expect("<item>second</item>");
    }
    // Hold enough foreground commands to cover every shared session worker.
    std::vector<std::unique_ptr<Peer<Client, Format>>> busy;
    gate.reset();
    ReleaseGate release{gate};
    for (int i = 0; i < 3; ++i) {
        busy.push_back(std::make_unique<Peer<Client, Format>>(port));
        busy.back()->send(slow);
    }
    gate.waitStarted(3);
    {
        Peer<Client, Format> probe(port);
        probe.send(get);
        probe.expect("424242");
    }
    // Foreground commands on the same connection must remain ordered.
    busy.front()->send(get);
    gate.release();
    busy.front()->expect("finished");
    busy.front()->expect("424242");
    for (std::size_t i = 1; i < busy.size(); ++i) busy[i]->expect("finished");
    busy.clear();

    // A bound command can run asynchronously while this connection continues.
    gate.reset();
    Peer<Client, Format> async_peer(port);
    async_peer.send(background);
    async_peer.expect("accepted");
    gate.waitStarted(1);
    async_peer.send(get);
    async_peer.expect("424242");
    gate.release();
    gate.waitFinished(1);
    if constexpr (!std::is_same_v<Client, asio2::http_client>) async_peer.expect("finished");

    // An unbound async command uses this connection's execution queue.
    gate.reset();
    async_peer.send(R"({"cmd":"_test.service.slow","async":true,"id":4})");
    async_peer.expect("accepted");
    gate.waitStarted(1);
    {
        Peer<Client, Format> probe(port);
        probe.send(get);
        probe.expect("424242");
    }
    gate.release();
    gate.waitFinished(1);
    if constexpr (!std::is_same_v<Client, asio2::http_client>) async_peer.expect("finished");
    async_peer.send(get);
    async_peer.expect("424242");

    // Disconnect cannot join a long-running command on a transport worker.
    gate.reset();
    {
        Peer<Client, Format> retiring(port);
        retiring.send(slow);
        gate.waitStarted(1);
    }
    {
        Peer<Client, Format> probe(port);
        probe.send(get);
        probe.expect("424242");
    }
    gate.release();
    gate.waitFinished(1);
    std::cout << "PASS " << name << std::endl;
}


struct Collector
{
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Var> values;
    std::vector<Loop*> loops;

    Object::ActionT fn()
    {
        return [this](const Var& value) {
            std::lock_guard<std::mutex> lock(mutex);
            values.push_back(value);
            loops.push_back(loop::current());
            changed.notify_all();
        };
    }

    Var wait(std::size_t count = 1)
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(changed.wait_for(lock, 2s, [&] { return values.size() >= count; }), "reply was not delivered");
        return values[count - 1];
    }
};

enum : Object::SignalT { REPLIED = 1, CHANGED = 2 };
using Sink = service::BinTcpClient::Sink;

void checkBinClientEnvelopes()
{
    using Dict = Var::DictV;
    auto expect = [](const Var& reply, Dict envelope) {
        if (reply.toDict().has("id") || reply.toDict()["data"] != Var(envelope))
            throw std::runtime_error("wrong client request: " + reply.toString());
    };

    std::promise<void> bothReceived;
    auto received = bothReceived.get_future();
    int held = 0;
    Bytes buffer;
    asio2::tcp_server echo;
    echo.bind_recv([&](auto& peer, std::string_view chunk) {
        buffer.insert(buffer.end(), chunk.begin(), chunk.end());
        uint8_t flag;
        Var request;
        while (service::bin::tryPopFrame(buffer, flag, request)) {
            if (flag != service::bin::FLAG_REQUEST) continue;
            auto& fields = request.toDict();
            if (fields.has("op") && fields["op"].toString() == "hold") {
                if (++held == 2) bothReceived.set_value();
                continue;
            }
            Dict reply{{"id", fields["id"]}, {"code", 0}};
            fields.erase("id");
            reply["data"] = std::move(request);
            peer->async_send(service::bin::encodeFrame(service::bin::FLAG_RESPONSE, std::move(reply)));
        }
    });
    require(echo.start("127.0.0.1", 0), "binary echo server failed to start");
    AsioLoop replyLoop("test.bin.reply");
    replyLoop.start();
    Collector posted, triggered, direct;
    Object receiver;
    receiver.connect<REPLIED>(&receiver, triggered.fn());
    service::BinTcpClient client;
    require(client.connect("127.0.0.1", echo.listen_port()), "binary echo client failed to connect");

    const Dict path{{"path", "x"}};
    const Dict empty;
    expect(client.get(), {{"op", "get"}, {"params", empty}});
    expect(client.get({}), {{"op", "get"}, {"params", empty}});
    expect(client.get("x"), {{"op", "get"}, {"params", path}});
    expect(client.get({{"path", "x"}}), {{"op", "get"}, {"params", path}});
    expect(client.get(Var("x")), {{"op", "get"}, {"params", "x"}});
    const std::initializer_list<Dict::KV> fields{{"path", "x"}};
    expect(client.command("echo", fields), {{"cmd", "echo"}, {"params", path}});
    const std::initializer_list<Var> args{20, 22};
    expect(client.command("add", args), {{"cmd", "add"}, {"params", Var::ListV{20, 22}}});
    expect(client.set("x", 0), {{"op", "set"}, {"params", Dict{{"path", "x"}, {"value", 0}}}});
    expect(client.set("x", Var{}), {{"op", "set"}, {"params", Dict{{"path", "x"}, {"value", Var{}}}}});
    expect(client.meta("x"), {{"op", "meta"}, {"params", path}});
    expect(client.children("x", 0, -1, false, true), {{"op", "children"}, {"params",
           Dict{{"path", "x"}, {"offset", 0}, {"limit", -1}, {"value", false}, {"meta", true}}}});
    expect(client.erase("x"), {{"op", "erase"}, {"params", path}});
    expect(client.trigger("x"), {{"op", "trigger"}, {"params", path}});
    expect(client.subscribe("x", {nullptr, direct.fn()}, 0, false, true), {{"op", "subscribe"}, {"params",
           Dict{{"path", "x"}, {"depth", 0}, {"once", false}, {"immediate", true}}}});
    expect(client.unsubscribe("x"), {{"op", "unsubscribe"}, {"params", path}});
    expect(client.commands(), {{"op", "commands"}, {"params", empty}});
    expect(client.describe("search"), {{"op", "describe"}, {"params", Dict{{"name", "search"}}}});
    expect(client.export_("x", 0, "json"), {{"op", "export"}, {"params",
           Dict{{"path", "x"}, {"depth", 0}, {"format", "json"}}}});

    Node params;
    params.set("path", "x");
    params.set("indent", 0);
    Var data = schema::VarS::fromNode(&params);
    expect(client.export_(&params), {{"op", "export"}, {"params", data}});
    expect(client.import_("x", &params, 0, false, true, false, true), {{"op", "import"}, {"params",
           Dict{{"path", "x"}, {"tree", data}, {"flags", 0}, {"insert", false}, {"replace", true},
                {"remove", false}, {"update", true}}}});
    expect(client.set("x", &params), {{"op", "set"}, {"params", Dict{{"path", "x"}, {"value", data}}}});
    expect(client.command("search", &params), {{"cmd", "search"}, {"params", data}});
    expect(client.command("ping"), {{"cmd", "ping"}, {"params", empty}});
    Var::ListV items{Dict{{"op", "get"}, {"params", path}}};
    expect(client.batch(items), {{"batch", items}});

    expect(client.run(2000).get("x"), {{"op", "get"}, {"params", path}});
    client.call({&replyLoop, posted.fn()}).get("x");
    expect(posted.wait(), {{"op", "get"}, {"params", path}});
    require(posted.loops[0] == &replyLoop, "loop reply ran outside its loop");
    client.call(Sink::emit<REPLIED>(&receiver)).command("search", &params);
    expect(triggered.wait(), {{"cmd", "search"}, {"params", data}});

    client.call(Dict{{"op", "get"}}, {nullptr, [&](const Var&) {
        direct.fn()(client.get("x"));
    }});
    require(direct.wait().toDict()["message"].toString() == "synchronous call on the socket thread",
            "synchronous call on the socket thread did not fail");

    client.call({&replyLoop, posted.fn()}).op("hold");
    client.call({&replyLoop, posted.fn()}).op("hold");
    require(received.wait_for(2s) == std::future_status::ready, "peer did not receive both requests");
    echo.stop();
    const Var closed = Dict{{"code", int(Result::FAILED)}, {"message", "connection closed by peer"}};
    posted.wait(3);
    require(posted.values[1] == closed && posted.values[2] == closed, "peer close did not complete pending requests");
    replyLoop.stop();
}

void checkBinTcpClient(uint16_t port, Gate& gate)
{
    checkBinClientEnvelopes();
    AsioLoop callbackLoop("test.bin.notify");
    callbackLoop.start();
    Collector replies, notified, ordered, slots;
    Object receiver;
    receiver.connect<CHANGED>(&receiver, notified.fn());
    service::BinTcpClient client;
    const Var disconnected = Var::DictV{{"code", int(Result::FAILED)}, {"message", "not connected"}};
    require(client.get("probe") == disconnected, "disconnected client did not return a local error");
    require(client.connect("127.0.0.1", port), "BinTcpClient failed to connect");

    require(client.get("probe").toDict()["data"].toDict()["value"].toInt() == 424242, "wrong get result");
    require(client.run(2000).get("probe").toDict()["data"].toDict()["value"].toInt() == 424242,
            "wrong run(timeoutMs).get result");
    {
        Node params;
        params.set("pattern", "item");
        params.set("root", "read_probe");
        params.set("top", 1);
        client.call({&callbackLoop, replies.fn()}).command("search", &params);
    }
    require(replies.wait().toDict()["data"].toDict()["count"].toInt() == 1, "wrong search result");
    command::reg("_test.bin.add", [](int a, int b) { return a + b; });
    require(client.command("_test.bin.add", Var::ListV{20, 22}).toDict()["data"].toInt() == 42,
            "wrong positional command result");
    require(client.op("_test.bin.add").toDict()["code"].toInt() == service::ERR_NOT_FOUND,
            "missing remote error reply");

    // A loop sink can run back synchronously; a receiver sink replaces it for the same path.
    require(client.subscribe("/probe", {&callbackLoop, [&](const Var& value) {
        slots.fn()(Var::ListV{value, client.get("probe").toDict()["data"].toDict()["value"]});
    }}, 0, false, true).toDict()["data"].toInt() == 424242, "missing immediate subscription result");
    client.trigger("probe");
    require(slots.wait() == Var(Var::ListV{424242, 424242}) && slots.loops[0] == &callbackLoop,
            "notification failed to run get on its loop");
    require(client.subscribe("probe", Sink::emit<CHANGED>(&receiver), 0).toDict()["code"].toInt() == 0, "resubscribe failed");
    client.trigger("probe");
    require(notified.wait() == Var(424242), "receiver sink missed the notification");
    require(client.unsubscribe("probe").toDict()["code"].toInt() == 0, "unsubscribe failed");

    client.set("bin_notify", 0);
    client.subscribe("bin_notify", {nullptr, ordered.fn()}, 0);
    for (int i = 1; i <= 3; ++i) client.set("bin_notify", i);
    ordered.wait(3);
    require(ordered.values == std::vector<Var>{1, 2, 3}, "notifications arrived out of order");
    client.unsubscribe("bin_notify");

    ReleaseGate release{gate};
    const Var slowRequest = Var::DictV{{"cmd", "_test.service.bound"}, {"async", true}};
    gate.reset();
    client.call(slowRequest, {&callbackLoop, replies.fn()}, 2000);
    gate.waitStarted(1);
    require(client.get("probe").toDict()["data"].toDict()["value"].toInt() == 424242,
            "second request was blocked by the first");
    require(replies.values.size() == 1, "acknowledgement completed the request");
    gate.release();
    require(replies.wait(2).toDict()["data"].toDict()["finished"].toBool(), "missing final result");

    const auto error = [](const char* message) {
        return Var(Var::DictV{{"code", int(Result::FAILED)}, {"message", message}});
    };
    gate.reset();
    client.call(slowRequest, {&callbackLoop, replies.fn()}, 50);
    gate.waitStarted(1);
    require(replies.wait(3) == error("request timed out"), "request did not time out");
    gate.release();
    gate.waitFinished(1);

    gate.reset();
    require(client.run(50).command("_test.service.bound") == error("request timed out"),
            "blocking run(timeoutMs) did not time out");
    gate.release();
    gate.waitFinished(1);

    // Blocking run() on a single-threaded AsioLoop must NOT pump queued tasks (preserves seriality).
    {
        AsioLoop serialLoop("test.bin.serial");
        serialLoop.start();
        std::mutex orderMtx;
        std::vector<std::string> order;
        std::promise<void> allDone;
        auto allDoneFuture = allDone.get_future();
        auto record = [&](std::string tag) {
            std::lock_guard<std::mutex> lock(orderMtx);
            order.push_back(std::move(tag));
        };
        std::atomic<bool> runOk{false};
        gate.reset();
        serialLoop.post([&] {
            record("task1:begin");
            serialLoop.post([&] {
                record("task2");
                allDone.set_value();
            });
            Var r = client.run(slowRequest, 2000);
            runOk.store(r.toDict()["data"].toDict()["finished"].toBool());
            record("task1:end");
        });
        gate.waitStarted(1);
        std::this_thread::sleep_for(30ms);
        {
            std::lock_guard<std::mutex> lock(orderMtx);
            require(order == std::vector<std::string>{"task1:begin"},
                    "blocking run() re-entered queued task on calling loop");
        }
        gate.release();
        require(allDoneFuture.wait_for(2s) == std::future_status::ready, "queued task did not run after run()");
        require(runOk.load(), "serial run failed");
        require(order == std::vector<std::string>{"task1:begin", "task1:end", "task2"},
                "serial loop execution order violated");
        serialLoop.stop();
    }

    gate.reset();
    client.call(slowRequest, {&callbackLoop, replies.fn()});
    gate.waitStarted(1);
    client.disconnect();
    require(replies.wait(4) == error("client disconnected"), "disconnect stranded a pending request");
    gate.release();
    gate.waitFinished(1);
    require(client.connect("127.0.0.1", port), "reconnect failed");
    require(client.run(slowRequest, 2000).toDict()["data"].toDict()["finished"].toBool(),
            "synchronous run returned the acknowledgement");
    callbackLoop.stop();
    std::cout << "PASS BinTcpClient envelopes, multiplexing, timeouts and sinks" << std::endl;
}

void checkStatic(uint16_t port, Gate& gate)
{
    std::cout << "CHECK static proxy" << std::endl;
    std::vector<std::unique_ptr<Peer<asio2::http_client>>> busy;
    gate.reset();
    ReleaseGate release{gate};
    for (int i = 0; i < 3; ++i) {
        busy.push_back(std::make_unique<Peer<asio2::http_client>>(port));
        busy.back()->request("/proxy");
    }
    try {
        gate.waitStarted(3);
    } catch (...) {
        for (auto& peer : busy) std::cerr << "proxy response: " << peer->received() << std::endl;
        throw;
    }
    Peer<asio2::http_client> probe(port);
    probe.request("/probe.txt");
    probe.expect("static-probe-424242");
    gate.release();
    for (auto& peer : busy) peer->expect("finished");
    std::cout << "PASS static proxy" << std::endl;
}

void checkHttpRoutes(uint16_t port, Gate& gate)
{
    std::cout << "CHECK HTTP routes" << std::endl;
    gate.reset();
    ReleaseGate release{gate};
    Peer<asio2::http_client> peer(port);
    peer.request("/cmd/_test.service.bound?async=1", R"({"name":"abc","value":123})");
    peer.expect("accepted");
    gate.waitStarted(1);
    peer.request("/at/probe", "", http::verb::get);
    peer.expect("424242");
    gate.release();
    gate.waitFinished(1);
    std::cout << "PASS HTTP routes" << std::endl;
}

uint16_t unusedPort()
{
    asio::io_context io;
    asio::ip::tcp::acceptor socket(io, {asio::ip::tcp::v4(), 0});
    return socket.local_endpoint().port();
}

uint16_t unusedUdpPort()
{
    asio::io_context io;
    asio::ip::udp::socket socket(io, {asio::ip::udp::v4(), 0});
    return socket.local_endpoint().port();
}

void checkUdpAndTransportOptions(uint16_t tcp_port, uint16_t udp_port,
                                 std::unique_ptr<service::NodeUdpServer>& oneway_holder)
{
    std::cout << "CHECK UDP large first datagram, reply suppression, TCP_NODELAY" << std::endl;

    // 1. Fresh NodeUdpServer must accept >1024B payload on its very first datagram.
    {
        Peer<asio2::udp_client> udp_peer(udp_port);
        const std::string big(1700, 'x');
        udp_peer.send(R"({"op":"set","id":100,"reply":true,"params":{"path":"udp_large_first","value":")" + big + R"("}})");
        auto deadline = std::chrono::steady_clock::now() + 2s;
        std::string full_reply;
        while (std::chrono::steady_clock::now() < deadline) {
            full_reply = udp_peer.received();
            if (full_reply.find("\"code\": 0") != std::string::npos) break;
            std::this_thread::sleep_for(5ms);
        }
        require(full_reply.find("\"code\": 0") != std::string::npos,
                "first large UDP datagram failed");
        require(full_reply.find("\"reply\"") == std::string::npos,
                "reply flag leaked into JSON response");
        require(n("udp_large_first")->getString() == big,
                "first large UDP datagram was truncated");
    }

    // 2. Per-request reply:false suppresses foreground and async replies on UDP and TCP.
    auto checkPerRequestNoReply = [](auto& peer, const std::string& tag) {
        const std::string fg_path = "noreply_fg_" + tag;
        const std::string bg_path = "noreply_bg_" + tag;
        peer.send(R"({"op":"set","id":101,"reply":false,"params":{"path":")" + fg_path + R"(","value":12345}})");
        peer.send(R"({"op":"set","id":102,"reply":false,"async":true,"params":{"path":")" + bg_path + R"(","value":54321}})");
        peer.send(R"({"op":"get","id":103,"params":{"path":")" + fg_path + R"("}})");
        peer.expect("12345");
        auto deadline = std::chrono::steady_clock::now() + 2s;
        while (n(bg_path)->getInt() != 54321 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        require(n(bg_path)->getInt() == 54321, "async reply:false request did not execute");
        std::this_thread::sleep_for(50ms);
        const std::string extra = peer.received();
        require(extra.find("101") == std::string::npos
                && extra.find("102") == std::string::npos
                && extra.find("accepted") == std::string::npos,
                "unexpected reply received for reply:false request");
    };
    {
        Peer<asio2::udp_client> udp_peer(udp_port);
        checkPerRequestNoReply(udp_peer, "udp");
        Peer<asio2::tcp_client> tcp_peer(tcp_port);
        checkPerRequestNoReply(tcp_peer, "tcp");
    }

    // 3. Server-level NodeUdpServer config reply:false suppresses all replies (including errors).
    {
        const uint16_t oneway_port = unusedUdpPort();
        Node cfg;
        cfg.set("root", "/");
        cfg.set("port", oneway_port);
        cfg.set("reply", false);
        oneway_holder = std::make_unique<service::NodeUdpServer>(&cfg);
        require(oneway_holder->start(), "one-way NodeUdpServer failed to start");
        {
            Peer<asio2::udp_client> udp_peer(oneway_port);
            udp_peer.send(R"({"op":"set","id":201,"reply":true,"params":{"path":"udp_oneway","value":999}})");
            udp_peer.send(R"({"cmd":"_does_not_exist","id":202})");
            udp_peer.send("{invalid json");
            udp_peer.send(R"({"op":"set","id":203,"async":true,"params":{"path":"udp_oneway_async","value":888}})");
            auto deadline = std::chrono::steady_clock::now() + 2s;
            while ((n("udp_oneway")->getInt() != 999 || n("udp_oneway_async")->getInt() != 888)
                   && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(5ms);
            }
            require(n("udp_oneway")->getInt() == 999, "one-way UDP foreground request did not execute");
            require(n("udp_oneway_async")->getInt() == 888, "one-way UDP async request did not execute");
            std::this_thread::sleep_for(100ms);
            require(udp_peer.received().empty(), "one-way NodeUdpServer emitted an unexpected reply");
        }
        oneway_holder->stop(true);
    }

    // 4. enableTcpNoDelay sets TCP_NODELAY on accepted TCP sessions.
    {
        const uint16_t nodelay_port = unusedPort();
        asio2::tcp_server srv(1);
        std::promise<bool> checked;
        auto future = checked.get_future();
        srv.bind_connect([&checked](auto& socket) {
            service::enableTcpNoDelay(socket);
            checked.set_value(socket->is_no_delay());
        });
        require(srv.start("127.0.0.1", nodelay_port), "TCP_NODELAY probe server failed to start");
        asio2::tcp_client cli;
        require(cli.start("127.0.0.1", nodelay_port), "TCP_NODELAY probe client failed to connect");
        require(future.wait_for(2s) == std::future_status::ready && future.get(),
                "enableTcpNoDelay did not enable TCP_NODELAY");
        cli.stop();
        srv.stop();
    }

    std::cout << "PASS UDP large first datagram, reply suppression, TCP_NODELAY" << std::endl;
}

void checkEntryShutdown()
{
    Gate execution;
    execution.reset();
    ReleaseGate release{execution};
    Loop* original_main = loop::main();
    Loop* main_loop = nullptr;
    bool shutdown_started = false;
    bool late_deinit_dispatched = false;
    bool running_in_destructor = false;
    struct LifecycleProbe : Module {
        Loop*& main;
        bool& dispatched;
        bool& running;
        Gate& execution;
        bool& shutdown;
        LifecycleProbe(Loop*& m, bool& d, bool& r, Gate& e, bool& s)
            : Module("ve.shutdown_test"), main(m), dispatched(d), running(r), execution(e), shutdown(s) {}
        void deinit() override
        {
            shutdown = true;
            main->post([this] {
                dispatched = true;
                execution.release();
                entry::deinit();
                entry::requestQuit(11);
            });
        }
        ~LifecycleProbe() override { running = main->isRunning(); }
    };
    module::factory().reg("ve.shutdown_test", Var::callable([&]() -> Module* {
        return new LifecycleProbe(main_loop, late_deinit_dispatched, running_in_destructor,
                                  execution, shutdown_started);
    }));
    module::factory().node("ve.shutdown_test", '.')->set("priority", 60);

    Node options;
    options.set("config_file", "__ve_service_test_absent.json");
    options.set("log/level", "error");
    options.set("modules/ve/core/config/rescue/enabled", false);
    options.set("modules/ve/client/terminal/stdio/enabled", false);
    options.set("modules/ve/client/terminal/tcp/enabled", false);
    const char* paths[] = {"node/ws", "node/tcp", "node/udp", "bin/tcp", "terminal/repl", "terminal/ai", "static"};
    for (const char* path : paths) options.set("modules/ve/server/" + std::string(path) + "/enable", false);
    const auto port = unusedPort();
    options.set("modules/ve/server/node/http/enable", true);
    options.set("modules/ve/server/node/http/config/port", port);
    options.set("modules/ve/server/node/http/config/max_retry", 0);
    entry::setup(&options);
    entry::init();
    main_loop = loop::main();
    const std::string backend = main_loop->name();
    const auto main_thread = std::this_thread::get_id();
    bool on_main = false;
    bool completed = false;
    command::reg("_test.entry.slow", [&](Node*, Node*, Node*) {
        execution.enter();
        return Result::ok();
    });
    auto bound = command::reg("_test.entry.main", [&](Node*, Node*, Node*) {
        on_main = loop::current() == main_loop && std::this_thread::get_id() == main_thread
            && main_loop->isRunning() && shutdown_started;
        return Result::ok();
    });
    bound->set("loop", Var::ptr(main_loop));
    command::reg("_test.entry.finish", [&](Node*, Node*, Node*) {
        completed = true;
        return Result::ok();
    });
    auto requester = std::async(std::launch::async, [&] {
        try {
            Peer<asio2::http_client> peer(port);
            peer.send(R"({"async":true,"batch":[{"cmd":"_test.entry.slow"},{"cmd":"_test.entry.main"},{"cmd":"_test.entry.finish"}]})");
            peer.expect("accepted");
            execution.waitStarted(1);
            main_loop->quit(7);
        } catch (...) {
            execution.release();
            entry::requestQuit(1);
            throw;
        }
    });
    const int code = entry::run();
    entry::deinit();
    requester.get();
    bound->remove("loop");
    require(code == 7, "nested quit changed the requested exit code");
    require(on_main, "main-loop command lost affinity or did not run during shutdown");
    require(completed, "async batch did not finish before module destruction");
    require(late_deinit_dispatched, "main-loop provider released scheduling during deinit");
    require(running_in_destructor, "main loop stopped before module destruction");
    require(loop::main() == original_main, "main-loop provider did not restore the original main");
    std::cout << "PASS " << backend << " entry shutdown with connection/main/connection async batch" << std::endl;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--entry-shutdown") {
        try {
            checkEntryShutdown();
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << e.what() << std::endl;
            return 1;
        }
    }
    if (argc == 2 && std::string(argv[1]) == "--async-shutdown") {
        try {
            checkAsyncBatchShutdown(true);
            checkAsyncBatchShutdown(false);
            checkReplAsyncShutdown();
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << e.what() << std::endl;
            return 1;
        }
    }

    Gate gate;
    AsioLoop command_loop("test.service.command");
    command_loop.start();
    Node options;
    options.set("config_file", "__ve_service_test_absent.json");
    options.set("log/level", "error");
    options.set("modules/ve/core/config/rescue/enabled", false);
    options.set("modules/ve/client/terminal/stdio/enabled", false);
    options.set("modules/ve/client/terminal/tcp/enabled", false);
    options.set("modules/ve/server/terminal/repl/enable", false);
    const char* paths[] = {"node/http", "node/ws", "node/tcp", "node/udp", "bin/tcp", "terminal/ai"};
    std::vector<uint16_t> ports;
    for (const char* path : paths) {
        ports.push_back(unusedPort());
        auto server = options.at("modules/ve/server/" + std::string(path));
        server->set("enable", true);
        server->set("config/port", ports.back());
        server->set("config/max_retry", 0);
    }
    auto static_port = unusedPort();
    auto static_root = std::filesystem::temp_directory_path()
        / ("ve_service_test_" + std::to_string(static_port));
    std::filesystem::create_directory(static_root);
    std::ofstream(static_root / "probe.txt") << "static-probe-424242";
    auto static_config = options.at("modules/ve/server/static");
    static_config->set("enable", true);
    static_config->set("config/port", static_port);
    static_config->set("config/max_retry", 0);
    auto mount = static_config->at("config/mounts")->append();
    mount->set("prefix", "/");
    mount->set("root", static_root.string());
    auto proxy = mount->at("proxy")->append();
    proxy->set("prefix", "/proxy");
    proxy->set("target", "http://127.0.0.1:" + std::to_string(ports[0]) + "/cmd/_test.service.slow");
    entry::setup(&options);
    entry::init();
    n("probe")->set(424242);
    Node* read_probe = n("read_probe");
    read_probe->append("item")->set("first");
    read_probe->append("item")->set("second");
    read_probe->append()->set("anonymous");
    read_probe->child(0)->append("nested")->set(42);
    std::atomic<bool> wrong_loop{false};
    auto execute = [&](Node* out) {
        gate.enter();
        out->set("finished", true);
        return Result::ok();
    };
    command::reg("_test.service.slow", [&](Node*, Node*, Node* out) {
        if (!loop::current() || loop::current() == &command_loop) wrong_loop = true;
        return execute(out);
    });
    auto bound = command::reg("_test.service.bound", [&](Node*, Node*, Node* out) {
        if (loop::current() != &command_loop) wrong_loop = true;
        return execute(out);
    });
    bound->set("loop", Var::ptr(static_cast<Loop*>(&command_loop)));

    int result = 0;
    std::unique_ptr<service::NodeUdpServer> oneway_udp;
    try {
        checkAsyncBatchShutdown(true);
        checkAsyncBatchShutdown(false);
        checkReplAsyncShutdown();
        checkUdpAndTransportOptions(ports[2], ports[3], oneway_udp);
        checkTransport<asio2::http_client>("HTTP", ports[0], gate);
        checkTransport<asio2::ws_client>("WS", ports[1], gate);
        checkTransport<asio2::tcp_client>("TCP", ports[2], gate);
        checkTransport<asio2::udp_client>("UDP peers", ports[3], gate);
        checkTransport<asio2::tcp_client, Wire::Binary>("Bin TCP", ports[4], gate);
        checkBinTcpClient(ports[4], gate);
        checkTransport<asio2::tcp_client, Wire::Repl>("REPL", ports[5], gate);
        checkHttpRoutes(ports[0], gate);
        checkStatic(static_port, gate);
        require(!wrong_loop.load(), "unbound command executed outside a VE loop");
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << std::endl;
        result = 1;
    }
    gate.release();
    entry::deinit();
    oneway_udp.reset();
    bound->remove("loop");
    command_loop.stop();
    std::filesystem::remove_all(static_root);
    return result;
}
