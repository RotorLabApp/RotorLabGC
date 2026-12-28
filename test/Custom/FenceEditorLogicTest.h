#pragma once

#include "UnitTest.h"

/// G124: what the fence editor screen shows for a given boundary, aircraft and fence action. No UI, no network.
class FenceEditorLogicTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _sixPointBoundaryGivesAFence();
    void _crossingNamesThePoints();
    void _smallBoundaryLeavesNoArea();
    void _pointCount();
    void _noInsetNoFence();
    void _missingAltMinAndOrigin();
    void _signingNeedsTheSerial();
    void _typedValuesInWords();
    void _ceilingOffPx4WhenMaxVerDistIsZero();
    void _ceilingOffArduWhenFenceEnableIsZero();
    void _ceilingOffArduWhenAltitudeBitNotSet();
    void _ceilingOnWhenSetAndUnknownWhenNotRead();
    void _wordsAvoidApprovalTalk();
    void _mapOpensOnBoundaryFirst();
    void _mapOpensOnAircraftOnlyWithA3dFix();
    void _mapOpensWherePlanMapWasAndNeverAtZeroZero();
    void _addAtAircraftNeedsAConnectedAircraftAnd3dFix();
    void _fenceLatLonMatchesBoundaryScale();
    void _clickAddsAtTheClickedCoordinateAndDragMovesOnlyThatPoint();
    void _planPolygonIsOfferedAsStartingBoundary();
    void _pointAtAircraftIsAddedOnlyWithAFix();
};
