#pragma once

#include "UnitTest.h"

#include "LinkInterface.h"
#include "MAVLinkLib.h"

#include <functional>

class MockLink;
class Vehicle;

/// G128/G121: the mode and arming waits in FirmwarePlugin (_setFlightModeAndValidate, _armVehicleAndValidate).
/// PX4 MockLink aircraft with RotorLab/px4DoSetMode on: the first two tries of a mode wait are DO_SET_MODE commands,
/// which the mock answers "unsupported" and never acts on, so a mode wait stays open until a newer request ends it (the
/// last try is the stock SET_MODE, which the mock does take). The waits are protected members, so a small test
/// subclass of the PX4 plugin calls them and returns their result. The interrupting request is fired from the event
/// loop: the wait calls processEvents on every poll, so the call runs inside it.
///
/// An ArduCopter MockLink could not be driven by mode name in CI: the plugin rejected "Guided" as an unknown mode, so
/// these tests use PX4 aircraft.
class ModeWaitTest : public UnitTest
{
    Q_OBJECT

protected slots:
    void init() override;
    void cleanup() override;

private slots:
    // control: nothing interrupts, so the takeoff goes out (the "no takeoff" checks below are not vacuous)
    void _takeoffGoesOutWhenNothingInterrupts();
    // M1
    void _pilotRequestDuringModeWaitIsSentOnceAndEndsTheWait();
    // disarm
    void _disarmDuringArmingWaitStopsTakeoff();
    // S3
    void _takeoffOnOtherAircraftRunsDuringAWait();
    void _pilotRequestsOnOtherAircraftAreNotHeldUp();
    // nested: aircraft B's wait runs inside aircraft A's wait
    void _stopsOnArmingAircraftWhileOtherWaits();
    void _stopsOnArmingAircraftWhileOtherWaitsSwapped();
    void _removedAircraftWhileOtherWaits();
    void _groupStartOfFourWithOneStopped();
    // emergency stop reaches the aircraft during a mode wait and during an arming wait
    void _emergencyStopDuringModeWait();
    void _emergencyStopDuringArmingWait();
    // a stop sent while an arm waits for its answer supersedes it: the arm's result says so once, the stop goes out
    void _emergencyStopSupersedesAPendingArm();
    void _disarmSupersedesAPendingArm();
    // G128 audit: a step that follows a command's answer is dropped when the pilot sent another flight mode request meanwhile
    void _followUpRuleOnRequestCount();
    void _repositionAndPauseCountAsModeRequests();
    void _interventionRules();
    void _interventionSequences();
    void _duplicatePauseWithAltitudeIsRefusedWithoutHarm();
    void _px4TakeoffAnswerArmsWhenNothingInterrupts();
    void _px4TakeoffAnswerDoesNotArmAfterPilotRtl();
    void _px4TakeoffAnswerDoesNotArmAfterDisarm();

private:
    /// PX4 guided takeoff (the plugin's own _guidedModeTakeoff): the takeoff command goes out, then `interrupt` runs before its
    /// answer is handled. The answer arms the aircraft only when nothing was sent in between. Returns the ARM (p1 = 1) count.
    int _px4TakeoffThenInterrupt(const std::function<void(Vehicle *)> &interrupt);
    void _stopOverPendingArm(bool emergency);
    /// Aircraft `ia` is in its arming wait for a takeoff. Inside it, aircraft `ib` starts a mode wait. While that runs,
    /// RTL and disarm on `ia` (one run each) must reach `ia` at once, and `ia` must send no takeoff afterwards.
    void _stopWhileOtherAircraftWaits(int ia, int ib);
    SharedLinkInterfacePtr _startMock(const QString &name, MAV_AUTOPILOT firmware = MAV_AUTOPILOT_PX4);
    bool _startAircraft(int count, MAV_AUTOPILOT firmware = MAV_AUTOPILOT_PX4);
    MockLink *_mock(int index) const;
    Vehicle *_vehicle(int index) const;
    /// Puts the mock aircraft in `modeName` the way a flight controller would (a SET_MODE message), and waits for the heartbeat.
    bool _mockTakesMode(int index, const QString &modeName);
    /// Sends the SET_MODE message only (no wait), for use from inside a running wait.
    bool _sendMockMode(int index, const QString &modeName);
    /// No DO_SET_MODE or ARM_DISARM left waiting for its answer on this aircraft.
    bool _commandsIdle(int index) const;

    QList<SharedLinkInterfacePtr> _links;
};
