#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QTimer>

#include "UnitTest.h"

#include "LinkInterface.h"
#include "MAVLinkLib.h"

class MockLink;
class SwarmControl;
class SwarmPlanning;
class Vehicle;

/// G117: swarm planning (swarm/SwarmPlanning.h, swarm/SwarmPlanPolicy.h).
/// Pure rules first (type match, summary gate, spacing, wording), then PX4
/// MockLink aircraft: no auto-assign, one plan per aircraft, a plan only ever
/// goes to the Vehicle object it was assigned to, removed, replaced, stale and
/// duplicate-identity aircraft held until assigned again, the summary gate on
/// start, group start with a second confirmation, and per-aircraft results.
class SwarmPlanningTest : public UnitTest
{
    Q_OBJECT

protected slots:
    void cleanup() override;

private slots:
    // pure rules
    void _readPlanAndTypeMatch();
    void _summaryGateOrder();
    void _spacingCrossing();
    void _spacingParallel();
    void _spacingMixedFrames();
    void _spacingFrameNotChecked();
    void _spacingSharedTakeoff();
    void _summaryWords();
    void _spacingReturnAndRelativeHomes();
    // MockLink
    void _noAutoAssignOnePlanPerAircraft();
    void _typeMismatchHeld();
    void _uploadOnlyToAssignedVehicle();
    void _replacedVehicleGetsNothing();
    void _staleAircraftHeldUntilReassigned();
    void _duplicateIdentityHeld();
    void _summaryGateOnStart();
    void _groupStartSecondConfirmation();
    // review round 1
    void _foreignUploadHoldsStart();
    void _refusedReuploadKeepsUploaded();
    void _staleBetweenConfirmationAndSend();
    void _replacedBetweenConfirmationAndSend();
    void _removalDuringUpload();
    void _arduPilotNumberingAndSettings();
    // review round 2
    void _partialUploadHoldsStart();
    void _transferInProgressHoldsStart();
    void _newWarningHoldsStart();
    // review round 3
    void _inAirRefused();
    void _px4FallbackSetsFirstItem();
    void _firstItemDeniedOrUnanswered();
    // review round 4
    void _fallbackChecksInAir();
    void _fallbackChecksDuplicate();
    void _newCommandCancelsWaitingStart();
    void _removalBeforeStartSent();
    // review round 5
    void _startTwiceSameAircraft();
    // final review
    void _confirmDuringStartRefused();

private:
    SharedLinkInterfacePtr _startMock(const QString &name, bool increment, MAV_TYPE type = MAV_TYPE_QUADROTOR,
                                      MAV_AUTOPILOT firmware = MAV_AUTOPILOT_PX4);
    /// Assign planNear to each, upload, wait for both uploaded, read the summary.
    bool _uploadAndRead(SwarmPlanning &sp, const QList<Vehicle *> &vehicles);
    /// A planned start for `vehicle` waiting for its set-current answer, as
    /// _execute leaves it, made in the aircraft's state now. Returns the token.
    int _injectWaitingStart(SwarmControl &sc, Vehicle *vehicle);
    MockLink *_mock(const SharedLinkInterfacePtr &link) const;
    Vehicle *_vehicleFor(const SharedLinkInterfacePtr &link) const;
    bool _startAircraft(int count);
    bool _waitReady(Vehicle *vehicle) const;

    QList<SharedLinkInterfacePtr> _links;
    // Diagnostic only: how long the test thread's event loop was blocked (a stalled machine looks like a lost link).
    void _startLagProbe();
    QString _lagReport() const;
    QTimer *_lagTimer = nullptr;
    QElapsedTimer _lagClock;
    qint64 _lagLast = 0;
    qint64 _lagMax = 0;
    qint64 _lagAt = 0;
};
