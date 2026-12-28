#pragma once

#include "UnitTest.h"

/// G118: the per-aircraft live relay (video/relay/SwarmRelay.h) against the
/// in-process mock Fleet Server on 127.0.0.1 (never production): one stream
/// per aircraft with its own `vehicle` and `flight_ref`, today's single stream
/// without the server capability, identity and report name changes, held and
/// removed aircraft, a receiver moving between aircraft, 429 "stream_cap" and
/// "memory_budget", and the station's bandwidth budget.
class SwarmRelayTest : public UnitTest
{
    Q_OBJECT

private slots:
    void init() override;
    void cleanup() override;

    void _withoutCapabilityOneStreamAsBefore();
    void _sessionSurvivesItsTransportBeingDeletedFirst();
    void _streamPerAircraftWithVehicleAndFlight();
    void _aircraftIdPatchedNeverVehicle();
    void _nameChangeWhileDisarmedRestarts();
    void _heldRemovedOrReplacedEnds();
    void _sharedReceiverNeverCarriesOtherAircraft();
    void _streamCapWaitsForAnotherToEnd();
    void _memoryBudgetDropsOneFragment();
    void _bandwidthBudgetAndQuality();
    void _sameNameForwardedOnce();
    void _feedsFromRows();
    void _codecKeptOverRetryAndRelearned();
    void _activeAttachedOnlyForTheActiveAircraft();
    void _streamCapRetriedSlowly();
    void _fullMeasurementSustainedAndExpiring();
    void _startRatePausesThenStarts();
    void _initMemoryBudgetRetriedOnSameStream();
    void _repeatedMemoryRefusalsShown();
    void _refusedFlightRefLeftOut();
    void _vehicleStrippedAndAircraftIdOnlyWithIt();
    void _memoryFullYieldsToPaused();
    void _initRetryRestartsPerStream();
    void _departedAircraftLeavesCapBackoff();
};
