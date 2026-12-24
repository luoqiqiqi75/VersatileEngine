// ----------------------------------------------------------------------------
// data_qobject.h — forward ve::Data signals to Qt (QObject)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/global.h"

#include <QObject>
#include <QVariant>
#include <memory>

namespace ve {

class Data;
class DataSignalBridge;

class VE_API DataQObject : public QObject
{
    Q_OBJECT

public:
    explicit DataQObject(Data* data, QObject* parent = nullptr);
    ~DataQObject() override;

    Data* watchedData() const { return data_; }

signals:
    void dataValueChanged(const QVariant& newValue, const QVariant& oldValue);
    void dataChildAdded(const QString& key, int overlap);
    void dataChildRemoved(const QString& key, int overlap);
    void dataChildReordered();

private:
    std::unique_ptr<DataSignalBridge> bridge_;
    Data* data_ = nullptr;
};

} // namespace ve
