#include "ModeWaitTest.h"

#include "Fact.h"
#include "FirmwarePlugin.h"
#include "GeoFenceManager.h"
#include "LinkManager.h"
#include "MAVLinkProtocol.h"
#include "MissionManager.h"
#include "MockConfiguration.h"
#include "MockLink.h"
#include "PX4FirmwarePlugin.h"
#include "MultiVehicleManager.h"
#include "QGCMAVLink.h"
#include "QmlObjectListModel.h"
#include "RallyPointManager.h"
#include "Vehicle.h"

#include <cmath>
#include <functional>
#include <memory>

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDebug>
#include <QtCore/QThread>
#include <QtCore/QSettings>
#include <QtCore/QVariant>
#include <QtCore/QEvent>
#include <QtCore/QPointer>
#include <QtCore/QElapsedTimer>
#include <QtCore/QMetaObject>
#include <QtCore/QObject>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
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

/// Runs `action` once, from the event loop, as soon as `ready` is true (no `ready` means at the first pass).
/// FirmwarePlugin's waits call processEvents on every poll, so when this is created just before the call that
/// starts a wait, the action runs inside that wait. Both a queued call and a zero-interval timer are used: the
/// queued call is a sure first pass, the timer keeps checking `ready`. Destroying the object drops what is pending.
class FireWhen : public QObject
{
public:
    FireWhen(std::function<bool()> ready, std::function<void()> action)
        : _ready(std::move(ready))
        , _action(std::move(action))
    {
        _timer.setInterval(0);
        QObject::connect(&_timer, &QTimer::timeout, this, [this] { _poll(); });
        _timer.start();
        QMetaObject::invokeMethod(this, [this] { _poll(); }, Qt::QueuedConnection);
    }

    bool fired() const { return _fired; }

private:
    void _poll()
    {
        if (_fired || (_ready && !_ready())) {
            return;
        }
        _fired = true;
        _timer.stop();
        _action();
    }

    std::function<bool()> _ready;
    std::function<void()> _action;
    QTimer _timer;
    bool _fired = false;
};

/// The PX4 plugin with its protected waits made callable. takeoff() is the ArduPilot takeoff sequence
/// (APMFirmwarePlugin::_guidedModeTakeoff): mode, arm, then the takeoff command, each step only if the one before returned true.
class WaitProbe : public PX4FirmwarePlugin
{
public:
    bool setMode(Vehicle *v, const QString &mode) const { return _setFlightModeAndValidate(v, mode); }
    bool arm(Vehicle *v) const { return _armVehicleAndValidate(v); }
    bool takeoff(Vehicle *v, const QString &mode) const
    {
        if (!setMode(v, mode)) {
            return false;
        }
        if (!arm(v)) {
            return false;
        }
        v->sendMavCommand(v->defaultComponentId(), MAV_CMD_NAV_TAKEOFF, true, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 10.0f);
        return true;
    }
};

/// Puts RotorLab/px4DoSetMode on or off for one test and puts back what was there before.
class DoSetModeOption
{
public:
    explicit DoSetModeOption(bool on)
        : _key(QStringLiteral("RotorLab/px4DoSetMode"))
        , _had(QSettings().contains(_key))
        , _before(QSettings().value(_key))
    {
        QSettings().setValue(_key, on);
    }
    ~DoSetModeOption()
    {
        if (_had) {
            QSettings().setValue(_key, _before);
        } else {
            QSettings().remove(_key);
        }
    }

private:
    const QString _key;
    const bool _had;
    const QVariant _before;
};

bool isModeRequest(const MockLink::ReceivedRecord &r)
{
    return r.isSetMode || (r.command == MAV_CMD_DO_SET_MODE);
}

/// Same kind of mode request: both SET_MODE messages, or both DO_SET_MODE with the same mode parameters.
bool sameModeRequest(const MockLink::ReceivedRecord &x, const MockLink::ReceivedRecord &y)
{
    if (x.isSetMode || y.isSetMode) {
        return x.isSetMode && y.isSetMode;
    }
    return (x.command == y.command) && (x.p2 == y.p2) && (x.p3 == y.p3);
}

/// Wall-clock time the mock received an emergency stop (ARM_DISARM, p1 0, p2 21196) at or after `sinceMs`; -1 when none.
qint64 emergencyStopArrival(const MockLink *mock, qint64 sinceMs)
{
    for (const MockLink::ReceivedRecord &r : mock->receivedRecords()) {
        if (!r.isSetMode && (r.command == MAV_CMD_COMPONENT_ARM_DISARM) && (r.p1 == 0.0f) && (r.p2 == 21196.0f) && (r.wallMs >= sinceMs)) {
            return r.wallMs;
        }
    }
    return -1;
}

} // namespace

// ---------------------------------------------------------------- set up

void ModeWaitTest::init()
{
    UnitTest::init();
}

void ModeWaitTest::cleanup()
{
    MultiVehicleManager::instance()->deselectAllVehicles();
    for (const SharedLinkInterfacePtr &link : _links) {
        if (link) {
            link->disconnect();
        }
    }
    _links.clear();
    QVERIFY(waitFor([] { return MultiVehicleManager::instance()->vehicles()->count() == 0; }, 10000));
    UnitTest::cleanup();
}

