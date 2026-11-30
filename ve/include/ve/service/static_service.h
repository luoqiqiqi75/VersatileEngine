// static_service.h — StaticServer: static file hosting + HTTP proxy
#pragma once

#include "ve/global.h"
#include <string>

namespace ve {

class Data;

namespace service {

class VE_API StaticServer
{
public:
    explicit StaticServer(const Data* config_d);
    ~StaticServer();

    void addMount(const std::string& prefix, const std::string& root,
                  const std::string& defaultFile = "index.html",
                  bool spaFallback = false);

    void addMountProxy(const std::string& mountPrefix,
                       const std::string& proxyPrefix,
                       const std::string& target);

    bool updateMountProxy(const std::string& mountPrefix,
                          const std::string& proxyPrefix,
                          const std::string& target);

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
