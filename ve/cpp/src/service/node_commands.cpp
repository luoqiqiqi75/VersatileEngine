// node_commands.cpp — envelope v2: op|cmd/params → code/message/data
//
// Command implementations registered in factory::at("service/op").
// resolveCmd() reads "op" (std factory) or "cmd" (command factory) from ctx.
// finalizeReply() mutates a Pipeline's contextData into reply format.

#include "node_commands.h"

#include "ve/core/data.h"
#include "ve/core/command.h"
#include "ve/core/schema.h"
#include "ve/core/pipeline.h"
#include "ve/core/res.h"

namespace ve {
namespace service {

static std::string toJson(const Data& n)
{
    return schema::fromData<schema::JsonS>(&n, schema::JsonS::compact());
}

static std::string normalizePath(std::string path)
{
    while (!path.empty() && path.front() == VE_NODE_PATH_SEP) path.erase(path.begin());
    return path;
}

// ============================================================================
// Command implementations — Proc(ctx, params, data)
// ============================================================================
namespace op {

static Session* session(Data* ctx) { return ctx->get("_session").as<Session*>(); }
static Data*    root(Data* ctx)    { return session(ctx)->root; }

static Result get(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    data->at("value")->set(target->get());
    return Result::ok();
}

static Result set(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    Data* vn = params->find("value");
    if (!vn) return Result::fail(ERR_INVALID, "value required");
    Data* target = r->at(params->get("path").toString());
    target->copy(vn);
    data->set("path", target->path(r));
    return Result::ok();
}

static Result import_(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    Data* tree = params->find("tree");
    if (!tree) return Result::fail(ERR_INVALID, "tree required");
    int flags = (params->get("insert").toBool(true)   ? Data::COPY_INSERT  : 0)
              | (params->get("replace").toBool(true)  ? Data::COPY_REPLACE : 0)
              | (params->get("remove").toBool(false)  ? Data::COPY_REMOVE  : 0)
              | (params->get("update").toBool(false)  ? Data::COPY_UPDATE  : 0);
    if (params->find("flags")) flags = params->get("flags").toInt(flags);
    Data* target = r->at(params->get("path").toString());
    target->copy(tree, flags);
    data->set("path", target->path(r));
    return Result::ok();
}

static Result export_(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    std::string format = params->get("format").toString();
    if (!format.empty()) {
        if (!schema::hasSchemaFormat(format)) return Result::fail(ERR_INVALID, "unknown format: " + format);
        if (format == "bin") return Result::fail(ERR_UNSUPPORTED, "bin is not a text format");
        data->set("format", format);
        data->set("text", schema::schemaFromData(format, target, params));
        return Result::ok();
    }
    data->at("tree")->copy(target, Data::COPY_DEFAULT, params->get("depth").toInt(-1));
    return Result::ok();
}

// meta fields, shared by meta and children(meta:true)
static void setMeta(Data* out, const Data* n)
{
    out->set("type", Var::typeName(n->get().type()));
    out->set("count", n->count());
}

static Result meta(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    setMeta(data, target);
    return Result::ok();
}

static Result children(Data* ctx, Data* params, Data* out)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    const int offset = params->get("offset").toInt(0);
    const int limit = params->get("limit").toInt(-1);
    const bool with_value = params->get("value").toBool(false);
    const bool with_meta  = params->get("meta").toBool(false);
    Data* list = out->at("children");
    auto entries = target->childEntries(offset, limit);
    if (entries.empty()) return Result::ok();
    list->reserve(entries.sizeAsInt(), 0);
    for (const auto& entry : entries) {
        Data* item = list->append();
        item->set("key", entry.key);
        if (with_value && entry.data) item->at("value")->set(entry.data->get());
        if (with_meta && entry.data) setMeta(item, entry.data);
    }
    return Result::ok();
}

static Result erase(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = params->get("path").toString();
    if (path.empty()) return Result::fail(ERR_INVALID, "cannot erase root");
    if (!r->erase(path)) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    data->set("path", path);
    return Result::ok();
}

static Result reorder(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);

    const bool hasFrom = params->find("from") != nullptr;
    const bool hasTo   = params->find("to") != nullptr;
    Data* orderNode    = params->find("order");

