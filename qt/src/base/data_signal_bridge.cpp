#include "ve/qt/data_signal_bridge.h"

#include "ve/core/data.h"
#include "ve/core/object.h"
#include "ve/qt/var_qt.h"

#include <QPointer>
#include <QTimer>

namespace ve {

struct DataSignalBridge::Impl : Object
{
    DataSignalBridge* owner = nullptr;
    QPointer<QObject> target;
    Data* d = nullptr;

    explicit Impl(DataSignalBridge* o, QObject* t)
        : Object("data_signal_bridge"), owner(o), target(t) {}

    void attach(Data* data)
    {
        if (d) {
            d->disconnect(this);
        }
        d = data;
        if (!d || !target) {
            return;
        }

        if (owner->onChanged) {
            d->connect<Data::DATA_CHANGED>(this, [this](const Var& nv, const Var& ov) {
                if (!target || !owner->onChanged) {
                    return;
                }
                const QVariant qn = qt::varToQVariant(nv);
                const QVariant qo = qt::varToQVariant(ov);
                auto cb = owner->onChanged;
                QPointer<QObject> tp = target;
                QTimer::singleShot(0, tp.data(), [tp, cb, qn, qo]() {
                    if (tp) {
                        cb(qn, qo);
                    }
                });
            });
        }

        if (owner->onAdded) {
            d->connect<Data::DATA_ADDED>(this, [this](const std::string& key, int overlap) {
                if (!target || !owner->onAdded) {
                    return;
                }
                const QString qk = qt::utf8ToQString(key);
                auto cb = owner->onAdded;
                QPointer<QObject> tp = target;
                QTimer::singleShot(0, tp.data(), [tp, cb, qk, overlap]() {
                    if (tp) {
                        cb(qk, overlap);
                    }
                });
            });
        }

        if (owner->onRemoved) {
            d->connect<Data::DATA_REMOVED>(this, [this](const std::string& key, int overlap) {
                if (!target || !owner->onRemoved) {
                    return;
                }
                const QString qk = qt::utf8ToQString(key);
                auto cb = owner->onRemoved;
                QPointer<QObject> tp = target;
                QTimer::singleShot(0, tp.data(), [tp, cb, qk, overlap]() {
                    if (tp) {
                        cb(qk, overlap);
                    }
                });
            });
        }

        if (owner->onReordered) {
            d->connect<Data::DATA_REORDERED>(this, [this]() {
                if (!target || !owner->onReordered) {
                    return;
                }
                auto cb = owner->onReordered;
                QPointer<QObject> tp = target;
                QTimer::singleShot(0, tp.data(), [tp, cb]() {
                    if (tp) {
                        cb();
                    }
                });
            });
        }
    }

    ~Impl()
    {
        if (d) {
            d->disconnect(this);
        }
    }
};

DataSignalBridge::DataSignalBridge(QObject* target,
                                   ChangedFn onChanged_,
                                   ChildFn onAdded_,
                                   ChildFn onRemoved_,
                                   ReorderedFn onReordered_)
    : onChanged(std::move(onChanged_))
    , onAdded(std::move(onAdded_))
    , onRemoved(std::move(onRemoved_))
    , onReordered(std::move(onReordered_))
    , impl_(std::make_unique<Impl>(this, target))
{
}

DataSignalBridge::~DataSignalBridge() = default;

void DataSignalBridge::attach(Data* data)
{
    impl_->attach(data);
}

void DataSignalBridge::detach()
{
    impl_->attach(nullptr);
}

Data* DataSignalBridge::data() const
{
    return impl_->d;
}

} // namespace ve
