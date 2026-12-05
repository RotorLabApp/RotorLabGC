#pragma once

#include "UnitTest.h"

#include "LinkInterface.h"

class MockLink;
class Vehicle;

/// G118: per-aircraft video feeds (video/swarm/SwarmFeedPolicy.h,
/// video/swarm/SwarmVideo.h) and the main view override in VideoManager.
/// Pure rules first: binding by hardware ID with the system ID fallback, a
/// different aircraft on the same system ID, the duplicate-sysid hold, the
/// decode cap and its placeholders, feature off or one vehicle. Then PX4
/// MockLink aircraft: receivers stop on removal and start again for the same
/// aircraft, a tile tap goes through G116's active-vehicle change, and the
/// receivers are reused, not leaked.
class SwarmVideoTest : public UnitTest
{
    Q_OBJECT

protected slots:
    void cleanup() override;

private slots:
    // pure rules
    void _bindingByHardwareId();
    void _bindingFallsBackToSysid();
    void _otherAircraftDoesNotInherit();
    void _hardwareIdKindsNotCompared();
    void _duplicateSysidHeldDecodesNothing();
    void _decodeCapPlaceholders();
    void _decodeCapChangeApplies();
    void _offOrSingleVehicleIsToday();
    void _receiverUriAndChecks();
    void _recordingFileNames();
    void _plainWording();
    // VideoManager
    void _mainOverrideOnVideoManager();
    // MockLink
    void _receiversStopOnRemovalAndRestart();
    void _tileTapChangesActiveThroughG116();
    void _receiversReusedNotLeaked();
    void _recordingNameOnlyWhenOn();
    // review round 1
    void _addressConflictsByPort();
    void _vehicleStreamOnBoundPortRefused();
    void _partFollowsActiveAircraft();
    void _departedAircraftSavedPortHeld();
    void _tileStopsBeforeMainGetsUri();
    // review round 2
    void _gateDropsOldStreamAfterSwitch();
    void _noActiveAircraftRecordsNoIdentity();
    void _recoveryCountsOnlyFollowedRefs();
    void _thermalOnBoundPortRefused();
    void _lonePlanSkipsOwnBindings();
    // review round 3
    void _gateReleasedWhenMainGoesOn();
    void _keepWithoutRefSticky();
    // review round 4
    void _gateDecidedAfterLaterRestart();
    void _pendingGateNotReleased();
    void _attachChangesInTimeMap();
    // review round 5
    void _gateWaitsForActiveAfterRemoval();
    // per-aircraft live relay (part 2)
    void _relayKeepsAndReleasesReceivers();
    void _relayOwnStreamOfActiveAircraft();

private:
    SharedLinkInterfacePtr _startMock(const QString &name);
    MockLink *_mock(const SharedLinkInterfacePtr &link) const;
    Vehicle *_vehicleFor(const SharedLinkInterfacePtr &link) const;
    bool _startAircraft(int count);

    QList<SharedLinkInterfacePtr> _links;
};
