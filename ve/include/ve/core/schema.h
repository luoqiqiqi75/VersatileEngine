// ----------------------------------------------------------------------------
// schema.h — Schema definition + format-based Data serialization
// ----------------------------------------------------------------------------
// SchemaField / Schema: describe the expected structure of a Data subtree.
// schema::fromData<F> / toData<F>: forward to F::fromData / F::toData.
//
// Format structs: schema::JsonS, BinS, XmlS, VarS, MdS
// Runtime extension: schema::registerSchemaFormat() for plugin formats.
// ----------------------------------------------------------------------------
#pragma once

#include "var.h"

namespace ve {

class Data;

// --- SchemaField / Schema --------------------------------------------------

struct SchemaField
{
    std::string name;
    std::shared_ptr<struct Schema> sub;

    SchemaField(const std::string& n) : name(n) {}
    SchemaField(std::string n, std::shared_ptr<struct Schema> s)
        : name(std::move(n)), sub(std::move(s)) {}
};

struct VE_API Schema
{
    Vector<SchemaField> fields;

    Schema() = default;
    Schema(std::initializer_list<SchemaField> f) : fields(f.begin(), f.end()) {}

    static std::shared_ptr<Schema> create(std::initializer_list<SchemaField> f)
    { return std::make_shared<Schema>(f); }

    int fieldCount() const { return static_cast<int>(fields.size()); }
    void build(Data* d) const;
};

// --- Format structs --------------------------------------------------------

namespace schema {

struct JsonS
{
    struct ExportOptions
    {
        int         indent      = 2;     // spaces per level
        bool        auto_ignore = true;  // skip "_"-prefixed children
        std::string newline     = "\n";  // between lines; "" = single-line output
        std::string tail        = "\n";  // appended once after the document
        int         depth       = -1;    // -1 = unlimited, 0 = value only, 1 = direct children
        int         decimal_places = -1; // <0 = shortest roundtrip; otherwise fractional digits (capped at 324), trim zeros; abs>=1e15 stays shortest
        double      zero_epsilon = 0.0;  // finite >0: abs(double) <= epsilon exports as 0, before rounding

        // Read fields from opts children by name; null = defaults.
        VE_API static ExportOptions fromData(const Data* opts);
    };
    // Single-line, no trailing newline: for framed transports.
    static ExportOptions compact() { return {0, true, "", "", -1}; }

    VE_API static std::string fromData(const Data* d, int indent = 2);
    VE_API static std::string fromData(const Data* d, const ExportOptions& options);
    VE_API static bool        toData(Data* d, const std::string& data);
    VE_API static bool        toData(Data* d, const std::string& data, int copy_flags);
};

struct BinS
{
    struct ExportOptions
    {
        bool auto_ignore = true;
        bool compress    = false;
        bool checksum    = false;

        VE_API static ExportOptions fromData(const Data* opts);
    };

    VE_API static Bytes fromData(const Data* d);
    VE_API static Bytes fromData(const Data* d, const ExportOptions& options);
    VE_API static bool  toData(Data* d, const uint8_t* data, size_t len);
    VE_API static bool  toData(Data* d, const uint8_t* data, size_t len, int copy_flags);
};

struct XmlS
{
    struct ExportOptions
    {
        int         indent      = 2;
        bool        auto_ignore = true;
        std::string newline     = "\n";
        std::string tail        = "\n";
        int         depth       = -1;    // -1 = unlimited, 0 = value only, 1 = direct children

        VE_API static ExportOptions fromData(const Data* opts);
    };
    static ExportOptions compact() { return {0, true, "", "", -1}; }

    VE_API static std::string fromData(const Data* d, int indent = 2);
    VE_API static std::string fromData(const Data* d, const ExportOptions& options);
    VE_API static bool        toData(Data* d, const std::string& data);
    VE_API static bool        toData(Data* d, const std::string& data, int copy_flags);
};

struct VarS
{
    struct ExportOptions { bool auto_ignore = true; };

    VE_API static Var  fromData(const Data* d);
    VE_API static Var  fromData(const Data* d, const ExportOptions& options);
    VE_API static bool toData(Data* d, const Var& data);
    VE_API static bool toData(Data* d, const Var& data, int copy_flags);
};

struct MdS
{
    struct ExportOptions
    {
        bool auto_ignore = true;
        int  depth       = -1;  // -1 = unlimited, 0 = preamble only, 1 = top headings

        VE_API static ExportOptions fromData(const Data* opts);
    };

    VE_API static std::string fromData(const Data* d);
    VE_API static std::string fromData(const Data* d, const ExportOptions& options);
    VE_API static bool        toData(Data* d, const std::string& data);
    VE_API static bool        toData(Data* d, const std::string& data, int copy_flags);
};

// --- Convenience wrappers --------------------------------------------------

template<typename Format, typename... Args>
auto fromData(const Data* d, Args&&... args)
    -> decltype(Format::fromData(d, std::forward<Args>(args)...))
{
    return Format::fromData(d, std::forward<Args>(args)...);
}

template<typename Format, typename... Args>
bool toData(Data* d, Args&&... args)
{
    return Format::toData(d, std::forward<Args>(args)...);
}

// --- Runtime format registry ---------------------------------------------

struct VE_API SchemaFormatHandler
{
    std::function<std::string(const Data* d, const Data* opts)> fromDataFn;
    std::function<bool(Data*, const std::string&)> toDataFn;
};

VE_API void registerSchemaFormat(const std::string& name, SchemaFormatHandler handler);
VE_API bool hasSchemaFormat(const std::string& name);
VE_API std::vector<std::string> schemaFormatNames();
// opts: format-specific export options as child nodes; null = defaults.
VE_API std::string schemaFromData(const std::string& name, const Data* d, const Data* opts = nullptr);
VE_API bool schemaToData(const std::string& name, Data* d, const std::string& data);

} // namespace schema
} // namespace ve
