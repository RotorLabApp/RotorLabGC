#include "SwarmControlTest.h"

#include "swarm/SwarmControl.h"
#include "swarm/SwarmPolicy.h"
#include "tak/TakManager.h"

#include "Fact.h"
#include "FactGroup.h"
#include "LinkManager.h"
#include "MAVLinkProtocol.h"
#include "MockConfiguration.h"
#include "MockLink.h"
#include "MultiVehicleManager.h"
#include "ParameterManager.h"
#include "QmlObjectListModel.h"
#include "SysidLinkGuard.h"
#include "FirmwarePlugin.h"
#include "Vehicle.h"
#include "VehicleLinkManager.h"

#include <functional>

#include <QtCore/QElapsedTimer>
#include <QtCore/QSettings>
#include <QtCore/QTimer>
#include <QtCore/QRegularExpression>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

namespace {

bool waitFor(const std::function<bool()> &condition, int timeoutMs)
{
    QElapsedTimer t;
    t.start();
    while (!condition()) {
        if (t.elapsed() > timeoutMs) {
            return false;
        }
        QTest::qWait(50);
    }
    return true;
}

/// Decision 613 and RotorLab's wording rules: no authorization words, no em dash.
bool plainWording(const QString &text)
{
    static const QRegularExpression banned(QStringLiteral("\\b(safe|approved|cleared|compliant)\\b"),
                                           QRegularExpression::CaseInsensitiveOption);
    return !text.contains(banned) && !text.contains(QChar(0x2014));
}

QVariantList resultRows(const SwarmControl &sc)
{
    return sc.results().value(QStringLiteral("rows")).toList();
}

bool allFinal(const SwarmControl &sc, int expected)
{
    const QVariantList rows = resultRows(sc);
    if (rows.size() != expected) {
        return false;
    }
    for (const QVariant &r : rows) {
        if (!r.toMap().value(QStringLiteral("final")).toBool()) {
            return false;
        }
    }
    return true;
}

QVariantMap rowFor(const SwarmControl &sc, int sysid)
{
    for (const QVariant &r : resultRows(sc)) {
        const QVariantMap m = r.toMap();
        if (m.value(QStringLiteral("sysid")).toInt() == sysid) {
            return m;
        }
    }
    return {};
}

int holdCommands(MockLink *mock)
{
    return mock->receivedMavCommandCount(MAV_CMD_DO_REPOSITION)
           + mock->receivedMavCommandCount(MAV_CMD_DO_SET_MODE)
           + mock->receivedMavCommandCount(MAV_CMD_DO_PAUSE_CONTINUE);
}

} // namespace

// ---------------------------------------------------------------- set up

void SwarmControlTest::cleanup()
{
    MultiVehicleManager::instance()->deselectAllVehicles();
    for (const SharedLinkInterfacePtr &link : _links) {
        if (link) {
            link->disconnect();
        }
    }
    _links.clear();
    QVERIFY(waitFor([] { return MultiVehicleManager::instance()->vehicles()->count() == 0; }, 10000));
    Swarm::setAssetNameLookup({});
    UnitTest::cleanup();
}

SharedLinkInterfacePtr SwarmControlTest::_startMock(const QString &name)
{
    MockConfiguration *const c = new MockConfiguration(name);
    SharedLinkConfigurationPtr cfg(c);
    c->setDynamic(true);
    c->setFirmwareType(MAV_AUTOPILOT_PX4);
    c->setVehicleType(MAV_TYPE_QUADROTOR);
    c->setIncrementVehicleId(true);     // one aircraft per link, each its own system ID
    SharedLinkInterfacePtr link;
    if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
        link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
    }
    return link;
}

MockLink *SwarmControlTest::_mock(const SharedLinkInterfacePtr &link) const
{
    return qobject_cast<MockLink *>(link.get());
}

Vehicle *SwarmControlTest::_vehicleFor(const SharedLinkInterfacePtr &link) const
{
    MockLink *const mock = _mock(link);
    return mock ? MultiVehicleManager::instance()->getVehicleById(mock->vehicleId()) : nullptr;
}

bool SwarmControlTest::_startAircraft(int count)
{
    while (_links.size() < count) {
        const SharedLinkInterfacePtr link = _startMock(QStringLiteral("G116 mock %1").arg(_links.size() + 1));
        if (!link) {
            return false;
        }
        _links << link;
    }
    return waitFor([this, count] {
        if (MultiVehicleManager::instance()->vehicles()->count() != count) {
            return false;
        }
        for (const SharedLinkInterfacePtr &l : _links) {
            Vehicle *v = _vehicleFor(l);
            if (!v || !v->isInitialConnectComplete()) {
                return false;
            }
        }
        return true;
    }, 20000);
}

void SwarmControlTest::_armAll()
{
    for (const SharedLinkInterfacePtr &l : _links) {
        _vehicleFor(l)->setArmed(true, false);
    }
    QVERIFY(waitFor([this] {
        for (const SharedLinkInterfacePtr &l : _links) {
            if (!_vehicleFor(l)->armed()) {
                return false;
            }
        }
        return true;
    }, 10000));
}

// ---------------------------------------------------------------- pure rules

void SwarmControlTest::_nameResolutionOrder()
{
    Swarm::NameSources s;
    s.sysid = 2;
    s.takPrefix = QStringLiteral("ALPHA");
    QCOMPARE(Swarm::resolveName(s), QStringLiteral("ALPHA-2"));          // until it resolves (G47)
    s.tail = QStringLiteral("N12AB");
    QCOMPARE(Swarm::resolveName(s), QStringLiteral("N12AB"));
    s.assetName = QStringLiteral("Survey One");
    QCOMPARE(Swarm::resolveName(s), QStringLiteral("Survey One"));       // the resolved asset name
    s.registryCallsign = QStringLiteral("HAWK");
    QCOMPARE(Swarm::resolveName(s), QStringLiteral("HAWK"));             // what the operator set on this station
    s.registryCallsign = QStringLiteral("   ");
    QCOMPARE(Swarm::resolveName(s), QStringLiteral("Survey One"));       // blank is not a name

    Swarm::NameSources none;
    none.sysid = 9;
    QCOMPARE(Swarm::resolveName(none), QStringLiteral("Vehicle 9"));     // no prefix on this station

    QCOMPARE(Swarm::lookupAssetName(4), QString());
    Swarm::setAssetNameLookup([](int sysid) { return sysid == 4 ? QStringLiteral("Mapper") : QString(); });
    QCOMPARE(Swarm::lookupAssetName(4), QStringLiteral("Mapper"));
    QCOMPARE(Swarm::lookupAssetName(5), QString());
    Swarm::setAssetNameLookup({});
    QCOMPARE(Swarm::lookupAssetName(4), QString());
}

void SwarmControlTest::_takManagerUsesTheOneName()
{
    TakManager tak;
    tak._callsignPrefix = QStringLiteral("ALPHA");
    tak._fleet.clear();
    QCOMPARE(tak.vehicleName(2), QStringLiteral("ALPHA-2"));
    tak._fleet[2].tail = QStringLiteral("N12AB");
    QCOMPARE(tak.vehicleName(2), QStringLiteral("N12AB"));
    Swarm::setAssetNameLookup([](int sysid) { return sysid == 2 ? QStringLiteral("Survey One") : QString(); });
    QCOMPARE(tak.vehicleName(2), QStringLiteral("Survey One"));
    tak._fleet[2].callsign = QStringLiteral("HAWK");
    QCOMPARE(tak.vehicleName(2), QStringLiteral("HAWK"));
    QCOMPARE(tak.fleetCallsign(2), QStringLiteral("HAWK"));
    QCOMPARE(tak.fleetTail(2), QStringLiteral("N12AB"));
    QCOMPARE(tak.vehicleName(3), QStringLiteral("ALPHA-3"));
    Swarm::setAssetNameLookup({});
}

void SwarmControlTest::_stripVisibilityRule()
{
    QVERIFY(!Swarm::stripVisible(0));
    QVERIFY(!Swarm::stripVisible(1));
    QVERIFY(Swarm::stripVisible(2));
    QVERIFY(Swarm::stripVisible(3));

    QCOMPARE(Swarm::linkAgeText(500, false), QString());
    QCOMPARE(Swarm::linkAgeText(4200, false), QStringLiteral("Link 4 s"));
    QCOMPARE(Swarm::linkAgeText(12000, true), QStringLiteral("Link lost 12 s"));
}

