#include "ve/ros/runtime.h"

#include "ve/ros/service.h"
#include "ve/ros/topic.h"
#include "ve/core/schema.h"

#include <mutex>

namespace ve::ros {

namespace {

struct RuntimeState {
    std::mutex mu;
    BackendPtr active;
    Data* runtime_d = nullptr;
};

RuntimeState& runtimeState()
{
    static RuntimeState state;
    return state;
}

} // namespace

bool activateBackend(const std::string& requested_key,
                     Data* runtime_d,
                     std::string& error)
{
    BackendPtr next = requested_key.empty() ? defaultBackend() : backend(requested_key);
    if (!next) {
        error = requested_key.empty()
            ? "no ROS backend is available"
            : ("ROS backend not found: " + requested_key);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(runtimeState().mu);
        if (runtimeState().active && runtimeState().active->key() != next->key())
            runtimeState().active->stop();
        runtimeState().runtime_d = runtime_d;
    }

    if (!next->start(runtime_d, error))
        return false;

    {
        std::lock_guard<std::mutex> lock(runtimeState().mu);
        runtimeState().active = next;
    }
    return refreshRuntime(runtime_d, error);
}

void deactivateBackend()
{
    std::lock_guard<std::mutex> lock(runtimeState().mu);
    if (runtimeState().active)
        runtimeState().active->stop();
    runtimeState().active.reset();
    runtimeState().runtime_d = nullptr;
}

BackendPtr activeBackend()
{
    std::lock_guard<std::mutex> lock(runtimeState().mu);
    return runtimeState().active;
}

std::string activeBackendKey()
{
    if (auto current = activeBackend())
        return current->key();
    return "";
}

bool refreshRuntime(Data* runtime_d, std::string& error)
{
    BackendPtr current;
    {
        std::lock_guard<std::mutex> lock(runtimeState().mu);
        if (runtime_d)
            runtimeState().runtime_d = runtime_d;
        current = runtimeState().active;
        runtime_d = runtimeState().runtime_d;
    }

    if (!current) {
        error = "no active ROS backend";
        return false;
    }

    if (!runtime_d) return true;

    runtime_d->set("state", Var("ready"));
    runtime_d->set("backend_active", Var(current->key()));

    backendInfoList(runtime_d->at("backends"));
    envInfo(runtime_d->at("env"));
    schema::VarS::toData(runtime_d->at("nodes"), Var(current->listNodes()), Data::COPY_STRICT);
    schema::VarS::toData(runtime_d->at("topics"), Var(current->listTopics()), Data::COPY_STRICT);
    schema::VarS::toData(runtime_d->at("services"), Var(current->listServices()), Data::COPY_STRICT);
    return true;
}

Result runtimeInfo(Data* out)
{
    auto current = activeBackend();
    if (!current) return Result::fail("no active ROS backend");
    out->set("backend_active", Var(current->key()));
    current->info(out->at("backend"));
    backendInfoList(out->at("backends"));
    envInfo(out->at("env"));
    schema::VarS::toData(out->at("nodes"), Var(current->listNodes()), Data::COPY_STRICT);
    schema::VarS::toData(out->at("topics"), Var(current->listTopics()), Data::COPY_STRICT);
    schema::VarS::toData(out->at("services"), Var(current->listServices()), Data::COPY_STRICT);
    return Result::ok();
}

Var::ListV listNodes(const std::string& filter)
{
    if (auto current = activeBackend())
        return current->listNodes(filter);
    return {};
}

Result listParams(const std::string& node_name, Data* out)
{
    auto current = activeBackend();
    if (!current) return Result::fail("no active ROS backend");
    return current->listParams(node_name, out);
}

Result getParam(const std::string& node_name, const std::string& name, Data* out)
{
    auto current = activeBackend();
    if (!current) return Result::fail("no active ROS backend");
    return current->getParam(node_name, name, out);
}

Result setParam(const std::string& node_name, const std::string& name, const Var& value, Data* out)
{
    auto current = activeBackend();
    if (!current) return Result::fail("no active ROS backend");
    return current->setParam(node_name, name, value, out);
}

} // namespace ve::ros
