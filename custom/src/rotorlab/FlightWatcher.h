/****************************************************************************
 *
 * RotorLab GC RotorLab Connector - when did a flight happen, and how big was it?
 *
 * Unlike the Fleet Server, RotorLab.app never learns about a flight until the
 * whole story is told at once. There is no "open a flight" call and no
 * server-side timeout that closes one, so the GC has to decide for itself when
 * a sortie has ended - and it files only then. Never on arm, never mid-flight.
 *
 * WHAT QGC ALREADY HAS, AND WHAT IT DOES NOT
 *
 * `flightTime` and `flightDistance` exist on the vehicle fact group, but
 * Vehicle::_flightTimerStop() only stops the updater: it writes no final value
 * and resets nothing until the next arm. So the fact is up to a second short
 * and lives in a window. That is fine as a cross-check and wrong as a record,
 * so the timestamps here are latched from the armed edges instead.
 *
 * There is no max-altitude and no max-distance anywhere in QGC, and
 * `distanceToHome` is instantaneous and NaN whenever either coordinate is
 * invalid. Both maxima are therefore sampled and latched here while armed.
 *
 * `Vehicle::armedPosition()` IS already captured on the arming edge and
 * survives disarm, so it is the honest operating-area position - better than
 * `homePosition`, which the vehicle can re-set mid-flight.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QTimer>
#include <QtPositioning/QGeoCoordinate>

#include <functional>

class Vehicle;

class FlightWatcher : public QObject
{
    Q_OBJECT

public:
    explicit FlightWatcher(QObject *parent = nullptr);

    /// One completed sortie, as the GC observed it.
    struct Flight {
        int       sysid = 0;
        QDateTime takeoffAt;        ///< UTC, latched on the arming edge
        QDateTime landingAt;        ///< UTC, latched on the disarming edge
        double    durationS = 0;
        double    maxHeightM = 0;   ///< above the launch point
        double    maxDistanceM = 0; ///< from home
        double    lat = 0;
        double    lon = 0;
        bool      hasPosition = false;
        /// Read back from disk at start-up: the station closed during the
        /// re-arm window, so the receiver checks it was not already queued.
        bool      recovered = false;
        /// The aircraft was out of contact when it landed (R4-1): there is
        /// no landing time, and the sortie is never filed as complete. A
        /// person completes it. `lastSeenAt` is when GC lost it.
        bool      landingUnknown = false;
        QDateTime lastSeenAt;
        /// G117: the RotorLab sortie of the pulled group leg GC uploaded to
        /// this aircraft, read on the arming edge that began the flight.
        /// Empty when the flight did not start with such a leg on board.
        QString   sortieId;
    };

    /// G117: who says which sortie an aircraft flies, read on the arming edge
    /// of a new flight (SwarmPlanning::sortieOnAircraft). Unset: none.
    using SortieSource = std::function<QString(int sysid)>;
    static void setSortieSource(SortieSource source);
    static SortieSource currentSortieSource();

    /// A sortie that has disarmed but not yet settled is written here at
    /// every disarm, so closing GC inside the 30 s window does not lose it.
    /// It is read back and reported as complete at the next start.
    static QString pendingPath();
    static bool savePending(const QString &path, const QList<Flight> &flights);
    static QList<Flight> loadPending(const QString &path);

    /// True while any vehicle is armed. The connector uses this to keep the
    /// crew screen and checklist offers away from a live sortie.
    ///
    /// A vehicle removed while armed still counts ("lost while armed"): QGC
    /// removes a vehicle when its last link closes, which happens in flight.
    /// It stops counting when it reconnects (its real armed state then
    /// applies), when the operator confirms it has landed (confirmLanded()),
    /// or kLostHoldMs after it was lost. Kept in memory only: a restart
    /// clears it, as it clears the armed count.
    bool anyArmed() const { return _armedCount > 0; }

    /// How long a vehicle lost while armed counts as armed, at most.
    static constexpr qint64 kLostHoldMs = qint64(2) * 60 * 60 * 1000;

    /// The vehicles lost while armed, by sysid, oldest loss first.
    QList<int> lostWhileArmed() const;
    /// The operator says a vehicle lost while armed has landed. It stops
    /// counting as armed. Its sortie is left as it is: no landing time is
    /// made up, and nothing is filed for it here.
    void confirmLanded(int sysid);

signals:
    /// A sortie ended and stayed ended. Emitted once the re-arm window has
    /// closed, so a touch-and-go is one flight rather than two.
    void flightComplete(const FlightWatcher::Flight &flight);
    /// The arming edges, for whoever wants to offer a checklist.
    void armedChanged(bool anyArmed);
    /// lostWhileArmed() changed.
    void lostChanged();
    /// A sortie lost while armed ended without its landing being seen: it
    /// came back disarmed, the operator confirmed it landed, or two hours
    /// passed. `flight` has a takeoff time, `landingUnknown` and no landing
    /// time. It is never sent as flightComplete().
    void landingUnseen(const FlightWatcher::Flight &flight);
    /// A line for the station log.
    void logMessage(const QString &line);

private:
    friend class RotorLabSpoolTest;
    friend class DjiLogSyncTest;
    friend class SwarmGroupPullTest;

    void _watch(Vehicle *vehicle);
    /// A vehicle went away (its last link closed, or it was removed). If it
    /// was armed it is now "lost while armed" and still counts as armed.
    void _vehicleGone(int sysid);
    /// The same vehicle is back and its first HEARTBEAT has been read, so
    /// its armed state is known (QGC adds a vehicle before it reads that
    /// heartbeat, when armed() is always false). Still armed carries on the
    /// same sortie; disarmed ends it with the landing not seen.
    void _vehicleBack(int sysid, bool armedNow);
    /// A HEARTBEAT from `fromSysid`/`fromCompid` reached the returning vehicle
    /// `sysid`, whose autopilot is `autopilotCompid`. Only the autopilot's
    /// own heartbeat counts: then _vehicleBack() and true. Any other (a
    /// camera, a gimbal, a companion computer): false, still lost.
    bool _heartbeatBack(int sysid, int fromSysid, int fromCompid, int autopilotCompid,
                        bool armedNow);
    /// A lost vehicle stops counting as armed: the sortie ends with the
    /// landing not seen. `why` goes to the log.
    void _releaseLost(int sysid, const QString &why);
    /// End a sortie whose landing GC did not see: no landing time, never
    /// filed as complete, landingUnseen() for a person, and the next arm
    /// starts a new sortie.
    void _endUnseen(int sysid, const QString &why);
    /// Release every vehicle lost for kLostHoldMs or longer.
    void _checkLost();
    qint64 _nowMs() const;
    void _onArmed(Vehicle *vehicle, bool armed);
    /// The arming edge for `sysid`. `armedAt` is the vehicle's armed
    /// position, read on a disarm.
    void _setArmed(int sysid, bool armed, const QGeoCoordinate &armedAt);
    void _sample();
    void _settle();
    struct Live;
    /// One disarmed flight is complete: flightComplete() when long enough,
    /// then its record is reset for the next one.
    void _closeFlight(int sysid, Live &live);
    /// Every disarmed sortie still inside its window, to pendingPath().
    /// `closed`: a flight was just reported while another aircraft is armed,
    /// so the file is written even when nothing else is pending.
    void _persistPending(bool closed = false);
    /// Report what the last run left in pendingPath(), then clear it.
    void _restorePending();

    struct Live {
        QDateTime takeoffAt;
        QDateTime landingAt;
        double    maxHeightM = 0;
        double    maxDistanceM = 0;
        double    lat = 0;
        double    lon = 0;
        bool      hasPosition = false;
        bool      armed = false;
        bool      lost = false;         ///< removed while armed; still counts as armed
        qint64    lostAtMs = 0;
        double    accumulatedS = 0;     ///< across a touch-and-go
        QString   sortieId;             ///< G117, read when the flight began
    };

    QHash<int, Live> _live;
    QTimer _sampler;        ///< 1 Hz, only while something is armed
    QTimer _settleTimer;    ///< 30 s after the last disarm
    QTimer _lostTimer;      ///< every minute while a vehicle is lost while armed
    int    _armedCount = 0;
    qint64 _clockMs = 0;    ///< tests: 0 = the clock
};