void SwarmControlTest::_targetNaming()
{
    const QString rtl = Swarm::verbTitle(Swarm::Verb::Rtl);
    QCOMPARE(rtl, QStringLiteral("Return to launch"));
    // single, alone
    QCOMPARE(Swarm::targetLine(rtl, { QStringLiteral("ALPHA-2") }, 0, 0),
             QStringLiteral("Return to launch: ALPHA-2"));
    // selected or all: every aircraft by name
    QCOMPARE(Swarm::targetLine(rtl, { QStringLiteral("ALPHA-1"), QStringLiteral("ALPHA-2"), QStringLiteral("ALPHA-4") }, 1, 1),
             QStringLiteral("Return to launch: 3 aircraft (ALPHA-1, ALPHA-2, ALPHA-4)"));
    // one of several: says the others are left alone
    QCOMPARE(Swarm::targetLine(QStringLiteral("Land"), { QStringLiteral("ALPHA-2") }, 2, 2),
             QStringLiteral("Land: ALPHA-2 only. 2 other aircraft are flying."));
    QCOMPARE(Swarm::targetLine(QStringLiteral("Land"), { QStringLiteral("ALPHA-2") }, 1, 1),
             QStringLiteral("Land: ALPHA-2 only. 1 other aircraft is flying."));
    QCOMPARE(Swarm::targetLine(QStringLiteral("Land"), { QStringLiteral("ALPHA-2") }, 2, 0),
             QStringLiteral("Land: ALPHA-2 only. 2 other aircraft are connected and not flying."));

    Swarm::Verb verb = Swarm::Verb::Arm;
    QVERIFY(Swarm::verbFromName(QStringLiteral("rtl"), verb) && verb == Swarm::Verb::Rtl);
    QVERIFY(Swarm::verbFromName(QStringLiteral("hold"), verb) && verb == Swarm::Verb::Hold);
    QVERIFY(!Swarm::verbFromName(QStringLiteral("goto"), verb));     // GOTO is never a group verb
    Swarm::Scope scope = Swarm::Scope::Active;
    QVERIFY(Swarm::scopeFromName(QStringLiteral("all"), scope) && scope == Swarm::Scope::All);
    QVERIFY(!Swarm::scopeFromName(QStringLiteral("everyone"), scope));

    // Every text this feature shows keeps to the wording rules.
    QStringList texts;
    for (Swarm::Verb v : { Swarm::Verb::Rtl, Swarm::Verb::Land, Swarm::Verb::Hold, Swarm::Verb::Arm,
                           Swarm::Verb::Disarm, Swarm::Verb::StartMission }) {
        texts << Swarm::verbTitle(v);
    }
    for (int k = 0; k <= int(Swarm::AlertKind::ActiveReplaced); ++k) {
        texts << Swarm::alertText(Swarm::AlertKind(k), QStringLiteral("ALPHA-2"), QStringLiteral("Return"));
    }
    for (int o = 0; o <= int(Swarm::Outcome::SentEveryLink); ++o) {
        texts << Swarm::outcomeWord(Swarm::Outcome(o));
    }
    texts << Swarm::failsafeLine(QStringLiteral("ALPHA-2"), { { QStringLiteral("link loss"), QString(), QString() } });
    texts << SysidLinkGuard::duplicateText(2, QStringLiteral("Radio"), QStringLiteral("UDP"));
    texts << SysidLinkGuard::clearedText(2);
    texts << SysidLinkGuard::newcomerText(2) << SysidLinkGuard::unconfirmedText(2) << SysidLinkGuard::goneText(2);
    texts << Swarm::everyLinkLine(QStringLiteral("Hold"), 2, { QStringLiteral("Radio"), QStringLiteral("UDP") });
    texts << SysidLinkGuard::holdReason(2);
    texts << Swarm::chooseName({ 2, QStringLiteral("BRAVO 1"), QString(), QString(), QStringLiteral("ALPHA") }, {}).note;
    for (const QString &t : texts) {
        QVERIFY2(plainWording(t), qPrintable(t));
    }
}

void SwarmControlTest::_armConsentOrder()
{
    QVERIFY(!Swarm::needsSecondConfirmation(Swarm::Verb::Arm, 1));
    QVERIFY(Swarm::needsSecondConfirmation(Swarm::Verb::Arm, 2));
    QVERIFY(!Swarm::needsSecondConfirmation(Swarm::Verb::Rtl, 3));

    Swarm::ArmConsent straight;
    QVERIFY(straight.confirmFirst());
    QVERIFY(straight.confirmSecond());
    QVERIFY(straight.step() == Swarm::ArmConsent::Step::Sent);
    QVERIFY(!straight.confirmSecond());        // never twice
    QVERIFY(!straight.confirmFirst());

    Swarm::ArmConsent secondFirst;
    QVERIFY(!secondFirst.confirmSecond());     // the second never stands in for the first
    QVERIFY(secondFirst.step() == Swarm::ArmConsent::Step::Prepared);

    Swarm::ArmConsent firstTwice;
    QVERIFY(firstTwice.confirmFirst());
    QVERIFY(!firstTwice.confirmFirst());       // one slide is one confirmation
    QVERIFY(firstTwice.step() == Swarm::ArmConsent::Step::FirstConfirmed);
}

void SwarmControlTest::_outcomeWords()
{
    QVERIFY(Swarm::outcomeForAck(MAV_RESULT_ACCEPTED, false) == Swarm::Outcome::Accepted);
    QVERIFY(Swarm::outcomeForAck(MAV_RESULT_IN_PROGRESS, false) == Swarm::Outcome::Waiting);
    QVERIFY(Swarm::outcomeForAck(MAV_RESULT_DENIED, false) == Swarm::Outcome::Refused);
    QVERIFY(Swarm::outcomeForAck(MAV_RESULT_UNSUPPORTED, false) == Swarm::Outcome::Refused);
    QVERIFY(Swarm::outcomeForAck(MAV_RESULT_TEMPORARILY_REJECTED, false) == Swarm::Outcome::Refused);
    QVERIFY(Swarm::outcomeForAck(MAV_RESULT_FAILED, true) == Swarm::Outcome::NoAnswer);
    QCOMPARE(Swarm::outcomeWord(Swarm::Outcome::Accepted), QStringLiteral("accepted"));
    QCOMPARE(Swarm::outcomeWord(Swarm::Outcome::Refused), QStringLiteral("refused"));
    QCOMPARE(Swarm::outcomeWord(Swarm::Outcome::NoAnswer), QStringLiteral("no answer"));
}

void SwarmControlTest::_batteryLevels()
{
    QCOMPARE(Swarm::batteryLevel(MAV_BATTERY_CHARGE_STATE_OK, 12.0, 30.0), 0);       // the aircraft's own state wins
    QCOMPARE(Swarm::batteryLevel(MAV_BATTERY_CHARGE_STATE_LOW, 80.0, 30.0), 1);
    QCOMPARE(Swarm::batteryLevel(MAV_BATTERY_CHARGE_STATE_CRITICAL, 80.0, 30.0), 2);
    QCOMPARE(Swarm::batteryLevel(MAV_BATTERY_CHARGE_STATE_EMERGENCY, 5.0, 30.0), 2);
    QCOMPARE(Swarm::batteryLevel(MAV_BATTERY_CHARGE_STATE_UNDEFINED, 25.0, 30.0), 1); // percent against the station level
    QCOMPARE(Swarm::batteryLevel(MAV_BATTERY_CHARGE_STATE_UNDEFINED, 45.0, 30.0), 0);
    QCOMPARE(Swarm::batteryLevel(MAV_BATTERY_CHARGE_STATE_UNDEFINED, 0.0, 30.0), 0);  // nothing reported yet
}

void SwarmControlTest::_ownModeChangeWindow()
{
    QVERIFY(Swarm::modeChangeWasOwn(0, 100000));
    QVERIFY(!Swarm::modeChangeWasOwn(95000, 100000));
    QVERIFY(Swarm::modeChangeWasOwn(100000 - Swarm::kOwnModeChangeWindowMs - 1, 100000));
}

