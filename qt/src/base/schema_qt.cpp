// schema_qt.cpp — QJsonS / QVariantS format implementation
#include "ve/qt/schema_qt.h"

namespace ve::schema {

// ============================================================================
// QJsonS — delegates to VarS via varToQJsonValue / qJsonValueToVar
// ============================================================================

QJsonValue QJsonS::fromData(const Data* d)
{
    return fromData(d, {});
}

QJsonValue QJsonS::fromData(const Data* d, const ExportOptions& options)
{
    const Var v = VarS::fromData(d, {options.auto_ignore});
    return qt::varToQJsonValue(v);
}

bool QJsonS::toData(Data* d, const QJsonValue& data)
{
    return toData(d, data, Data::COPY_DEFAULT);
}

bool QJsonS::toData(Data* d, const QJsonValue& data, int copy_flags)
{
    if (!d) {
        return false;
    }
    const Var v = qt::qJsonValueToVar(data);
    return VarS::toData(d, v, copy_flags);
}

// ============================================================================
// QVariantS — delegates to VarS via varToQVariant / qVariantToVar
// ============================================================================

QVariant QVariantS::fromData(const Data* d)
{
    return fromData(d, {});
}

QVariant QVariantS::fromData(const Data* d, const ExportOptions& options)
{
    const Var v = VarS::fromData(d, {options.auto_ignore});
    return qt::varToQVariant(v);
}

bool QVariantS::toData(Data* d, const QVariant& data)
{
    return toData(d, data, Data::COPY_DEFAULT);
}

bool QVariantS::toData(Data* d, const QVariant& data, int copy_flags)
{
    if (!d) {
        return false;
    }
    const Var v = qt::qVariantToVar(data);
    return VarS::toData(d, v, copy_flags);
}

} // namespace ve::schema
