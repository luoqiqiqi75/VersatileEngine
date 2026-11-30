// data_service.h — Data access servers: HTTP, WebSocket, TCP, UDP
#pragma once

#include "ve/global.h"
#include <cstdint>

namespace ve {

class Data;

namespace service {

class VE_API DataHttpServer
{
public:
    explicit DataHttpServer(const Data* config_d);
    ~DataHttpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API DataWsServer
{
public:
    explicit DataWsServer(const Data* config_d);
    ~DataWsServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;
    int  connectionCount() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API DataTcpServer
{
public:
    explicit DataTcpServer(const Data* config_d);
    ~DataTcpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;
    int  connectionCount() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API DataUdpServer
{
public:
    explicit DataUdpServer(const Data* config_d);
    ~DataUdpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