// G116 M1-M3, R1, R2: identity decides, never state; nothing is refused or
// dropped; hardware IDs compare like with like; the hold ends only on the
// aircraft GC knew first.
void SwarmControlTest::_duplicateSysidByIdentity()
{
    using Same = SysidLinkGuard::Same;
    const int px4 = MAV_AUTOPILOT_PX4;
    const int quad = MAV_TYPE_QUADROTOR;
    const QString none;

    // R1: like with like only.
    QVERIFY(SysidLinkGuard::sameHardware(QStringLiteral("11"), none, QStringLiteral("11"), QStringLiteral("aa")) == Same::Yes);
    QVERIFY(SysidLinkGuard::sameHardware(none, QStringLiteral("aa"), QStringLiteral("11"), none) == Same::Unknown);
    QVERIFY(SysidLinkGuard::sameHardware(QStringLiteral("11"), QStringLiteral("aa"), QStringLiteral("11"), QStringLiteral("bb")) == Same::No);
    QVERIFY(SysidLinkGuard::sameHardware(QStringLiteral("11"), none, QStringLiteral("22"), none) == Same::No);
    QVERIFY(SysidLinkGuard::sameHardware(none, none, none, none) == Same::Unknown);

    qint64 t = 1000;
    SysidLinkGuard g;
    // One link: nothing to judge, and no extra request goes out.
    g.observeHeartbeat(1, QStringLiteral("Radio"), 5, px4, quad, t);
    QVERIFY(!g.duplicate(5, t).found);
    QVERIFY(!g.takeIdRequest(1, 5, t));
    // A second link, same kind: not judged until the IDs can be compared.
    g.observeHeartbeat(2, QStringLiteral("LTE"), 5, px4, quad, t + 10);
    QVERIFY(!g.duplicate(5, t + 10).found);
    QVERIFY(g.takeIdRequest(2, 5, t + 10));
    QVERIFY(!g.takeIdRequest(2, 5, t + 20));
    QVERIFY(g.takeIdRequest(1, 5, t + 20));
    // R1: one PX4 aircraft, uid only on its MAVLink 1 radio, uid and uid2 on LTE.
    g.observeHardwareId(1, 5, QStringLiteral("00000000000000ab"), none);
    g.observeHardwareId(2, 5, QStringLiteral("00000000000000ab"), QStringLiteral("3f00ab"));
    QVERIFY(!g.duplicate(5, t + 30).found);
    QVERIFY(!g.updateHold(5, t + 30));
    QVERIFY(!g.held(5));
    // ... and uid on one link with only uid2 on the other is unknown, not a duplicate.
    SysidLinkGuard half;
    half.observeHeartbeat(1, QStringLiteral("Radio"), 6, px4, quad, t);
    half.observeHeartbeat(2, QStringLiteral("LTE"), 6, px4, quad, t + 5);
    half.observeHardwareId(1, 6, QStringLiteral("00000000000000ab"), none);
    half.observeHardwareId(2, 6, none, QStringLiteral("3f00ab"));
    QVERIFY(!half.duplicate(6, t + 6).found);
    half.updateHold(6, t + 6);
    QVERIFY(!half.held(6));

    // M1: two identical quads, disarmed, same mode: told apart by their IDs.
    SysidLinkGuard twins;
    twins.observeHeartbeat(1, QStringLiteral("Radio A"), 1, px4, quad, t);
    twins.observeHeartbeat(2, QStringLiteral("Radio B"), 1, px4, quad, t + 5);
    twins.observeHardwareId(1, 1, none, QStringLiteral("0001"));
    twins.observeHardwareId(2, 1, none, QStringLiteral("0002"));
    const SysidLinkGuard::Duplicate d = twins.duplicate(1, t + 6);
    QVERIFY(d.found);
    QCOMPARE(d.linkA, QStringLiteral("Radio A"));
    QCOMPARE(d.linkB, QStringLiteral("Radio B"));
    QVERIFY(twins.updateHold(1, t + 6));
    QVERIFY(twins.held(1));
    QCOMPARE(twins.holdText(1), SysidLinkGuard::duplicateText(1, QStringLiteral("Radio A"), QStringLiteral("Radio B")));

    // R2: the first aircraft goes quiet and the newcomer remains: the hold stays.
    const qint64 later = t + SysidLinkGuard::kRecentMs + 1000;
    twins.observeHeartbeat(2, QStringLiteral("Radio B"), 1, px4, quad, later);
    twins.updateHold(1, later);
    QVERIFY(twins.held(1));
    QCOMPARE(twins.holdText(1), SysidLinkGuard::newcomerText(1));
    QVERIFY(twins.holdText(1).contains(QStringLiteral("is not the one this station was flying")));
    // ... and when it is the first aircraft that remains, the hold ends.
    SysidLinkGuard back;
    back.observeHeartbeat(1, QStringLiteral("Radio A"), 1, px4, quad, t);
    back.observeHeartbeat(2, QStringLiteral("Radio B"), 1, px4, quad, t + 5);
    back.observeHardwareId(1, 1, none, QStringLiteral("0001"));
    back.observeHardwareId(2, 1, none, QStringLiteral("0002"));
    back.updateHold(1, t + 6);
    QVERIFY(back.held(1));
    back.observeHeartbeat(1, QStringLiteral("Radio A"), 1, px4, quad, later);
    QVERIFY(back.updateHold(1, later));
    QVERIFY(!back.held(1));
    QCOMPARE(back.holdText(1), SysidLinkGuard::clearedText(1));

    // M2 and R2: another kind on a quiet owner's system ID, even long after.
    SysidLinkGuard quiet;
    quiet.observeHeartbeat(1, QStringLiteral("Radio"), 7, MAV_AUTOPILOT_ARDUPILOTMEGA, quad, 0);
    quiet.observeHeartbeat(2, QStringLiteral("UDP"), 7, px4, MAV_TYPE_FIXED_WING, 60000);
    QVERIFY(quiet.duplicate(7, 60000).found);
    quiet.updateHold(7, 60000);
    QVERIFY(quiet.held(7));
    QCOMPARE(quiet.holdText(7), SysidLinkGuard::newcomerText(7));

    // M3: a lagging redundant copy of a type change overlaps: never a duplicate.
    SysidLinkGuard lag;
    for (int i = 0; i < 10; ++i) {
        lag.observeHeartbeat(1, QStringLiteral("Radio"), 3, MAV_AUTOPILOT_ARDUPILOTMEGA,
                             i < 4 ? MAV_TYPE_FIXED_WING : MAV_TYPE_VTOL_FIXEDROTOR, i * 1000);
        lag.observeHeartbeat(2, QStringLiteral("LTE"), 3, MAV_AUTOPILOT_ARDUPILOTMEGA,
                             MAV_TYPE_FIXED_WING, i * 1000 + 6000);
        QVERIFY(!lag.duplicate(3, i * 1000 + 6000).found);
        lag.updateHold(3, i * 1000 + 6000);
        QVERIFY(!lag.held(3));
    }

    // Vehicle removed: forgotten. A link gone: the origin's identity stays.
    twins.forgetSysid(1);
    QVERIFY(!twins.held(1));
    g.forgetLink(2);
    QVERIFY(!g.takeIdRequest(1, 5, t + 50000));
}

