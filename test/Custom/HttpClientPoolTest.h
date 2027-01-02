#pragma once

#include "UnitTest.h"

/// Connection reuse in HttpClient, against a local server.
class HttpClientPoolTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _idleConnectionsExpireBeforeTheServers();
    void _resetStartsAfresh();
    void _noAnswerDropsTheOtherConnections();
    void _aRequestUnderWaySurvivesIt();
    void _after408OnSpareConnectionsRetriesArrive();
};
