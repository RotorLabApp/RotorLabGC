#include "LicenseRecheckTest.h"
#include "LicenseTestRecords.h"

#include "LicenseManager.h"

#include <QtCore/QDateTime>
#include <QtCore/QSettings>
#include <QtCore/QTimer>
#include <QtTest/QTest>

namespace {

const QString kKey = QStringLiteral("TEST-0000-0000-0001");

bool noVehicle()  { return false; }
bool oneVehicle() { return true; }

/// The signed offline record (G89).
bool recordStored()
{
    return QSettings().contains(QStringLiteral("svc/sr"));
}

} // namespace

QByteArray LicenseRecheckTest::_goodReply(LicenseManager &lm, const QString &state)
{
    const LicenseTestRecords::Signer s = LicenseTestRecords::makeSigner();
    lm._pinned = {s.pinned()};
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    return LicenseTestRecords::reply(
        state, LicenseTestRecords::envelope(
                   s, LicenseTestRecords::recordObject(s, lm._deviceId, kKey, now, now + 14 * 24 * 60 * 60)));
}

void LicenseRecheckTest::_openSession(LicenseManager &lm)
{
    lm._handleReply(LicenseManager::Op::Activate, kKey, _goodReply(lm, QStringLiteral("activated")), true, 200);
    QVERIFY(lm.activated());
    QVERIFY(lm._inSession);
    QCOMPARE(lm._key, kKey);
}

void LicenseRecheckTest::cleanup()
{
    QSettings s;
    for (const char *k : {"svc/sr", "svc/lk", "svc/rk", "svc/hw", "svc/mg", "svc/sv"}) {
        s.remove(QLatin1String(k));
    }
    s.sync();
    UnitTest::cleanup();
}

void LicenseRecheckTest::_inSessionProblemKeepsSession()
{
    const QStringList states = {QStringLiteral("expired"), QStringLiteral("revoked"),
                                QStringLiteral("wrong_device"), QStringLiteral("invalid")};
    for (const QString &state : states) {
        LicenseManager lm;
        _openSession(lm);
        const QByteArray body = QStringLiteral(R"({"state":"%1"})").arg(state).toUtf8();
        lm._handleReply(LicenseManager::Op::Verify, kKey, body, true, 200);

        QVERIFY2(lm.activated(), qPrintable(state));          // the gate stays down
        QVERIFY2(lm.attention(), qPrintable(state));          // and the state is noted
        QCOMPARE(lm._key, kKey);                              // nothing forgotten
        QVERIFY2(recordStored(), qPrintable(state));          // offline record kept
        QVERIFY2(lm.statusText().contains(QStringLiteral("keeps running for this session")),
                 qPrintable(lm.statusText()));
    }
}

void LicenseRecheckTest::_inSessionOfflineKeepsSession()
{
    LicenseManager lm;
    _openSession(lm);
    lm._handleReply(LicenseManager::Op::Verify, kKey, {}, false, 0);
    QVERIFY(lm.activated());
    QVERIFY(!lm.attention());
    QVERIFY(recordStored());
    QCOMPARE(lm.statusText(), QStringLiteral("Offline: using stored activation"));
}

void LicenseRecheckTest::_inSessionInconclusiveIsNotAProblem()
{
    LicenseManager lm;
    _openSession(lm);
    lm._handleReply(LicenseManager::Op::Verify, kKey, QByteArrayLiteral(R"({"state":"maintenance"})"), true, 503);
    QVERIFY(lm.activated());
    QVERIFY(!lm.attention());
    QVERIFY(lm.statusText().contains(QStringLiteral("using stored activation")));

    lm._handleReply(LicenseManager::Op::Verify, kKey, {}, true, 429);
    QVERIFY(lm.activated());
}

void LicenseRecheckTest::_inSessionValidClearsNote()
{
    LicenseManager lm;
    _openSession(lm);
    lm._handleReply(LicenseManager::Op::Verify, kKey, QByteArrayLiteral(R"({"state":"expired"})"), true, 200);
    QVERIFY(lm.attention());
    lm._handleReply(LicenseManager::Op::Verify, kKey, _goodReply(lm, QStringLiteral("valid")), true, 200);
    QVERIFY(lm.activated());
    QVERIFY(!lm.attention());
    QVERIFY(lm.statusText().startsWith(QStringLiteral("License valid")));
}

void LicenseRecheckTest::_firstVerifyIsTheLaunchCheck()
{
    // At launch, before the session opens, the check still decides the gate,
    // as it always has: this is the start, not a flight.
    LicenseManager lm;
    lm._vehicleConnected = &noVehicle;
    _openSession(lm);
    QVERIFY(recordStored());
    lm._inSession = false;
    lm._handleReply(LicenseManager::Op::Verify, kKey, QByteArrayLiteral(R"({"state":"expired"})"), true, 200);
    QVERIFY(!lm.activated());
    QVERIFY(!recordStored());
    QVERIFY(lm._inSession);

    // An offline launch check opens the session too: later checks only note.
    LicenseManager offline;
    _openSession(offline);
    offline._inSession = false;
    offline._handleReply(LicenseManager::Op::Verify, kKey, {}, false, 0);
    QVERIFY(offline._inSession);
    offline._handleReply(LicenseManager::Op::Verify, kKey, QByteArrayLiteral(R"({"state":"revoked"})"), true, 200);
    QVERIFY(offline.activated());
    QVERIFY(offline.attention());
}

