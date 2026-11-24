#include "ve/service/bin_service.h"
#include "ve/core/command.h"
#include "ve/core/loop.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <asio2/tcp/tcp_client.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <atomic>
#include <future>
#include <limits>
#include <mutex>

namespace ve::service {

namespace {

using Done = std::function<void(Var)>;

Var failure(const char* message) { return Var::DictV{{"code", int(Result::FAILED)}, {"message", message}}; }

std::string pathKey(const std::string& path)
{
    auto begin = path.find_first_not_of('/');
    if (begin == std::string::npos) return {};
    return path.substr(begin, path.find_last_not_of('/') - begin + 1);
}

Done deliver(BinTcpClient::Sink sink)
{
    if (!sink.fn) return [](Var) {};
    if (sink.loop)
        return [loop = sink.loop, fn = std::move(sink.fn)](Var value) {
            loop->post([fn, value = std::move(value)] { fn(value); });
        };
    return [fn = std::move(sink.fn)](Var value) { fn(value); };
}

} // namespace

struct BinTcpClient::Private
{
    struct Pending {
        Done done;
        bool background;
    };
    struct Subscription {
        Done notify;
        bool once;
    };

    asio2::tcp_client socket;
    std::mutex mutex;
    UnorderedHashMap<int64_t, Pending> pending;
    UnorderedHashMap<std::string, Subscription> subscriptions;
    int64_t nextId = 1;
    std::atomic<uint64_t> connection{0};
    Bytes input;

    void invalidate()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++connection;
    }

    void fail(const char* message)
    {
        decltype(pending) failed;
        {
            std::lock_guard<std::mutex> lock(mutex);
            failed.swap(pending);
            subscriptions.clear();
            input.clear();
        }
        for (auto& entry : failed) entry.second.done(failure(message));
    }

    void submit(Var request, Done done, int timeoutMs)
    {
        if (!request.isDict()) return done(failure("request must be a dictionary"));
        auto& fields = request.toDict();
        int64_t id;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!socket.is_started()) return done(failure("not connected"));
            id = nextId;
            nextId = id == (std::numeric_limits<int64_t>::max)() ? 1 : id + 1;
            fields["id"] = id;
            pending.emplace(id, Pending{std::move(done), fields.has("async") && fields["async"].toBool()});
        }
        socket.async_send(bin::encodeFrame(bin::FLAG_REQUEST, request));
        socket.post([this, id] { expire(id); }, std::chrono::milliseconds((std::max)(0, timeoutMs)));
    }

    void expire(int64_t id)
    {
        Done done;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = pending.find(id);
            if (it == pending.end()) return;
            done = std::move(it->second.done);
            pending.erase(it);
        }
        done(failure("request timed out"));
    }

    void receive(std::string_view bytes)
    {
        input.insert(input.end(), bytes.begin(), bytes.end());
        uint8_t flag;
        Var message;
        while (bin::tryPopFrame(input, flag, message)) frame(flag & bin::FLAG_TYPE_MASK, std::move(message));
    }

    void frame(uint8_t type, Var message)
    {
        if (!message.isDict()) return;
        auto& fields = message.toDict();
        Done done;
        if (type == bin::FLAG_NOTIFY) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto it = subscriptions.find(pathKey(fields["path"].toString()));
                if (it == subscriptions.end()) return;
                done = it->second.notify;
                if (it->second.once) subscriptions.erase(it);
            }
            done(fields["data"]);
            return;
        }
        if (type != bin::FLAG_RESPONSE && type != bin::FLAG_ERROR) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = pending.find(fields["id"].toInt64());
            if (it == pending.end()) return;
            if (it->second.background && fields.has("accepted") && fields["accepted"].toBool()) return;
            done = std::move(it->second.done);
            pending.erase(it);
        }
        fields.erase("id");
        done(std::move(message));
    }
};

BinTcpClient::BinTcpClient() : _p(std::make_unique<Private>())
{
    _p->socket.set_auto_reconnect(false);
}

BinTcpClient::~BinTcpClient() { disconnect(); }

bool BinTcpClient::connect(const std::string& host, uint16_t port)
{
    disconnect();
    const uint64_t connection = _p->connection;
    _p->socket.bind_recv([this, connection](std::string_view bytes) {
        if (connection == _p->connection) _p->receive(bytes);
    });
    _p->socket.bind_disconnect([this, connection] {
        if (connection != _p->connection) return;
        _p->invalidate();
        _p->fail("connection closed by peer");
    });
    return _p->socket.start(host, port);
}

void BinTcpClient::disconnect()
{
    _p->invalidate();
    _p->socket.stop();
    _p->fail("client disconnected");
}

bool BinTcpClient::isConnected() const { return _p->socket.is_started(); }

Var BinTcpClient::call(Var request, int timeoutMs)
{
    if (_p->socket.running_in_this_thread()) return failure("synchronous call on the socket thread");
    auto reply = std::make_shared<std::promise<Var>>();
    auto future = reply->get_future();
    _p->submit(std::move(request), [reply](Var value) { reply->set_value(std::move(value)); }, timeoutMs);
    using namespace std::chrono_literals;
    if (auto* current = loop::current()) {
        while (future.wait_for(0ms) != std::future_status::ready) {
            if (!current->processEvents()) future.wait_for(1ms);
        }
    }
    return future.get();
}

void BinTcpClient::callAsync(Var request, Sink sink, int timeoutMs)
{
    _p->submit(std::move(request), deliver(std::move(sink)), timeoutMs);
}

Var BinTcpClient::subscribe(const std::string& path, Sink sink, std::optional<int> depth,
                            std::optional<bool> once, std::optional<bool> immediate)
{
    const auto key = pathKey(path);
    bool replaced;
    {
        std::lock_guard<std::mutex> lock(_p->mutex);
        replaced = _p->subscriptions.has(key);
    }
    if (replaced) op("unsubscribe", {{"path", path}});
    {
        std::lock_guard<std::mutex> lock(_p->mutex);
        _p->subscriptions[key] = Private::Subscription{deliver(std::move(sink)), once.value_or(false)};
    }
    Var::DictV params{{"path", path}};
    if (depth) params["depth"] = *depth;
    if (once) params["once"] = *once;
    if (immediate) params["immediate"] = *immediate;
    Var reply = op("subscribe", std::move(params));
    if (reply.toDict()["code"].toInt() < 0) {
        std::lock_guard<std::mutex> lock(_p->mutex);
        _p->subscriptions.erase(key);
    }
    return reply;
}

Var BinTcpClient::unsubscribe(const std::string& path)
{
    {
        std::lock_guard<std::mutex> lock(_p->mutex);
        _p->subscriptions.erase(pathKey(path));
    }
    return op("unsubscribe", {{"path", path}});
}

} // namespace ve::service
