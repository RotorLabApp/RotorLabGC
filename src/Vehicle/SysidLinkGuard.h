/****************************************************************************
 *
 * RotorLab GC (G116): two aircraft on one MAVLink system ID.
 *
 * QGC treats every link that carries a system ID as another path to the same
 * aircraft. That is right for a radio plus a cellular link to one aircraft,
 * and wrong when two aircraft were set up with the same system ID: their
 * telemetry is merged into one vehicle and a command reaches whichever
 * aircraft the primary link happens to lead to.
 *
 * The guard only DETECTS. It never drops, refuses or delays a link or a
 * message, so a single aircraft and its redundant links behave exactly as in
 * QGC, a slow redundant link included.
 *
 * It decides by identity, never by state (armed, mode):
 *   - hardware IDs from AUTOPILOT_VERSION, like with like only: uid2 with
 *     uid2 when both links report it, else uid with uid when both report it,
 *     else unknown (a MAVLink 1 link carries no uid2, so one aircraft can
 *     report uid on one link and uid2 on another);
 *   - when the IDs are unknown, the autopilot and vehicle type: no type in
 *     common over kKindWindowMs (a lagging copy of a type change overlaps).
 *
 * The aircraft GC knew first on a system ID (the origin: the link that
 * brought the vehicle in, its types and its IDs) is kept for the life of the
 * vehicle. Every link heard recently is judged against it as well as against
 * each other, so a second aircraft is found even when the first has gone
 * quiet. Once a hold starts it ends only when every link still heard is the
 * origin aircraft: its own link, or a matching hardware ID.
 *
 * MultiVehicleManager raises the operator message and SwarmControl holds the
 * commands; RTL, LAND and HOLD go on every link of the system ID instead.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QPair>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QtGlobal>

class SysidLinkGuard
{
public:
    struct Duplicate {
        bool    found = false;
        QString linkA;
        QString linkB;
    };

    enum class Same { Yes, No, Unknown };

    /// Hardware IDs compared like with like (R1).
    static Same sameHardware(const QString &uidA, const QString &uid2A,
                             const QString &uidB, const QString &uid2B);

    /// An autopilot heartbeat for `sysid` on the link `linkKey` (its address).
    void observeHeartbeat(quintptr linkKey, const QString &linkName, int sysid,
                          int autopilot, int type, qint64 nowMs);
    /// AUTOPILOT_VERSION for `sysid` on `linkKey`: uid and uid2 as hex, each
    /// empty when not reported.
    void observeHardwareId(quintptr linkKey, int sysid, const QString &uid, const QString &uid2);

    /// True when an AUTOPILOT_VERSION request should go out on `linkKey` now:
    /// the system ID is heard on two or more links, this link has not
    /// reported an ID, and the last request is old enough. Counts the request.
    bool takeIdRequest(quintptr linkKey, int sysid, qint64 nowMs);

    /// Two aircraft heard on `sysid` now: two recent links that are not the
    /// same aircraft, or a recent link that is not the origin aircraft.
    Duplicate duplicate(int sysid, qint64 nowMs) const;

    /// Re-judge the hold on `sysid`. True when the hold or its text changed.
    bool updateHold(int sysid, qint64 nowMs);
    bool held(int sysid) const;
    QString holdText(int sysid) const;

    /// The links heard on `sysid` (all, not only recent), and their names.
    QList<quintptr> links(int sysid) const;
    /// The links that carried an autopilot message from `sysid` within
    /// `maxAgeMs`: the only ones RTL, LAND and HOLD may go on in a duplicate.
    QList<quintptr> freshLinks(int sysid, qint64 nowMs, qint64 maxAgeMs) const;

    /// What GC knows of the aircraft on `sysid`: its links and hardware IDs.
    struct Identity {
        QList<quintptr> links;
        QString         uid;
        QString         uid2;
    };
    Identity identity(int sysid) const;
    /// True when two identities are surely the same aircraft: a link in
    /// common, or the same hardware ID (like with like).
    static bool sameIdentity(const Identity &a, const Identity &b);
    QString linkName(int sysid, quintptr linkKey) const;
    QList<int> sysids() const { return _bySysid.keys(); }

    /// The vehicle for `sysid` was removed: start again.
    void forgetSysid(int sysid);
    /// The link went away: its address may be reused by a new link.
    void forgetLink(quintptr linkKey);

    static QString duplicateText(int sysid, const QString &linkA, const QString &linkB);
    static QString newcomerText(int sysid);
    static QString unconfirmedText(int sysid);
    static QString clearedText(int sysid);
    static QString goneText(int sysid);
    /// The reason a command is held, for results and refusals.
    static QString holdReason(int sysid);

    static constexpr qint64 kRecentMs         = 10000;
    static constexpr qint64 kKindWindowMs     = 20000;
    static constexpr qint64 kIdRequestEveryMs = 3000;
    static constexpr int    kMaxIdRequests    = 5;

private:
    struct LinkState {
        QString                         name;
        qint64                          lastMs = 0;
        QList<QPair<qint64, int>>       kinds;          ///< (ms, autopilot << 8 | type), recent
        QString                         uid;
        QString                         uid2;
        qint64                          lastIdRequestMs = 0;
        int                             idRequests = 0;
    };
    struct SysidState {
        QHash<quintptr, LinkState>      links;
        quintptr                        originLink = 0;
        bool                            originSet = false;
        QSet<int>                       originKinds;
        QString                         originUid;
        QString                         originUid2;
        bool                            held = false;
        QString                         text;
    };

    static QSet<int> _recentKinds(const LinkState &l, qint64 nowMs);
    /// No: not the same aircraft. Yes: the same. Unknown: cannot tell.
    static Same _sameAircraft(const LinkState &a, const LinkState &b, qint64 nowMs);
    static Same _isOrigin(const SysidState &s, quintptr key, const LinkState &l, qint64 nowMs);

    QHash<int, SysidState> _bySysid;
};