SharedLinkInterfacePtr ModeWaitTest::_startMock(const QString &name, MAV_AUTOPILOT firmware)
{
    MockConfiguration *const c = new MockConfiguration(name);
    SharedLinkConfigurationPtr cfg(c);
    c->setDynamic(true);
    c->setFirmwareType(firmware);
    c->setVehicleType(MAV_TYPE_QUADROTOR);
    c->setIncrementVehicleId(true);
    SharedLinkInterfacePtr link;
    if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
        link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
    }
    return link;
}

MockLink *ModeWaitTest::_mock(int index) const
{
    return qobject_cast<MockLink *>(_links.at(index).get());
}

Vehicle *ModeWaitTest::_vehicle(int index) const
{
    MockLink *const mock = _mock(index);
    return mock ? MultiVehicleManager::instance()->getVehicleById(mock->vehicleId()) : nullptr;
}

bool ModeWaitTest::_startAircraft(int count, MAV_AUTOPILOT firmware)
{
    while (_links.size() < count) {
        const SharedLinkInterfacePtr link = _startMock(QStringLiteral("G128 mock %1").arg(_links.size() + 1), firmware);
        if (!link) {
            return false;
        }
        _links << link;
    }
    if (!waitFor([this, count] {
            if (MultiVehicleManager::instance()->vehicles()->count() != count) {
                return false;
            }
            for (int i = 0; i < count; i++) {
                if (!_vehicle(i)) {
                    return false;
                }
            }
            return true;
        }, 20000)) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        Vehicle *const v = _vehicle(i);
        if (!waitFor([v] {
                return v->isInitialConnectComplete() && v->homePosition().isValid() && v->initialPlanRequestComplete()
                       && !v->missionManager()->inProgress() && !v->geoFenceManager()->inProgress()
                       && !v->rallyPointManager()->inProgress()
                       && std::isfinite(v->altitudeAMSL()->rawValue().toDouble());
            }, 30000)) {
            return false;
        }
    }
    // The first aircraft is the active one .
    return waitFor([this] { return MultiVehicleManager::instance()->activeVehicle() == _vehicle(0); }, 10000);
}

bool ModeWaitTest::_sendMockMode(int index, const QString &modeName)
{
    Vehicle *const v = _vehicle(index);
    const SharedLinkInterfacePtr &link = _links.at(index);
    if (!v || !link) {
        return false;
    }
    uint8_t baseMode = 0;
    uint32_t customMode = 0;
    if (!v->firmwarePlugin()->setFlightMode(modeName, &baseMode, &customMode)) {
        return false;
    }
    mavlink_message_t msg{};
    (void) mavlink_msg_set_mode_pack_chan(MAVLinkProtocol::instance()->getSystemId(), MAVLinkProtocol::getComponentId(),
                                          link->mavlinkChannel(), &msg, v->id(), MAV_MODE_FLAG_CUSTOM_MODE_ENABLED,
                                          customMode);
    return v->sendMessageOnLinkThreadSafe(link.get(), msg);
}

bool ModeWaitTest::_mockTakesMode(int index, const QString &modeName)
{
    Vehicle *const v = _vehicle(index);
    return _sendMockMode(index, modeName) && waitFor([v, modeName] { return v->flightMode() == modeName; }, 10000);
}

bool ModeWaitTest::_commandsIdle(int index) const
{
    Vehicle *const v = _vehicle(index);
    return v && !v->isMavCommandPending(v->defaultComponentId(), MAV_CMD_DO_SET_MODE)
           && !v->isMavCommandPending(v->defaultComponentId(), MAV_CMD_COMPONENT_ARM_DISARM);
}

// ---------------------------------------------------------------- control

void ModeWaitTest::_takeoffGoesOutWhenNothingInterrupts()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(1));
    Vehicle *const v = _vehicle(0);
    MockLink *const mock = _mock(0);
    QVERIFY(_mockTakesMode(0, probe.takeOffFlightMode()));
    mock->clearReceivedMavCommandCounts();

    QVERIFY(probe.takeoff(v, probe.takeOffFlightMode()));

    QVERIFY(waitFor([mock] { return mock->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF) > 0; }, 10000));
    QVERIFY(mock->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM) >= 1);
}

// ---------------------------------------------------------------- G128 audit: follow-ups after an answer

void ModeWaitTest::_followUpRuleOnRequestCount()
{
    QVERIFY(FirmwarePlugin::followUpMayContinue(7, 7));     // nothing was sent after the command: go on
    QVERIFY(!FirmwarePlugin::followUpMayContinue(7, 8));    // the pilot sent something after it: drop the follow-up
    QVERIFY(!FirmwarePlugin::followUpMayContinue(7, 9));
}

// The Pause-with-altitude guard stores `flightModeRequestCount() + 1` before it sends the pause, and drops the DO_REPOSITION that
// follows when the count is anything else. That "+1" is right only while the pause command counts as one mode request, and the
// follow-up (DO_REPOSITION) counts too, so a pilot command sent in between is seen. If either leaves the mode-affecting list, this
// fails before the guard silently stops working.
void ModeWaitTest::_repositionAndPauseCountAsModeRequests()
{
    QVERIFY(Vehicle::isModeAffectingCommand(MAV_CMD_DO_PAUSE_CONTINUE));
    QVERIFY(Vehicle::isModeAffectingCommand(MAV_CMD_DO_REPOSITION));

    if (!_startAircraft(1)) {
        QFAIL("no PX4 aircraft");
    }
    Vehicle *const v = _vehicle(0);
    const int before = v->flightModeRequestCount();
    v->sendMavCommand(MAV_COMP_ID_AUTOPILOT1, MAV_CMD_DO_PAUSE_CONTINUE, false, 0.0f);
    QCOMPARE(v->flightModeRequestCount(), before + 1);                 // one send, one count: the "+1"
    v->sendMavCommand(MAV_COMP_ID_AUTOPILOT1, MAV_CMD_DO_REPOSITION, false, -1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 30.0f);
    QCOMPARE(v->flightModeRequestCount(), before + 2);                 // the follow-up counts too
    // a command that is not a mode request leaves the count alone
    v->sendMavCommand(MAV_COMP_ID_AUTOPILOT1, MAV_CMD_DO_CHANGE_SPEED, false, 1.0f, 5.0f);
    QCOMPARE(v->flightModeRequestCount(), before + 2);
}

