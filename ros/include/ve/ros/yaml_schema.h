#pragma once

#include "ve/core/schema.h"

#include <yaml-cpp/yaml.h>

namespace ve::ros::yaml {

VE_API YAML::Node varToYaml(const Var& v);
VE_API Var        yamlToVar(const YAML::Node& yn);

VE_API YAML::Node dataToYaml(Data* n);
VE_API void       yamlToData(const YAML::Node& yn, Data* n);

VE_API std::string encode(const Var& v);
VE_API std::string encode(Data* n);
VE_API Var         decode(const std::string& yaml_str);

} // namespace ve::ros::yaml

namespace ve::schema {

// YAML's compact form is flow style ({a: 1, b: [2, 3]}), not a line-ending change.
struct YamlS
{
    struct ExportOptions
    {
        int  indent = 2;
        bool flow   = false;  // true = single-line flow style
    };
    static ExportOptions compact() { return {2, true}; }

    VE_API static std::string fromData(const Data* d, int indent = 2);
    VE_API static std::string fromData(const Data* d, const ExportOptions& options);
    VE_API static bool toData(Data* d, const std::string& data);
    VE_API static bool toData(Data* d, const std::string& data, int copy_flags);
};

} // namespace ve::schema
