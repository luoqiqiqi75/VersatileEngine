// Real transports exercise connection isolation, ordering and command affinity.
#include <ve/entry.h>
#include <ve/core/asset.h>
#include <ve/core/command.h>
#include <ve/core/pipeline.h>
#include <ve/core/schema.h>
#include <ve/service/bin_service.h>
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
                Data node;
                schema::toData<schema::VarS>(&node, value);
                _received += schema::fromData<schema::JsonS>(&node, schema::JsonS::compact()) + "\n";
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
            Data node;
            schema::toData<schema::JsonS>(&node, json);
            auto frame = service::bin::encodeFrame(service::bin::FLAG_REQUEST,
                                                   schema::fromData<schema::VarS>(&node));
            _client.async_send(std::string(frame.begin(), frame.end()));
        } else if constexpr (Format == Wire::Repl) {
            Data node;
            schema::toData<schema::JsonS>(&node, json);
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
    Data root;
    service::ConnectionLoops<service::NodeConnection> connections("test.shutdown.connection");
    auto state = std::make_shared<service::NodeConnection>();
    state->session = std::make_shared<service::Session>(&root, &root);
    require(connections.add(1, state), "connection loop failed to start");
    std::weak_ptr<service::NodeConnection> weak_state = state;
    std::atomic<int> completed{0};
    std::atomic<int> replies{0};
    std::atomic<bool> wrong_loop{false};
    const std::string prefix = push_result ? "_test.shutdown.reply" : "_test.shutdown.http";
    auto bound = command::reg(prefix + ".bound", [&](Data*, Data*, Data*) {
        execution.enter();
        return Result::ok();
    });
    bound->set("loop", Var::ptr(static_cast<Loop*>(&worker)));
    command::reg(prefix + ".default", [&](Data* ctx, Data*, Data*) {
        if (loop::current() != state->loop.get()
            || ctx->get("_session").as<service::Session*>() != state->session.get()) wrong_loop = true;
        ++completed;
        return Result::ok();
    });
    // Keep the public handle alive after completion; it must not delay shutdown.
    Pipeline pipe;
    pipe.contextData()->set("async", true);
    auto batch = pipe.contextData()->at("batch");
    batch->append()->set("cmd", prefix + ".bound");
    batch->append()->set("cmd", prefix + ".default");
    ReleaseGate release_registration{registration};
    ReleaseGate release_execution{execution};
    state->loop->post([&] {
        // Disconnect while the current request has not registered its async work.
        registration.enter();
        service::executeNodeRequest(pipe, state->session, [&](const Data&) { ++replies; }, push_result);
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
    Data root;
    service::ConnectionLoops<ReplConnection> connections("test.shutdown.repl");
    auto state = std::make_shared<ReplConnection>();
    state->session = std::make_unique<service::TerminalSession>(&root);
    require(connections.add(1, state), "REPL connection loop failed to start");
    std::weak_ptr<ReplConnection> weak_state = state;
    std::atomic<int> completed{0};
    std::atomic<int> outputs{0};
    command::reg("_test.shutdown.repl", [&](Data*, Data*, Data*) {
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
    std::cout << "CHECK HTTP routes (/d, /a, /cmd, /data, /asset, /command)" << std::endl;
    gate.reset();
    ReleaseGate release{gate};
    Peer<asio2::http_client> peer(port);

    // 1. /command async POST + /d GET read-only
    peer.request("/command/_test.service.bound?async=1", R"({"name":"abc","value":123})");
    peer.expect("accepted");
    gate.waitStarted(1);
    peer.request("/d/probe", "", http::verb::get);
    peer.expect("424242");
    gate.release();
    gate.waitFinished(1);

    // 2. /d read-only never creates missing nodes; /data PUT/POST/GET/DELETE
    peer.request("/d/http_crud/absent", "", http::verb::get);
    peer.expect("data not found");
    require(data::root()->find("http_crud") == nullptr, "GET /d must never auto-create nodes");

    peer.request("/data/http_crud", R"({"k1":10,"k2":20})", http::verb::put);
    peer.request("/d/http_crud/k1", "", http::verb::get);
    peer.expect("10");
    peer.request("/data/http_crud", R"({"k1":99})", http::verb::post);
    peer.request("/data/http_crud", "", http::verb::get);
    peer.expect("99");
    require(data::root()->find("http_crud/k2") == nullptr, "POST /data must overwrite strictly");
    peer.request("/data/http_crud", "", http::verb::delete_);
    peer.request("/d/http_crud", "", http::verb::get);
    peer.expect("data not found");

    // 3. /asset PUT + /a GET JSON + /asset GET .bin + /asset DELETE
    peer.request("/asset/http_cat", R"({"ver":3,"name":"arm6"})", http::verb::put);
    peer.request("/a", "", http::verb::get);
    peer.expect("http_cat");
    peer.request("/a/http_cat/name", "", http::verb::get);
    peer.expect("arm6");
    peer.request("/asset/http_cat", "", http::verb::get);
    peer.expect("VEBN");
    peer.request("/asset/http_cat", "", http::verb::delete_);
    peer.request("/a/http_cat", "", http::verb::get);
    peer.expect("asset not found");

    // 4. /cmd & /command GET list & describe
    peer.request("/cmd", "", http::verb::get);
    peer.expect("_test.service.bound");
    peer.request("/command/get", "", http::verb::get);
    peer.expect("\"name\": \"get\"");

    std::cout << "PASS HTTP routes" << std::endl;
}

uint16_t unusedPort()
{
    asio::io_context io;
    asio::ip::tcp::acceptor socket(io, {asio::ip::tcp::v4(), 0});
    return socket.local_endpoint().port();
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
    module::factory().data("ve.shutdown_test", '.')->set("priority", 60);

    Data options;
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
    command::reg("_test.entry.slow", [&](Data*, Data*, Data*) {
        execution.enter();
        return Result::ok();
    });
    auto bound = command::reg("_test.entry.main", [&](Data*, Data*, Data*) {
        on_main = loop::current() == main_loop && std::this_thread::get_id() == main_thread
            && main_loop->isRunning() && shutdown_started;
        return Result::ok();
    });
    bound->set("loop", Var::ptr(main_loop));
    command::reg("_test.entry.finish", [&](Data*, Data*, Data*) {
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
    Data options;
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
    proxy->set("target", "http://127.0.0.1:" + std::to_string(ports[0]) + "/command/_test.service.slow");
    entry::setup(&options);
    entry::init();
    d("probe")->set(424242);
    Data* read_probe = d("read_probe");
    read_probe->append("item")->set("first");
    read_probe->append("item")->set("second");
    read_probe->append()->set("anonymous");
    read_probe->child(0)->append("nested")->set(42);
    std::atomic<bool> wrong_loop{false};
    auto execute = [&](Data* out) {
        gate.enter();
        out->set("finished", true);
        return Result::ok();
    };
    command::reg("_test.service.slow", [&](Data*, Data*, Data* out) {
        if (!loop::current() || loop::current() == &command_loop) wrong_loop = true;
        return execute(out);
    });
    auto bound = command::reg("_test.service.bound", [&](Data*, Data*, Data* out) {
        if (loop::current() != &command_loop) wrong_loop = true;
        return execute(out);
    });
    bound->set("loop", Var::ptr(static_cast<Loop*>(&command_loop)));

    int result = 0;
    try {
        checkAsyncBatchShutdown(true);
        checkAsyncBatchShutdown(false);
        checkReplAsyncShutdown();
        checkTransport<asio2::http_client>("HTTP", ports[0], gate);
        checkTransport<asio2::ws_client>("WS", ports[1], gate);
        checkTransport<asio2::tcp_client>("TCP", ports[2], gate);
        checkTransport<asio2::udp_client>("UDP peers", ports[3], gate);
        checkTransport<asio2::tcp_client, Wire::Binary>("Bin TCP", ports[4], gate);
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
    bound->remove("loop");
    command_loop.stop();
    std::filesystem::remove_all(static_root);
    return result;
}
