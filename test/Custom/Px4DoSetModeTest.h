#pragma once

#include "UnitTest.h"

/// G120 GA12: the bytes a PX4 DO_SET_MODE needs, taken from QGC's packed PX4 custom_mode.
class Px4DoSetModeTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _mainAndSubSplit();
    void _everyListedModeRoundTrips();
    void _optionOffByDefault();
    void _retriesStopWhenSomeoneElseChoosesTheMode();
    void _everyModeAffectingCommandCounts();
    void _fiveModesUseTheStockPath();
};
