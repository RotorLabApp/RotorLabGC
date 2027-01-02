#pragma once

#include "UnitTest.h"

/// G130: a checklist is on disk before it is sent, and goes when the server has answered. Local server, no internet.
class FleetChecklistsTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _keptBeforeTheServerAnswers();
    void _sentTwiceStaysOneRecord();
    void _goneWhenTheServerAnswers();
    void _stillKeptWhenTheServerFails();
    void _refusedForBadRequestIsKeptAndNotResent();
    // Held checklists across disconnect
    void _keptThroughDisconnectAndSentToTheSameServer();
    void _neverSentToAnotherServer();
    void _notSentWhileTheClientPointsElsewhere();
    void _heldBy590BelongsToThisEnrollment();
    void _droppingOverTheLimitIsCounted();
    void _anotherStationNameIsNotSentAndCanBeRemoved();
    void _heldUntilItsFlightIsReported();
    void _unknownFlightStaysQueued();
};