int ModeWaitTest::_px4TakeoffThenInterrupt(const std::function<void(Vehicle *)> &interrupt)
{
    WaitProbe probe;
    if (!_startAircraft(1)) {
        return -1;
    }
    Vehicle *const v = _vehicle(0);
    MockLink *const mock = _mock(0);
    mock->clearReceivedRecords();

    // The answer to the takeoff command, seen from outside: connected first, so it is told before the plugin's own handler runs.
    bool answered = false;
    const QMetaObject::Connection spy = QObject::connect(v, &Vehicle::mavCommandResult, v,
        [&answered](int, int, int command, int result, int) {
            if ((command == MAV_CMD_NAV_TAKEOFF) && (result == MAV_RESULT_ACCEPTED)) {
                answered = true;
            }
        });

    probe.guidedModeTakeoff(v, 10.0);
    if (interrupt) {
        interrupt(v);     // runs in the same call stack: the answer to the takeoff cannot have been handled yet
    }
    if (!waitFor([mock] { return mock->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF) >= 1; }, 10000)) {
        QObject::disconnect(spy);
        return -1;
    }
    // Wait for the answer itself (not for a fixed time), then a short settle for any arming it sent to reach the mock. A case
    // where the answer never came would prove nothing, so it is an error, not a pass.
    const bool gotAnswer = waitFor([&answered] { return answered; }, 10000);
    QObject::disconnect(spy);
    if (!gotAnswer) {
        return -1;
    }
    QTest::qWait(600);
    int arms = 0;
    for (const MockLink::ReceivedRecord &r : mock->receivedRecords()) {
        if (!r.isSetMode && (r.command == MAV_CMD_COMPONENT_ARM_DISARM) && (r.p1 == 1.0f)) {
            ++arms;
        }
    }
    return arms;
}

void ModeWaitTest::_duplicatePauseWithAltitudeIsRefusedWithoutHarm()
{
    // The second pause-then-altitude call is refused by the command queue as a duplicate: its handler runs inside the send and
    // frees its data there. The first call's data must be untouched, and no altitude change goes out (the mock answers the pause
    // "unsupported", so none is expected either way; this case is about not crashing and not sending twice).
    WaitProbe probe;
    QVERIFY(_startAircraft(1));
    Vehicle *const v = _vehicle(0);
    MockLink *const mock = _mock(0);
    mock->clearReceivedMavCommandCounts();

    probe.guidedModeChangeAltitude(v, 5.0, true);
    probe.guidedModeChangeAltitude(v, 8.0, true);

    QVERIFY(waitFor([mock] { return mock->receivedMavCommandCount(MAV_CMD_DO_REPOSITION) >= 1; }, 10000));
    QTest::qWait(1000);
    QCOMPARE(mock->receivedMavCommandCount(MAV_CMD_DO_REPOSITION), 1);
}

void ModeWaitTest::_px4TakeoffAnswerArmsWhenNothingInterrupts()
{
    // control: the arming the next two cases rule out does happen when nothing is sent in between
    QVERIFY(_px4TakeoffThenInterrupt(nullptr) >= 1);
}

void ModeWaitTest::_px4TakeoffAnswerDoesNotArmAfterPilotRtl()
{
    WaitProbe probe;
    QCOMPARE(_px4TakeoffThenInterrupt([&probe](Vehicle *x) { x->setFlightMode(probe.rtlFlightMode()); }), 0);
}

void ModeWaitTest::_px4TakeoffAnswerDoesNotArmAfterDisarm()
{
    QCOMPARE(_px4TakeoffThenInterrupt([](Vehicle *x) { x->setArmed(false, false); }), 0);
}

// ---------------------------------------------------------------- M1