// G116 M4: the shown and TAK name is unique and never reads as a TAK address.
void SwarmControlTest::_namesUniqueAndNotAddresses()
{
    const QString prefix = QStringLiteral("ALPHA");
    auto src = [&prefix](int sysid, const QString &callsign, const QString &asset = QString(),
                         const QString &tail = QString()) {
        Swarm::NameSources s;
        s.sysid = sysid;
        s.registryCallsign = callsign;
        s.assetName = asset;
        s.tail = tail;
        s.takPrefix = prefix;
        return s;
    };

    // A good name is used as is.
    Swarm::NameChoice c = Swarm::chooseName(src(2, QStringLiteral("HAWK")), {});
    QCOMPARE(c.name, QStringLiteral("HAWK"));
    QVERIFY(c.note.isEmpty());
    QCOMPARE(Swarm::chooseName(src(2, QString(), QStringLiteral("Survey One")), {}).name, QStringLiteral("Survey One"));

    // Names that read as an aircraft's TAK address fall back, with a note.
    for (const QString &bad : { QStringLiteral("ALPHA-3"), QStringLiteral("BRAVO 1"), QStringLiteral("42"),
                                QStringLiteral("ALPHA"), QStringLiteral("HAWK ALL"), QStringLiteral("Survey #1") }) {
        c = Swarm::chooseName(src(2, QString(), bad), {});
        QVERIFY2(c.name == QStringLiteral("ALPHA-2"), qPrintable(bad));
        QVERIFY2(c.note.contains(bad), qPrintable(c.note));
    }

    // The same name on two connected aircraft: both fall back, each to its own.
    const Swarm::NameSources a = src(2, QStringLiteral("HAWK"));
    const Swarm::NameSources b = src(3, QString(), QStringLiteral("hawk"));
    QCOMPARE(Swarm::chooseName(a, { b }).name, QStringLiteral("ALPHA-2"));
    QCOMPARE(Swarm::chooseName(b, { a }).name, QStringLiteral("ALPHA-3"));
    QVERIFY(Swarm::chooseName(b, { a }).note.contains(QStringLiteral("another aircraft")));
    // The asset named "ALPHA-3" on sysid 2 never shows as sysid 3's name.
    QCOMPARE(Swarm::chooseName(src(2, QString(), QStringLiteral("ALPHA-3")), { src(3, QString()) }).name,
             QStringLiteral("ALPHA-2"));

    // Through TakManager with two connected aircraft: unique names, and the note for the card.
    QVERIFY(_startAircraft(2));
    const int id1 = _vehicleFor(_links.at(0))->id();
    const int id2 = _vehicleFor(_links.at(1))->id();
    TakManager tak;
    tak._callsignPrefix = prefix;
    tak._fleet.clear();
    tak._fleet[id1].callsign = QStringLiteral("HAWK");
    tak._fleet[id2].tail = QStringLiteral("Hawk");
    QCOMPARE(tak.vehicleName(id1), QStringLiteral("ALPHA-%1").arg(id1));
    QCOMPARE(tak.vehicleName(id2), QStringLiteral("ALPHA-%1").arg(id2));
    QVERIFY(!tak.vehicleNameNote(id1).isEmpty());
    tak._fleet[id2].tail = QStringLiteral("N12AB");
    QCOMPARE(tak.vehicleName(id1), QStringLiteral("HAWK"));
    QCOMPARE(tak.vehicleName(id2), QStringLiteral("N12AB"));
    QVERIFY(tak.vehicleNameNote(id1).isEmpty());
}

// ---------------------------------------------------------------- MockLink

void SwarmControlTest::_stripShownForTwoNotOne()
{
    SwarmControl sc;
    QVERIFY(!sc.stripVisible());
    QVERIFY(_startAircraft(1));
    QVERIFY(!sc.stripVisible());                // a single-vehicle Fly view is unchanged
    QVERIFY(_startAircraft(2));
    QVERIFY(sc.stripVisible());

    // One name per aircraft, in the strip as in TAK.
    Vehicle *const a = _vehicleFor(_links.at(0));
    QCOMPARE(sc.vehicleName(a->id()), TakManager::instance()->vehicleName(a->id()));
    QVERIFY(sc.batteryText(a).startsWith(QStringLiteral("Battery")));

    _links.last()->disconnect();
    _links.removeLast();
    QVERIFY(waitFor([] { return MultiVehicleManager::instance()->vehicles()->count() == 1; }, 10000));
    QVERIFY(!sc.stripVisible());
}

void SwarmControlTest::_groupHoldFanOutTwoOfThree()
{
    QVERIFY(_startAircraft(3));
    _armAll();
    SwarmControl sc;
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    Vehicle *const c = _vehicleFor(_links.at(2));
    for (const SharedLinkInterfacePtr &l : _links) {
        _mock(l)->clearReceivedMavCommandCounts();
    }

    mvm->selectVehicle(a->id());
    mvm->selectVehicle(c->id());
    const QVariantMap plan = sc.prepare(QStringLiteral("hold"), QStringLiteral("selected"));
    QVERIFY(plan.value(QStringLiteral("ok")).toBool());
    QCOMPARE(plan.value(QStringLiteral("count")).toInt(), 2);
    const QStringList names = plan.value(QStringLiteral("names")).toStringList();
    QVERIFY(names.contains(sc.vehicleName(a->id())));
    QVERIFY(names.contains(sc.vehicleName(c->id())));
    QVERIFY(!names.contains(sc.vehicleName(b->id())));
    const QString message = plan.value(QStringLiteral("message")).toString();
    QVERIFY2(message.startsWith(QStringLiteral("Hold: 2 aircraft (")), qPrintable(message));
    QVERIFY(plainWording(message));
    QVERIFY(!plan.value(QStringLiteral("needsSecond")).toBool());

    // Nothing goes before the confirmation.
    QCOMPARE(holdCommands(_mock(_links.at(0))), 0);

    const QVariantMap sent = sc.confirm(plan.value(QStringLiteral("token")).toInt());
    QVERIFY(sent.value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&sc] { return allFinal(sc, 2); }, SwarmControl::kResultTimeoutMs + 5000));

    // A result for each target, and only for the targets.
    QVERIFY(!rowFor(sc, a->id()).isEmpty());
    QVERIFY(!rowFor(sc, c->id()).isEmpty());
    QVERIFY(rowFor(sc, b->id()).isEmpty());
    for (const QVariant &r : resultRows(sc)) {
        const QVariantMap m = r.toMap();
        QVERIFY(m.value(QStringLiteral("text")).toString().startsWith(m.value(QStringLiteral("name")).toString()));
        const int outcome = m.value(QStringLiteral("outcome")).toInt();
        QVERIFY(outcome == int(Swarm::Outcome::Accepted) || outcome == int(Swarm::Outcome::Refused)
                || outcome == int(Swarm::Outcome::NoAnswer));
    }

    // The command reached A and C, and never B.
    QVERIFY(holdCommands(_mock(_links.at(0))) >= 1);
    QVERIFY(holdCommands(_mock(_links.at(2))) >= 1);
    QCOMPARE(holdCommands(_mock(_links.at(1))), 0);

    // A confirmation is used once.
    const int before = holdCommands(_mock(_links.at(0)));
    QVERIFY(!sc.confirm(plan.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QCOMPARE(holdCommands(_mock(_links.at(0))), before);
}

void SwarmControlTest::_groupRtlAllThreeAccepted()
{
    QVERIFY(_startAircraft(3));
    _armAll();
    SwarmControl sc;

    const QVariantMap plan = sc.prepare(QStringLiteral("rtl"), QStringLiteral("all"));
    QVERIFY(plan.value(QStringLiteral("ok")).toBool());
    QCOMPARE(plan.value(QStringLiteral("count")).toInt(), 3);
    QVERIFY(plan.value(QStringLiteral("message")).toString().startsWith(QStringLiteral("Return to launch: 3 aircraft (")));

    QVERIFY(sc.confirm(plan.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&sc] { return allFinal(sc, 3); }, SwarmControl::kResultTimeoutMs + 5000));
    for (const SharedLinkInterfacePtr &l : _links) {
        Vehicle *const v = _vehicleFor(l);
        const QVariantMap row = rowFor(sc, v->id());
        QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::Accepted));
        QCOMPARE(v->flightMode(), v->rtlFlightMode());
    }
}

