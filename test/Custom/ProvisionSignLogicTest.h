#pragma once

#include "UnitTest.h"

/// G124 / A339: the station's reading of RotorLab's replies to "send the setup bundle for signing".
/// No network. Reply bodies follow tests/test_provision_signature.py in the RotorLab server.
class ProvisionSignLogicTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _startBodyCarriesTheExactBytes();
    void _startAnswerWaits();
    void _startAnswerForAnotherBundleIsNotWaitedFor();
    void _startRefusalsShowRotorLabsWords();
    void _noNetworkIsOfflineAndNotRetried();
    void _pollWaitingKeepsTheCode();
    void _oneDroppedPollIsNotAnEnding();
    void _manyDroppedPollsAreOffline();
    void _signedKeepsTheStatementAndSaysItIsNotAReview();
    void _signedForAnotherBundleOrAircraftIsNotKept();
    void _endedAnswers();
    void _clockRunsOut();
};
