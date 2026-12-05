#pragma once

#include "UnitTest.h"

#include "LinkInterface.h"

#include <functional>

class Vehicle;

/// G117 part 2: pull a mission group from RotorLab 3.32.0
/// (swarm/SwarmGroupPull.h). The agreed shapes (W332 NOTES-swarm.md) read
/// with unknown keys ignored, only today's .plan route asked for, plain words
/// for a server without the route (404) or the add-on (402), GETs only
/// against a local stub, no auto-assign (the crew assigns each leg by hand,
/// one leg per aircraft), the slot label and sortie on the row and the leg
/// seam, and a flight that begins with a pulled leg on board filed with its
/// sortie_id. Never against a real RotorLab.
class SwarmGroupPullTest : public UnitTest
{
    Q_OBJECT

protected slots:
    void init() override;
    void cleanup() override;

private slots:
    // pure
    void _parseShapesIgnoresUnknownKeys();
    void _onlyTheMissionPlanRoute();
    void _plainWords();
    void _pendingKeepsSortie();
    void _malformedGroupRefused();
    void _rearmWithAnotherSortieIsANewFlight();
    // local stub
    void _pullFromStub();
    void _missingRouteOrAddon();
    void _notConnectedAsksNothing();
    void _readsGivenUpAndClearedOnConnectionChange();
    // local stub and MockLink
    void _legAssignedByHandAndFlown();
    void _rearmAfterNewLegWhileOtherArmed();

private:
    bool _startAircraft(int count);
    Vehicle *_vehicleFor(const SharedLinkInterfacePtr &link) const;

    QList<SharedLinkInterfacePtr> _links;
    std::function<QString(int)>   _savedSortieSource;
};