    bool changed = false;
    if (hasFrom || hasTo) {
        if (!hasFrom || !hasTo) return Result::fail(ERR_INVALID, "both from and to required");
        const Var fv = params->get("from");
        const Var tv = params->get("to");
        if (!fv.isInt() || !tv.isInt()) return Result::fail(ERR_INVALID, "from and to must be integers");
        const int sz = target->count();
        int from = fv.toInt();
        int to   = tv.toInt();
        if (from < 0) from += sz;
        if (to < 0) to += sz;
        if (sz == 0 || from < 0 || from >= sz || to < 0 || to >= sz) {
            return Result::fail(ERR_INVALID, "index out of range");
        }
        changed = target->reorder(from, to);
    } else if (orderNode) {
        Data::Datas picked;
        if (!orderNode->empty()) {
            if (!orderNode->child(0)->name().empty()) {
                return Result::fail(ERR_INVALID, "order must be an array");
            }
            picked.reserve(static_cast<size_t>(orderNode->count()));
            for (auto* item : *orderNode) {
                const Var v = item->get();
                if (v.isInt()) {
                    if (auto* c = target->child(v.toInt())) picked.push_back(c);
                } else if (v.isString()) {
                    const std::string k = v.toString();
                    if (!k.empty()) {
                        if (auto* c = static_cast<const Data*>(target)->atKey(k)) picked.push_back(c);
                    }
                } else {
                    return Result::fail(ERR_INVALID, "order items must be keys or indices");
                }
            }
        } else if (orderNode->get().isList() && !orderNode->get().toList().empty()) {
            const auto& list = orderNode->get().toList();
            picked.reserve(list.size());
            for (const auto& v : list) {
                if (v.isInt()) {
                    if (auto* c = target->child(v.toInt())) picked.push_back(c);
                } else if (v.isString()) {
                    const std::string k = v.toString();
                    if (!k.empty()) {
                        if (auto* c = static_cast<const Data*>(target)->atKey(k)) picked.push_back(c);
                    }
                } else {
                    return Result::fail(ERR_INVALID, "order items must be keys or indices");
                }
            }
        } else {
            return Result::fail(ERR_INVALID, "order must be a non-empty array");
        }
        changed = target->reorder(picked);
    } else {
        return Result::fail(ERR_INVALID, "from/to or order required");
    }

    data->set("path", target->path(r));
    data->set("changed", changed);
    return Result::ok();
}

static Result trigger(Data* ctx, Data* params, Data*)
{
    Data* r = root(ctx);
    std::string path = params->get("path").toString();
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    Var value = target->get();
    target->trigger<Data::DATA_CHANGED>(value, value);
    return Result::ok();
}

static Result subscribe(Data* ctx, Data* params, Data* data)
{
    Session* s = session(ctx);
    if (!s->send) return Result::fail(ERR_UNSUPPORTED, "subscribe not supported");
    Data* r = s->root;
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    int depth = params->get("depth").toInt(-1);

    auto emit = [s, r, target, depth](const Var& new_v, const Var&) {
        Data event;
        event.set("event", "data.changed");
        event.set("path", target->path(r));
        if (depth == 0 || target->empty())
            event.at("data")->set(new_v);
        else
            event.at("data")->copy(target, Data::COPY_DEFAULT, depth);
        s->send(toJson(event));
    };

    if (params->get("once").toBool(false)) {
        target->once<Data::DATA_CHANGED>(s, emit);
    } else {
        target->onChanged(s, emit);
    }

    if (params->get("immediate").toBool(false))
        data->copy(target, Data::COPY_DEFAULT, depth);

    return Result::ok();
}

static Result unsubscribe(Data* ctx, Data* params, Data*)
{
    Session* s = session(ctx);
    Data* r = s->root;
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    target->disconnect(s);
    return Result::ok();
}

static Result commandList(Data*, Data*, Data* data)
{
    Data* commands = data->at("commands");
    for (const auto& key : command::factory().keys()) {
        Data* item = commands->append();
        item->set("name", key);
        item->set("help", command::description(key));
    }
    return Result::ok();
}

// Self-description: the command's instruction subtree (description / usage /
// input_schema / output_schema). Looks up service/op factory first, then cmd factory.
static Result describe(Data*, Data* params, Data* data)
{
    std::string name = params->get("name").toString();
    if (name.empty()) return Result::fail(ERR_INVALID, "name required");

    const Factory& sf = factory::at("service/op");
    const Factory& cf = command::factory();
    Data* n = sf.data(name, VE_FACTORY_KEY_SEP);
    if (!n || !n->get().isCallable()) n = cf.data(name, VE_FACTORY_KEY_SEP);
    if (!n || !n->get().isCallable()) return Result::fail(ERR_NOT_FOUND, "not found: " + name);

    data->set("name", name);
    data->copy(n->find("instruction"));
    // Expand local #/definitions $ref so clients see concrete schemas.
    // Prefer the factory that actually owns the command node.
    Data* root = (sf.data(name, VE_FACTORY_KEY_SEP) == n) ? sf.data() : cf.data();
    command::resolveSchemas(data, root);
    return Result::ok();
}

} // namespace op

