/****************************************************************************
 *
 * RotorLab GC (G116): swarm control on QGC's own multi-vehicle model.
 *
 * Builds on MultiVehicleManager (vehicles, active, selected) and the Fly
 * view's guided actions. It keeps no vehicle list of its own: every target is
 * a Vehicle from MultiVehicleManager, held by system ID and by pointer.
 *
 * A COMMAND'S TARGET SET
 *
 *   prepare(verb, scope) takes the target set once, when the confirmation is
 *   shown: the active vehicle, the selected vehicles or all connected
 *   vehicles, less those the verb does not apply to and those with a stale
 *   link. The confirmation names every one of them. The set never grows
 *   after that.
 *
 *   At send time (_execute) each target is looked up again by system ID and
 *   must still be the very same Vehicle object with a current link. A target
 *   that was removed, replaced by another aircraft with the same system ID,
 *   or went quiet is not commanded and its result says why. Nothing outside
 *   the set is ever commanded: _execute walks the plan's targets and nothing
 *   else.
 *
 *   Group arm takes a second, separate confirmation (Swarm::ArmConsent).
 *   GOTO is not a group verb and stays one aircraft (G39).
 *
 * FAILSAFES
 *
 *   GC reads each aircraft's configured failsafe actions for the arm
 *   confirmation and raises a banner, with a sound, for link loss, battery,
 *   a mode change GC did not ask for, a disarm in flight and a landing. It
 *   never changes a failsafe or the active vehicle.
 *
 ****************************************************************************/

#pragma once

#include <functional>

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QVariantList>
#include <QtCore/QVariantMap>

#include "SwarmPolicy.h"

class Vehicle;
class SwarmControlTest;

class SwarmControl : public QObject
{
    Q_OBJECT
    /// True with two or more aircraft connected (Swarm::stripVisible).
    Q_PROPERTY(bool         stripVisible READ stripVisible NOTIFY vehicleCountChanged)
    /// Counts up once a second so QML text that reads link age refreshes.
    Q_PROPERTY(int          clock        READ clock        NOTIFY clockChanged)
    /// Banners: rows {id, text}. Newest last.
    Q_PROPERTY(QVariantList alerts       READ alerts       NOTIFY alertsChanged)
    /// The last group command: {title, line, rows: [{sysid, name, word, detail, final}]}.
    Q_PROPERTY(QVariantMap  results      READ results      NOTIFY resultsChanged)
    /// Joystick and RC-override output held after a removal moved the active
    /// vehicle (MultiVehicleManager), until the operator confirms it.
    Q_PROPERTY(bool         manualControlHeld READ manualControlHeld NOTIFY manualControlHeldChanged)

    friend class SwarmControlTest;
    friend class SwarmPlanningTest;

public:
    explicit SwarmControl(QObject *parent = nullptr);
    ~SwarmControl() override;

    static SwarmControl *instance();

    bool         stripVisible() const;
    int          clock() const { return _clock; }
    QVariantList alerts() const { return _alerts; }
    QVariantMap  results() const { return _results; }
    bool         manualControlHeld() const;

    // ------------------------------------------------------------ names (5)

    /// The one name for a system ID, from this station's TAK registry, the
    /// RotorLab asset lookup and the TAK prefix (Swarm::resolveName).
    static QString nameFor(int sysid);
    Q_INVOKABLE QString vehicleName(int sysid) const;
    /// Why the asked-for name is not used, for the strip card, or empty (M4).
    Q_INVOKABLE QString vehicleNameNote(int sysid) const;

    // ------------------------------------------------------------ strip (1)

    Q_INVOKABLE QString linkAgeText(int sysid) const;
    Q_INVOKABLE bool    linkStale(int sysid) const;
    /// "Battery 64%", or "Battery not reported".
    Q_INVOKABLE QString batteryText(QObject *vehicle) const;

    // ------------------------------------------------ group commands (2, 3)

