// ----------------------------------------------------------------------------
// schema.cpp — Schema::build + format export/import implementations
// ----------------------------------------------------------------------------
#include "ve/core/schema.h"
#include "ve/core/data.h"
#include "ve/core/impl/json.h"
#include "ve/core/impl/bin.h"
#include "ve/core/impl/xml.h"
#include "ve/core/impl/md.h"

namespace ve {

// ============================================================================
// Schema::build
// ============================================================================

void Schema::build(Data* d) const
{
    if (!d) return;
    d->reserve(static_cast<int>(fields.size()));
    for (auto& f : fields) {
        if (f.sub) f.sub->build(d->append(f.name));
    }
}

// ============================================================================
// JsonS
// ============================================================================

namespace schema {

JsonS::ExportOptions JsonS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions o;
    if (!opts) return o;
    o.indent         = opts->get("indent").toInt(o.indent);
    o.auto_ignore    = opts->get("auto_ignore").toBool(o.auto_ignore);
    o.newline        = opts->get("newline").toString(o.newline);
    o.tail           = opts->get("tail").toString(o.tail);
    o.depth          = opts->get("depth").toInt(o.depth);
    o.decimal_places = opts->get("decimal_places").toInt(o.decimal_places);
    o.zero_epsilon   = opts->get("zero_epsilon").toDouble(o.zero_epsilon);
    return o;
}

std::string JsonS::fromData(const Data* d, int indent)
{
    ExportOptions o;
    o.indent = indent;
    return fromData(d, o);
}

std::string JsonS::fromData(const Data* d, const JsonS::ExportOptions& options)
{
    impl::json::ExportOpts o;
    o.indent      = options.indent;
    o.auto_ignore = options.auto_ignore;
    o.newline     = options.newline;
    o.tail        = options.tail;
    o.depth       = options.depth;
    o.decimal_places = options.decimal_places;
    o.zero_epsilon = options.zero_epsilon;
    return impl::json::exportTree(d, o);
}

bool JsonS::toData(Data* d, const std::string& data)
{
    return impl::json::importTree(d, data);
}

bool JsonS::toData(Data* d, const std::string& data, int copy_flags)
{
    return impl::json::importTree(d, data, copy_flags);
}

// ============================================================================
// BinS
// ============================================================================

BinS::ExportOptions BinS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions out;
    if (!opts) return out;
    if (auto* n = opts->find("auto_ignore")) out.auto_ignore = n->getBool(out.auto_ignore);
    if (auto* n = opts->find("compress"))    out.compress    = n->getBool(out.compress);
    if (auto* n = opts->find("checksum"))    out.checksum    = n->getBool(out.checksum);
    return out;
}

Bytes BinS::fromData(const Data* d)
{
    return impl::bin::exportTree(d);
}

Bytes BinS::fromData(const Data* d, const BinS::ExportOptions& options)
{
    return impl::bin::exportTree(d, options.auto_ignore, options.compress, options.checksum);
}

bool BinS::toData(Data* d, const uint8_t* data, size_t len)
{
    return impl::bin::importTree(d, data, len);
}

bool BinS::toData(Data* d, const uint8_t* data, size_t len, int copy_flags)
{
    return impl::bin::importTree(d, data, len, copy_flags);
}

// ============================================================================
// XmlS
// ============================================================================

XmlS::ExportOptions XmlS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions o;
    if (!opts) return o;
    o.indent      = opts->get("indent").toInt(o.indent);
    o.auto_ignore = opts->get("auto_ignore").toBool(o.auto_ignore);
    o.newline     = opts->get("newline").toString(o.newline);
    o.tail        = opts->get("tail").toString(o.tail);
    o.depth       = opts->get("depth").toInt(o.depth);
    return o;
}

std::string XmlS::fromData(const Data* d, int indent)
{
    ExportOptions o;
    o.indent = indent;
    return fromData(d, o);
}

std::string XmlS::fromData(const Data* d, const XmlS::ExportOptions& options)
{
    impl::xml::ExportOpts o;
    o.indent      = options.indent;
    o.auto_ignore = options.auto_ignore;
    o.newline     = options.newline;
    o.tail        = options.tail;
    o.depth       = options.depth;
    return impl::xml::exportTree(d, o);
}