void ModeWaitTest::_pilotRequestDuringModeWaitIsSentOnceAndEndsTheWait()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(1));
    Vehicle *const v = _vehicle(0);
    MockLink *const mock = _mock(0);

    struct Request {
        const char *name;
        bool modeCommand;       // PX4 pause is a DO_REPOSITION command, not a mode change
        std::function<void(Vehicle *)> send;
    };
    const QList<Request> requests = {
        { "RTL", true, [&probe](Vehicle *x) { probe.guidedModeRTL(x, false); } },
        { "Land", true, [&probe](Vehicle *x) { probe.guidedModeLand(x); } },
        { "Pause", false, [&probe](Vehicle *x) { probe.pauseVehicle(x); } },
    };

    for (const Request &r : requests) {
        // The aircraft is not in Guided and the mock never takes DO_SET_MODE, so the takeoff's mode wait stays open.
        QVERIFY2(waitFor([this] { return _commandsIdle(0); }, 10000), r.name);
        mock->clearReceivedMavCommandCounts();

        bool outerDone = false;
        bool insideWait = false;
        quint64 countAtFire = 0;
        QElapsedTimer sinceFire;
        // Fired once the wait's own request reached the mock and was answered, so the pilot's request is not a duplicate
        // of one still waiting in the command queue.
        FireWhen fire([&] { return (mock->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 1) && _commandsIdle(0); },
                      [&] {
                          insideWait = !outerDone;
                          countAtFire = v->flightModeRequestCount();
                          sinceFire.start();
                          r.send(v);
                      });

        const bool started = probe.takeoff(v, probe.takeOffFlightMode());
        const qint64 endedAfterMs = sinceFire.isValid() ? sinceFire.elapsed() : -1;
        outerDone = true;

        QVERIFY2(fire.fired(), r.name);
        QVERIFY2(insideWait, r.name);
        QVERIFY2(!started, r.name);
        // The send moved the count, and the wait that was running ended at its next poll, not after its tries.
        QVERIFY2(v->flightModeRequestCount() > countAtFire, r.name);
        QVERIFY2((endedAfterMs >= 0) && (endedAfterMs < 1000), qPrintable(QStringLiteral("%1: wait ended %2 after the request").arg(r.name).arg(endedAfterMs)));
        // Sent once, not dropped: the wait's own request and the pilot's request, and nothing after them.
        const int expectedModeCommands = r.modeCommand ? 2 : 1;
        if (r.modeCommand) {
            QVERIFY2(waitFor([mock] { return mock->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 2; }, 10000), r.name);
        } else {
            QVERIFY2(waitFor([mock] { return mock->receivedMavCommandCount(MAV_CMD_DO_REPOSITION) >= 1; }, 10000), r.name);
        }
        QTest::qWait(500);
        QVERIFY2(mock->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) == expectedModeCommands,
                 qPrintable(QStringLiteral("%1: %2 mode commands").arg(r.name).arg(mock->receivedMavCommandCount(MAV_CMD_DO_SET_MODE))));
        QCOMPARE(mock->receivedMavCommandCount(MAV_CMD_DO_REPOSITION), r.modeCommand ? 0 : 1);
        // The takeoff stopped at its mode wait.
        QCOMPARE(mock->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 0);
        QCOMPARE(mock->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
    }
}

// ---------------------------------------------------------------- disarm

void ModeWaitTest::_disarmDuringArmingWaitStopsTakeoff()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(1));
    Vehicle *const v = _vehicle(0);
    MockLink *const mock = _mock(0);
    QVERIFY(_mockTakesMode(0, probe.takeOffFlightMode()));
    mock->clearReceivedMavCommandCounts();

    bool outerDone = false;
    bool insideWait = false;
    quint64 countAtFire = 0;
    qint64 disarmCalledMs = 0;
    FireWhen fire(nullptr, [&] {
        insideWait = !outerDone;
        countAtFire = v->flightModeRequestCount();
        disarmCalledMs = QDateTime::currentMSecsSinceEpoch();
        v->setArmed(false, false);
    });

    const bool started = probe.takeoff(v, probe.takeOffFlightMode());
    outerDone = true;

    QVERIFY(fire.fired());
    QVERIFY(insideWait);
    QVERIFY(!started);
    QVERIFY(v->flightModeRequestCount() > countAtFire);
    // The pilot's disarm itself reaches the mock (ARM_DISARM, p1 0, no emergency-stop number), at once, even though the
    // wait's own arm request may still be waiting for its answer.
    qint64 disarmArrivedMs = -1;
    QVERIFY(waitFor([&] {
        for (const MockLink::ReceivedRecord &r : mock->receivedRecords()) {
            if (!r.isSetMode && (r.command == MAV_CMD_COMPONENT_ARM_DISARM) && (r.p1 == 0.0f) && (r.p2 == 0.0f) && (r.wallMs >= disarmCalledMs)) {
                disarmArrivedMs = r.wallMs;
                return true;
            }
        }
        return false;
    }, 3000));
    QVERIFY2((disarmArrivedMs - disarmCalledMs) < 300, qPrintable(QStringLiteral("disarm reached the mock %1 after the call").arg(disarmArrivedMs - disarmCalledMs)));
    QTest::qWait(500);
    QCOMPARE(mock->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
}

// ---------------------------------------------------------------- S3

void ModeWaitTest::_takeoffOnOtherAircraftRunsDuringAWait()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicle(0);
    Vehicle *const b = _vehicle(1);
    MockLink *const mockA = _mock(0);
    MockLink *const mockB = _mock(1);
    // B is in the mode its takeoff needs. A is not, and its mock never takes the mode, so A's mode wait stays open.
    QVERIFY(_mockTakesMode(1, probe.takeOffFlightMode()));
    mockA->clearReceivedMavCommandCounts();
    mockB->clearReceivedMavCommandCounts();

    bool outerDone = false;
    bool insideWait = false;
    quint64 aCountAtFire = 0;
    quint64 aCountAfterB = 0;
    FireWhen fire([&] { return (mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 1) && _commandsIdle(0); },
                  [&] {
                      insideWait = !outerDone;
                      aCountAtFire = a->flightModeRequestCount();
                      probe.takeoff(b, probe.takeOffFlightMode());     // B's own mode check, arming wait and takeoff, inside A's wait
                      aCountAfterB = a->flightModeRequestCount();
                  });

    probe.takeoff(a, probe.takeOffFlightMode());
    outerDone = true;

    QVERIFY(fire.fired());
    QVERIFY(insideWait);
    // B's takeoff reached B: arm, then the takeoff command (a shared guard would have refused it).
    QVERIFY(waitFor([mockB] { return mockB->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF) > 0; }, 10000));
    QVERIFY(mockB->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM) >= 1);
    // Nothing B did counted against A, so A's wait went on by itself and tried again.
    QCOMPARE(aCountAfterB, aCountAtFire);
    QVERIFY(waitFor([mockA] { return mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 2; }, 10000));
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
}

