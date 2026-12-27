#pragma once

#include "UnitTest.h"

#include "LinkInterface.h"

class MockLink;
class Vehicle;

/// G116: swarm control (swarm/SwarmControl.h, swarm/SwarmPolicy.h) and the
/// one-aircraft-per-system-ID guard (SysidLinkGuard.h). Pure rules first, then
/// two and three PX4 MockLink aircraft: target naming, group fan-out with a
/// result per aircraft, nothing sent outside the target set, no command to a
/// removed or stale aircraft, the group-arm double confirmation, and the
/// per-aircraft alerts for a non-active aircraft.
class SwarmControlTest : public UnitTest
{
    Q_OBJECT

protected slots:
    void cleanup() override;

private slots:
    // pure rules
    void _nameResolutionOrder();
    void _takManagerUsesTheOneName();
    void _stripVisibilityRule();
    void _targetNaming();
    void _armConsentOrder();
    void _outcomeWords();
    void _batteryLevels();
    void _ownModeChangeWindow();
    void _duplicateSysidByIdentity();
    void _namesUniqueAndNotAddresses();
    // MockLink
    void _stripShownForTwoNotOne();
    void _groupHoldFanOutTwoOfThree();
    void _groupRtlAllThreeAccepted();
    void _removedAndStaleNeverCommanded();
    void _groupArmNeedsSecondConfirmation();
    void _singleTargetRefusal();
    void _alertsForNonActiveAircraft();
    void _duplicateSysidHoldsCommands();
    void _duplicateEndsWhenFirstAircraftRemains();
    void _joystickHoldReleasableWithOneLeft();
    void _everyLinkOnlyFreshNonForwarding();
    void _sameAircraftBackIsNotReplaced();
    void _disarmInFlightArduPilotOrder();
    void _removalKeepsActiveVehicle();
    void _startNotSentWhileAWaitRunsOnThatAircraft();

private:
    SharedLinkInterfacePtr _startMock(const QString &name);
    MockLink *_mock(const SharedLinkInterfacePtr &link) const;
    Vehicle *_vehicleFor(const SharedLinkInterfacePtr &link) const;
    bool _startAircraft(int count);
    void _armAll();

    QList<SharedLinkInterfacePtr> _links;
};
