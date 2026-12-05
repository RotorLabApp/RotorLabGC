/****************************************************************************
 *
 * RotorLab GC (G117 part 2): pull a mission group from RotorLab 3.32.0.
 *
 * READS ONLY, with the station's Device Key (`flights` scope):
 *
 *   GET /api/v1/missions/groups          the organization's groups
 *   GET /api/v1/missions/groups/{id}     one group: slots, facts, pilots
 *   GET /api/v1/authorizations/{id}      the authorization the group names
 *   GET /api/v1/missions/{id}/plan       each shared leg, today's .plan route
 *
 * GC never writes a group, a mission or a sortie.
 *
 * WHAT A PULL GIVES THE CREW
 *
 *   One leg per slot, in the server's position order. A shared slot's plan
 *   is pulled; a not_shared or missing slot is shown as such and has no plan.
 *   The crew assigns each pulled leg to a connected aircraft by hand, in the
 *   Swarm panel, exactly as a plan from a file: no auto-assign. The slot's
 *   planned aircraft is shown as information only.
 *
 *   The slot label and sortie_id go to the aircraft's row (G117's leg seam,
 *   SwarmPlan::Leg). A flight that starts while GC's upload of that leg is
 *   on the aircraft is filed with that sortie_id (FlightWatcher).
 *
 * Facts, the pilots' words and the authorization's recorded aircraft per
 * pilot number are shown as information only. GC holds nothing on them and
 * no text here says an operation is permitted (decision 613). 14 CFR 107.35
 * is context only.
 *
 * Unknown keys are ignored. A server without the route (404) or without the
 * add-on (402) says so in plain words, and the rest of the panel is unchanged.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QHash>
#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QVariantList>
#include <QtCore/QVariantMap>

#include <functional>

#include "SwarmPlanPolicy.h"

class RotorLabClient;
class SwarmPlanning;
class SwarmGroupPullTest;

namespace SwarmGroup {

/// One row of GET /api/v1/missions/groups.
struct ListEntry {
    int     id = 0;
    QString name;
    int     slotCount = 0;
    QString updated;
};

/// The authorization reading, from the group or from /authorizations/{id}.
struct Authorization {
    bool    present = false;
    int     id = 0;
    QString label;
    QString kind;
    QString status;
    QString standing;
    QString basis;              ///< "recorded", "107.35" or ""
    QString words;
    QString expires;
    int     aircraftPerPilot = -1;  ///< -1: none recorded
};

/// One slot of a group, as the server sent it.
struct Slot {
    int     id = 0;
    int     position = 0;
    QString label;
    QString legState;           ///< "shared", "not_shared", "missing", or a new word
    int     missionId = 0;
    QString missionName;
    int     waypoints = -1;
    QString planPath;
    int     assetId = -1;       ///< the planned aircraft, information only
    QString aircraftName;
    QString aircraftRegistration;
    int     sortieId = -1;
    QString sortieDay;
    QString sortieWindow;
    QString sortieStatus;
    QString sortiePilot;
    int     flights = 0;
};

struct Group {
    bool          ok = false;
    QString       error;
    int           id = 0;
    QString       name;
    QString       notes;
    QString       jobTitle;
    int           authorisationId = 0;
    Authorization authorization;
    QList<Slot>   slotList;
    QStringList   pilots;       ///< the server's words per day and pilot
    QStringList   facts;
    QString       note;
};

QList<ListEntry> parseList(const QJsonObject &body);
/// `body` is the whole answer, {"group": {...}}.
Group parseGroup(const QJsonObject &body);
Authorization parseAuthorization(const QJsonObject &o);

/// The mission id in "/api/v1/missions/<id>/plan", or 0 for any other path.
/// Only that route is ever asked for.
int planPathMissionId(const QString &path);

enum class Read { List, Group, Authorization, Plan };

/// A plain sentence for an answer that is not 200.
QString refusalText(Read what, bool netOk, int status, const QString &serverError);

/// "Not shared with the organization: ..." or empty for a shared slot.
QString legStateText(const Slot &slot);
/// "Planned aircraft: Hawk 1 (N501RL), information only." or empty.
QString plannedAircraftText(const Slot &slot);
/// "Sortie 77: 2026-12-04, 14:00-16:00, planned, pilot Lee Smith" or empty.
QString sortieText(const Slot &slot);
/// The authorization as lines of information.
QStringList authorizationLines(const Authorization &a);

} // namespace SwarmGroup

class SwarmGroupPull : public QObject, public SwarmPlan::LegSource
{
    Q_OBJECT
    /// The organization's groups: {id, name, detail}.
    Q_PROPERTY(QVariantList groups   READ groups   NOTIFY changed)
    /// The pulled group, or an empty map: see group().
    Q_PROPERTY(QVariantMap  group    READ group    NOTIFY changed)
    Q_PROPERTY(bool         hasGroup READ hasGroup NOTIFY changed)
    /// What the last read said, in plain words.
    Q_PROPERTY(QString      status   READ status   NOTIFY changed)
    Q_PROPERTY(bool         busy     READ busy     NOTIFY changed)

    friend class SwarmGroupPullTest;

public:
    explicit SwarmGroupPull(SwarmPlanning *planning = nullptr, QObject *parent = nullptr);
    ~SwarmGroupPull() override;

    static SwarmGroupPull *instance();

    /// The connector's client. `ready` says whether the station is connected
    /// to RotorLab now (enabled and keyed); `identity` names the server and
    /// key in use (never the key itself), so a change can be seen.
    void setClient(RotorLabClient *client, std::function<bool()> ready = {},
                   std::function<QString()> identity = {});

    /// The connector's state or identity changed. With the
    /// station no longer connected, or another server or key, the list and
    /// the pulled group are cleared and reads on their way are dropped.
    void stationChanged();

    /// Reads with no answer for this long are given up. Longer
    /// than the plan read's own 30 s timeout.
    static constexpr int kReadWaitMs = 45000;

    QVariantList groups() const;
    /// {id, name, jobTitle, notes, authorization: [lines], authorizationNote,
    ///  pilots: [words], facts: [..], note, info, legs: [{slotId, position,
    ///  label, legState, stateText, missionName, waypoints, aircraftText,
    ///  sortieText, sortieId, planState, planStatus, ready, assignedTo}]}
    QVariantMap  group() const;
    bool         hasGroup() const { return _group.ok; }
    QString      status() const { return _status; }
    bool         busy() const { return _pending > 0 || _listBusy; }

    /// GET /api/v1/missions/groups.
    Q_INVOKABLE void    refreshGroups();
    /// GET the group, its authorization and each shared leg's plan.
    Q_INVOKABLE void    pullGroup(int groupId);
    Q_INVOKABLE void    clearGroup();
    /// The crew assigns a pulled leg to the aircraft on `sysid`, by hand.
    /// Empty when assigned, else why not.
    Q_INVOKABLE QString assignLeg(int sysid, int slotId);

    /// The pulled legs whose plan is here, in position order.
    QList<SwarmPlan::Leg> legs() const override;

    /// "group:<id>:slot:<id>", the key a row holds for a pulled leg.
    static QString legKey(int groupId, int slotId);

signals:
    void changed();

private:
    enum class PlanState { None, Pulling, Ready, Failed };

    struct Leg {
        SwarmGroup::Slot slot;
        PlanState        state = PlanState::None;
        QString          detail;
        QJsonObject      plan;
    };

    QString _notReady() const;
    void    _readGroup(int gen, int groupId);
    void    _readAuthorization(int gen, int authorisationId);
    void    _readPlan(int gen, int slotId);
    void    _done();
    void    _started();
    void    _giveUp();
    void    _clearAll();
    const Leg *_leg(int slotId) const;
    QString _planName(const Leg &leg) const;

    QPointer<SwarmPlanning>   _planning;
    QPointer<RotorLabClient>  _client;
    std::function<bool()>     _ready;
    std::function<QString()>  _identity;
    QString                   _identityUsed;      ///< the identity the list and group were read with
    QTimer                    _watchdog;
    QList<SwarmGroup::ListEntry> _list;
    SwarmGroup::Group         _group;
    QList<Leg>                _legs;
    QString                   _authorizationNote;
    QString                   _status;
    int                       _gen = 0;           ///< the group pull
    int                       _pending = 0;
    int                       _listGen = 0;       ///< the group list
    bool                      _listBusy = false;
};