void ModeWaitTest::_pilotRequestsOnOtherAircraftAreNotHeldUp()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicle(0);
    Vehicle *const b = _vehicle(1);
    MockLink *const mockA = _mock(0);
    MockLink *const mockB = _mock(1);
    // Make B the active aircraft. A's takeoff mode wait stays open (its mock never takes the mode).
    MultiVehicleManager::instance()->setActiveVehicle(b);
    QVERIFY(waitFor([b] { return MultiVehicleManager::instance()->activeVehicle() == b; }, 10000));
    mockA->clearReceivedMavCommandCounts();
    mockB->clearReceivedMavCommandCounts();

    QStringList problems;
    bool outerDone = false;
    bool insideWait = false;
    quint64 aCountAtFire = 0;
    quint64 aCountAfterB = 0;

    struct Request {
        QString mode;
        bool modeCommand;       // PX4 pause is a DO_REPOSITION command, not a mode change
        std::function<void(Vehicle *)> send;
    };
    const QList<Request> requests = {
        { probe.rtlFlightMode(), true, [&probe](Vehicle *x) { probe.guidedModeRTL(x, false); } },
        { probe.landFlightMode(), true, [&probe](Vehicle *x) { probe.guidedModeLand(x); } },
        { QStringLiteral("Pause"), false, [&probe](Vehicle *x) { probe.pauseVehicle(x); } },
    };

    FireWhen fire([&] { return (mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 1) && _commandsIdle(0); },
                  [&] {
        insideWait = !outerDone;
        aCountAtFire = a->flightModeRequestCount();

        for (const Request &r : requests) {
            if (!waitFor([this] { return _commandsIdle(1); }, 10000)) {
                problems << QStringLiteral("%1: B's queue did not drain").arg(r.mode);
                continue;
            }
            if (!r.modeCommand) {
                // No wait on B for a pause: the command itself must reach B, and A's count must stay put.
                const int repoBefore = mockB->receivedMavCommandCount(MAV_CMD_DO_REPOSITION);
                r.send(b);
                if (!waitFor([&] { return mockB->receivedMavCommandCount(MAV_CMD_DO_REPOSITION) > repoBefore; }, 3000)) {
                    problems << QStringLiteral("%1: B's request never reached B").arg(r.mode);
                }
                continue;
            }
            const int sentBefore = mockB->receivedMavCommandCount(MAV_CMD_DO_SET_MODE);
            // B's flight controller takes the mode once B's request reached it, so B's own wait ends.
            FireWhen takes([&] { return (mockB->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) > sentBefore) && _commandsIdle(1); },
                           [&] { (void) _sendMockMode(1, r.mode); });
            r.send(b);
            if (!takes.fired()) {
                problems << QStringLiteral("%1: B's request never reached B").arg(r.mode);
            }
            if (b->flightMode() != r.mode) {
                problems << QStringLiteral("%1: B did not end in the requested mode (%2)").arg(r.mode, b->flightMode());
            }
        }

        aCountAfterB = a->flightModeRequestCount();
    });

    probe.takeoff(a, probe.takeOffFlightMode());
    outerDone = true;

    QVERIFY(fire.fired());
    QVERIFY(insideWait);
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QStringLiteral("; "))));
    // Every request on B reached B's mock (one mode command each; B's mock took each mode).
    QVERIFY(mockB->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 2);
    QVERIFY(mockB->receivedMavCommandCount(MAV_CMD_DO_REPOSITION) >= 1);
    // None of it counted against A: A's wait kept going on its own and tried again.
    QCOMPARE(aCountAfterB, aCountAtFire);
    QVERIFY(waitFor([mockA] { return mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 2; }, 10000));
}

// ---------------------------------------------------------------- nested waits

