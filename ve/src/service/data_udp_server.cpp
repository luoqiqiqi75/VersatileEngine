// data_udp_server.cpp - per-peer JSON datagram execution, no subscriptions
#include "ve/service/data_service.h"
#include "data_server_util.h"

namespace ve {
namespace service {

struct DataUdpServer::Private
{
    Data* root = nullptr;
    uint16_t port = 12300;
    asio2::udp_server server{serverRuntime().pool()};
    ConnectionLoops<DataConnection> connections{"node.udp"};
};

DataUdpServer::DataUdpServer(const Data* config_d) : _p(std::make_unique<Private>())
{
    _p->root = ve::d(config_d->get("root").toString("/"));
    _p->port = config_d->get("port").toInt(0);
}

DataUdpServer::~DataUdpServer() { stop(); }

bool DataUdpServer::start()
{
    bindDataConnections(_p->server, _p->connections, _p->root, false);
    _p->server.bind_recv([this](auto& socket, std::string_view data) {
        if (data.empty()) return;
        auto state = _p->connections.get(connectionKey(socket));
        if (!state) return;
        std::weak_ptr<DataConnection> weak_state = state;
        std::weak_ptr<typename std::decay_t<decltype(socket)>::element_type> weak_socket = socket;
        state->loop->post([weak_state, weak_socket, message = std::string(data)] {
            auto state = weak_state.lock();
            if (state && state->connected.load(std::memory_order_acquire))
                processDataJson(state, weak_socket, message);
        });
    });
    disableWindowsPortReuse(_p->server);
    return _p->server.start("0.0.0.0", _p->port);
}

void DataUdpServer::stop(bool wait)
{
    _p->server.stop();
    _p->connections.stop(wait);
}

bool DataUdpServer::isRunning() const { return _p->server.is_started(); }

} // namespace service
} // namespace ve
