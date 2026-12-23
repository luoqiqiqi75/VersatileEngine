// node_http_server.cpp - ve::service::NodeHttpServer
//
// Short routes (GET only, read-only, never auto-create): /d, /a, /cmd
// Long routes  (GET + POST / PUT / DELETE):              /data, /asset, /command
// Envelope & health:                                     POST /ve, GET /health
#include "ve/service/node_service.h"

#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/pipeline.h"
#include "ve/core/schema.h"

#include "node_commands.h"
#include "node_server_util.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <asio2/http/http_server.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <cstring>

namespace ve {

namespace service {

static constexpr char HTTP_KEY_SEP = ':';

struct HttpRep : std::pair<http::status, std::string>
{
    using std::pair<http::status, std::string>::pair;
    explicit HttpRep() { first = http::status::ok; }
};

struct HttpResultRep : std::pair<Result, Data*>
{
    using std::pair<Result, Data*>::pair;
    explicit HttpResultRep(Result&& r) { first = std::move(r); second = nullptr; }
    explicit HttpResultRep(Data* n) { first = Result::ok(); second = n; }
};

static std::string_view subPath(std::string_view full, std::size_t prefixLen)
{
    full.remove_prefix((std::min)(prefixLen, full.size()));
    if (!full.empty() && full.front() == '/') full.remove_prefix(1);
    return full;
}

static std::string_view queryParam(std::string_view query, std::string_view key)
{
    while (!query.empty()) {
        auto amp = query.find('&');
        auto part = query.substr(0, amp);
        query = (amp == std::string_view::npos) ? std::string_view{} : query.substr(amp + 1);
        auto eq = part.find('=');
        if (eq != std::string_view::npos && part.substr(0, eq) == key) return part.substr(eq + 1);
    }
    return {};
}

static bool queryFlag(std::string_view query, std::string_view key)
{
    auto v = queryParam(query, key);
    return v == "1" || v == "true";
}

} // namespace service

namespace convert {

static bool parse(const service::HttpRep& r, http::web_response& rep)
{
    rep.fill_json(r.second, r.first);
    return true;
}

static bool parse(const service::HttpResultRep& r, http::web_response& rep)
{
    Data proto_d;
    parse(r.first, proto_d);
    proto_d.at("data")->copy(r.second);
    http::status status = r.first.isAccepted() ? http::status::accepted : http::status::ok;
    return parse(service::HttpRep { status, schema::fromData<schema::JsonS>(&proto_d, schema::JsonS::compact()) }, rep);
}

} // namespace convert

namespace service {

struct NodeHttpServer::Private
{
    Data*    root = nullptr;
    uint16_t port = 12000;

    asio2::http_server server{serverRuntime().pool()};

    std::chrono::steady_clock::time_point startTime;
    ConnectionLoops<NodeConnection> connections{"node.http"};

    template<typename Handler>
    auto route(Handler handler)
    {
        return [this, handler](std::shared_ptr<asio2::http_session>& socket, http::web_request& req, http::web_response& rep) {
            postHttpRequest(connections.get(connectionKey(socket)), socket, req, rep,
                [handler](auto& req, auto& rep, const auto& state) {
                    if constexpr (std::is_invocable_v<Handler, http::web_request&,
                                  http::web_response&, const std::shared_ptr<NodeConnection>&>)
                        handler(req, rep, state);
                    else
                        handler(req, rep);
                });
        };
    }

    template<http::verb Method, typename Handler>
    void bind(const std::string& path, Handler handler)
    {
        server.bind<Method>(path, route(std::move(handler)));
    }