void ModeWaitTest::_stopWhileOtherAircraftWaits(int ia, int ib)
{
    DoSetModeOption option(true);
    WaitProbe probe;
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicle(ia);
    Vehicle *const b = _vehicle(ib);
    MockLink *const mockA = _mock(ia);
    MockLink *const mockB = _mock(ib);
    MultiVehicleManager::instance()->setActiveVehicle(a);
    QVERIFY(waitFor([a] { return MultiVehicleManager::instance()->activeVehicle() == a; }, 10000));

    const QStringList kinds = { QStringLiteral("RTL"), QStringLiteral("disarm") };
    for (const QString &kind : kinds) {
        const QByteArray tag = kind.toUtf8();
        // A is in Guided and not armed (so its takeoff goes straight to the arming wait). B is not in Guided and its
        // mock never takes the mode, so B's takeoff holds a mode wait open.
        QVERIFY2(_mockTakesMode(ia, probe.takeOffFlightMode()), tag.constData());
        QVERIFY2(waitFor([a] { return !a->armed(); }, 10000), tag.constData());
        QVERIFY2(waitFor([this, ia, ib] { return _commandsIdle(ia) && _commandsIdle(ib); }, 10000), tag.constData());
        mockA->clearReceivedMavCommandCounts();
        mockB->clearReceivedMavCommandCounts();

        QStringList problems;
        bool insideA = false;
        bool bEnded = false;

        FireWhen inA(nullptr, [&] {
            insideA = true;
            FireWhen inB([&] { return (mockB->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 1) && _commandsIdle(ia) && _commandsIdle(ib); },
                         [&] {
                             // B's wait is running (we are inside it). A's request goes out now.
                             const bool disarm = (kind == QLatin1String("disarm"));
                             const int modeBefore = mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MODE);
                             const int armBefore = mockA->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM);
                             if (disarm) {
                                 a->setArmed(false, false);
                             } else {
                                 probe.guidedModeRTL(a, false);
                             }
                             const bool reached = waitFor([&] {
                                 return disarm ? (mockA->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM) > armBefore)
                                               : (mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) > modeBefore);
                             }, 10000);
                             if (!reached) {
                                 problems << QStringLiteral("%1: the request did not reach A's mock while B's wait ran").arg(kind);
                             }
                             if (bEnded) {
                                 problems << QStringLiteral("%1: B's wait had already ended").arg(kind);
                             }
                             b->noteFlightModeRequestQuiet();    // B's wait ends at its next poll
                         });
            probe.takeoff(b, probe.takeOffFlightMode());       // B's mode wait, inside A's arming wait
            bEnded = true;
            if (!inB.fired()) {
                problems << QStringLiteral("%1: B's wait never ran").arg(kind);
            }
        });

        probe.takeoff(a, probe.takeOffFlightMode());

        QVERIFY2(inA.fired() && insideA, tag.constData());
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QStringLiteral("; "))));
        QTest::qWait(500);
        // A's arming wait saw the count move and returned false: no takeoff from A. B never got its mode: none from B.
        QVERIFY2(mockA->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF) == 0, tag.constData());
        QVERIFY2(mockB->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF) == 0, tag.constData());
    }
}

void ModeWaitTest::_stopsOnArmingAircraftWhileOtherWaits()
{
    _stopWhileOtherAircraftWaits(0, 1);
}

void ModeWaitTest::_stopsOnArmingAircraftWhileOtherWaitsSwapped()
{
    _stopWhileOtherAircraftWaits(1, 0);
}

void ModeWaitTest::_removedAircraftWhileOtherWaits()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicle(0);
    Vehicle *const b = _vehicle(1);
    MockLink *const mockA = _mock(0);
    MockLink *const mockB = _mock(1);
    const int aId = a->id();
    QPointer<Vehicle> aGuard(a);
    QVERIFY(_mockTakesMode(0, probe.takeOffFlightMode()));
    mockA->clearReceivedMavCommandCounts();
    mockB->clearReceivedMavCommandCounts();

    QStringList problems;
    bool aDeletedInsideB = false;
    bool insideA = false;
    bool bEnded = false;
    FireWhen inA(nullptr, [&] {
        insideA = true;
        FireWhen inB([&] { return (mockB->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 1) && _commandsIdle(1); },
                     [&] {
                         // B's wait is running. A's link closes and A's Vehicle object is deleted under A's arming wait.
                         _links.at(0)->disconnect();
                         if (!waitFor([aId] { return MultiVehicleManager::instance()->getVehicleById(aId) == nullptr; }, 10000)) {
                             problems << QStringLiteral("A was not removed");
                         }
                         // deleteLater is not delivered from inside a running loop on its own: ask for it.
                         waitFor([&] {
                             QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                             return aGuard.isNull();
                         }, 5000);
                         aDeletedInsideB = aGuard.isNull();
                         b->noteFlightModeRequestQuiet();    // B's wait ends at its next poll
                     });
        probe.takeoff(b, probe.takeOffFlightMode());
        bEnded = true;
        if (!inB.fired()) {
            problems << QStringLiteral("B's wait never ran");
        }
    });

    probe.takeoff(a, probe.takeOffFlightMode());       // `a` may be deleted by now; nothing touches it after this call

    QVERIFY(inA.fired() && insideA && bEnded);
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QStringLiteral("; "))));
    qInfo() << "A's Vehicle object deleted while B's wait ran:" << aDeletedInsideB;
    QTest::qWait(500);
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
    QCOMPARE(mockB->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
}

void ModeWaitTest::_groupStartOfFourWithOneStopped()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    constexpr int kCount = 4;
    constexpr int kStopped = 1;
    QVERIFY(_startAircraft(kCount));
    QList<Vehicle *> vehicles;
    for (int i = 0; i < kCount; i++) {
        vehicles << _vehicle(i);
        QVERIFY(_mockTakesMode(i, probe.takeOffFlightMode()));
        _mock(i)->clearReceivedMavCommandCounts();
    }

    // The group start sends to each aircraft in turn. Aircraft k's arming wait starts aircraft k+1 inside it, so the
    // four waits are nested. The last one stops aircraft kStopped (RTL) while all four are waiting.
    bool stopReached = false;
    std::function<void(int)> start;
    start = [&](int k) {
        std::unique_ptr<FireWhen> next;
        if ((k + 1) < kCount) {
            next = std::make_unique<FireWhen>(nullptr, [&, k] { start(k + 1); });
        } else {
            next = std::make_unique<FireWhen>(nullptr, [&] {
                MockLink *const stopped = _mock(kStopped);
                const int before = stopped->receivedMavCommandCount(MAV_CMD_DO_SET_MODE);
                probe.guidedModeRTL(vehicles.at(kStopped), false);
                stopReached = waitFor([stopped, before] { return stopped->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) > before; }, 10000);
            });
        }
        probe.takeoff(vehicles.at(k), probe.takeOffFlightMode());
    };
    start(0);

    QVERIFY(stopReached);
    for (int i = 0; i < kCount; i++) {
        MockLink *const mock = _mock(i);
        if (i == kStopped) {
            continue;
        }
        // Every other aircraft got its own arm and takeoff, and the stop never touched it.
        QVERIFY2(waitFor([mock] { return mock->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF) >= 1; }, 10000),
                 qPrintable(QStringLiteral("aircraft %1 got no takeoff").arg(i)));
        QVERIFY(mock->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM) >= 1);
        QCOMPARE(mock->receivedMavCommandCount(MAV_CMD_DO_SET_MODE), 0);
    }
    QTest::qWait(500);
    // The stopped aircraft got its RTL and sent no takeoff.
    QVERIFY(_mock(kStopped)->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 1);
    QCOMPARE(_mock(kStopped)->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
}

