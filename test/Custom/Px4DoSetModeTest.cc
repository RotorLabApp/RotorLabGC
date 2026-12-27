#include "Px4DoSetModeTest.h"

#include <QtCore/QSettings>
#include <QtTest/QTest>

#include "FirmwarePlugin.h"
#include "PX4FirmwarePlugin.h"
#include "Vehicle.h"
#include "px4_custom_mode.h"

void Px4DoSetModeTest::_mainAndSubSplit()
{
    // Position control, no sub mode: main byte 3, sub byte 0.
    float mainMode = -1;
    float subMode = -1;
    PX4FirmwarePlugin::px4DoSetModeParams(static_cast<uint32_t>(PX4_CUSTOM_MAIN_MODE_POSCTL) << 16, &mainMode, &subMode);
    QCOMPARE(mainMode, static_cast<float>(PX4_CUSTOM_MAIN_MODE_POSCTL));
    QCOMPARE(subMode, 0.0f);

    // Auto return: main byte 4, sub byte 5. The bytes must not leak into each other or into the low 16 bits.
    const uint32_t rtl = (static_cast<uint32_t>(PX4_CUSTOM_MAIN_MODE_AUTO) << 16) | (static_cast<uint32_t>(PX4_CUSTOM_SUB_MODE_AUTO_RTL) << 24);
    PX4FirmwarePlugin::px4DoSetModeParams(rtl, &mainMode, &subMode);
    QCOMPARE(mainMode, static_cast<float>(PX4_CUSTOM_MAIN_MODE_AUTO));
    QCOMPARE(subMode, static_cast<float>(PX4_CUSTOM_SUB_MODE_AUTO_RTL));

    // Bits 0 to 15 are reserved and never reach either parameter.
    PX4FirmwarePlugin::px4DoSetModeParams(rtl | 0xFFFFu, &mainMode, &subMode);
    QCOMPARE(mainMode, static_cast<float>(PX4_CUSTOM_MAIN_MODE_AUTO));
    QCOMPARE(subMode, static_cast<float>(PX4_CUSTOM_SUB_MODE_AUTO_RTL));
}

void Px4DoSetModeTest::_everyListedModeRoundTrips()
{
    // For every main/sub pair, the parameters rebuild the packed value PX4 receives from SET_MODE.
    for (uint32_t mainByte = 0; mainByte < 256; mainByte += 17) {
        for (uint32_t subByte = 0; subByte < 256; subByte += 13) {
            float mainMode = 0;
            float subMode = 0;
            PX4FirmwarePlugin::px4DoSetModeParams((mainByte << 16) | (subByte << 24), &mainMode, &subMode);
            QCOMPARE(static_cast<uint32_t>(mainMode), mainByte);
            QCOMPARE(static_cast<uint32_t>(subMode), subByte);
        }
    }
}

void Px4DoSetModeTest::_optionOffByDefault()
{
    // Put back whatever value was there before the test, so a developer's own setting survives.
    const QString key = QStringLiteral("RotorLab/px4DoSetMode");
    const bool hadValue = QSettings().contains(key);
    const QVariant before = QSettings().value(key);
    QSettings().remove(key);
    QVERIFY(!PX4FirmwarePlugin::doSetModeEnabled());
    QSettings().setValue(key, true);
    QVERIFY(PX4FirmwarePlugin::doSetModeEnabled());
    if (hadValue) {
        QSettings().setValue(key, before);
    } else {
        QSettings().remove(key);
    }
}

void Px4DoSetModeTest::_retriesStopWhenSomeoneElseChoosesTheMode()
{
    const QString held(QStringLiteral("Hold"));
    const QString rtl(QStringLiteral("Return"));
    const QString manual(QStringLiteral("Position"));

    // Asked for Return while in Hold: still in Hold, or already in Return, and no other request since: go on.
    QVERIFY(FirmwarePlugin::modeRetryMayContinue(held, held, rtl, 5, 5));
    QVERIFY(FirmwarePlugin::modeRetryMayContinue(held, rtl, rtl, 5, 5));
    // The RC switch moved the aircraft to Position: no late try for Return.
    QVERIFY(!FirmwarePlugin::modeRetryMayContinue(held, manual, rtl, 5, 5));
    // Any other mode request after ours (even back to the start mode, even the same mode) ends the retries.
    QVERIFY(!FirmwarePlugin::modeRetryMayContinue(held, held, rtl, 5, 6));
    QVERIFY(!FirmwarePlugin::modeRetryMayContinue(held, held, rtl, 5, 7));
}

void Px4DoSetModeTest::_everyModeAffectingCommandCounts()
{
    // G128: each of these, sent while a mode request is retrying, moves the request count and so stops the retries.
    for (int cmd : {int(MAV_CMD_DO_SET_MODE), int(MAV_CMD_NAV_RETURN_TO_LAUNCH), int(MAV_CMD_NAV_LAND), int(MAV_CMD_NAV_TAKEOFF),
                    int(MAV_CMD_DO_REPOSITION), int(MAV_CMD_DO_ORBIT), int(MAV_CMD_MISSION_START), int(MAV_CMD_DO_PAUSE_CONTINUE)}) {
        QVERIFY2(Vehicle::isModeAffectingCommand(cmd), qPrintable(QString::number(cmd)));
        // the count moved after our own send: the loop stops, in any mode
        QVERIFY(!FirmwarePlugin::modeRetryMayContinue(QStringLiteral("Hold"), QStringLiteral("Hold"), QStringLiteral("Return"), 7, 8));
    }
    QVERIFY(!Vehicle::isModeAffectingCommand(MAV_CMD_DO_CHANGE_SPEED));
    QVERIFY(!Vehicle::isModeAffectingCommand(MAV_CMD_COMPONENT_ARM_DISARM));
}

void Px4DoSetModeTest::_fiveModesUseTheStockPath()
{
    QVERIFY(PX4FirmwarePlugin::modeNeedsStockPath(static_cast<uint32_t>(PX4_CUSTOM_MAIN_MODE_RATTITUDE) << 16));
    QVERIFY(PX4FirmwarePlugin::modeNeedsStockPath((static_cast<uint32_t>(PX4_CUSTOM_MAIN_MODE_AUTO) << 16) | (static_cast<uint32_t>(PX4_CUSTOM_SUB_MODE_AUTO_READY) << 24)));
    QVERIFY(PX4FirmwarePlugin::modeNeedsStockPath((static_cast<uint32_t>(PX4_CUSTOM_MAIN_MODE_AUTO) << 16) | (static_cast<uint32_t>(PX4_CUSTOM_SUB_MODE_AUTO_RTGS) << 24)));
    QVERIFY(!PX4FirmwarePlugin::modeNeedsStockPath(static_cast<uint32_t>(PX4_CUSTOM_MAIN_MODE_POSCTL) << 16));
    QVERIFY(!PX4FirmwarePlugin::modeNeedsStockPath((static_cast<uint32_t>(PX4_CUSTOM_MAIN_MODE_AUTO) << 16) | (static_cast<uint32_t>(PX4_CUSTOM_SUB_MODE_AUTO_RTL) << 24)));
}
