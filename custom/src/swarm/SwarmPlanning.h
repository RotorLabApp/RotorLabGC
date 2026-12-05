/****************************************************************************
 *
 * RotorLab GC (G117): swarm planning, the local part.
 *
 * The crew assigns one plan to each connected aircraft by hand, uploads each
 * plan to its own aircraft, reads an upload summary with a spacing re-check,
 * and starts one aircraft or the selected set. Shown in the Plan view only
 * with two or more aircraft connected; the single-vehicle Plan view and its
 * upload are unchanged.
 *
 * WHERE A PLAN GOES
 *
 *   An assignment holds the Vehicle object it was made for, by pointer, and
 *   the system ID. Nothing is ever chosen for the crew: no assignment by
 *   system ID order, list order or anything else.
 *
 *   An upload builds a PlanMasterController started on that very Vehicle
 *   (startStaticActiveVehicle), loads the plan into it and sends. Straight
 *   before the send the Vehicle is looked up again by system ID and must be
 *   the same object, with a current link and no second aircraft on its
 *   system ID (G116 SysidLinkGuard). A plan never goes to any other vehicle.
 *
 *   An aircraft that is removed, replaced under its system ID, goes stale or
 *   shares its system ID with a second aircraft marks its row. The mark
 *   stays, and nothing is uploaded or started for that row, until the crew
 *   assigns again.
 *
 *   After a successful upload the row watches the aircraft's plan managers
 *   and the plan ids it reports (MISSION_CURRENT). Any plan transaction that
 *   is not the row's own upload, or a changed id, means the aircraft may no
 *   longer hold what was uploaded: the row says so and cannot be started
 *   until it is uploaded again. The start also compares the aircraft's
 *   mission items with the items sent.
 *
 * START
 *
 *   Through SwarmControl::prepareTargets, with G116's named confirmation,
 *   per-aircraft results and stale rule. Only rows whose upload succeeded and
 *   whose summary was read since the last change are targets; two or more
 *   need a second confirmation. Each target is checked again straight before
 *   its start.
 *
 * Guidance, never authorization (decision 613): spacing results are
 * warnings. GC adds no gate of its own on how many aircraft one pilot flies.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtCore/QVariantList>
#include <QtCore/QVariantMap>

#include "SwarmPlanPolicy.h"

class PlanMasterController;
class SwarmControl;
class SwarmPlanningTest;
class Vehicle;

class SwarmPlanning : public QObject, public SwarmPlan::LegSource
{
    Q_OBJECT
    /// One row per connected aircraft, plus rows whose aircraft went away.
    Q_PROPERTY(QVariantList rows              READ rows              NOTIFY rowsChanged)
    /// The upload summary, as it is now: {rows, warnings, note}.
    Q_PROPERTY(QVariantMap  summary           READ summary           NOTIFY rowsChanged)
    /// True when the summary was opened after the last change.
    Q_PROPERTY(bool         summaryCurrent    READ summaryCurrent    NOTIFY rowsChanged)
    Q_PROPERTY(double       spacingHorizontalM READ spacingHorizontalM WRITE setSpacingHorizontalM NOTIFY spacingChanged)
    Q_PROPERTY(double       spacingVerticalM   READ spacingVerticalM   WRITE setSpacingVerticalM   NOTIFY spacingChanged)

    friend class SwarmPlanningTest;
    friend class SwarmGroupPullTest;

public:
    explicit SwarmPlanning(SwarmControl *control = nullptr, QObject *parent = nullptr);
    ~SwarmPlanning() override;

    static SwarmPlanning *instance();

    QVariantList rows() const;
    QVariantMap  summary() const;
    bool         summaryCurrent() const { return _gate.current(); }
    double       spacingHorizontalM() const { return _limits.horizontalM; }
    double       spacingVerticalM() const { return _limits.verticalM; }
    void         setSpacingHorizontalM(double meters);
    void         setSpacingVerticalM(double meters);

    // ---------------------------------------------------------- assign (1)

    /// Each returns an empty string when the plan was assigned to `sysid`'s
    /// aircraft as connected now, else why not. One plan per aircraft: a new
    /// assignment replaces that row's plan. What the aircraft holds from an
    /// earlier upload stays until a new upload succeeds.
    Q_INVOKABLE QString assignFile(int sysid, const QString &path);
    /// The plan open in the Plan view editor.
    Q_INVOKABLE QString assignEditor(int sysid, QObject *planMasterController);
    /// The library download of `missionId` goes to `sysid`'s row
    /// (RotorLabConnector::loadMission), not to the Plan view.
    Q_INVOKABLE void    expectLibraryPlan(int sysid, int missionId);
    /// MainWindow asks this first when a library plan is ready. True when it
    /// was the mission asked for a row and was assigned or refused there.
    Q_INVOKABLE bool    takeLibraryPlan(const QString &path, const QString &missionName);
    /// The library download of `missionId` failed: if it is the one a row
    /// waits for, nothing is waited for any more.
    void                libraryFailed(int missionId, const QString &why);
    Q_INVOKABLE void    clearAssignment(int sysid);
    /// The crew assigns the row's plan again to the aircraft on its system ID
    /// now. Clears the row's mark.
    Q_INVOKABLE QString reassign(int sysid);
    /// A plan as an object, for the assign calls above and for tests. A leg
    /// pulled from a RotorLab group (SwarmGroupPull) also gives its slot label,
    /// sortie and `legKey`; one leg goes to one aircraft only.
    QString assignPlan(int sysid, const QJsonObject &plan, const QString &planName, const QString &source,
                       const QString &sortieId = QString(), const QString &slotLabel = QString(),
                       const QString &legKey = QString());

    // ------------------------------------------------ pulled group legs (G117 part 2)

    /// The row holding the pulled leg `legKey`, or 0.
    int     rowWithLeg(const QString &legKey) const;
    /// The row's one name, for "assigned to".
    QString legRowName(int sysid) const;
    /// True when the row's assigned plan is exactly `plan` with `sortieId`.
    bool    rowHoldsPlan(int sysid, const QJsonObject &plan, const QString &sortieId) const;
    /// Why a row other than `sysid` stops this leg or sortie: it is assigned
    /// there, or that row's aircraft still holds GC's upload of it. Empty
    /// when no other row has it.
    QString legHeldElsewhere(int sysid, const QString &legKey, const QString &sortieId) const;
    /// The sortie_id of the leg GC uploaded to the aircraft on `sysid`, while
    /// that upload is still what the very aircraft holds; else empty. Read on
    /// the arming edge, so the flight is filed with it (FlightWatcher).
    QString sortieOnAircraft(int sysid) const;

    // ---------------------------------------------------------- upload (2)

    /// Empty when the upload went out, else why not (also on the row).
    Q_INVOKABLE QString upload(int sysid);
    /// Each assigned row not already holding its plan, each to its own aircraft.
    Q_INVOKABLE void    uploadAll();

    // --------------------------------------------------------- summary (3)

    /// The crew opened (or read again) the summary: Start may be used until
    /// the next change. Returns the summary as read.
    Q_INVOKABLE QVariantMap openSummary();

    // ----------------------------------------------------------- start (5)

    Q_INVOKABLE void        setSelected(int sysid, bool selected);
    /// SwarmControl's confirmation for one aircraft. Confirm and cancel with
    /// SwarmControl.confirm / confirmSecond / cancel.
    Q_INVOKABLE QVariantMap prepareStart(int sysid);
    /// The same for the selected rows.
    Q_INVOKABLE QVariantMap prepareStartSelected();

    // ------------------------------------------------------ group seam (6)

    /// The crew's own rows as legs: slot label is the aircraft name.
    QList<SwarmPlan::Leg> legs() const override;

    /// How long a library download asked for a row is waited for.
    static constexpr int kLibraryWaitMs = 120000;
    /// An upload with no progress from the aircraft for this long has no answer.
    static constexpr int kUploadQuietMs = 60000;

signals:
    void rowsChanged();
    void spacingChanged();
    /// A plain message for the panel (a library plan assigned or refused).
    void message(const QString &text);

private slots:
    void _vehicleAdded(Vehicle *vehicle);
    void _vehicleRemoved(Vehicle *vehicle);
    void _evaluate();

private:
    /// A mission item exactly as GC holds it, for the start's comparison.
    struct RawItem {
        int    command = 0;
        int    frame = 0;
        double params[7] = { 0, 0, 0, 0, 0, 0, 0 };
        bool   autoContinue = false;
    };

    /// What the aircraft holds from this row's last successful upload: the
    /// items exactly as written, numbered as the Plan view numbers them.
    struct OnAircraft {
        bool                   valid = false;
        QPointer<Vehicle>      vehicle;
        QJsonObject            plan;
        QString                planName;
        QString                sortieId;          ///< the uploaded leg's sortie, if any
        QString                legKey;            ///< the uploaded leg's key, if any
        QList<SwarmPlan::Item> items;
        QList<RawItem>         raw;
        bool                   homeValid = false;
        double                 homeLat = 0;
        double                 homeLon = 0;
        double                 homeAltAmsl = 0;
        int                    gen = 0;
        /// Plan ids the autopilot reports in MISSION_CURRENT after the
        /// upload (0: not reported).
        quint32                missionId = 0;
        quint32                fenceId = 0;
        quint32                rallyId = 0;
    };

    struct Assignment {
        int                   sysid = 0;
        QPointer<Vehicle>     vehicle;            ///< the aircraft it was assigned to
        QString               name;               ///< its name, kept for when it is gone
        QJsonObject           plan;
        QString               planName;
        QString               source;             ///< "file", "library", "editor"
        QString               sortieId;
        QString               slotLabel;          ///< a pulled leg's slot label
        QString               legKey;             ///< a pulled leg's key (SwarmGroupPull::legKey)
        SwarmPlan::PlanInfo   info;
        QString               mark;               ///< removed/replaced/stale/duplicate: held until reassigned
        int                   rowGen = 0;         ///< counts every change to this row

        // The last upload attempt.
        SwarmPlan::Upload     attempt = SwarmPlan::Upload::None;
        QString               attemptDetail;
        int                   uploadGen = 0;
        bool                  missionDone = false;
        bool                  missionSent = false;
        bool                  partsSent = false;  ///< a geofence or rally points went
        SwarmPlan::Upload     partResult = SwarmPlan::Upload::Uploaded;
        QString               partDetail;
        QList<SwarmPlan::Item> pendingItems;
        QList<RawItem>        pendingRaw;
        bool                  pendingHomeValid = false;
        double                pendingHomeLat = 0;
        double                pendingHomeLon = 0;
        double                pendingHomeAltAmsl = 0;
        QPointer<PlanMasterController> controller;
        QPointer<QTimer>      uploadTimer;
        QList<QMetaObject::Connection> uploadConnections;

        OnAircraft            onAircraft;
        QString               changedNote;        ///< why what was uploaded no longer counts
        QList<QMetaObject::Connection> watchConnections;
    };

    static QList<Vehicle *> _connectedVehicles();
    QString _nameFor(int sysid) const;
    /// The one name now for a connected row, else the name it had.
    QString _rowName(const Assignment &a) const;
    /// Why the aircraft is not the one assigned any more, or empty: removed,
    /// replaced under the system ID, a second aircraft on it, or link lost.
    QString _liveMark(const Assignment &a) const;
    /// Empty when the row may be uploaded now.
    QString _uploadRefusal(const Assignment &a) const;
    /// Empty when the row may be started now. `gate`: the summary must have
    /// been read since the last change (at prepare; the send-time check uses
    /// the row's own generation instead).
    QString _startRefusal(const Assignment &a, bool gate) const;
    /// Empty when the aircraft's mission is still the one uploaded (M1).
    QString _aircraftMismatch(const Assignment &a) const;
    static QList<SwarmPlan::Item> _itemsOf(Vehicle *vehicle);
    static QList<RawItem> _rawOf(Vehicle *vehicle);
    /// Empty, or "a plan transfer with NAME is in progress" (M2-2).
    QString _transferInProgress(const Assignment &a) const;
    QVariantMap _prepareStart(const QList<int> &sysids);
    void _endUpload(Assignment &a);
    void _finishUpload(int sysid, int gen);
    void _watchAircraft(Assignment &a);
    void _unwatchAircraft(Assignment &a);
    void _aircraftChanged(int sysid, const QString &why);
    void _clearOnAircraft(Assignment &a, const QString &why);
    void _bumpRow(Assignment &a);
    void _changed();
    void _recheckSpacing();
    void _loadSettings();

    SwarmControl                *_control = nullptr;
    QHash<int, Assignment>       _assignments;
    QSet<int>                    _selected;
    SwarmPlan::SummaryGate       _gate;
    SwarmPlan::Limits            _limits;
    QList<SwarmPlan::Finding>    _findings;
    QHash<int, QStringList>      _warnings;           ///< spacing warnings per sysid
    QStringList                  _spacingNames;       ///< names the findings were written with
    int                          _nextUploadGen = 1;
    int                          _libraryFor = 0;
    int                          _libraryMission = 0;
    QPointer<Vehicle>            _libraryVehicle;
    qint64                       _libraryAtMs = 0;
    QTimer                       _ticker;
};