// ---------------------------------------------------------------- emergency stop

void ModeWaitTest::_emergencyStopDuringModeWait()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicle(0);
    Vehicle *const b = _vehicle(1);
    MockLink *const mockA = _mock(0);
    MockLink *const mockB = _mock(1);
    mockA->clearReceivedMavCommandCounts();
    mockB->clearReceivedMavCommandCounts();

    QStringList problems;
    bool insideWait = false;
    bool outerDone = false;
    // A's takeoff holds a mode wait open (not in Guided, the mock never takes the mode).
    FireWhen fire([&] { return mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MODE) >= 1; },
                  [&] {
                      insideWait = !outerDone;
                      for (int k = 0; k < 2; k++) {
                          Vehicle *const x = (k == 0) ? a : b;
                          MockLink *const m = (k == 0) ? mockA : mockB;
                          const QString who = (k == 0) ? QStringLiteral("the aircraft in the wait") : QStringLiteral("the other aircraft");
                          const qint64 t = QDateTime::currentMSecsSinceEpoch();
                          x->emergencyStop();
                          if (!waitFor([m, t] { return emergencyStopArrival(m, t) >= 0; }, 3000)) {
                              problems << QStringLiteral("emergency stop did not reach %1 during the mode wait").arg(who);
                          } else if ((emergencyStopArrival(m, t) - t) >= 300) {
                              problems << QStringLiteral("emergency stop reached %1 %2 after the call").arg(who).arg(emergencyStopArrival(m, t) - t);
                          }
                      }
                  });

    const bool started = probe.takeoff(a, probe.takeOffFlightMode());
    outerDone = true;

    QVERIFY(fire.fired());
    QVERIFY(insideWait);
    QVERIFY(!started);
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QStringLiteral("; "))));
}

void ModeWaitTest::_emergencyStopDuringArmingWait()
{
    DoSetModeOption option(true);   // mode changes go as DO_SET_MODE, which the mock never acts on
    WaitProbe probe;
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicle(0);
    Vehicle *const b = _vehicle(1);
    MockLink *const mockA = _mock(0);
    MockLink *const mockB = _mock(1);
    QVERIFY(_mockTakesMode(0, probe.takeOffFlightMode()));
    mockA->clearReceivedMavCommandCounts();
    mockB->clearReceivedMavCommandCounts();

    QStringList problems;
    bool insideWait = false;
    bool outerDone = false;
    // The first pass of A's arming wait: A's own arm request may still be waiting for its answer. Not waited for on purpose.
    FireWhen fire(nullptr, [&] {
        insideWait = !outerDone;
        for (int k = 0; k < 2; k++) {
            Vehicle *const x = (k == 0) ? a : b;
            MockLink *const m = (k == 0) ? mockA : mockB;
            const QString who = (k == 0) ? QStringLiteral("the aircraft in the wait") : QStringLiteral("the other aircraft");
            const qint64 t = QDateTime::currentMSecsSinceEpoch();
            x->emergencyStop();
            if (!waitFor([m, t] { return emergencyStopArrival(m, t) >= 0; }, 3000)) {
                problems << QStringLiteral("emergency stop did not reach %1 during the arming wait").arg(who);
            } else if ((emergencyStopArrival(m, t) - t) >= 300) {
                problems << QStringLiteral("emergency stop reached %1 %2 after the call").arg(who).arg(emergencyStopArrival(m, t) - t);
            }
        }
    });

    const bool started = probe.takeoff(a, probe.takeOffFlightMode());
    outerDone = true;

    QVERIFY(fire.fired());
    QVERIFY(insideWait);
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QStringLiteral("; "))));
    // The stop ended A's arming wait: no takeoff goes out after it.
    QVERIFY(!started);
    QTest::qWait(500);
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
    QCOMPARE(mockB->receivedMavCommandCount(MAV_CMD_NAV_TAKEOFF), 0);
}

// ---------------------------------------------------------------- a stop supersedes a pending arm