    static void execute(Pipeline pipe, const std::shared_ptr<Session>& session,
                        http::web_response& rep, bool notFoundAs404 = false)
    {
        const bool background = pipe.contextData()->get("async").toBool(false);
        Result result = executeNodeRequest(pipe, session, [&rep, notFoundAs404](const Data& data) {
            http::status st = data.get("accepted").toBool(false) ? http::status::accepted
                : (notFoundAs404 && data.get("code").toInt() == ERR_NOT_FOUND) ? http::status::not_found
                : http::status::ok;
            rep.fill_json(schema::fromData<schema::JsonS>(&data, schema::JsonS::compact()), st);
        }, false);
        if (!background && result.isAccepted())
            convert::parse(HttpRep(http::status::accepted,
                "{\"code\":" + std::to_string(result.code()) + "}"), rep);
    }
};

NodeHttpServer::NodeHttpServer(const Data* config_d) : _p(std::make_unique<Private>())
{
    _p->root = ve::d(config_d->get("root").toString("/"));
    _p->port = config_d->get("port").toInt(0);
}

NodeHttpServer::~NodeHttpServer()
{
    stop();
}

bool NodeHttpServer::start()
{
    bindNodeConnections(_p->server, _p->connections, _p->root, false);

    // 1. Health
    _p->startTime = std::chrono::steady_clock::now();
    _p->bind<http::verb::get>("/health", [this](http::web_request&, http::web_response& rep) {
        auto elapsed = std::chrono::steady_clock::now() - _p->startTime;
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
        convert::parse(HttpRep(http::status::ok,
            "{\"status\":\"ok\",\"uptime_s\":" + std::to_string(seconds) + "}"), rep);
    });

    // 2. Data: /d (GET read-only) & /data (GET / PUT / POST / DELETE)
    {
        auto readData = [root_d = _p->root](std::size_t pfx) {
            return [root_d, pfx](http::web_request& req, http::web_response& rep) {
                auto sv = subPath(req.path(), pfx);
                const Data* tar = sv.empty() ? root_d : root_d->find(sv, VE_NODE_PATH_SEP, HTTP_KEY_SEP);
                if (!tar) {
                    convert::parse(HttpRep(http::status::not_found, "{\"error\":\"data not found\"}"), rep);
                    return;
                }
                convert::parse(HttpRep(http::status::ok, schema::fromData<schema::JsonS>(tar, schema::JsonS::compact())), rep);
            };
        };
        auto writeData = [root_d = _p->root](int flags) {
            return [root_d, flags](http::web_request& req, http::web_response& rep) {
                Data tmp;
                if (!schema::toData<schema::JsonS>(&tmp, req.body())) {
                    convert::parse(HttpRep(http::status::bad_request, "{\"error\":\"invalid json\"}"), rep);
                    return;
                }
                auto sv = subPath(req.path(), 5);
                Data* tar = sv.empty() ? root_d : root_d->atPath(sv, VE_NODE_PATH_SEP, HTTP_KEY_SEP);
                tar->copy(&tmp, flags);
                convert::parse(HttpRep(), rep);
            };
        };
        auto deleteData = [root_d = _p->root](http::web_request& req, http::web_response& rep) {
            auto sv = subPath(req.path(), 5);
            if (sv.empty()) {
                convert::parse(HttpRep(http::status::forbidden, "{\"error\":\"cannot delete root\"}"), rep);
                return;
            }
            Data* tar = root_d->find(sv, VE_NODE_PATH_SEP, HTTP_KEY_SEP);
            if (!tar || !tar->parent() || !tar->parent()->remove(tar)) {
                convert::parse(HttpRep(http::status::not_found, "{\"error\":\"data not found\"}"), rep);
                return;
            }
            convert::parse(HttpRep(), rep);
        };

        _p->bind<http::verb::get>("/d", readData(2));
        _p->bind<http::verb::get>("/d/*", readData(2));

        _p->bind<http::verb::get>("/data", readData(5));
        _p->bind<http::verb::get>("/data/*", readData(5));
        _p->bind<http::verb::put>("/data", writeData(Data::COPY_DEFAULT));
        _p->bind<http::verb::put>("/data/*", writeData(Data::COPY_DEFAULT));
        _p->bind<http::verb::post>("/data", writeData(Data::COPY_STRICT));
        _p->bind<http::verb::post>("/data/*", writeData(Data::COPY_STRICT));
        _p->bind<http::verb::delete_>("/data", deleteData);
        _p->bind<http::verb::delete_>("/data/*", deleteData);
    }

    // 3. Asset: /a (GET read-only, default JSON) & /asset (GET default .bin / PUT / POST / DELETE)
    {
        auto replyMounts = [](http::web_response& rep) {
            Data list;
            for (const auto& m : asset::mounts()) list.append()->set(m);
            convert::parse(HttpRep(http::status::ok, schema::fromData<schema::JsonS>(&list, schema::JsonS::compact())), rep);
        };
        auto readAsset = [replyMounts](std::size_t pfx, bool defaultBin) {
            return [replyMounts, pfx, defaultBin](http::web_request& req, http::web_response& rep) {
                auto sv = subPath(req.path(), pfx);
                if (sv.empty()) {
                    replyMounts(rep);
                    return;
                }
                auto fmt = queryParam(req.query(), "format");
                const bool asBin = fmt.empty() ? defaultBin : (fmt == "bin");
                const bool gz = queryFlag(req.query(), "compress");
                bool found = asset::with(sv, [&](Asset* a) {
                    Data tmp;
                    tmp.fromAsset(a);
                    if (asBin) {
                        auto raw = Asset::fromData(&tmp, false, false).toBytes(gz);
                        rep.fill_text(std::string(reinterpret_cast<const char*>(raw.data()), raw.size()),
                                      http::status::ok, "application/octet-stream");
                    } else {
                        convert::parse(HttpRep(http::status::ok, schema::fromData<schema::JsonS>(&tmp, schema::JsonS::compact())), rep);
                    }
                }, VE_NODE_PATH_SEP, HTTP_KEY_SEP);
                if (!found) convert::parse(HttpRep(http::status::not_found, "{\"error\":\"asset not found\"}"), rep);
            };
        };
        auto writeAsset = [](http::web_request& req, http::web_response& rep) {
            auto sv = subPath(req.path(), 6);
            auto body = req.body();
            const bool isBin = (body.size() >= 4 && std::memcmp(body.data(), "VEBN", 4) == 0)
                            || (body.size() >= 2 && static_cast<uint8_t>(body[0]) == 0x1F && static_cast<uint8_t>(body[1]) == 0x8B);
            Asset::Pack pack;
            Data tmp;
            if (isBin) pack = Asset::fromBytes(body.data(), body.size());
            else if (schema::toData<schema::JsonS>(&tmp, body)) pack = Asset::fromData(&tmp, false, false);
            if (!sv.empty() && pack && asset::mount(sv, std::move(pack)))
                convert::parse(HttpRep(), rep);
            else
                convert::parse(HttpRep(http::status::bad_request, "{\"error\":\"invalid asset\"}"), rep);
        };

        _p->bind<http::verb::get>("/a", readAsset(2, false));
        _p->bind<http::verb::get>("/a/*", readAsset(2, false));

        _p->bind<http::verb::get>("/asset", readAsset(6, true));
        _p->bind<http::verb::get>("/asset/*", readAsset(6, true));
        _p->bind<http::verb::put>("/asset/*", writeAsset);
        _p->bind<http::verb::post>("/asset/*", writeAsset);
        _p->bind<http::verb::delete_>("/asset/*", [](http::web_request& req, http::web_response& rep) {
            auto sv = subPath(req.path(), 6);
            convert::parse(!sv.empty() && asset::unmount(sv)
                ? HttpRep()
                : HttpRep(http::status::not_found, "{\"error\":\"asset not found\"}"), rep);
        });
    }

    // 4. Command: /cmd (GET read-only list/describe) & /command (GET list/describe + POST execute)
    {
        auto readCmd = [](std::size_t pfx) {
            return [pfx](http::web_request& req, http::web_response& rep,
                         const std::shared_ptr<NodeConnection>& state) {
                auto name = subPath(req.path(), pfx);
                Pipeline pipe;
                pipe.contextData()->set("op", name.empty() ? "commands" : "describe");
                if (!name.empty()) pipe.contextData()->at("params")->set("name", std::string(name));
                Private::execute(std::move(pipe), state->session, rep, !name.empty());
            };
        };

        _p->bind<http::verb::get>("/cmd", readCmd(4));
        _p->bind<http::verb::get>("/cmd/*", readCmd(4));

        _p->bind<http::verb::get>("/command", readCmd(8));
        _p->bind<http::verb::get>("/command/*", readCmd(8));
        _p->bind<http::verb::post>("/command/*", [](http::web_request& req, http::web_response& rep,
                                                    const std::shared_ptr<NodeConnection>& state) {
            Pipeline pipe;
            pipe.contextData()->set("cmd", std::string(subPath(req.path(), 8)));
            std::string body = req.body().empty() ? "{}" : std::string(req.body());
            if (!schema::toData<schema::JsonS>(pipe.contextData()->at("params"), body)) {
                convert::parse(HttpResultRep(Result::fail(ERR_INVALID, "bad request")), rep);
                return;
            }
            pipe.contextData()->set("async", queryFlag(req.query(), "async"));
            Private::execute(std::move(pipe), state->session, rep);
        });
    }

    // 5. Envelope: POST /ve
    _p->bind<http::verb::post>("/ve", [](http::web_request& req, http::web_response& rep,
                                         const std::shared_ptr<NodeConnection>& state) {
        Pipeline pipe;
        if (!schema::toData<schema::JsonS>(pipe.contextData(), std::string(req.body()))) {
            convert::parse(HttpResultRep(Result::fail(ERR_INVALID, "invalid JSON")), rep);
            return;
        }
        Private::execute(std::move(pipe), state->session, rep);
    });

    _p->server.bind_not_found(_p->route([](http::web_request&, http::web_response& rep) {
        convert::parse(HttpRep(http::status::not_found, "{\"error\":\"not found\"}"), rep);
    }));

    disableWindowsPortReuse(_p->server);
    return _p->server.start("0.0.0.0", _p->port);
}

void NodeHttpServer::stop(bool wait)
{
    _p->server.stop();
    _p->connections.stop(wait);
}

bool NodeHttpServer::isRunning() const
{
    return _p->server.is_started();
}

} // namespace service
} // namespace ve
