// ----------------------------------------------------------------------------
// data_signal_bridge.h — shared Data signal -> Qt thread marshaling
// ----------------------------------------------------------------------------
#pragma once

#include "ve/global.h"

#include <QObject>
#include <QVariant>
#include <functional>
#include <memory>

namespace ve {

class Data;

class VE_API DataSignalBridge
{
public:
    using ChangedFn   = std::function<void(const QVariant& newVal, const QVariant& oldVal)>;
    using ChildFn     = std::function<void(const QString& key, int overlap)>;
    using ReorderedFn = std::function<void()>;

    explicit DataSignalBridge(QObject* target,
                              ChangedFn onChanged = {},
                              ChildFn onAdded = {},
                              ChildFn onRemoved = {},
                              ReorderedFn onReordered = {});
    ~DataSignalBridge();

    void attach(Data* data);
    void detach();

    Data* data() const;

    ChangedFn   onChanged;
    ChildFn     onAdded;
    ChildFn     onRemoved;
    ReorderedFn onReordered;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ve
