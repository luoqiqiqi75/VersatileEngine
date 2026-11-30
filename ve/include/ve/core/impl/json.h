// ----------------------------------------------------------------------------
// ve/core/impl/json.h — JSON serialization for Var and Data
// ----------------------------------------------------------------------------
// Internal API. Used by service layer (terminal, http, ws).
// Parse side uses simdjson on-demand; stringify is pure C++.
//
// Data export (exportTree): leaf nodes use Var JSON; non-leaf shape is decided by the first child:
//   - no children: serialize node value (or null if Var is NONE / isNull()).
//   - first child has a non-empty name: JSON object (named keys, optional "_value", "" for anonymous children).
//     Repeated named siblings are not representable in JSON and only the first one is exported.
//   - first child has an empty name: JSON array (children in order, names ignored).
// Parse/import follows unique-key schema semantics. Repeated object keys overwrite earlier ones.
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/var.h"

namespace ve {

class Data;

namespace impl::json {

// Var <-> JSON string
VE_API std::string stringify(const Var& v);
VE_API Var         parse(const std::string& json);

// Data tree <-> JSON string
// importTree(copy_flags) performs merge-style import through Data::copy().
struct ExportOpts
{
    int         indent      = 2;     // spaces per level; 0 = no indent
    bool        auto_ignore = true;  // skip "_"-prefixed children
    std::string newline     = "\n";  // between lines; "" = single-line output
    std::string tail        = "\n";  // appended once after the document
    int         depth       = -1;    // -1 = unlimited, 0 = value only, 1 = direct children
    int         decimal_places = -1; // <0 = shortest roundtrip; otherwise fractional digits (capped at 324), trim zeros; abs>=1e15 stays shortest
    double      zero_epsilon = 0.0;  // finite >0: abs(double) <= epsilon exports as 0, before rounding
};

VE_API std::string exportTree(const Data* d, const ExportOpts& opts = {});
VE_API bool        importTree(Data* d, const std::string& json);
VE_API bool        importTree(Data* d, const std::string& json, int copy_flags);

} // namespace json
} // namespace ve