void ModeWaitTest::_stopOverPendingArm(bool emergency)
{
    QVERIFY(_startAircraft(1));
    Vehicle *const v = _vehicle(0);
    MockLink *const mock = _mock(0);
    QVERIFY(waitFor([this] { return _commandsIdle(0); }, 10000));
    mock->clearReceivedMavCommandCounts();

    struct Result {
        int result;
        int failure;
    };
    QList<Result> results;
    (void) connect(v, &Vehicle::mavCommandResult, this, [&](int, int, int command, int result, int failureCode) {
        if (command == MAV_CMD_COMPONENT_ARM_DISARM) {
            results.append({ result, failureCode });
        }
    });

    // The arm reaches the mock but its answer is cut, so the arm stays pending.
    mock->setCommLost(true);
    v->setArmed(true, false);
    QVERIFY(waitFor([&] { return mock->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM) >= 1; }, 3000));
    QVERIFY(v->isMavCommandPending(v->defaultComponentId(), MAV_CMD_COMPONENT_ARM_DISARM));
    QVERIFY(results.isEmpty());
    mock->setCommLost(false);      // the stop's own answer will come

    const qint64 t = QDateTime::currentMSecsSinceEpoch();
    if (emergency) {
        v->emergencyStop();
    } else {
        v->setArmed(false, false);
    }
    // The superseded arm is reported as failed (duplicate/superseded) at once, and only once.
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.at(0).result, int(MAV_RESULT_FAILED));
    QCOMPARE(results.at(0).failure, int(Vehicle::MavCmdResultFailureDuplicateCommand));

    // The stop itself reaches the mock at once.
    qint64 arrivedMs = -1;
    QVERIFY(waitFor([&] {
        for (const MockLink::ReceivedRecord &r : mock->receivedRecords()) {
            if (!r.isSetMode && (r.command == MAV_CMD_COMPONENT_ARM_DISARM) && (r.p1 == 0.0f) && (r.wallMs >= t)) {
                arrivedMs = r.wallMs;
                return true;
            }
        }
        return false;
    }, 3000));
    QVERIFY2((arrivedMs - t) < 300, qPrintable(QStringLiteral("stop reached the mock %1 after the call").arg(arrivedMs - t)));

    // The stop's own answer is matched to the stop, and nothing follows it: no "did not respond" (that would come
    // from a retry or time-out of an entry that was left waiting).
    QVERIFY(waitFor([&] { return results.size() >= 2; }, 3000));
    QVERIFY2(results.at(1).failure != int(Vehicle::MavCmdResultFailureNoResponseToCommand), "the stop got no response");
    QTest::qWait(3500);
    QCOMPARE(results.size(), 2);
    QVERIFY(!v->isMavCommandPending(v->defaultComponentId(), MAV_CMD_COMPONENT_ARM_DISARM));
    QCOMPARE(mock->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM), 2);      // one arm, one stop, no resend
}

void ModeWaitTest::_emergencyStopSupersedesAPendingArm()
{
    _stopOverPendingArm(true);
}

void ModeWaitTest::_disarmSupersedesAPendingArm()
{
    _stopOverPendingArm(false);
}

// G131: the rules that decide whether the transmitter (or another station, or the aircraft) took over while GC waited.
void ModeWaitTest::_interventionRules()
{
    const QString start = QStringLiteral("Position");
    const QString asked = QStringLiteral("Hold");
    // nothing intervened: the mode before the send, or the one asked for
    QVERIFY(!FirmwarePlugin::modeChangeIsIntervention(start, start, asked));
    QVERIFY(!FirmwarePlugin::modeChangeIsIntervention(asked, start, asked));
    // RC Return during a pause with an altitude change: any other mode drops the follow-up
    QVERIFY(FirmwarePlugin::modeChangeIsIntervention(QStringLiteral("Return"), start, asked));
    QVERIFY(FirmwarePlugin::modeChangeIsIntervention(QStringLiteral("Land"), start, asked));
    QVERIFY(FirmwarePlugin::modeChangeIsIntervention(QStringLiteral("Manual"), start, asked));
    // G131 (pm, m9643): the asked mode was seen, then the pilot takes the STARTING mode back on the transmitter: that is
    // an intervention too (Position, pause -> Hold seen, RC back to Position; or Takeoff seen, RC back to Position)
    QVERIFY(FirmwarePlugin::modeChangeIsIntervention(start, start, asked, true));
    QVERIFY(!FirmwarePlugin::modeChangeIsIntervention(asked, start, asked, true));
    QVERIFY(FirmwarePlugin::modeChangeIsIntervention(QStringLiteral("Return"), start, asked, true));
    // a disarm after a takeoff; arming is not an intervention
    QVERIFY(FirmwarePlugin::armedChangeIsIntervention(false));
    QVERIFY(!FirmwarePlugin::armedChangeIsIntervention(true));
}

void ModeWaitTest::_interventionSequences()
{
    // The same rule as the watch applies it, one heartbeat at a time.
    const auto run = [](const QStringList &heartbeats, const QString &start, const QString &asked) {
        bool seen = false, askedSeen = false;
        for (const QString &m : heartbeats) {
            if (FirmwarePlugin::modeChangeIsIntervention(m, start, asked, askedSeen)) {
                seen = true;
            }
            if (m == asked) {
                askedSeen = true;
            }
        }
        return seen;
    };
    const QString pos = QStringLiteral("Position"), hold = QStringLiteral("Hold"), takeoff = QStringLiteral("Takeoff");
    QVERIFY(!run({hold}, pos, hold));                                   // pause, answer late: nothing else happened
    QVERIFY(run({hold, pos}, pos, hold));                               // back to the starting mode after the pause
    QVERIFY(run({QStringLiteral("Return")}, pos, hold));                // RC Return during the pause
    QVERIFY(!run({takeoff}, pos, takeoff));
    QVERIFY(run({takeoff, pos}, pos, takeoff));                         // back to Position after the takeoff was seen
    QVERIFY(run({takeoff, QStringLiteral("Return")}, pos, takeoff));
}
