#include "ve/qt/data_qobject.h"
#include "ve/qt/data_signal_bridge.h"

#include "ve/core/data.h"

namespace ve {

DataQObject::DataQObject(Data* data, QObject* parent)
    : QObject(parent)
    , bridge_(std::make_unique<DataSignalBridge>(
          this,
          [this](const QVariant& nv, const QVariant& ov) { emit dataValueChanged(nv, ov); },
          [this](const QString& key, int overlap) { emit dataChildAdded(key, overlap); },
          [this](const QString& key, int overlap) { emit dataChildRemoved(key, overlap); },
          [this]() { emit dataChildReordered(); }))
    , data_(data)
{
    bridge_->attach(data_);
}

DataQObject::~DataQObject() = default;

} // namespace ve
