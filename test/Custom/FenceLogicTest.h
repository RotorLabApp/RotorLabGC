#pragma once

#include "UnitTest.h"

/// G124 (GA13, GA17): insets, the inset ring, boundary rules and the bundle hash. No UI, no network.
class FenceLogicTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _insetsPerAction();
    void _noInsetNoFence();
    void _ringRules();
    void _insetSquare();
    void _insetRefusesSmallBoundary();
    void _insetConcave();
    void _nedRoundTrip();
    void _bundleIsStable();
    void _documentedExample();
    void _boundaryJson();
    void _profileKeysAreRequired();
    void _arduPilotNeedsFenceAltMin();
    void _boundaryNeedsEkfOrigin();
};
