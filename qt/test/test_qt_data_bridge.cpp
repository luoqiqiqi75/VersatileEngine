// ----------------------------------------------------------------------------
// test_qt_data_bridge.cpp — DataSignalBridge / DataQObject / QuickData signals
// ----------------------------------------------------------------------------

#include "qt_test.h"

#include "ve/core/data.h"
#include "ve/qt/data_qobject.h"
#include "ve/qt/qml/quick_data.h"

#include <QObject>

using namespace ve;

VE_TEST(qt_data_qobject_and_quick_data_forward_single_reordered_signal) {
    Data list("list");
    list.append("a")->set(1);
    list.append("b")->set(2);
    list.append("c")->set(3);

    DataQObject qobj(&list);
    QuickData quick(&list, nullptr);

    int qobj_added = 0, qobj_removed = 0, qobj_reordered = 0;
    QObject::connect(&qobj, &DataQObject::dataChildAdded, &qobj, [&](const QString&, int) { ++qobj_added; });
    QObject::connect(&qobj, &DataQObject::dataChildRemoved, &qobj, [&](const QString&, int) { ++qobj_removed; });
    QObject::connect(&qobj, &DataQObject::dataChildReordered, &qobj, [&]() { ++qobj_reordered; });

    int quick_added = 0, quick_removed = 0, quick_reordered = 0;
    QObject::connect(&quick, &QuickData::added, &quick, [&](const QString&) { ++quick_added; });
    QObject::connect(&quick, &QuickData::removed, &quick, [&](const QString&) { ++quick_removed; });
    QObject::connect(&quick, &QuickData::reordered, &quick, [&]() { ++quick_reordered; });

    VE_ASSERT(list.reorder(0, 2));
    VE_ASSERT(VE_QT_WAIT([&] { return qobj_reordered == 1 && quick_reordered == 1; }));
    VE_QT_SETTLE(20);

    VE_ASSERT_EQ(qobj_added, 0);
    VE_ASSERT_EQ(qobj_removed, 0);
    VE_ASSERT_EQ(qobj_reordered, 1);
    VE_ASSERT_EQ(quick_added, 0);
    VE_ASSERT_EQ(quick_removed, 0);
    VE_ASSERT_EQ(quick_reordered, 1);

    // No-op reorder emits nothing
    VE_ASSERT(!list.reorder(1, 1));
    VE_QT_SETTLE(20);
    VE_ASSERT_EQ(qobj_reordered, 1);
    VE_ASSERT_EQ(quick_reordered, 1);
}
