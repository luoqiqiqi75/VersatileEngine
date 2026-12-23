//
// Created by luoqi on 2026/3/24.
//

#include "src/module/server_module.h"

#include "ve/core/log.h"
#include "ve/core/command.h"
#include "ve/core/res.h"
#include "ve/entry.h"

#include "src/service/node_commands.h"
#include "src/service/cmd_commands.h"
#include "src/service/terminal_session.h"

namespace ve {

// Module-scoped default runtime used by the built-in server wrappers.
namespace {
    service::ServerRuntime* g_server_runtime = nullptr;
}

namespace service {
ServerRuntime& serverRuntime()
{
    if (!g_server_runtime) {
        veLogE("ve.server not registered — server components require ServerModule");
        std::abort();
    }
    return *g_server_runtime;
}
} // namespace service

template<typename T> void openServer(std::shared_ptr<T>& server, Data* n, int default_port,
                                     const std::string& name)
{
    int port = n->get("config/port").toInt(default_port);
    int maxRetry = n->get("config/max_retry").toInt(-1);

    int endPort = port;
    if (maxRetry >= 0) {
        endPort = port + maxRetry;
    } else if ((port % 100) == 0) {
        endPort = port + 99;
    }

    for (int p = port; p <= endPort; ++p) {
        n->set("config/port", p);
        server = service::serverRuntime().make<T>(n->at("config"));
        if (server->start()) {
            n->set("runtime/port", p);
            n->set("runtime/listening", true);
            if (p != port) {
                veLogIs(name, "started on fallback port", p, "(default", port, "failed)");
            } else if (entry::verbose()) {
                veLogIs(name, "started on port", p);
            }
            return;
        }
        // The runtime retains failed wrappers until pool shutdown, so retrying
        // cannot destroy an object still referenced by asio2 handlers.
        server->stop(false);
        server.reset();
    }
    n->set("runtime/listening", false);
    if (port == endPort) {
        veLogEs(name, "failed to start on port", port);
    } else {
        veLogEs(name, "failed to start on any port between", port, "and", endPort);
    }
}

ServerModule::ServerModule()
{
    g_server_runtime = &_runtime;

    { // register op commands
        auto& f = factory::at("service/op");
        schema::JsonS::toData(f.data(), std::string(res::read("ve/service/op.json")));
        service::registerNodeCommands(f);
    }

    { // register repl commands
        auto& f = factory::at("service/repl");
        schema::JsonS::toData(f.data(), std::string(res::read("ve/service/repl.json")));
        service::registerReplCommands(f);
    }

    { // register cmd commands (save/load)
        auto& f = factory::at("cmd");
        schema::JsonS::toData(f.data(), std::string(res::read("ve/service/cmd.json")));
        service::registerCmdCommands(f);
    }
}

ServerModule::~ServerModule()
{
    // Idempotent fallback for paths that skip deinit().
    _runtime.shutdown();
    g_server_runtime = nullptr;
}

template<> void openServer(std::shared_ptr<ve::service::StaticServer>& server,
                           Data* n, int default_port, const std::string& name)
{
    int port = n->get("config/port").toInt(default_port);
    int maxRetry = n->get("config/max_retry").toInt(-1);

    int endPort = port;
    if (maxRetry >= 0) {
        endPort = port + maxRetry;
    } else if ((port % 10) == 0) {
        endPort = port + 9;
    }

    for (int p = port; p <= endPort; ++p) {
        n->set("config/port", p);
        server = service::serverRuntime().make<service::StaticServer>(n->at("config"));
        if (server->start()) {
            n->set("runtime/port", p);
            n->set("runtime/listening", true);
            if (p != port) {
                veLogIs(name, "started on fallback port", p, "(default", port, "failed)");
            } else if (entry::verbose()) {
                veLogIs(name, "started on port", p);
            }
            return;
        }
        // Runtime keeps the discarded wrapper alive until pool shutdown.
        server->stop(false);
        server.reset();
    }
    n->set("runtime/listening", false);
    if (port == endPort) {
        veLogEs(name, "failed to start on port", port);
    } else {
        veLogEs(name, "failed to start on any port between", port, "and", endPort);
    }
}

void ServerModule::init() {
    _data_root = data()->get("file_io/data_root").toString("./data");
}

void ServerModule::prepare() {
    // Resolve cross-module config: if a terminal client is enabled, force the
    // matching server-side REPL off (mutually exclusive, client wins).
    const bool terminal_client_stdio = d("ve/client/terminal/stdio/enabled")->getBool(false);
    const bool terminal_client_tcp = d("ve/client/terminal/tcp/enabled")->getBool(false);
    if (terminal_client_stdio || terminal_client_tcp) {
        d("ve/server/terminal/repl/enable")->set(false);
    }
}

void ServerModule::bindStaticProxyTargets()
{
    if (!_static_s) return;
    Data* mounts_d = data()->find("static/config/mounts");
    if (!mounts_d) return;

    for (Data* mount : mounts_d->children()) {
        std::string prefix = mount->get("prefix").toString("/");
        Data* proxy_d = mount->find("proxy");
        if (!proxy_d) continue;

        for (Data* rule : proxy_d->children()) {
            std::string pfx = rule->get("prefix").toString();
            if (pfx.empty()) continue;

            Data* target_d = rule->find("target");
            if (!target_d) continue;

            target_d->onChanged(this, [this, prefix, pfx](const Var& newVal, const Var&) {
                if (_static_s) {
                    _static_s->updateMountProxy(prefix, pfx, newVal.toString());
                }
            });
        }
    }
}

void ServerModule::ready() {
    auto setTerminalDefaults = [](Data* config, bool human) {
        for (const char* key : {"banner", "title", "prompt_color"})
            if (!config->find(key)) config->set(key, human);
    };
    // Human REPL: banner, title, color (if enabled, can be disabled for token saving)
    if (data()->get("terminal/repl/enable").toBool(true)) {
        auto repl_config_n = data()->at("terminal/repl/config");
        setTerminalDefaults(repl_config_n, true);
        openServer(_terminal_repl_s, data()->at("terminal/repl"), 10000, "TerminalReplServer");
    }

    // AI REPL: no banner, no title, no color (save tokens), but keep cd/current (AI can handle state)
    if (data()->get("terminal/ai/enable").toBool(true)) {
        auto ai_config_n = data()->at("terminal/ai/config");
        setTerminalDefaults(ai_config_n, false);
        openServer(_terminal_ai_s, data()->at("terminal/ai"), 10100, "TerminalAiServer");
    }

    if (data()->get("bin/tcp/enable").toBool(true)) openServer(_bin_tcp_s, data()->at("bin/tcp"), 11000, "BinTcpServer");
    if (data()->get("node/http/enable").toBool(true)) openServer(_node_http_s, data()->at("node/http"), 12000, "NodeHttpServer");
    if (data()->get("node/ws/enable").toBool(true)) openServer(_node_ws_s, data()->at("node/ws"), 12100, "NodeWsServer");
    if (data()->get("node/tcp/enable").toBool(true)) openServer(_node_tcp_s, data()->at("node/tcp"), 12200, "NodeTcpServer");
    if (data()->get("node/udp/enable").toBool(true)) openServer(_node_udp_s, data()->at("node/udp"), 12300, "NodeUdpServer");

    if (data()->get("static/enable").toBool(false)) {
        openServer(_static_s, data()->at("static"), 12400, "StaticServer");
        bindStaticProxyTargets();
    }
}

void ServerModule::deinit() {
    // Includes active servers and discarded failed-start instances. Runtime
    // retains every wrapper while requesting stop and joining the shared pool.
    _runtime.shutdown();

    auto close_one = [](auto& s, Data* n) {
        s.reset();
        n->set("runtime/listening", false);
    };
    close_one(_node_http_s,     data()->at("node/http"));
    close_one(_node_ws_s,       data()->at("node/ws"));
    close_one(_node_tcp_s,      data()->at("node/tcp"));
    close_one(_node_udp_s,      data()->at("node/udp"));
    close_one(_bin_tcp_s,       data()->at("bin/tcp"));
    close_one(_terminal_repl_s, data()->at("terminal/repl"));
    close_one(_terminal_ai_s,   data()->at("terminal/ai"));
    close_one(_static_s,        data()->at("static"));
}

}

VE_REGISTER_PRIORITY_MODULE(ve.server, ve::ServerModule, 50)