    /// Take a target set for `verb` ("rtl", "land", "hold", "arm", "disarm",
    /// "startMission") over `scope` ("active", "selected", "all").
    /// Returns {ok, token, title, message, names, count, needsSecond, reason}.
    Q_INVOKABLE QVariantMap prepare(const QString &verb, const QString &scope);
    /// The first slide. Sends, or for group arm returns the second
    /// confirmation {ok, needsSecond: true, title, message}.
    Q_INVOKABLE QVariantMap confirm(int token);
    /// The second slide of a group arm. Sends only straight after confirm().
    Q_INVOKABLE QVariantMap confirmSecond(int token);
    Q_INVOKABLE void        cancel(int token);
    Q_INVOKABLE void        dismissResults();

    /// G117: a target set the caller chose (the Plan view's start control),
    /// with the same rules as prepare(): stale and duplicate-identity
    /// aircraft are left out and named, the set never grows, and _execute
    /// looks each target up again by pointer. `excluded` lists what the caller
    /// already left out ("ALPHA-3 (not uploaded)"). With `secondForGroup`, two
    /// or more targets need the second confirmation, as group arm. `recheck`
    /// runs per target at prepare and again straight before the send; a
    /// non-empty answer leaves that aircraft out with that reason.
    /// `plannedStart`: Start mission from a planning upload, which may arm a
    /// disarmed aircraft on the ground (as QGC's start does), so the
    /// confirmation shows each target's failsafe actions as the arm one does.
    using Recheck = std::function<QString(int sysid, Vehicle *vehicle)>;
    /// `targetLines` (by system ID) go in the confirmation for targets only
    /// (the plan each aircraft flies).
    ///
    /// A planned start is refused for an aircraft in the air (flying, or armed
    /// in its mission mode). For each target it runs in steps: set the current
    /// mission item to the plan's first item (DO_SET_MISSION_CURRENT, or the
    /// MISSION_SET_CURRENT message when the autopilot answers unsupported),
    /// wait until the aircraft reports that item (kFirstItemWaitMs), check the
    /// target again, and only then QGC's start. A refused, unanswered or
    /// duplicate set, or no report of the first item, leaves the aircraft not
    /// started, with the reason.
    QVariantMap prepareTargets(Swarm::Verb verb, const QList<Vehicle *> &vehicles, const QStringList &excluded,
                               bool secondForGroup, const Recheck &recheck, bool plannedStart,
                               const QHash<int, QString> &targetLines = QHash<int, QString>());

    /// Empty, or why a planned start does not go to `vehicle`: in the air.
    static QString inAirRefusal(Vehicle *vehicle, const QString &name);
    /// Empty, or why a planned start does not go to `vehicle`: its primary
    /// link is high latency (answers take minutes there).
    static QString highLatencyRefusal(Vehicle *vehicle, const QString &name);

    /// The answer to a planned start's DO_SET_MISSION_CURRENT (internal:
    /// called from the vehicle's command handler). `failureCode` is
    /// Vehicle::MavCmdResultFailureCode_t.
    void firstItemAnswered(int token, int sysid, int result, int failureCode);

    // ------------------------------------- single-vehicle guided actions (2)

    /// The target line for a guided action on one vehicle.
    Q_INVOKABLE QString singleTargetLine(QObject *vehicle, const QString &title) const;
    /// Empty when `vehicle`, confirmed earlier, may still be commanded: it is
    /// still connected as the same Vehicle and, with two or more aircraft
    /// connected, its link is current. Otherwise why not, in plain words.
    /// With `verb` "rtl", "land" or "hold", a system ID two aircraft share is
    /// not a refusal: sendRecoveryOnEveryLink sends it to both (R1).
    Q_INVOKABLE QString singleTargetRefusal(QObject *vehicle, const QString &verb = QString()) const;
    /// While two aircraft share `vehicle`'s system ID: send `verb` ("rtl",
    /// "land", "hold") on every link of it and return what was done, in plain
    /// words. Empty when there is no duplicate or the verb is not one of those
    /// three: then the caller sends as usual.
    Q_INVOKABLE QString sendRecoveryOnEveryLink(QObject *vehicle, const QString &verb);
    /// For a confirmation: the line that says the command goes to every aircraft
    /// on the system ID, or empty.
    Q_INVOKABLE QString everyLinkNote(QObject *vehicle, const QString &verb) const;
    /// The configured failsafe actions of one aircraft, for its arm confirmation.
    Q_INVOKABLE QString failsafeText(QObject *vehicle) const;
    /// GC is about to command `sysid`: a mode change that follows is GC's own.
    Q_INVOKABLE void    noteCommanded(int sysid);