// ============================================================================
// Registration + helpers
// ============================================================================

// Command docs (description / usage / input_schema / output_schema) are embedded
// via ve_embed_files and parsed once; each command's instruction subtree is attached
// to its registered node at <key>/instruction.
VE_API void registerNodeCommands(Factory& op_f)
{
    auto R = [&](const char* key, auto callable) { op_f.reg(key, std::move(Var::callable(callable))); };

    R("get",         op::get);
    R("set",         op::set);
    R("export",      op::export_);
    R("import",      op::import_);
    R("meta",        op::meta);
    R("children",    op::children);
    R("erase",       op::erase);
    R("reorder",     op::reorder);
    R("trigger",     op::trigger);
    R("subscribe",   op::subscribe);
    R("unsubscribe", op::unsubscribe);
    R("commands",    op::commandList);
    R("describe",    op::describe);
}

CmdRef resolveCmd(Data* ctx)
{
    std::string op = ctx->get("op").toString();
    if (!op.empty()) {
        Factory& f = factory::at("service/op");
        return {f.has(op) ? &f : nullptr, op};
    }
    std::string cmd = ctx->get("cmd").toString();
    if (!cmd.empty()) {
        Factory& f = command::factory();
        return {f.has(cmd) ? &f : nullptr, cmd};
    }
    return {nullptr, {}};
}

static bool formatReply(Data* ctx, const Result& result)
{
    if (result.isAccepted()) return false;
    ctx->erase("op");
    ctx->erase("cmd");
    ctx->erase("batch");
    ctx->erase("params");
    ctx->erase("async");
    ctx->set("code", static_cast<std::int64_t>(result.code()));
    if (result.isError()) {
        ctx->erase("data");
        if (!result.message().empty())
            ctx->set("message", result.message());
    }
    return true;
}

bool finalizeReply(Pipeline& pipe)
{
    return formatReply(pipe.contextData(), pipe.result());
}

Result executeNodeRequest(Pipeline pipe, const std::shared_ptr<Session>& session, NodeReply reply,
                          bool push_async_result)
{
    Data* ctx = pipe.contextData();
    ctx->set("_session", Var::ptr(session.get()));
    const bool background = ctx->get("async").toBool(false);
    std::vector<Command> commands;
    auto add = [&](Data* item, Data* out) {
        auto ref = resolveCmd(item);
        if (!ref.factory) {
            ctx->erase("batch");
            ctx->set("code", int64_t(ref.key.empty() ? ERR_INVALID : ERR_NOT_FOUND));
            ctx->set("message", ref.key.empty() ? std::string("op or cmd required") : "unknown: " + ref.key);
            reply(*ctx);
            return false;
        }
        Command command = command::create(*ref.factory, ref.key);
        command.setContextDatas(ctx, item->at("params"), out);
        if (background && !command.loop()) command.setLoop(loop::current());
        if (!background && command.loop() == loop::current()) command.setLoop(nullptr);
        commands.push_back(std::move(command));
        return true;
    };
    if (Data* batch = ctx->find("batch")) {
        Data* out = ctx->at("data");
        for (auto* item : batch->children())
            if (!add(item, out->append())) return Result::fail(ctx->get("code").toInt(), ctx->get("message").toString());
    } else if (!add(ctx, ctx->at("data"))) {
        return Result::fail(ctx->get("code").toInt(), ctx->get("message").toString());
    }

    if (!background) {
        Result result = Result::ok();
        // Advance on the connection thread so an unbound batch step cannot
        // inherit the registered loop of the preceding step.
        for (auto& command : commands) {
            std::promise<Result> completed;
            auto finished = completed.get_future();
            command.call([&completed](Command& command) { completed.set_value(command.result()); });
            result = finished.get();
            if (!result.isSuccess()) break;
        }
        if (formatReply(ctx, result)) reply(*ctx);
        return result;
    }

    for (auto& command : commands) pipe.add(std::move(command));
    // HTTP has a single acknowledgement response. Its response callback must
    // not be retained by the background command after the handler returns.
    NodeReply result_reply = push_async_result ? reply : NodeReply{};
    auto token = session->beginAsync();
    pipe.onFinished(nullptr, [session, token, result_reply](Pipeline& pipe) {
        if (finalizeReply(pipe) && result_reply) result_reply(*pipe.contextData());
    });
    Data accepted;
    if (auto id = ctx->find("id")) accepted.at("id")->copy(id);
    accepted.set("code", 0);
    accepted.set("accepted", true);
    reply(accepted);
    pipe.async();
    return Result::accept();
}

} // namespace service
} // namespace ve