void SwarmControlTest::_removedAndStaleNeverCommanded()
{
    QVERIFY(_startAircraft(3));
    _armAll();
    SwarmControl sc;
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    const int aId = a->id();
    const int bId = b->id();
    const int cId = _vehicleFor(_links.at(2))->id();
    MockLink *const mockA = _mock(_links.at(0));
    MockLink *const mockB = _mock(_links.at(1));
    for (const SharedLinkInterfacePtr &l : _links) {
        _mock(l)->clearReceivedMavCommandCounts();
    }

    // All three are named. Then B's link goes quiet and C is removed.
    const QVariantMap plan = sc.prepare(QStringLiteral("hold"), QStringLiteral("all"));
    QCOMPARE(plan.value(QStringLiteral("count")).toInt(), 3);
    mockB->setCommLost(true);
    QVERIFY(waitFor([&sc, bId] { return sc.linkStale(bId); }, int(Swarm::kStaleLinkMs) * 3));
    _links.at(2)->disconnect();
    QVERIFY(waitFor([mvm, cId] { return mvm->getVehicleById(cId) == nullptr; }, 10000));

    QVERIFY(sc.confirm(plan.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&sc] { return allFinal(sc, 3); }, SwarmControl::kResultTimeoutMs + 5000));

    QCOMPARE(rowFor(sc, bId).value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QCOMPARE(rowFor(sc, bId).value(QStringLiteral("detail")).toString(), QStringLiteral("link lost"));
    QCOMPARE(rowFor(sc, cId).value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QCOMPARE(rowFor(sc, cId).value(QStringLiteral("detail")).toString(), QStringLiteral("disconnected since the confirmation"));
    QVERIFY(rowFor(sc, aId).value(QStringLiteral("outcome")).toInt() != int(Swarm::Outcome::NotSent));
    QVERIFY(holdCommands(mockA) >= 1);
    QCOMPARE(holdCommands(mockB), 0);

    // A stale aircraft is left out of a new target set and says why.
    const QVariantMap next = sc.prepare(QStringLiteral("hold"), QStringLiteral("all"));
    QVERIFY(next.value(QStringLiteral("ok")).toBool());
    QCOMPARE(next.value(QStringLiteral("count")).toInt(), 1);
    QVERIFY(next.value(QStringLiteral("message")).toString().contains(QStringLiteral("Not included: ")));
    QVERIFY(next.value(QStringLiteral("message")).toString().contains(QStringLiteral("(link lost)")));
    sc.cancel(next.value(QStringLiteral("token")).toInt());
    QVERIFY(!sc.confirm(next.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    mockB->setCommLost(false);
}

void SwarmControlTest::_groupArmNeedsSecondConfirmation()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    QVERIFY(waitFor([a, b] { return a->parameterManager()->parametersReady() && b->parameterManager()->parametersReady(); }, 20000));
    MockLink *const mockA = _mock(_links.at(0));
    MockLink *const mockB = _mock(_links.at(1));
    mockA->clearReceivedMavCommandCounts();
    mockB->clearReceivedMavCommandCounts();
    mvm->selectVehicle(a->id());
    mvm->selectVehicle(b->id());

    // The arm confirmation shows each aircraft's configured failsafe, read from its parameters.
    QVariantMap plan = sc.prepare(QStringLiteral("arm"), QStringLiteral("selected"));
    QVERIFY(plan.value(QStringLiteral("ok")).toBool());
    QVERIFY(plan.value(QStringLiteral("needsSecond")).toBool());
    const QString message = plan.value(QStringLiteral("message")).toString();
    QVERIFY2(message.contains(QStringLiteral("NAV_DLL_ACT")), qPrintable(message));
    QVERIFY2(message.contains(QStringLiteral("COM_LOW_BAT_ACT")), qPrintable(message));
    QVERIFY(message.contains(QStringLiteral("changes no failsafe")));
    QVERIFY(plainWording(message));
    const int token = plan.value(QStringLiteral("token")).toInt();

    // The second slide never stands in for the first.
    QVERIFY(!sc.confirmSecond(token).value(QStringLiteral("ok")).toBool());
    QVERIFY(!sc.confirmSecond(token).value(QStringLiteral("ok")).toBool());
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 0);

    // First slide: nothing armed yet, a second confirmation that names both.
    const QVariantMap first = sc.confirm(token);
    QVERIFY(first.value(QStringLiteral("ok")).toBool());
    QVERIFY(first.value(QStringLiteral("needsSecond")).toBool());
    QVERIFY(first.value(QStringLiteral("message")).toString().startsWith(QStringLiteral("Second confirmation.")));
    QVERIFY(first.value(QStringLiteral("message")).toString().contains(sc.vehicleName(a->id())));
    QVERIFY(first.value(QStringLiteral("message")).toString().contains(sc.vehicleName(b->id())));
    QTest::qWait(300);
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 0);
    QCOMPARE(mockB->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 0);
    QVERIFY(!a->armed());
    QVERIFY(!b->armed());
    QVERIFY(!sc.confirm(token).value(QStringLiteral("ok")).toBool());      // the first slide again is not the second

    // Second slide: both armed, each with its own result.
    QVERIFY(sc.confirmSecond(token).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([a, b] { return a->armed() && b->armed(); }, 10000));
    QVERIFY(waitFor([&sc] { return allFinal(sc, 2); }, SwarmControl::kResultTimeoutMs + 5000));
    QCOMPARE(rowFor(sc, a->id()).value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::Accepted));
    QCOMPARE(rowFor(sc, b->id()).value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::Accepted));
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 1);
    QCOMPARE(mockB->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 1);
    QVERIFY(!sc.confirmSecond(token).value(QStringLiteral("ok")).toBool());     // used up

    // One selected aircraft: one confirmation, as for a single arm.
    for (const SharedLinkInterfacePtr &l : _links) {
        _vehicleFor(l)->setArmed(false, false);
    }
    QVERIFY(waitFor([a, b] { return !a->armed() && !b->armed(); }, 10000));
    mvm->deselectVehicle(b->id());
    plan = sc.prepare(QStringLiteral("arm"), QStringLiteral("selected"));
    QVERIFY(!plan.value(QStringLiteral("needsSecond")).toBool());
    sc.cancel(plan.value(QStringLiteral("token")).toInt());
}

void SwarmControlTest::_singleTargetRefusal()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    QCOMPARE(sc.singleTargetRefusal(a), QString());
    QCOMPARE(sc.singleTargetRefusal(nullptr), QStringLiteral("No aircraft. Command not sent."));

    const QString line = sc.singleTargetLine(a, QStringLiteral("Land"));
    QVERIFY2(line.startsWith(QStringLiteral("Land: %1 only. 1 other aircraft").arg(sc.vehicleName(a->id()))), qPrintable(line));

    // Stale with two connected: refused.
    _mock(_links.at(1))->setCommLost(true);
    QVERIFY(waitFor([&sc, b] { return sc.linkStale(b->id()); }, int(Swarm::kStaleLinkMs) * 3));
    QVERIFY(sc.singleTargetRefusal(b).contains(QStringLiteral("link lost")));
    _mock(_links.at(1))->setCommLost(false);
    QVERIFY(waitFor([&sc, b] { return !sc.linkStale(b->id()); }, 10000));

    // Removed: refused by pointer, even if asked by a stale reference.
    const QPointer<Vehicle> gone(b);
    _links.at(1)->disconnect();
    QVERIFY(waitFor([&gone] { return gone.isNull() || MultiVehicleManager::instance()->getVehicleById(gone->id()) != gone.data(); }, 10000));
    if (!gone.isNull()) {
        QVERIFY(sc.singleTargetRefusal(gone.data()).contains(QStringLiteral("no longer connected")));
    }
    // One aircraft left: the target line names it alone.
    QCOMPARE(sc.singleTargetLine(a, QStringLiteral("Land")), QStringLiteral("Land: %1").arg(sc.vehicleName(a->id())));
}

