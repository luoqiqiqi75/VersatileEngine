// ----------------------------------------------------------------------------
// quick_data.cpp — QML bridge for ve::Data tree (slash-path access)
// ----------------------------------------------------------------------------

#include "ve/qt/qml/quick_data.h"

#ifndef QT_QML_LIB
#warning "QuickData compiled without Qt::Qml - QJSValue unwrapping disabled, QML integration may not work correctly"
#endif

#include "ve/qt/data_signal_bridge.h"
#include "ve/qt/schema_qt.h"

#include "ve/core/data.h"
#include "ve/qt/var_qt.h"

#ifdef QT_QML_LIB
#include <QJSValue>
#endif
#include <QTimer>

namespace ve {

static QVariant unwrapJsValue(const QVariant& var)
{
#ifdef QT_QML_LIB
    return qstrcmp(var.typeName(), "QJSValue") == 0 ? var.value<QJSValue>().toVariant() : var;
#else
    return var;  // Fallback: no QJSValue unwrapping without Qt::Qml
#endif
}

// ============================================================================
// QuickData — single reactive node (registered as VEData in QML)
// ============================================================================

struct QuickData::Private
{
    QuickData* qobj = nullptr;
    DataSignalBridge bridge;
    QString path;

    explicit Private(QuickData* q)
        : qobj(q), bridge(q)
    {
        bridge.onChanged = [this](const QVariant& nv, const QVariant&) {
            if (qobj) {
                emit qobj->changed(nv);
            }
        };
        bridge.onAdded = [this](const QString& key, int) {
            if (qobj) {
                emit qobj->added(key);
            }
        };
        bridge.onRemoved = [this](const QString& key, int) {
            if (qobj) {
                emit qobj->removed(key);
            }
        };
        bridge.onReordered = [this]() {
            if (qobj) {
                emit qobj->reordered();
            }
        };
    }
};

QuickData::QuickData(QObject* parent) : QObject(parent), _p(std::make_unique<Private>(this)) {}

QuickData::QuickData(Data* data, QObject* parent) : QuickData(parent)
{
    _p->bridge.attach(data);
}

QuickData::QuickData(const QString& path, QObject* parent) : QuickData(parent)
{
    setPath(path);
}

QuickData::~QuickData() = default;

Data* QuickData::veData() const { return _p->bridge.data(); }

bool QuickData::valid() const { return _p->bridge.data() != nullptr; }

QString QuickData::path() const { return _p->path; }

void QuickData::setPath(const QString& path)
{
    _p->path = path;
    Data* data = path.isEmpty() ? nullptr : ve::d(qt::qStringToUtf8(path));
    _p->bridge.attach(data);
    emit pathChanged(path);
}

QVariant QuickData::value() const
{
    if (!_p->bridge.data()) {
        return {};
    }
    return qt::varToQVariant(_p->bridge.data()->get());
}

void QuickData::setValue(const QVariant& value)
{
    if (_p->bridge.data()) {
        _p->bridge.data()->set(qt::qVariantToVar(unwrapJsValue(value)));
    }
}

void QuickData::trigger()
{
    if (_p->bridge.data()) {
        emit changed(qt::varToQVariant(_p->bridge.data()->get()));
    }
}

void QuickData::fromVar(const QVariant& var)
{
    setValue(var);
}

QVariant QuickData::toVar() const
{
    return value();
}

void QuickData::fromVar(const QString& subPath, const QVariant& var, bool auto_trigger)
{
    if (subPath.isEmpty()) {
        fromVar(var);
        return;
    }
    if (!_p->bridge.data()) {
        return;
    }
    Data* child = _p->bridge.data()->at(qt::qStringToUtf8(subPath));
    child->set(qt::qVariantToVar(unwrapJsValue(var)));
    if (auto_trigger) {
        trigger();
    }
}

QVariant QuickData::toVar(const QString& subPath) const
{
    if (!_p->bridge.data()) {
        return {};
    }
    Data* child = _p->bridge.data()->find(qt::qStringToUtf8(subPath));
    if (!child) {
        return {};
    }
    return qt::varToQVariant(child->get());
}

void QuickData::fromProperties(QObject* obj)
{
    if (!obj || !_p->bridge.data()) {
        return;
    }
    QVariantMap map;
    for (auto* child = _p->bridge.data()->first(); child; child = child->next()) {
        const std::string& nm = child->name();
        if (nm.empty()) {
            continue;
        }
        QVariant v = obj->property(nm.c_str());
        if (v.isValid()) {
            map.insert(qt::utf8ToQString(nm), v);
        }
    }
    schema::toData<schema::QVariantS>(_p->bridge.data(), QVariant(map));
}

void QuickData::toProperties(QObject* obj) const
{
    if (!obj || !_p->bridge.data()) {
        return;
    }
    for (auto* child = _p->bridge.data()->first(); child; child = child->next()) {
        const std::string& nm = child->name();
        if (nm.empty()) {
            continue;
        }
        obj->setProperty(nm.c_str(), qt::varToQVariant(child->get()));
    }
}

// ============================================================================
// QuickRootData — root accessor (registered as VENode singleton in QML)
// ============================================================================

struct QuickRootData::Private {
    Data* d = nullptr;
};

QuickRootData::QuickRootData(QObject* parent) : QObject(parent), _p(std::make_unique<Private>())
{
    _p->d = data::root();
}

QuickRootData::QuickRootData(const QString& path, QObject* parent) : QuickRootData(parent)
{
    if (!path.isEmpty()) {
        _p->d = ve::d(qt::qStringToUtf8(path));
    }
}

QuickRootData::~QuickRootData() = default;

Data* QuickRootData::veData() const { return _p->d; }

bool QuickRootData::valid() const { return _p->d != nullptr; }

QuickData* QuickRootData::data() const
{
    return new QuickData(_p->d, const_cast<QuickRootData*>(this));
}

QuickRootData* QuickRootData::at(const QString& path) const
{
    if (!_p->d) {
        return new QuickRootData(const_cast<QuickRootData*>(this));
    }
    Data* child = _p->d->at(qt::qStringToUtf8(path));
    auto* sub = new QuickRootData(const_cast<QuickRootData*>(this));
    sub->_p->d = child;
    return sub;
}

QVariant QuickRootData::get(const QString& path) const
{
    if (!_p->d) {
        return {};
    }
    Data* child = _p->d->find(qt::qStringToUtf8(path));
    if (!child) {
        return {};
    }
    return qt::varToQVariant(child->get());
}

QVariant QuickRootData::get(const QString& path, const QVariant& default_var) const
{
    if (!_p->d) {
        return default_var;
    }
    Data* child = _p->d->find(qt::qStringToUtf8(path));
    if (!child || child->get().isNull()) {
        return default_var;
    }
    return qt::varToQVariant(child->get());
}

void QuickRootData::set(const QString& path, const QVariant& var) const
{
    if (!_p->d) {
        return;
    }
    _p->d->at(qt::qStringToUtf8(path))->set(qt::qVariantToVar(var));
}

void QuickRootData::trigger(const QString& path) const
{
    if (!_p->d) {
        return;
    }
    Data* child = _p->d->find(qt::qStringToUtf8(path));
    if (child) {
        child->set(child->get());
    }
}

QVariant QuickRootData::toVar(const QString& path) const
{
    if (!_p->d) {
        return {};
    }
    Data* child = _p->d->find(qt::qStringToUtf8(path));
    if (!child) {
        return {};
    }
    return schema::fromData<schema::QVariantS>(child);
}

void QuickRootData::fromVar(const QString& path, const QVariant& var) const
{
    if (!_p->d) {
        return;
    }
    Data* child = _p->d->at(qt::qStringToUtf8(path));
    schema::toData<schema::QVariantS>(child, var);
}

} // namespace ve
