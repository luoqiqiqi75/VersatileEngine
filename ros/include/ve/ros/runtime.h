#pragma once

#include "ve/ros/backend.h"

namespace ve::ros {

VE_API bool activateBackend(const std::string& requested_key,
                            Data* runtime_d,
                            std::string& error);
VE_API void deactivateBackend();
VE_API BackendPtr activeBackend();
VE_API std::string activeBackendKey();

VE_API bool refreshRuntime(Data* runtime_d, std::string& error);
VE_API Result runtimeInfo(Data* out);

VE_API Var::ListV listNodes(const std::string& filter = "");
VE_API Result listParams(const std::string& node_name, Data* out);
VE_API Result getParam(const std::string& node_name, const std::string& name, Data* out);
VE_API Result setParam(const std::string& node_name, const std::string& name, const Var& value, Data* out);

} // namespace ve::ros