void SwarmControlTest::_alertsForNonActiveAircraft()
{
    QVERIFY(_startAircraft(2));
    _armAll();
    SwarmControl sc;
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const active = mvm->activeVehicle();
    QVERIFY(active);
    Vehicle *other = _vehicleFor(_links.at(0));
    int otherIndex = 0;
    if (other == active) {
        other = _vehicleFor(_links.at(1));
        otherIndex = 1;
    }
    const int otherId = other->id();
    const QString otherName = sc.vehicleName(otherId);
    MockLink *const mock = _mock(_links.at(otherIndex));
    QSignalSpy raised(&sc, &SwarmControl::alertRaised);

    const auto waitAlert = [&raised, otherId](Swarm::AlertKind kind, int timeoutMs) {
        return waitFor([&raised, otherId, kind] {
            for (const QList<QVariant> &args : raised) {
                if (args.at(0).toInt() == otherId && args.at(1).toInt() == int(kind)) {
                    return true;
                }
            }
            return false;
        }, timeoutMs);
    };

    // A mode change GC did not ask for: the aircraft goes to Return on its own.
    {
        mavlink_message_t msg{};
        const uint32_t rtlCustomMode = (4u << 16) | (5u << 24);       // PX4 AUTO / RTL
        mavlink_msg_set_mode_pack_chan(MAVLinkProtocol::instance()->getSystemId(),
                                       MAVLinkProtocol::getComponentId(),
                                       _links.at(otherIndex)->mavlinkChannel(), &msg, uint8_t(otherId),
                                       MAV_MODE_FLAG_CUSTOM_MODE_ENABLED | MAV_MODE_FLAG_SAFETY_ARMED,
                                       rtlCustomMode);
        uint8_t buffer[MAVLINK_MAX_PACKET_LEN];
        const uint16_t len = mavlink_msg_to_send_buffer(buffer, &msg);
        (void) _links.at(otherIndex)->writeBytesThreadSafe(reinterpret_cast<const char *>(buffer), len);
    }
    QVERIFY(waitAlert(Swarm::AlertKind::ModeChangedOnItsOwn, 10000));
    QVERIFY(mvm->activeVehicle() == active);                         // never steals the active vehicle
    bool named = false;
    for (const QList<QVariant> &args : raised) {
        if (args.at(0).toInt() == otherId && args.at(2).toString().startsWith(otherName)) {
            named = true;
        }
    }
    QVERIFY(named);

    // A mode change GC asked for raises nothing.
    raised.clear();
    other->setFlightMode(other->pauseFlightMode());
    QVERIFY(waitFor([other] { return other->flightMode() == other->pauseFlightMode(); }, 10000));
    QTest::qWait(500);
    for (const QList<QVariant> &args : raised) {
        QVERIFY(!(args.at(0).toInt() == otherId && args.at(1).toInt() == int(Swarm::AlertKind::ModeChangedOnItsOwn)));
    }

    // Battery: the aircraft reports low, then critical.
    raised.clear();
    {
        FactGroup *const battery = qobject_cast<FactGroup *>(other->batteries()->get(0));
        QVERIFY(battery);
        // From a known OK (MockLink's own battery drains as the test runs).
        battery->getFact(QStringLiteral("chargeState"))->setRawValue(MAV_BATTERY_CHARGE_STATE_OK);
        sc._tick();
        battery->getFact(QStringLiteral("chargeState"))->setRawValue(MAV_BATTERY_CHARGE_STATE_LOW);
        sc._tick();
        battery->getFact(QStringLiteral("chargeState"))->setRawValue(MAV_BATTERY_CHARGE_STATE_CRITICAL);
        sc._tick();
    }
    QVERIFY(waitAlert(Swarm::AlertKind::BatteryLow, 1000));
    QVERIFY(waitAlert(Swarm::AlertKind::BatteryCritical, 1000));

    // Link lost and back.
    raised.clear();
    mock->setCommLost(true);
    QVERIFY(waitAlert(Swarm::AlertKind::LinkLost, int(Swarm::kStaleLinkMs) * 3));
    mock->setCommLost(false);
    QVERIFY(waitAlert(Swarm::AlertKind::LinkRegained, int(Swarm::kStaleLinkMs) * 3));
    QVERIFY(mvm->activeVehicle() == active);

    // Each banner can be dismissed.
    QVERIFY(!sc.alerts().isEmpty());
    const int firstId = sc.alerts().first().toMap().value(QStringLiteral("id")).toInt();
    const int count = int(sc.alerts().size());
    sc.dismissAlert(firstId);
    QCOMPARE(int(sc.alerts().size()), count - 1);
}

// G116 M1, R1, R2: two aircraft on one system ID (here a quad and a plane,
// which MockLink can tell apart; identical aircraft differ by hardware ID,
// tested above). Nothing is dropped: the vehicle keeps both links. ARM and
// the other commands are held; RTL goes on every link, so both aircraft get
// it. When the first aircraft goes and the newcomer remains, the hold stays.
void SwarmControlTest::_duplicateSysidHoldsCommands()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    QSignalSpy raised(&sc, &SwarmControl::alertRaised);

    const auto startSame = [](const QString &name, MAV_TYPE type) {
        MockConfiguration *const c = new MockConfiguration(name);
        SharedLinkConfigurationPtr cfg(c);
        c->setDynamic(true);
        c->setFirmwareType(MAV_AUTOPILOT_PX4);
        c->setVehicleType(type);
        c->setIncrementVehicleId(false);        // the same system ID on both links
        SharedLinkInterfacePtr link;
        if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
            link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
        }
        return link;
    };
    _links << startSame(QStringLiteral("G116 quad"), MAV_TYPE_QUADROTOR);
    QVERIFY(_links.last());
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    Vehicle *const v = qobject_cast<Vehicle *>(mvm->vehicles()->get(0));
    QVERIFY(v);
    const int sysid = v->id();
    QVERIFY(!mvm->sysidDuplicate(sysid));
    QCOMPARE(sc.singleTargetRefusal(v), QString());

    _links << startSame(QStringLiteral("G116 plane"), MAV_TYPE_FIXED_WING);
    QVERIFY(_links.last());
    MockLink *const quad = _mock(_links.at(0));
    MockLink *const plane = _mock(_links.at(1));
    QCOMPARE(plane->vehicleId(), sysid);
    QVERIFY(waitFor([mvm, sysid] { return mvm->sysidDuplicate(sysid); }, 10000));
    QCOMPARE(mvm->vehicles()->count(), 1);
    // Nothing dropped: the vehicle still has both links.
    QVERIFY(waitFor([v] { return v->vehicleLinkManager()->linkNames().size() == 2; }, 5000));

    // The banner names the system ID and both links.
    QVERIFY(waitFor([&raised, sysid] {
        for (const QList<QVariant> &args : raised) {
            if (args.at(0).toInt() == sysid && args.at(1).toInt() == int(Swarm::AlertKind::DuplicateSysid)) {
                return args.at(2).toString().contains(QStringLiteral("G116 quad"))
                       && args.at(2).toString().contains(QStringLiteral("G116 plane"));
            }
        }
        return false;
    }, 2000));

    // ARM: held on both paths, with the reason; nothing arms either aircraft.
    QVERIFY(sc.singleTargetRefusal(v).contains(QStringLiteral("system ID %1").arg(sysid)));
    QVERIFY(sc.singleTargetRefusal(v, QStringLiteral("arm")).contains(QStringLiteral("system ID %1").arg(sysid)));
    const QVariantMap armPlan = sc.prepare(QStringLiteral("arm"), QStringLiteral("all"));
    QVERIFY(!armPlan.value(QStringLiteral("ok")).toBool());
    QVERIFY(armPlan.value(QStringLiteral("reason")).toString().contains(SysidLinkGuard::holdReason(sysid)));
    QCOMPARE(quad->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 0);
    QCOMPARE(plane->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 0);

    // R1: RTL is never held by a duplicate. It goes on every link, so both get it.
    QCOMPARE(sc.singleTargetRefusal(v, QStringLiteral("rtl")), QString());
    QVERIFY(sc.everyLinkNote(v, QStringLiteral("rtl")).contains(QStringLiteral("goes to every aircraft on system ID %1").arg(sysid)));
    quad->clearReceivedMavCommandCounts();
    plane->clearReceivedMavCommandCounts();
    const QVariantMap rtlPlan = sc.prepare(QStringLiteral("rtl"), QStringLiteral("all"));
    QVERIFY(rtlPlan.value(QStringLiteral("ok")).toBool());
    QVERIFY2(rtlPlan.value(QStringLiteral("message")).toString().contains(
                 QStringLiteral("Return to launch goes to every aircraft on system ID %1").arg(sysid)),
             qPrintable(rtlPlan.value(QStringLiteral("message")).toString()));
    QVERIFY(sc.confirm(rtlPlan.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([quad, plane] {
        return quad->receivedMavCommandCount(MAV_CMD_NAV_RETURN_TO_LAUNCH) >= 1
               && plane->receivedMavCommandCount(MAV_CMD_NAV_RETURN_TO_LAUNCH) >= 1;
    }, 5000));
    const QVariantMap row = rowFor(sc, sysid);
    QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::SentEveryLink));
    QVERIFY(row.value(QStringLiteral("detail")).toString().contains(QStringLiteral("G116 quad")));
    QVERIFY(row.value(QStringLiteral("detail")).toString().contains(QStringLiteral("G116 plane")));
    // The single-vehicle slider path does the same.
    quad->clearReceivedMavCommandCounts();
    plane->clearReceivedMavCommandCounts();
    QVERIFY(sc.sendRecoveryOnEveryLink(v, QStringLiteral("land")).contains(QStringLiteral("every aircraft on system ID")));
    QVERIFY(waitFor([quad, plane] {
        return quad->receivedMavCommandCount(MAV_CMD_NAV_LAND) >= 1 && plane->receivedMavCommandCount(MAV_CMD_NAV_LAND) >= 1;
    }, 5000));
    QCOMPARE(sc.sendRecoveryOnEveryLink(v, QStringLiteral("arm")), QString());

    // R2: the first aircraft (the quad) goes and the plane remains: the hold
    // stays, and the banner says this is not the aircraft GC was flying.
    _links.first()->disconnect();
    _links.removeFirst();
    QVERIFY(waitFor([v] { return v->vehicleLinkManager()->linkNames().size() == 1; }, 10000));
    QVERIFY(mvm->sysidDuplicate(sysid));
    QVERIFY(waitFor([mvm, sysid] {
        return mvm->sysidDuplicateText(sysid).contains(QStringLiteral("is not the one this station was flying"));
    }, int(SysidLinkGuard::kRecentMs) + 5000));
    QVERIFY(mvm->sysidDuplicate(sysid));
    QVERIFY(sc.singleTargetRefusal(v, QStringLiteral("arm")).contains(QStringLiteral("is not the one this station was flying")));
}