    // ------------------------------------------------------------ alerts (4)

    Q_INVOKABLE void dismissAlert(int id);
    /// The operator confirms the active vehicle a removal moved to: releases
    /// joystick and RC-override output and clears that banner.
    Q_INVOKABLE void confirmActiveVehicle();

    static constexpr qint64 kPlanLifeMs       = 120000;
    /// "All" means all at the moment the confirmation opened: kept short.
    static constexpr qint64 kAllPlanLifeMs    = 30000;
    static constexpr qint64 kResultTimeoutMs  = 10000;
    static constexpr int    kMaxAlerts        = 6;
    /// A non-active aircraft's "has landed" waits this long, so a disarm in
    /// flight that turned "flying" off first is not announced as a landing (M5).
    static constexpr int    kLandedHoldMs     = 1500;
    /// How long a planned start waits for the aircraft to report its first item.
    static constexpr int    kFirstItemWaitMs  = 3000;
    /// The whole two-step start, from the confirmation: QGC's answer window
    /// (DO_SET_MISSION_CURRENT is sent once, not retried: 3 s), the first
    /// item wait, and one more answer time.
    static constexpr qint64 kStartTotalCapMs  = 3000 + kFirstItemWaitMs + 3000;

signals:
    void vehicleCountChanged();
    void clockChanged();
    void alertsChanged();
    void resultsChanged();
    /// Every banner as it is raised (tests and logs).
    void alertRaised(int sysid, int kind, const QString &text);
    void manualControlHeldChanged();

private slots:
    void _vehicleAdded(Vehicle *vehicle);
    void _vehicleRemoved(Vehicle *vehicle);
    void _tick();
    void _sysidDuplicateChanged(int sysid, bool duplicate, const QString &text);
    void _activeVehicleReplaced(int removedSysid, Vehicle *newActive);

private:
    struct Target {
        int               sysid = 0;
        QString           name;
        QPointer<Vehicle> vehicle;
    };
    struct Plan {
        int               token = 0;
        Swarm::Verb       verb = Swarm::Verb::Rtl;
        Swarm::Scope      scope = Swarm::Scope::Active;
        QList<Target>     targets;
        QStringList       excluded;       ///< "ALPHA-3 (not armed)"
        qint64            createdMs = 0;
        bool              needsSecond = false;
        Swarm::ArmConsent consent;
        Recheck           recheck;            ///< G117: the caller's own rule, per target
        bool              plannedStart = false;
        QHash<int, QString> targetLines;
    };
    struct Pending {
        int               token = 0;
        int               sysid = 0;
        QPointer<Vehicle> vehicle;
        Swarm::Verb       verb = Swarm::Verb::Rtl;
        qint64            sentMs = 0;
        Swarm::Outcome    outcome = Swarm::Outcome::Waiting;
        QString           detail;
        /// A planned start still setting the first item: no answer or mode
        /// change counts for the start yet.
        bool              settingItem = false;
        int               firstSeq = 0;
        // G117 round 4: what the start must still find at its last check.
        qint64            confirmMs = 0;
        bool              armedAtConfirm = false;
        QString           modeAtConfirm;
        bool              firstItemSeen = false;      ///< MISSION_CURRENT with firstSeq after the request
        QMetaObject::Connection currentWatch;
        quintptr          requestId = 0;
        /// A start ended by a newer command: kept, with its own token, in
        /// the results shown; never matched by a later request.
        bool              cancelled = false;
    };
    struct Watch {
        QPointer<Vehicle>              vehicle;
        QElapsedTimer                  lastMessage;
        int                            batteryLevel = 0;
        bool                           flying = false;
        bool                           armed = false;
        QString                        mode;
        qint64                         lastFlyingMs = 0;        ///< when flying was last seen true (M5)
        qint64                         disarmedInFlightMs = 0;  ///< when "disarmed in flight" was raised
        QList<QMetaObject::Connection> connections;
    };

