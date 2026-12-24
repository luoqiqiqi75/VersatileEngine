// ----------------------------------------------------------------------------
// quick_data.h — QML bridge for ve::Data tree (slash-path access)
// ----------------------------------------------------------------------------
#pragma once

#include "ve_qml_global.h"

#include <QObject>
#include <QVariant>

namespace ve {

class Data;

class VE_QML_API QuickData : public QObject
{
    Q_OBJECT

public:
    explicit QuickData(QObject* parent = nullptr);
    explicit QuickData(Data* data, QObject* parent);
    explicit QuickData(const QString& path, QObject* parent);

    ~QuickData() override;

    Data* veData() const;

    Q_PROPERTY(bool valid READ valid)
    Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
    Q_PROPERTY(QVariant value READ value WRITE setValue NOTIFY changed)

    bool valid() const;

    QString path() const;
    void setPath(const QString& path);

    QVariant value() const;
    void setValue(const QVariant& value);

signals:
    void pathChanged(const QString& path);
    void changed(const QVariant& value);
    void added(const QString& rname);
    void removed(const QString& rname);
    void reordered();

public slots:
    void trigger();

    void fromVar(const QVariant& var);
    QVariant toVar() const;

    void fromVar(const QString& path, const QVariant& var, bool auto_trigger = false);
    QVariant toVar(const QString& path) const;

    void fromProperties(QObject* obj);
    void toProperties(QObject* obj) const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_QML_API QuickRootData : public QObject
{
    Q_OBJECT

public:
    explicit QuickRootData(QObject* parent = nullptr);
    explicit QuickRootData(const QString& path, QObject* parent = nullptr);
    ~QuickRootData() override;

    Data* veData() const;

    Q_PROPERTY(bool valid READ valid)

    bool valid() const;

public slots:
    QuickData* data() const;

    QuickRootData* at(const QString& path) const;

    QVariant get(const QString& path) const;
    QVariant get(const QString& path, const QVariant& default_var) const;

    void set(const QString& path, const QVariant& var) const;

    void trigger(const QString& path) const;

    QVariant toVar(const QString& path) const;
    void fromVar(const QString& path, const QVariant& var) const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace ve
