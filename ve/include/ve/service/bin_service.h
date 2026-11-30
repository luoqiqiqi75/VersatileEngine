// Binary service protocol for the node tree and registered commands.
//
// A frame carries a flag byte, a 4-byte little-endian length and a MessagePack payload.
#pragma once

#include "ve/core/node.h"

#include <initializer_list>
#include <optional>

namespace ve {

namespace service {

namespace bin {

constexpr uint8_t FLAG_REQUEST   = 0x00;
constexpr uint8_t FLAG_RESPONSE  = 0x40;
constexpr uint8_t FLAG_NOTIFY    = 0x80;
constexpr uint8_t FLAG_ERROR     = 0xC0;
constexpr uint8_t FLAG_TYPE_MASK = 0xC0;

constexpr std::size_t FRAME_HEADER_SIZE = 5;

VE_API Bytes encodeFrame(uint8_t flag, const Var& payload);
VE_API bool  tryPopFrame(Bytes& buf, uint8_t& flag, Var& outVar);

namespace detail {

// Both dispatch modes use these same envelope builders.
template<class Derived>
class Operations
{
    using Fields = std::initializer_list<Var::DictV::KV>;

    // Leave strings to the path/name overloads. Bare braces supply dictionary fields.
    template<typename T>
    using FullParams = std::enable_if_t<std::is_base_of_v<Var, T> || std::is_base_of_v<Var::DictV, T>
        || std::is_same_v<T, Fields> || std::is_convertible_v<T, const Node*>, int>;

    static Var toVar(Fields fields) { return Var::DictV(fields); }
    static Var toVar(std::initializer_list<Var> items) { return Var::ListV(items); }

    template<typename T>
    static Var toVar(T&& value)
    {
        if constexpr (std::is_convertible_v<T, const Node*>)
            return schema::VarS::fromNode(std::forward<T>(value));
        else if constexpr (std::is_base_of_v<Var::DictV, std::decay_t<T>>)
            return Var::DictV(std::forward<T>(value));
        else
            return Var(std::forward<T>(value));
    }

    template<typename T>
    static void optional(Var::DictV& params, const char* key, const std::optional<T>& value)
    {
        if (value.has_value()) params[key] = *value;
    }

    auto named(const char* field, const std::string& name, Var params)
    {
        Var::DictV request;
        request[field] = name;
        request["params"] = std::move(params);
        return static_cast<Derived&>(*this).dispatch(std::move(request));
    }

public:
    template<typename T = Fields, FullParams<T> = 0>
    auto op(const std::string& name, T params = {})
    {
        return named("op", name, toVar(std::move(params)));
    }

    template<typename T = Fields, FullParams<T> = 0>
    auto get(T params = {}) { return op("get", std::move(params)); }
    auto get(const std::string& path) { return get(Var::DictV{{"path", path}}); }

    template<typename T = Fields, FullParams<T> = 0>
    auto set(T params) { return op("set", std::move(params)); }
    template<typename T = Var::DictV>
    auto set(const std::string& path, T&& value)
    {
        Var::DictV params{{"path", path}};
        params["value"] = toVar(std::forward<T>(value));
        return set(std::move(params));
    }

    template<typename T = Fields, FullParams<T> = 0>
    auto export_(T params = {}) { return op("export", std::move(params)); }
    auto export_(const std::string& path, std::optional<int> depth = {},
                 std::optional<std::string> format = {})
    {
        Var::DictV params{{"path", path}};
        optional(params, "depth", depth);
        optional(params, "format", format);
        return export_(std::move(params));
    }

    template<typename T = Fields, FullParams<T> = 0>
    auto import_(T params) { return op("import", std::move(params)); }
    template<typename T = Var::DictV>
    auto import_(const std::string& path, T&& tree, std::optional<int> flags = {},
                 std::optional<bool> insert = {}, std::optional<bool> replace = {},
                 std::optional<bool> remove = {}, std::optional<bool> update = {})
    {
        Var::DictV params{{"path", path}};
        params["tree"] = toVar(std::forward<T>(tree));
        optional(params, "flags", flags);
        optional(params, "insert", insert);
        optional(params, "replace", replace);
        optional(params, "remove", remove);
        optional(params, "update", update);
        return import_(std::move(params));
    }

    template<typename T = Fields, FullParams<T> = 0>
    auto meta(T params = {}) { return op("meta", std::move(params)); }
    auto meta(const std::string& path) { return meta(Var::DictV{{"path", path}}); }