    static QList<Vehicle *> _connectedVehicles();
    static Vehicle *_activeVehicle();
    bool _isStale(Vehicle *vehicle) const;
    /// Empty when `verb` applies to `vehicle` now, else a short reason.
    static QString _notApplicable(Swarm::Verb verb, Vehicle *vehicle);
    static bool _inTargetState(Swarm::Verb verb, Vehicle *vehicle);
    static bool _verbUsesCommand(Swarm::Verb verb, int mavCmd);
    QList<Swarm::FailsafeReading> _failsafeReadings(Vehicle *vehicle) const;
    /// RTL, LAND or HOLD on every link of `sysid`; the names of those links.
    QStringList _sendRecoveryEveryLink(int sysid, Swarm::Verb verb);
    QStringList _linksOf(int sysid) const;
    bool _protectedAlert(const QVariant &row) const;
    QString _planMessage(const Plan &plan, bool second) const;
    Plan *_livePlan(int token, QString &reason);
    QVariantMap _execute(Plan plan);
    Pending *_pendingFor(int token, int sysid);
    void _setFirstItem(int token, int sysid, Vehicle *vehicle);
    void _waitFirstItem(int token, int sysid);
    void _startAfterFirstItem(int token, int sysid);
    void _endSettingItem(Pending &p, Swarm::Outcome outcome, const QString &detail);
    /// Every check a planned start makes before it sends anything more to the
    /// aircraft: empty, or why not (MUST-A).
    QString _startCheck(Pending &p);
    void _stopFirstItemWatch(Pending &p);
    /// Starts still setting their first item end, named as cancelled by `by`;
    /// returns them so they stay in the results shown.
    QList<Pending> _cancelWaitingStarts(const QString &by);
    /// Fill `plan` from `scoped` by the target rules, then register it.
    QVariantMap _finishPrepare(Plan &plan, const QList<Vehicle *> &scoped);
    /// _notApplicable, except a planned start, which may begin on the ground.
    static QString _notApplicableFor(const Plan &plan, Vehicle *vehicle);
    void _setOutcome(int sysid, Swarm::Outcome outcome, const QString &detail, int mavCmd, bool fromAck);
    void _publishResults();
    void _refreshNames();
    void _raise(int sysid, Swarm::AlertKind kind, const QString &detail = QString(), bool evenIfSingle = false);
    bool _multiVehicle() const;
    qint64 _lastGcCommandMs(Vehicle *vehicle) const;
    void _checkBattery(Watch &watch);
    /// Height above home in meters, NaN when not known. Tests replace it.
    std::function<double(Vehicle *)> _heightAboveHome;

    QTimer                  _ticker;
    int                     _clock = 0;
    int                     _nextToken = 1;
    int                     _nextAlertId = 1;
    QHash<int, Plan>        _plans;
    QHash<int, Plan>        _startPlans;      ///< planned starts still setting the first item
    QHash<int, int>         _sysidGen;        ///< counts commands sent per system ID
    QHash<int, int>         _lastToken;       ///< the last command's token per system ID
    /// > 0 while QGC's startMission() runs: it waits for answers in a nested
    /// event loop, and a confirm reached from there is refused.
    int                     _startRunning = 0;
    QList<Pending>          _pending;
    int                     _resultsToken = 0;
    QString                 _resultsTitle;
    QString                 _resultsLine;
    QVariantMap             _results;
    QVariantList            _alerts;
    QHash<int, Watch>       _watches;
    QHash<int, QString>     _names;
    int                     _lastCount = 0;
};
