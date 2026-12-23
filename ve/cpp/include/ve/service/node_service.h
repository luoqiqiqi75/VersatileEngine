// node_service.h — Node access servers (Data + Asset + Command): HTTP, WebSocket, TCP, UDP
#pragma once

#include "ve/global.h"
#include <cstdint>

namespace ve {

class Data;

namespace service {

class VE_API NodeHttpServer
{
public:
    explicit NodeHttpServer(const Data* config_d);
    ~NodeHttpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API NodeWsServer
{
public:
    explicit NodeWsServer(const Data* config_d);
    ~NodeWsServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;
    int  connectionCount() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API NodeTcpServer
{
public:
    explicit NodeTcpServer(const Data* config_d);
    ~NodeTcpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;
    int  connectionCount() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API NodeUdpServer
{
public:
    explicit NodeUdpServer(const Data* config_d);
    ~NodeUdpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
