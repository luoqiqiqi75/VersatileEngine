// terminal_service.h — TCP text REPL (remote shell) over the Data tree
#pragma once

#include "ve/global.h"

namespace ve {

class Data;

namespace service {

class VE_API TerminalReplServer
{
public:
    struct Options {
        bool banner;
        bool title;
        bool prompt_color;
        bool use_current;
        Options() : banner(true), title(true), prompt_color(true), use_current(true) {}
    };

    explicit TerminalReplServer(const Data* config_d);
    ~TerminalReplServer();

    bool     start();
    void     stop(bool wait = true);
    bool     isRunning() const;
    int      connectionCount() const;
    uint16_t port() const;

    static std::string dataToJson(const Data* data, int indent = 2);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

struct VE_API TerminalStdioClient
{
    explicit TerminalStdioClient(Data* root = nullptr);
    ~TerminalStdioClient();

    // Run the stdio REPL:
    //   1 => continue pumping (fallback cooked stdin mode)
    //   0 => stop (quit/exit/EOF/requestStop)
    //  -1 => I/O error
    int  run();
    void requestStop();

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API TerminalTcpClient
{
public:
    explicit TerminalTcpClient(const Data* config_d);
    ~TerminalTcpClient();

    // Connect to the remote terminal, forward local console input, and block
    // until disconnect / EOF / requestStop. Returns a process-style exit code.
    int  run();
    void requestStop();

    bool isConnected() const;
    const std::string& host() const;
    uint16_t port() const;
    std::string lastError() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