bool XmlS::toData(Data* d, const std::string& data)
{
    return impl::xml::importTree(d, data);
}

bool XmlS::toData(Data* d, const std::string& data, int copy_flags)
{
    return impl::xml::importTree(d, data, copy_flags);
}

// ============================================================================
// VarS
// ============================================================================

static Var dataToVarImpl(const Data* d, const VarS::ExportOptions& options)
{
    if (!d) return Var();

    auto all_children = d->children();
    Vector<const Data*> visible_children;
    visible_children.reserve(all_children.sizeAsInt());
    for (auto* child : all_children) {
        if (options.auto_ignore && child && !child->name().empty() && child->name()[0] == '_') {
            continue;
        }
        visible_children.push_back(child);
    }

    const int nch = visible_children.sizeAsInt();
    if (nch == 0) {
        return d->get();
    }

    // First child has empty name => List
    if (visible_children[0]->name().empty()) {
        Var::ListV list;
        list.reserve(nch);
        for (auto* c : visible_children) {
            list.push_back(dataToVarImpl(c, options));
        }
        return Var(std::move(list));
    }

    // Otherwise => Dict
    Var::DictV dict;
    const bool hasVal = !d->get().isNull();
    
    if (hasVal) {
        dict["_value"] = d->get();
    }

    Strings names;
    Hash<Vector<const Data*>> named_groups;
    Vector<const Data*> anonymous_children;
    Hash<char> seen;
    for (auto* child : visible_children) {
        if (child->name().empty()) {
            anonymous_children.push_back(child);
            continue;
        }
        if (!seen.count(child->name())) {
            seen[child->name()] = 0;
            names.push_back(child->name());
        }
        named_groups[child->name()].push_back(child);
    }

    for (auto& nm : names) {
        auto& group = named_groups[nm];
        dict[nm] = dataToVarImpl(group[0], options);
    }

    if (!anonymous_children.empty()) {
        Var::ListV list;
        list.reserve(anonymous_children.size());
        for (auto* c : anonymous_children) {
            list.push_back(dataToVarImpl(c, options));
        }
        dict[""] = Var(std::move(list));
    }

    return Var(std::move(dict));
}

Var VarS::fromData(const Data* d)
{
    return fromData(d, VarS::ExportOptions{});
}

Var VarS::fromData(const Data* d, const VarS::ExportOptions& options)
{
    return dataToVarImpl(d, options);
}

static void resetDataContent(Data* d)
{
    if (!d) return;
    d->clear();
    d->set(Var());
}

static void clearAnonymousChildren(Data* d)
{
    if (!d) return;
    for (int i = d->count() - 1; i >= 0; --i) {
        auto* child = d->child(i);
        if (child && child->name().empty())
            d->remove(child);
    }
}

static Data* ensureSchemaChild(Data* d, const std::string& key)
{
    if (!d) return nullptr;

    while (d->count(key) > 1)
        d->remove(key, d->count(key) - 1);

    if (auto* child = d->child(key)) {
        resetDataContent(child);
        return child;
    }
    return d->append(key);
}

static void varToDataImpl(const Var& var, Data* d)
{
    if (!d) return;

    if (var.type() == Var::DICT) {
        auto& dict = var.toDict();
        for (auto& kv : dict) {
            if (kv.first == "_value") {
                d->set(kv.second);
            } else if (kv.first.empty()) {
                // Anonymous children list
                clearAnonymousChildren(d);
                if (kv.second.type() == Var::LIST) {
                    for (auto& elem : kv.second.toList()) {
                        varToDataImpl(elem, d->append());
                    }
                }
            } else {
                // Named child
                Data* c = ensureSchemaChild(d, kv.first);
                if (!c) continue;
                
                if (kv.second.type() == Var::LIST) {
                    for (auto& elem : kv.second.toList()) {
                        varToDataImpl(elem, c->append());
                    }
                } else {
                    varToDataImpl(kv.second, c);
                }
            }
        }
    } else if (var.type() == Var::LIST) {
        auto& list = var.toList();
        for (auto& elem : list) {
            varToDataImpl(elem, d->append());
        }
    } else {
        d->set(var);
    }
}