// G116 R2: with the newcomer gone and the first aircraft remaining, commands go again.
void SwarmControlTest::_duplicateEndsWhenFirstAircraftRemains()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    const auto startSame = [](const QString &name, MAV_TYPE type) {
        MockConfiguration *const c = new MockConfiguration(name);
        SharedLinkConfigurationPtr cfg(c);
        c->setDynamic(true);
        c->setFirmwareType(MAV_AUTOPILOT_PX4);
        c->setVehicleType(type);
        c->setIncrementVehicleId(false);
        SharedLinkInterfacePtr link;
        if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
            link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
        }
        return link;
    };
    _links << startSame(QStringLiteral("G116 first"), MAV_TYPE_QUADROTOR);
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    Vehicle *const v = qobject_cast<Vehicle *>(mvm->vehicles()->get(0));
    const int sysid = v->id();
    _links << startSame(QStringLiteral("G116 second"), MAV_TYPE_FIXED_WING);
    QVERIFY(waitFor([mvm, sysid] { return mvm->sysidDuplicate(sysid); }, 10000));
    _links.last()->disconnect();
    _links.removeLast();
    QVERIFY(waitFor([mvm, sysid] { return !mvm->sysidDuplicate(sysid); }, int(SysidLinkGuard::kRecentMs) + 5000));
    QCOMPARE(sc.singleTargetRefusal(v), QString());
}

// G116 R3: with one aircraft left after the active one was removed, the
// joystick hold can always be released: its banner cannot be dismissed or
// pushed out while the hold is on, and picking the aircraft releases it.
void SwarmControlTest::_joystickHoldReleasableWithOneLeft()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    Vehicle *const active = mvm->activeVehicle();
    QVERIFY(active);
    const SharedLinkInterfacePtr activeLink = _vehicleFor(_links.at(0)) == active ? _links.at(0) : _links.at(1);
    const SharedLinkInterfacePtr otherLink = activeLink == _links.at(0) ? _links.at(1) : _links.at(0);
    Vehicle *const remaining = _vehicleFor(otherLink);
    activeLink->disconnect();
    QVERIFY(waitFor([mvm, remaining] { return mvm->activeVehicle() == remaining; }, 10000));
    QCOMPARE(mvm->vehicles()->count(), 1);
    QVERIFY(sc.manualControlHeld());
    QVERIFY(!sc.stripVisible());        // the strip is gone; the Fly view button is not

    int heldId = -1;
    for (const QVariant &r : sc.alerts()) {
        if (r.toMap().value(QStringLiteral("confirmActive")).toBool()) {
            heldId = r.toMap().value(QStringLiteral("id")).toInt();
        }
    }
    QVERIFY(heldId > 0);
    sc.dismissAlert(heldId);                                   // cannot be dismissed while held
    for (int i = 0; i < SwarmControl::kMaxAlerts + 3; ++i) {   // nor pushed out
        sc._raise(remaining->id(), Swarm::AlertKind::BatteryLow, QStringLiteral("%1%").arg(40 - i), true);
    }
    bool still = false;
    for (const QVariant &r : sc.alerts()) {
        still = still || r.toMap().value(QStringLiteral("id")).toInt() == heldId;
    }
    QVERIFY(still);

    // Picking the aircraft releases the hold, as Confirm does.
    mvm->setActiveVehicle(remaining);
    QVERIFY(!sc.manualControlHeld());
    sc.dismissAlert(heldId);
    for (const QVariant &r : sc.alerts()) {
        QVERIFY(r.toMap().value(QStringLiteral("id")).toInt() != heldId);
    }
}

// G116 M5: ArduPilot clears "flying" in the same heartbeat, before the armed
// state. A disarm at height is "disarmed in flight", never "has landed".
void SwarmControlTest::_disarmInFlightArduPilotOrder()
{
    QVERIFY(Swarm::disarmedInFlight(true, 40.0));
    QVERIFY(!Swarm::disarmedInFlight(true, 0.4));       // landed and disarmed
    QVERIFY(!Swarm::disarmedInFlight(false, 40.0));
    QVERIFY(Swarm::disarmedInFlight(true, std::nan("")));

    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *other = _vehicleFor(_links.at(0));
    if (other == mvm->activeVehicle()) {
        other = _vehicleFor(_links.at(1));
    }
    const int id = other->id();
    double height = 40.0;
    sc._heightAboveHome = [&height](Vehicle *) { return height; };
    QSignalSpy raised(&sc, &SwarmControl::alertRaised);
    const auto count = [&raised, id](Swarm::AlertKind kind) {
        int n = 0;
        for (const QList<QVariant> &args : raised) {
            n += (args.at(0).toInt() == id && args.at(1).toInt() == int(kind)) ? 1 : 0;
        }
        return n;
    };

    // In the air at 40 m.
    emit other->armedChanged(true);
    emit other->flyingChanged(true);
    // ArduPilot order: flying false first, then the disarm.
    emit other->flyingChanged(false);
    emit other->armedChanged(false);
    QCOMPARE(count(Swarm::AlertKind::DisarmedInFlight), 1);
    QTest::qWait(SwarmControl::kLandedHoldMs + 1000);
    QCOMPARE(count(Swarm::AlertKind::Landed), 0);

    // A real landing: down at 0.4 m, then disarmed. "Has landed", no disarm alert.
    raised.clear();
    height = 0.4;
    emit other->armedChanged(true);
    emit other->flyingChanged(true);
    emit other->flyingChanged(false);
    emit other->armedChanged(false);
    QCOMPARE(count(Swarm::AlertKind::DisarmedInFlight), 0);
    QVERIFY(waitFor([&count] { return count(Swarm::AlertKind::Landed) == 1; }, SwarmControl::kLandedHoldMs + 2000));
}

// G116 M6: removing a non-active aircraft leaves the active one. Removing the
// active one names both aircraft and holds joystick output until confirmed.
void SwarmControlTest::_removalKeepsActiveVehicle()
{
    QVERIFY(_startAircraft(3));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    QSignalSpy raised(&sc, &SwarmControl::alertRaised);
    Vehicle *const b = _vehicleFor(_links.at(1));
    mvm->setActiveVehicle(b);
    QVERIFY(waitFor([mvm, b] { return mvm->activeVehicle() == b; }, 5000));
    QVERIFY(!mvm->manualControlHeld());
    QSignalSpy activeChanged(mvm, &MultiVehicleManager::activeVehicleChanged);

    // C goes away: B stays active, no hold.
    const int cId = _vehicleFor(_links.at(2))->id();
    _links.at(2)->disconnect();
    QVERIFY(waitFor([mvm, cId] { return mvm->getVehicleById(cId) == nullptr; }, 10000));
    QTest::qWait(300);
    QVERIFY(mvm->activeVehicle() == b);
    QCOMPARE(int(activeChanged.count()), 0);
    QVERIFY(!mvm->manualControlHeld());

    // B, the active one, goes away: A is active, the banner names both, joystick held.
    const int bId = b->id();
    const QString bName = sc.vehicleName(bId);
    Vehicle *const a = _vehicleFor(_links.at(0));
    _links.at(1)->disconnect();
    QVERIFY(waitFor([mvm, a] { return mvm->activeVehicle() == a; }, 10000));
    QVERIFY(mvm->manualControlHeld());
    QVERIFY(sc.manualControlHeld());
    bool named = false;
    for (const QList<QVariant> &args : raised) {
        if (args.at(1).toInt() == int(Swarm::AlertKind::ActiveReplaced)) {
            const QString text = args.at(2).toString();
            named = text.contains(sc.vehicleName(a->id())) && text.contains(bName);
        }
    }
    QVERIFY(named);
    sc.confirmActiveVehicle();
    QVERIFY(!mvm->manualControlHeld());
}

