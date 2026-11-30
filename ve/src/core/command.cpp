// command.cpp - Command instance and command factory helpers

#include "ve/core/command.h"
#include "ve/core/schema.h"

#include "parse_util.h"

#include <algorithm>
#include <exception>
#include <unordered_set>

namespace ve {

struct Command::Private
{
    Loop* l = nullptr;

    Data* ctx_d = nullptr;
    Data* in_d = nullptr;
    Data* out_d = nullptr;

    Data internal_ctx_d;

    Result r;
};

Command::Command(Data* factory_d, Data* ctx_d, Data* in_d, Data* out_d) : DataRef(factory_d), _p(std::make_shared<Private>())
{
    _p->r = Result::fail(-0xff01, "command invalid");
    if (factory_d) {
        _p->l = factory_d->get("loop").as<Loop*>();
    }
    setContextDatas(ctx_d, in_d, out_d);
}

Command::~Command() = default;

Data* Command::contextData() const { return _p->ctx_d; }
Data* Command::inputData() const { return _p->in_d; }
Data* Command::outputData() const { return _p->out_d; }

Command& Command::setContextDatas(Data* ctx_d, Data* in_d, Data* out_d)
{
    _p->ctx_d = ctx_d ? ctx_d : &_p->internal_ctx_d;
    _p->in_d = in_d ? in_d : _p->ctx_d->at("in");
    _p->out_d = out_d ? out_d : _p->ctx_d->at("out");
    return *this;
}

bool Command::valid() const
{
    return data() != nullptr && data()->get().isCallable()
        && _p->ctx_d != nullptr && _p->in_d != nullptr && _p->out_d != nullptr;
}

Command& Command::run()
{
    if (!valid()) { _p->r = Result::fail("command invalid"); return *this; }
    try {
        _p->r = data()->get().invoke(_p->ctx_d, _p->in_d, _p->out_d).as<Result>();
    } catch (const std::exception& e) {
        _p->r = Result::fail(e.what());
    } catch (...) {
        _p->r = Result::fail("unknown exception");
    }
    return *this;
}

Loop* Command::loop() const { return _p->l; }
void Command::setLoop(Loop* l) { _p->l = l; }

Result Command::result() const { return _p->r; }

void Command::call(Callback cb, Loop* cb_loop) const
{
    auto task = [c = *this, cb, cb_l = cb_loop]() mutable {
        c.run(); // proc exec in l
        if (cb_l) {
            cb_l->post([cb, c]() mutable { if (cb) cb(c); }); // callback exec in loop
        } else if (cb) {
            cb(c); // callback exec in l
        }
    };
    _p->l ? _p->l->post(task) : task();
}

namespace command {

Factory& factory()
{
    return factory::at("cmd");
}

static Var::Type schemaVarType(const std::string& t)
{
    if (t == "string")  return Var::STRING;
    if (t == "integer") return Var::INT;
    if (t == "number")  return Var::DOUBLE;
    if (t == "boolean") return Var::BOOL;
    return Var::NONE;
}

std::string description(const Factory& f, const std::string& key)
{
    auto i_d = instruction(f, key);
    return i_d ? i_d->get("description").toString() : std::string{};
}

std::string usage(const Factory& f, const std::string& key)
{
    Data* d = instruction(f, key);
    if (!d) return key;

    std::string u = d->get("usage").toString();
    if (!u.empty()) return u;

    // Follow local $ref so usage matches terminal bind.
    Data* schema = inputSchema(f, key);
    Data* props  = schema ? schema->find("properties") : nullptr;
    if (!props) return key;

    std::unordered_set<std::string> required;
    if (Data* req = schema->find("required"))
        for (Data* c : req->children()) required.insert(c->get().toString());

    std::string out = key;
    for (Data* p : props->children()) {
        const std::string& name = p->name();
        out += required.count(name) ? " <" + name + ">" : " [" + name + "]";
    }
    return out;
}

bool bind(const Factory& f, const std::string& key, const Strings& tokens, Data* in, std::string* err)
{
    if (!in) { if (err) *err = "no input node"; return false; }

    // inputSchema() resolves #/definitions/... against the factory root so
    // instruction authors can keep JSON Schema $ref without breaking REPL bind.
    Data* schema = inputSchema(f, key);
    Data* props  = schema ? schema->find("properties") : nullptr;
    if (!props) return true;

    parse::Flags fl = parse::parseFlags(tokens, 0);

    std::unordered_set<std::string> required;
    if (Data* req = schema->find("required"))
        for (Data* c : req->children()) required.insert(c->get().toString());

    int posCursor = 0;
    for (Data* p : props->children()) {
        const std::string& name = p->name();
        Var::Type vt = schemaVarType(p->get("type").toString());

        std::string raw;
        bool have = false;
        if (fl.has(name)) {
            have = true;
            raw = fl.get(name);
            if (vt == Var::BOOL && raw.empty()) raw = "true";
        } else if (posCursor < fl.posCount()) {
            have = true;
            raw = fl.pos(posCursor++);
        }
        if (have) in->set(name, parse::parseValueAs(raw, vt));
    }

    for (const auto& r : required) {
        if (!in->find(r)) {
            if (err) *err = "missing required argument: " + r;
            return false;
        }
    }
    return true;
}

bool bindJson(const std::string& json, Data* in, std::string* err)
{
    if (!in) { if (err) *err = "no input node"; return false; }
    if (!schema::toData<schema::JsonS>(in, json)) {
        if (err) *err = "invalid JSON";
        return false;
    }
    return true;
}

Data* resolveSchema(Data* schema, Data* root, int depth)
{
    if (!schema) return nullptr;
    if (depth <= 0) return schema;

    // Prefer concrete schema when both exist (hot-patch / partial merge)
    if (schema->find("properties")) return schema;

    const std::string ref = schema->get("$ref").toString();
    if (ref.empty()) return schema;

    // Only local document refs: #/path/to/def
    if (ref.size() < 2 || ref[0] != '#' || ref[1] != '/') return schema;
    if (!root) return schema;

    const std::string path = ref.substr(2); // definitions/foo
    Data* target = root->find(path);
    if (!target) return schema;

    // One level of indirection only, or recurse with depth limit
    return resolveSchema(target, root, depth - 1);
}

Data* inputSchema(const Factory& f, const std::string& key)
{
    Data* d = instruction(f, key);
    if (!d) return nullptr;
    Data* schema = d->find("input_schema");
    if (!schema) return nullptr;
    return resolveSchema(schema, f.data(), 8);
}

Data* outputSchema(const Factory& f, const std::string& key)
{
    Data* d = instruction(f, key);
    if (!d) return nullptr;
    Data* schema = d->find("output_schema");
    if (!schema) return nullptr;
    return resolveSchema(schema, f.data(), 8);
}

void resolveSchemas(Data* d, Data* root, int depth)
{
    if (!d || !root || depth <= 0) return;

    // Expand only the schema slots used by command instructions. Do not walk
    // into property trees (those may contain nested $ref for documentation).
    auto expand = [&](const char* slot) {
        Data* slot_d = d->find(slot);
        if (!slot_d) return;
        Data* resolved = resolveSchema(slot_d, root, depth);
        if (!resolved || resolved == slot_d) return;
        d->erase(slot);
        d->at(slot)->copy(resolved);
    };
    expand("input_schema");
    expand("output_schema");
}

} // namespace command

} // namespace ve