bool VarS::toData(Data* d, const Var& data)
{
    return toData(d, data, Data::COPY_DEFAULT);
}

bool VarS::toData(Data* d, const Var& data, int copy_flags)
{
    if (!d) return false;
    Data parsed("var_import");
    varToDataImpl(data, &parsed);
    d->copy(&parsed, copy_flags);
    return true;
}

// ============================================================================
// MdS
// ============================================================================

MdS::ExportOptions MdS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions o;
    if (!opts) return o;
    o.auto_ignore = opts->get("auto_ignore").toBool(o.auto_ignore);
    o.depth       = opts->get("depth").toInt(o.depth);
    return o;
}

std::string MdS::fromData(const Data* d)
{
    return fromData(d, ExportOptions{});
}

std::string MdS::fromData(const Data* d, const MdS::ExportOptions& options)
{
    return impl::md::exportTree(d, options.auto_ignore, options.depth);
}

bool MdS::toData(Data* d, const std::string& data)
{
    return impl::md::importTree(d, data);
}

bool MdS::toData(Data* d, const std::string& data, int copy_flags)
{
    return impl::md::importTree(d, data, copy_flags);
}

// ============================================================================
// Runtime format registry
// ============================================================================

static Hash<SchemaFormatHandler>& formatRegistry()
{
    static Hash<SchemaFormatHandler> registry;
    return registry;
}

// Auto-register built-in formats
static struct BuiltinFormatRegistrar {
    BuiltinFormatRegistrar() {
        // json
        registerSchemaFormat("json", {
            [](const Data* n, const Data* o) { return JsonS::fromData(n, JsonS::ExportOptions::fromData(o)); },
            [](Data* n, const std::string& d) { return impl::json::importTree(n, d); }
        });
        // xml
        registerSchemaFormat("xml", {
            [](const Data* n, const Data* o) { return XmlS::fromData(n, XmlS::ExportOptions::fromData(o)); },
            [](Data* n, const std::string& d) { return impl::xml::importTree(n, d); }
        });
        // md
        registerSchemaFormat("md", {
            [](const Data* n, const Data* o) { return MdS::fromData(n, MdS::ExportOptions::fromData(o)); },
            [](Data* n, const std::string& d) { return impl::md::importTree(n, d); }
        });
        registerSchemaFormat("dump", {
            [](const Data* n, const Data* o) { return n->dump(o ? o->get("depth").toInt(-1) : -1); },
            {}
        });
        // bin: unified VEBN flat indexed binary (optional transparent gzip)
        registerSchemaFormat("bin", {
            [](const Data* n, const Data* o) {
                auto bytes = BinS::fromData(n, BinS::ExportOptions::fromData(o));
                return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            },
            [](Data* n, const std::string& d) {
                return impl::bin::importTree(n, reinterpret_cast<const uint8_t*>(d.data()), d.size());
            }
        });
    }
} _builtinFormatRegistrar;

void registerSchemaFormat(const std::string& name, SchemaFormatHandler handler)
{
    formatRegistry()[name] = std::move(handler);
}

bool hasSchemaFormat(const std::string& name)
{
    return formatRegistry().count(name) > 0;
}

std::vector<std::string> schemaFormatNames()
{
    std::vector<std::string> names;
    for (auto& [k, _] : formatRegistry())
        names.push_back(k);
    return names;
}

std::string schemaFromData(const std::string& name, const Data* d, const Data* opts)
{
    auto& reg = formatRegistry();
    auto it = reg.find(name);
    return it == reg.end() ? std::string() : it->second.fromDataFn(d, opts);
}

bool schemaToData(const std::string& name, Data* d, const std::string& data)
{
    auto& reg = formatRegistry();
    auto it = reg.find(name);
    return it != reg.end() && it->second.toDataFn && it->second.toDataFn(d, data);
}

} // namespace schema
} // namespace ve
