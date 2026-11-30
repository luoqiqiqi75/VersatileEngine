// ----------------------------------------------------------------------------
// schema_qt.h — ve::schema QJsonS / QVariantS format structs + helpers
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/data.h"
#include "ve/core/schema.h"
#include "ve/qt/var_qt.h"

#include <QJsonDocument>
#include <QJsonValue>
#include <QVariant>

namespace ve::schema {

struct QJsonS
{
    struct ExportOptions { bool auto_ignore = true; };

    VE_API static QJsonValue fromData(const Data* d);
    VE_API static QJsonValue fromData(const Data* d, const ExportOptions& options);
    VE_API static bool toData(Data* d, const QJsonValue& data);
    VE_API static bool toData(Data* d, const QJsonValue& data, int copy_flags);
};

struct QVariantS
{
    struct ExportOptions { bool auto_ignore = true; };

    VE_API static QVariant fromData(const Data* d);
    VE_API static QVariant fromData(const Data* d, const ExportOptions& options);
    VE_API static bool toData(Data* d, const QVariant& data);
    VE_API static bool toData(Data* d, const QVariant& data, int copy_flags);
};

} // namespace ve::schema

// --- Convenience helpers ---------------------------------------------------

namespace ve::qt {

inline QJsonDocument dataToQJsonDoc(const ve::Data* d, int indent = 2)
{
    const QJsonValue jv = ve::schema::fromData<ve::schema::QJsonS>(d);
    if (jv.isObject()) {
        return QJsonDocument(jv.toObject());
    }
    if (jv.isArray()) {
        return QJsonDocument(jv.toArray());
    }
    // scalar: wrap in object
    QJsonObject obj;
    obj["_value"] = jv;
    return QJsonDocument(obj);
}

inline bool importQJsonInto(ve::Data* d, const QJsonDocument& doc)
{
    QJsonValue jv;
    if (doc.isObject()) {
        jv = doc.object();
    } else if (doc.isArray()) {
        jv = doc.array();
    }
    return ve::schema::toData<ve::schema::QJsonS>(d, jv);
}

} // namespace ve::qt