// G116 round 3: during a duplicate, RTL, LAND and HOLD go only on links that
// carried a message from that system ID within the stale limit, and never on
// a forwarding link, so a bridge cannot carry them to another station's
// aircraft that shares the system ID. A link not heard from it gets nothing.
void SwarmControlTest::_everyLinkOnlyFreshNonForwarding()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    const auto start = [](const QString &name, MAV_TYPE type, bool increment) {
        MockConfiguration *const c = new MockConfiguration(name);
        SharedLinkConfigurationPtr cfg(c);
        c->setDynamic(true);
        c->setFirmwareType(MAV_AUTOPILOT_PX4);
        c->setVehicleType(type);
        c->setIncrementVehicleId(increment);
        SharedLinkInterfacePtr link;
        if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
            link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
        }
        return link;
    };
    // Another aircraft on its own system ID, never heard on the shared one.
    _links << start(QStringLiteral("G116 other"), MAV_TYPE_QUADROTOR, true);
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    const int otherId = _mock(_links.last())->vehicleId();
    // The shared system ID: a quad on a radio, a plane seen through a link named
    // as QGC's forwarding link, and a late plane whose link then goes quiet.
    _links << start(QStringLiteral("G116 radio"), MAV_TYPE_QUADROTOR, false);
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 2; }, 10000));
    const int sysid = _mock(_links.last())->vehicleId();
    QVERIFY(sysid != otherId);
    Vehicle *const v = mvm->getVehicleById(sysid);
    QVERIFY(v);
    _links << start(QStringLiteral("MAVLink Forwarding Link"), MAV_TYPE_FIXED_WING, false);
    _links << start(QStringLiteral("G116 late"), MAV_TYPE_FIXED_WING, false);
    QCOMPARE(_mock(_links.at(2))->vehicleId(), sysid);
    QCOMPARE(_mock(_links.at(3))->vehicleId(), sysid);
    QVERIFY(waitFor([mvm, sysid] { return mvm->sysidDuplicate(sysid); }, 10000));
    MockLink *const other = _mock(_links.at(0));
    MockLink *const radio = _mock(_links.at(1));
    MockLink *const forwarding = _mock(_links.at(2));
    MockLink *const late = _mock(_links.at(3));

    // The late plane's link goes quiet for longer than the stale limit.
    late->setCommLost(true);
    QTest::qWait(int(MultiVehicleManager::kEveryLinkFreshMs) + 1500);
    QVERIFY(mvm->sysidDuplicate(sysid));        // the forwarding link keeps it a duplicate
    for (MockLink *m : { other, radio, forwarding, late }) {
        m->clearReceivedMavCommandCounts();
    }

    const QString result = sc.sendRecoveryOnEveryLink(v, QStringLiteral("rtl"));
    QVERIFY2(result.contains(QStringLiteral("G116 radio")), qPrintable(result));
    QVERIFY(!result.contains(QStringLiteral("MAVLink Forwarding Link")));
    QVERIFY(!result.contains(QStringLiteral("G116 late")));
    QVERIFY(waitFor([radio] { return radio->receivedMavCommandCount(MAV_CMD_NAV_RETURN_TO_LAUNCH) >= 1; }, 5000));
    QTest::qWait(500);
    QCOMPARE(forwarding->receivedMavCommandCount(MAV_CMD_NAV_RETURN_TO_LAUNCH), 0);
    QCOMPARE(late->receivedMavCommandCount(MAV_CMD_NAV_RETURN_TO_LAUNCH), 0);
    QCOMPARE(other->receivedMavCommandCount(MAV_CMD_NAV_RETURN_TO_LAUNCH), 0);
    late->setCommLost(false);
}

// G116 round 3: the same aircraft back under the same system ID is not a
// change of aircraft, so no joystick hold starts for it.
void SwarmControlTest::_sameAircraftBackIsNotReplaced()
{
    SysidLinkGuard::Identity before;
    before.links = { 11, 12 };
    SysidLinkGuard::Identity sameLink;
    sameLink.links = { 12 };
    QVERIFY(SysidLinkGuard::sameIdentity(before, sameLink));
    SysidLinkGuard::Identity otherLink;
    otherLink.links = { 13 };
    QVERIFY(!SysidLinkGuard::sameIdentity(before, otherLink));
    before.uid2 = QStringLiteral("aa01");
    otherLink.uid2 = QStringLiteral("AA01");
    QVERIFY(SysidLinkGuard::sameIdentity(before, otherLink));      // same hardware ID
    otherLink.uid2 = QStringLiteral("bb02");
    QVERIFY(!SysidLinkGuard::sameIdentity(before, otherLink));
    otherLink.uid2.clear();
    otherLink.uid = QStringLiteral("00000000000000ab");            // uid against uid2: unknown, not the same
    QVERIFY(!SysidLinkGuard::sameIdentity(before, otherLink));
}

// G128: a Start mission for an aircraft whose takeoff or mode wait is still running is not sent; the row says so.
void SwarmControlTest::_startNotSentWhileAWaitRunsOnThatAircraft()
{
    // A mode change goes out as DO_SET_MODE, which the mock never acts on, so A's mode wait stays open.
    QSettings settings;
    const QVariant before = settings.value(QStringLiteral("RotorLab/px4DoSetMode"));
    const bool had = settings.contains(QStringLiteral("RotorLab/px4DoSetMode"));
    settings.setValue(QStringLiteral("RotorLab/px4DoSetMode"), true);

    QVERIFY(_startAircraft(2));
    _armAll();      // Start mission leaves out an aircraft that is not armed
    SwarmControl sc;
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    mvm->deselectAllVehicles();
    mvm->selectVehicle(a->id());
    const QVariantMap plan = sc.prepare(QStringLiteral("startmission"), QStringLiteral("selected"));
    QVERIFY2(plan.value(QStringLiteral("ok")).toBool(), qPrintable(plan.value(QStringLiteral("reason")).toString()));
    const int token = plan.value(QStringLiteral("token")).toInt();
    mockA->clearReceivedMavCommandCounts();

    bool confirmedInsideWait = false;
    bool confirmOk = false;
    QTimer::singleShot(0, this, [&] {
        // Inside A's RTL mode wait: the processEvents of the wait runs this.
        confirmedInsideWait = a->firmwarePlugin()->modeWaitRunning(a);
        confirmOk = sc.confirm(token).value(QStringLiteral("ok")).toBool();
        a->noteFlightModeRequestQuiet();     // A's wait ends at its next poll
    });
    a->firmwarePlugin()->guidedModeRTL(a, false);

    // Restore the setting before anything can fail.
    if (had) {
        settings.setValue(QStringLiteral("RotorLab/px4DoSetMode"), before);
    } else {
        settings.remove(QStringLiteral("RotorLab/px4DoSetMode"));
    }

    QVERIFY(confirmedInsideWait);
    QVERIFY(confirmOk);
    QVERIFY(waitFor([&sc] { return allFinal(sc, 1); }, SwarmControl::kResultTimeoutMs + 5000));
    const QVariantMap row = rowFor(sc, a->id());
    QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QVERIFY2(row.value(QStringLiteral("detail")).toString().contains(QStringLiteral("a takeoff or start was already waiting on this aircraft")),
             qPrintable(row.value(QStringLiteral("detail")).toString()));
    QVERIFY(plainWording(row.value(QStringLiteral("text")).toString()));
    // Nothing of a start went out: no arming, no takeoff.
    QTest::qWait(500);
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 0);
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
}