void LicenseRecheckTest::_activationOpensSession()
{
    LicenseManager lm;
    lm._inSession = false;
    lm._handleReply(LicenseManager::Op::Activate, kKey, _goodReply(lm, QStringLiteral("activated")), true, 200);
    QVERIFY(lm.activated());
    QVERIFY(lm._inSession);
    lm._handleReply(LicenseManager::Op::Verify, kKey, QByteArrayLiteral(R"({"state":"expired"})"), true, 200);
    QVERIFY(lm.activated());
}

void LicenseRecheckTest::_timerEvery24Hours()
{
    LicenseManager lm;
    QVERIFY(lm._recheckTimer);
    QVERIFY(lm._recheckTimer->isActive());
    QCOMPARE(lm._recheckTimer->interval(), 24 * 60 * 60 * 1000);
}

void LicenseRecheckTest::_networkRegainRechecksSpaced()
{
    // No key, so nothing is sent; only the decision to re-check is tested.
    LicenseManager lm;
    lm._key.clear();

    lm._wasOnline = true;
    QVERIFY(!lm._networkReachable(true));     // was online already

    QVERIFY(!lm._networkReachable(false));    // went offline
    lm._lastAttemptMs = 0;
    QVERIFY(lm._networkReachable(true));      // came back: re-check

    lm._networkReachable(false);
    lm._lastAttemptMs = QDateTime::currentMSecsSinceEpoch() - 60 * 1000;
    QVERIFY(!lm._networkReachable(true));     // a minute after the last one: wait

    lm._networkReachable(false);
    lm._lastAttemptMs = QDateTime::currentMSecsSinceEpoch() - LicenseManager::kRegainMinSpacingMs - 1000;
    QVERIFY(lm._networkReachable(true));
}

void LicenseRecheckTest::_offlineDeactivateNamesRelease()
{
    LicenseManager lm;
    _openSession(lm);
    lm._handleReply(LicenseManager::Op::Deactivate, kKey, {}, false, 0);
    QVERIFY(lm.activated());
    QVERIFY(recordStored());
    QVERIFY(lm.statusText().contains(
        QStringLiteral("an organization admin can release this key in RotorLab: "
                       "Organization, Billing, Product licenses, then Release")));
}

void LicenseRecheckTest::_lateLaunchReplyWhileConnectedOnlyNotes()
{
    // F3: GC restarted mid-flight, or the launch reply was slow, and a vehicle
    // is connected when it lands: note only, the gate stays down.
    LicenseManager lm;
    lm._vehicleConnected = &oneVehicle;
    _openSession(lm);
    lm._inSession = false;
    lm._handleReply(LicenseManager::Op::Verify, kKey, QByteArrayLiteral(R"({"state":"revoked"})"), true, 200);
    QVERIFY(lm.activated());
    QVERIFY(lm.attention());
    QVERIFY(recordStored());
    QVERIFY(lm._inSession);
}

// G114: a RotorLab Connector Device Key is told apart from a license key by
// its `rl_` prefix, in any case, after trimming. Nothing else is one.
void LicenseRecheckTest::_deviceKeyClassifier()
{
    QVERIFY(LicenseManager::isDeviceKey(QStringLiteral("rl_test_0000")));
    QVERIFY(LicenseManager::isDeviceKey(QStringLiteral("  RL_test_0000  ")));
    QVERIFY(LicenseManager::isDeviceKey(QStringLiteral("Rl_")));
    QVERIFY(LicenseManager::isDeviceKey(QStringLiteral("\trL_test_0000\n")));
    // A byte order mark or a zero-width space pasted in front of it.
    QVERIFY(LicenseManager::isDeviceKey(QStringLiteral("﻿rl_test_0000")));
    QVERIFY(LicenseManager::isDeviceKey(QStringLiteral(" ​rl_test_0000")));
    QVERIFY(!LicenseManager::isDeviceKey(QString()));
    QVERIFY(!LicenseManager::isDeviceKey(QStringLiteral("RLGC-TEST-0000-0000")));
    QVERIFY(!LicenseManager::isDeviceKey(QStringLiteral("TEST-0000-0000-0001")));
    QVERIFY(!LicenseManager::isDeviceKey(QStringLiteral("rl-test-0000")));
    QVERIFY(!LicenseManager::isDeviceKey(QStringLiteral("xrl_test_0000")));
    QVERIFY(!LicenseManager::isDeviceKey(QStringLiteral("r l_test")));

    // The words the gate and the settings page show.
    QVERIFY(LicenseManager::deviceKeyText().contains(QStringLiteral("Device Key for the RotorLab Connector")));
    QVERIFY(LicenseManager::deviceKeyText().contains(QStringLiteral("RLGC-")));
    QVERIFY(LicenseManager::keyHintText().contains(QStringLiteral("RLGC-")));
    QVERIFY(LicenseManager::keyHintText().contains(QStringLiteral("rl_")));
    for (const QString &t : {LicenseManager::deviceKeyText(), LicenseManager::keyHintText()}) {
        QVERIFY2(!t.contains(QChar(0x2014)), qPrintable(t));     // no em dash
        QVERIFY2(!t.contains(QLatin1Char('\n')), qPrintable(t));
    }
}

// G114: activate() with a Device Key says which key activates GC and sends
// nothing: not busy, no reply pending, nothing stored.
void LicenseRecheckTest::_deviceKeyIsNeverSent()
{
    LicenseManager lm;
    lm.activate(QStringLiteral("  rl_test_0000  "));
    QVERIFY(!lm.busy());
    QCOMPARE(lm.statusText(), LicenseManager::deviceKeyText());
    QVERIFY(!lm.activated());
    QVERIFY(lm._key.isEmpty());
    QVERIFY(!recordStored());

    lm.activate(QStringLiteral("RL_TEST_0000"));
    QVERIFY(!lm.busy());
    QCOMPARE(lm.statusText(), LicenseManager::deviceKeyText());
}
