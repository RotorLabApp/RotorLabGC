#pragma once

#include "UnitTest.h"

/// G115: the DJI flight log folders (rotorlab/DjiLogSync.h). The file-name
/// matcher, the settle rule (10 seconds still, a real date, no writer), the
/// streaming SHA-256, the atomic durable spool and its dedupe, every answer
/// of POST /api/v1/logs (the server's JSON as RotorLab 3.27.0 sends it,
/// fed straight in), answers on an old key, files
/// that leave their folder, file work off the GUI thread, nothing while
/// armed, `have` batching, the query names against the sync route's,
/// the crew pick only for logs written after it, the context frozen per log,
/// and one round trip through a local HTTP stub. Runs in QStandardPaths test
/// mode with the settings store off, so nothing on this computer is touched.
class DjiLogSyncTest : public UnitTest
{
    Q_OBJECT

protected slots:
    void init() override;
    void cleanup() override;

private slots:
    void _nameClassifier();
    void _stableFileOnly();
    void _oldDateIsStillSettling();
    void _writerHeldFileIsStillSettling();
    void _sha256Streaming();
    void _spoolSurvivesRestartAndDedupes();
    void _recordRewriteIsAtomic();
    void _answersMapToStates();
    void _onlyRouteAnswersAreFinal();
    void _busyBacksOff();
    void _shortBodyRehashesThreeTimes();
    void _rehashRunsOffTheGuiThread();
    void _scanRunsOffTheGuiThread();
    void _nothingWhileArmed();
    void _vehicleLostWhileArmedResumes();
    void _lostVehicleBackTakesItsRealState();
    void _lostVehicleConfirmedLanded();
    void _lostVehicleReleasedAfterTwoHours();
    void _lostAndDisarmedStillArmed();
    void _reconnectWaitsForFirstHeartbeat();
    void _onlyTheAutopilotHeartbeatDecides();
    void _oldKeyAnswersAreIgnored();
    void _missingFileWaitsForItsFolder();
    void _haveBatching();
    void _queryNamesAndEncoding();
    void _crewPickOnlyForLaterLogs();
    void _contextFrozenPerLog();
    void _stubRoundTrip();
};
