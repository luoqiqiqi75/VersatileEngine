#include "ve/qt/qml/qml_register.h"
#include "ve/qt/qml/quick_data.h"

#include <QtQml>

namespace ve {

void registerQuickNodeQml()
{
    static bool once = false;
    if (once) {
        return;
    }
    once = true;

    qmlRegisterType<QuickData>("VEQuickNode", 1, 0, "VEData");
    qmlRegisterSingletonType<QuickRootData>(
        "VEQuickNode",
        1,
        0,
        "VENode",
        [](QQmlEngine*, QJSEngine*) -> QObject* { return new QuickRootData(); });
}

void registerQuickNodeQml(QQmlEngine* engine)
{
    Q_UNUSED(engine);
    registerQuickNodeQml();
}

} // namespace ve