    template<typename T = Fields, FullParams<T> = 0>
    auto children(T params = {}) { return op("children", std::move(params)); }
    auto children(const std::string& path, std::optional<int> offset = {},
                  std::optional<int> limit = {}, std::optional<bool> value = {},
                  std::optional<bool> meta = {})
    {
        Var::DictV params{{"path", path}};
        optional(params, "offset", offset);
        optional(params, "limit", limit);
        optional(params, "value", value);
        optional(params, "meta", meta);
        return children(std::move(params));
    }

    template<typename T = Fields, FullParams<T> = 0>
    auto erase(T params) { return op("erase", std::move(params)); }
    auto erase(const std::string& path) { return erase(Var::DictV{{"path", path}}); }

    template<typename T = Fields, FullParams<T> = 0>
    auto trigger(T params) { return op("trigger", std::move(params)); }
    auto trigger(const std::string& path) { return trigger(Var::DictV{{"path", path}}); }

    template<typename T = Fields, FullParams<T> = 0>
    auto commands(T params = {}) { return op("commands", std::move(params)); }
    template<typename T = Fields, FullParams<T> = 0>
    auto describe(T params) { return op("describe", std::move(params)); }
    auto describe(const std::string& name) { return describe(Var::DictV{{"name", name}}); }

    template<typename T = Var::DictV>
    auto command(const std::string& name, T&& params = {})
    {
        return named("cmd", name, toVar(std::forward<T>(params)));
    }

    template<typename T = Var::ListV>
    auto batch(T&& items)
    {
        Var::DictV request;
        request["batch"] = toVar(std::forward<T>(items));
        return static_cast<Derived&>(*this).dispatch(std::move(request));
    }
};

} // namespace detail
} // namespace bin

class VE_API BinTcpServer
{
public:
    explicit BinTcpServer(const Node* config_n);
    ~BinTcpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;
    int  connectionCount() const;
    uint16_t port() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

// Replies and notifications go to a Sink: fn(value) posted to its loop, or called
// on the socket thread when the loop is null. Sink::emit<S>(receiver) triggers S.
class VE_API BinTcpClient : public bin::detail::Operations<BinTcpClient>
{
public:
    struct Sink
    {
        Loop* loop = nullptr;
        Object::ActionT fn;

        Sink(Loop* loop, Object::ActionT fn) : loop(loop), fn(std::move(fn)) {}

        template<Object::SignalT S>
        static Sink emit(Object* receiver)
        {
            return {nullptr, [receiver](const Var& value) { receiver->trigger<S>(value); }};
        }
    };

    class Run : public bin::detail::Operations<Run>
    {
        friend class BinTcpClient;
        friend class bin::detail::Operations<Run>;
        Run(BinTcpClient& client, int timeoutMs)
            : _client(client), _timeoutMs(timeoutMs) {}
        Var dispatch(Var request) { return _client.run(std::move(request), _timeoutMs); }
        BinTcpClient& _client;
        int _timeoutMs;
    };

    class Call : public bin::detail::Operations<Call>
    {
        friend class BinTcpClient;
        friend class bin::detail::Operations<Call>;
        Call(BinTcpClient& client, Sink sink, int timeoutMs)
            : _client(client), _sink(std::move(sink)), _timeoutMs(timeoutMs) {}
        void dispatch(Var request) { _client.call(std::move(request), _sink, _timeoutMs); }
        BinTcpClient& _client;
        Sink _sink;
        int _timeoutMs;
    };

    BinTcpClient();
    ~BinTcpClient();

    BinTcpClient(const BinTcpClient&) = delete;
    BinTcpClient& operator=(const BinTcpClient&) = delete;

    bool connect(const std::string& host, uint16_t port);
    void disconnect();
    bool isConnected() const;

    // Blocks the calling thread until the reply arrives (does not pump loop::current()).
    // Fails immediately when called on the socket thread.
    Var run(Var request, int timeoutMs = 30000);
    Run run(int timeoutMs = 30000) & { return Run(*this, timeoutMs); }

    // Non-blocking: sends the request and delivers the reply to sink.
    void call(Var request, Sink sink, int timeoutMs = 30000);
    Call call(Sink sink, int timeoutMs = 30000) & { return Call(*this, std::move(sink), timeoutMs); }

    // Notifications carry the event data. Subscribing a path again replaces its sink.
    Var subscribe(const std::string& path, Sink sink, std::optional<int> depth = {},
                  std::optional<bool> once = {}, std::optional<bool> immediate = {});
    Var unsubscribe(const std::string& path);

private:
    friend class bin::detail::Operations<BinTcpClient>;
    Var dispatch(Var request) { return run(std::move(request)); }
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
