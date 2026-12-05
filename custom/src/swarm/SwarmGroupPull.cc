/****************************************************************************
 *
 * RotorLab GC (G117 part 2): pull a mission group from RotorLab 3.32.0.
 *
 ****************************************************************************/

#include "SwarmGroupPull.h"

#include <algorithm>

#include <QtCore/QApplicationStatic>
#include <QtCore/QJsonArray>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>

#include "QGCLoggingCategory.h"
#include "SwarmPlanning.h"
#include "rotorlab/RotorLabClient.h"

QGC_LOGGING_CATEGORY(SwarmGroupPullLog, "gcs.custom.swarm.grouppull")

Q_APPLICATION_STATIC(SwarmGroupPull, _swarmGroupPullInstance);

namespace SwarmGroup {

namespace {

constexpr int kMaxShort = 120;      ///< names, labels, states
constexpr int kMaxLong  = 1000;     ///< words, facts, notes
constexpr int kMaxLines = 64;       ///< pilots' words, facts
constexpr int kMaxGroups = 1000;    ///< the server's own limit per organization
constexpr int kMaxLabel = 40;       ///< the server's slot label limit
constexpr int kMaxLegs  = 16;       ///< the server's slot limit, one station's set

/// Text as sent, trimmed and cut to `max` characters: a server
/// sentence is shown, never trusted to be short.
QString str(const QJsonObject &o, const char *key, int max = kMaxShort)
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isString() ? v.toString().trimmed().left(max) : QString();
}

/// A positive integer id, or `fallback` (null, missing, text, a fraction).
int intOf(const QJsonObject &o, const char *key, int fallback)
{
    const QJsonValue v = o.value(QLatin1String(key));
    if (!v.isDouble()) {
        return fallback;
    }
    const double d = v.toDouble();
    if (d != double(qint64(d)) || d < 0 || d > 2147483647.0) {
        return fallback;
    }
    return int(d);
}

QString spaced(const QString &word)
{
    QString out = word;
    out.replace(QLatin1Char('_'), QLatin1Char(' '));
    return out;
}

} // namespace

QList<ListEntry> parseList(const QJsonObject &body)
{
    QList<ListEntry> out;
    for (const QJsonValue &v : body.value(QStringLiteral("groups")).toArray()) {
        const QJsonObject o = v.toObject();
        ListEntry e;
        e.id = intOf(o, "id", 0);
        if (e.id <= 0) {
            continue;           // without an id there is nothing to pull
        }
        e.name = str(o, "name");
        if (e.name.isEmpty()) {
            e.name = QObject::tr("Group %1").arg(e.id);
        }
        e.slotCount = intOf(o, "slots", 0);
        e.updated = str(o, "updated");
        out << e;
        if (out.size() >= kMaxGroups) {
            break;
        }
    }
    return out;
}

Authorization parseAuthorization(const QJsonObject &o)
{
    Authorization a;
    if (o.isEmpty()) {
        return a;
    }
    a.present = true;
    a.id = intOf(o, "id", 0);
    a.label = str(o, "label");
    if (a.label.isEmpty()) {
        a.label = str(o, "number");
    }
    a.kind = str(o, "kind");
    a.status = str(o, "status");
    a.standing = str(o, "standing");
    a.basis = str(o, "basis");
    a.words = str(o, "words", kMaxLong);
    a.expires = str(o, "expires");
    a.aircraftPerPilot = intOf(o, "aircraft_per_pilot", -1);
    return a;
}

Group parseGroup(const QJsonObject &body)
{
    Group g;
    const QJsonObject o = body.value(QStringLiteral("group")).toObject();
    g.id = intOf(o, "id", 0);
    if (g.id <= 0) {
        g.error = QObject::tr("RotorLab sent a mission group GC could not read.");
        return g;
    }
    g.ok = true;
    g.name = str(o, "name");
    if (g.name.isEmpty()) {
        g.name = QObject::tr("Group %1").arg(g.id);
    }
    g.notes = str(o, "notes", kMaxLong);
    g.jobTitle = str(o, "job_title");
    g.authorisationId = intOf(o, "authorisation_id", 0);
    g.authorization = parseAuthorization(o.value(QStringLiteral("authorization")).toObject());
    g.note = str(o, "note", kMaxLong);

    // Refused whole, never cut: at most 16 legs, each with an id
    // and a label, no id, label or sortie twice.
    const QJsonArray slotArray = o.value(QStringLiteral("slots")).toArray();
    const auto refuse = [](const QString &why) {
        Group bad;
        bad.error = QObject::tr("RotorLab sent a mission group GC does not read: %1. Not pulled.").arg(why);
        return bad;
    };
    if (slotArray.size() > kMaxLegs) {
        return refuse(QObject::tr("more than %1 legs").arg(kMaxLegs));
    }
    QSet<int> ids;
    QSet<QString> labels;
    QSet<int> sorties;
    for (const QJsonValue &v : slotArray) {
        const QJsonObject so = v.toObject();
        Slot s;
        s.id = intOf(so, "id", 0);
        s.label = str(so, "label", kMaxLabel);
        if (s.id <= 0 || s.label.isEmpty()) {
            return refuse(QObject::tr("a leg without an id or a label"));
        }
        if (ids.contains(s.id) || labels.contains(s.label.toCaseFolded())) {
            return refuse(QObject::tr("leg %1 twice").arg(s.label));
        }
        ids.insert(s.id);
        labels.insert(s.label.toCaseFolded());
        s.position = intOf(so, "position", 0);
        s.legState = str(so, "leg_state");
        s.missionId = intOf(so, "mission_id", 0);
        const QJsonObject m = so.value(QStringLiteral("mission")).toObject();
        if (!m.isEmpty()) {
            s.missionId = intOf(m, "id", s.missionId);
            s.missionName = str(m, "name");
            s.waypoints = intOf(m, "waypoints", -1);
            s.planPath = str(m, "plan_path");
        }
        s.assetId = intOf(so, "asset_id", -1);
        const QJsonObject ac = so.value(QStringLiteral("aircraft")).toObject();
        if (!ac.isEmpty()) {
            s.aircraftName = str(ac, "name");
            s.aircraftRegistration = str(ac, "registration");
        }
        s.sortieId = intOf(so, "sortie_id", -1);
        if (s.sortieId == 0) {
            s.sortieId = -1;
        }
        if (s.sortieId > 0) {
            if (sorties.contains(s.sortieId)) {
                return refuse(QObject::tr("sortie %1 on two legs").arg(s.sortieId));
            }
            sorties.insert(s.sortieId);
        }
        const QJsonObject so2 = so.value(QStringLiteral("sortie")).toObject();
        if (!so2.isEmpty()) {
            s.sortieDay = str(so2, "day");
            s.sortieWindow = str(so2, "window");
            s.sortieStatus = str(so2, "status");
            s.sortiePilot = str(so2, "pilot_name");
        }
        s.flights = int(so.value(QStringLiteral("flights")).toArray().size());
        g.slotList << s;
    }
    // Position order, as the writer sent them; the server already sends them so.
    std::stable_sort(g.slotList.begin(), g.slotList.end(),
                     [](const Slot &x, const Slot &y) { return x.position < y.position; });

    for (const QJsonValue &v : o.value(QStringLiteral("pilots")).toArray()) {
        const QString w = str(v.toObject(), "words", kMaxLong);
        if (!w.isEmpty() && g.pilots.size() < kMaxLines) {
            g.pilots << w;
        }
    }
    for (const QJsonValue &v : o.value(QStringLiteral("facts")).toArray()) {
        if (v.isString() && !v.toString().trimmed().isEmpty() && g.facts.size() < kMaxLines) {
            g.facts << v.toString().trimmed().left(kMaxLong);
        }
    }
    return g;
}

int planPathMissionId(const QString &path)
{
    static const QRegularExpression re(QStringLiteral("^/api/v1/missions/([1-9][0-9]{0,9})/plan$"));
    const QRegularExpressionMatch m = re.match(path);
    if (!m.hasMatch()) {
        return 0;
    }
    bool ok = false;
    const qint64 id = m.captured(1).toLongLong(&ok);
    return (ok && id > 0 && id <= 2147483647) ? int(id) : 0;
}

QString refusalText(Read what, bool netOk, int status, const QString &serverError)
{
    if (!netOk || status == 0) {
        return serverError.isEmpty() ? QObject::tr("RotorLab did not answer.")
                                     : QObject::tr("RotorLab did not answer: %1").arg(serverError);
    }
    switch (status) {
    case 401:
        return QObject::tr("RotorLab did not accept this station's Device Key.");
    case 402:
        if (what == Read::Authorization) {
            return QObject::tr("The authorization record was not read: this organization does not have "
                               "the Authorizations add-on.");
        }
        return QObject::tr("This organization does not have the Mission Planning add-on, so mission "
                           "groups cannot be pulled.");
    case 403:
        return serverError.isEmpty()
            ? QObject::tr("RotorLab refused this read for this station's Device Key.")
            : QObject::tr("RotorLab refused this read for this station's Device Key: %1").arg(serverError);
    case 404:
        switch (what) {
        case Read::List:
            return QObject::tr("This RotorLab server does not serve mission groups. They come with "
                               "RotorLab 3.32.0.");
        case Read::Group:
            return QObject::tr("That mission group is not on RotorLab any more.");
        case Read::Authorization:
            return QObject::tr("The authorization record was not read: RotorLab did not find it.");
        case Read::Plan:
            return QObject::tr("RotorLab did not find this leg's mission.");
        }
        break;
    default:
        break;
    }
    return serverError.isEmpty() ? QObject::tr("RotorLab answered %1.").arg(status)
                                 : QObject::tr("RotorLab answered %1: %2").arg(status).arg(serverError);
}

QString legStateText(const Slot &slot)
{
    if (slot.legState == QLatin1String("shared")) {
        return QString();
    }
    if (slot.legState == QLatin1String("not_shared")) {
        return QObject::tr("Not shared with the organization, so this station cannot pull it.");
    }
    if (slot.legState == QLatin1String("missing")) {
        return QObject::tr("Its mission was deleted on RotorLab.");
    }
    return QObject::tr("Leg state \"%1\" is not known to this GC. Not pulled.").arg(slot.legState);
}

QString plannedAircraftText(const Slot &slot)
{
    if (slot.aircraftName.isEmpty()) {
        return QString();
    }
    const QString who = slot.aircraftRegistration.isEmpty()
        ? slot.aircraftName
        : QObject::tr("%1 (%2)").arg(slot.aircraftName, slot.aircraftRegistration);
    return QObject::tr("Planned aircraft on RotorLab: %1. Information only: assign the leg by hand.").arg(who);
}

QString sortieText(const Slot &slot)
{
    if (slot.sortieId <= 0) {
        return QString();
    }
    QStringList bits;
    if (!slot.sortieDay.isEmpty()) {
        bits << slot.sortieDay;
    }
    if (!slot.sortieWindow.isEmpty()) {
        bits << slot.sortieWindow;
    }
    if (!slot.sortieStatus.isEmpty()) {
        bits << spaced(slot.sortieStatus);
    }
    if (!slot.sortiePilot.isEmpty()) {
        bits << QObject::tr("pilot %1").arg(slot.sortiePilot);
    }
    if (bits.isEmpty()) {
        return QObject::tr("Sortie %1 (no longer on record)").arg(slot.sortieId);
    }
    return QObject::tr("Sortie %1: %2").arg(slot.sortieId).arg(bits.join(QStringLiteral(", ")));
}

QStringList authorizationLines(const Authorization &a)
{
    QStringList out;
    if (!a.present) {
        return out;
    }
    QStringList state;
    if (!a.kind.isEmpty()) {
        state << spaced(a.kind);
    }
    if (!a.status.isEmpty()) {
        state << spaced(a.status);
    }
    if (!a.standing.isEmpty() && a.standing != a.status) {
        state << QObject::tr("register: %1").arg(spaced(a.standing));
    }
    if (!a.expires.isEmpty()) {
        state << QObject::tr("expires %1").arg(a.expires);
    }
    out << (state.isEmpty() ? QObject::tr("Authorization: %1").arg(a.label)
                            : QObject::tr("Authorization: %1 (%2)").arg(a.label, state.join(QStringLiteral(", "))));
    if (a.aircraftPerPilot > 0) {
        out << QObject::tr("Recorded aircraft per pilot: %1").arg(a.aircraftPerPilot);
    } else {
        out << QObject::tr("No aircraft per pilot number is recorded on this authorization.");
    }
    if (!a.words.isEmpty()) {
        out << a.words;
    }
    return out;
}

} // namespace SwarmGroup

// ====================================================================== pull

SwarmGroupPull::SwarmGroupPull(SwarmPlanning *planning, QObject *parent)
    : QObject(parent)
    , _planning(planning ? planning : SwarmPlanning::instance())
{
    if (_planning) {
        // "Assigned to" follows the rows.
        (void) connect(_planning.data(), &SwarmPlanning::rowsChanged, this, &SwarmGroupPull::changed);
    }
    _watchdog.setSingleShot(true);
    _watchdog.setInterval(kReadWaitMs);
    (void) connect(&_watchdog, &QTimer::timeout, this, &SwarmGroupPull::_giveUp);
}

SwarmGroupPull::~SwarmGroupPull() = default;

SwarmGroupPull *SwarmGroupPull::instance()
{
    return _swarmGroupPullInstance();
}

void SwarmGroupPull::setClient(RotorLabClient *client, std::function<bool()> ready,
                               std::function<QString()> identity)
{
    _client = client;
    _ready = std::move(ready);
    _identity = std::move(identity);
}

void SwarmGroupPull::stationChanged()
{
    const bool ready = _client && (!_ready || _ready());
    const QString identity = _identity ? _identity() : QString();
    const bool holding = _group.ok || !_list.isEmpty() || busy();
    if (!holding || (ready && identity == _identityUsed)) {
        return;
    }
    qCInfo(SwarmGroupPullLog) << "RotorLab connection changed: pulled group cleared";
    _clearAll();
    _status = tr("The RotorLab connection changed. Pull the group again.");
    emit changed();
}

void SwarmGroupPull::_clearAll()
{
    ++_gen;
    ++_listGen;
    _pending = 0;
    _listBusy = false;
    _watchdog.stop();
    _list.clear();
    _group = SwarmGroup::Group();
    _legs.clear();
    _authorizationNote.clear();
    _status.clear();
}

void SwarmGroupPull::_started()
{
    _identityUsed = _identity ? _identity() : QString();
    _watchdog.start();
}

void SwarmGroupPull::_giveUp()
{
    if (!busy()) {
        return;
    }
    // Answers that come later are dropped; what came stays.
    ++_gen;
    ++_listGen;
    _pending = 0;
    _listBusy = false;
    for (Leg &l : _legs) {
        if (l.state == PlanState::Pulling) {
            l.state = PlanState::Failed;
            l.detail = tr("RotorLab did not answer.");
        }
    }
    _status = tr("RotorLab did not answer in time. Pull again to try again.");
    emit changed();
}

QString SwarmGroupPull::legKey(int groupId, int slotId)
{
    return QStringLiteral("group:%1:slot:%2").arg(groupId).arg(slotId);
}

QString SwarmGroupPull::_notReady() const
{
    if (!_client || (_ready && !_ready())) {
        return tr("Connect this station to RotorLab first (Settings, RotorLab).");
    }
    return QString();
}

void SwarmGroupPull::_done()
{
    _pending = qMax(0, _pending - 1);
    if (!busy()) {
        _watchdog.stop();
    }
    emit changed();
}

QVariantList SwarmGroupPull::groups() const
{
    QVariantList out;
    for (const SwarmGroup::ListEntry &e : _list) {
        QVariantMap m;
        m[QStringLiteral("id")] = e.id;
        m[QStringLiteral("name")] = e.name;
        m[QStringLiteral("detail")] = tr("%n leg(s)", nullptr, e.slotCount);
        out << m;
    }
    return out;
}

void SwarmGroupPull::refreshGroups()
{
    const QString why = _notReady();
    if (!why.isEmpty()) {
        _status = why;
        emit changed();
        return;
    }
    const int gen = ++_listGen;
    _listBusy = true;
    _started();
    _status = tr("Asking RotorLab for mission groups");
    emit changed();
    const QPointer<SwarmGroupPull> self(this);
    _client->getMissionGroups([self, gen](const HttpReply &r) {
        if (!self || self->_listGen != gen) {
            return;
        }
        self->_listBusy = false;
        if (!self->busy()) {
            self->_watchdog.stop();
        }
        if (r.status != 200) {
            self->_list.clear();
            self->_status = SwarmGroup::refusalText(SwarmGroup::Read::List, r.netOk, r.status, r.error);
        } else {
            self->_list = SwarmGroup::parseList(r.body);
            self->_status = self->_list.isEmpty() ? tr("RotorLab has no mission groups for this organization.")
                                                  : tr("Pick a mission group to pull.");
        }
        qCInfo(SwarmGroupPullLog) << "groups:" << r.status << self->_list.size();
        emit self->changed();
    });
}

void SwarmGroupPull::clearGroup()
{
    ++_gen;
    _pending = 0;
    if (!busy()) {
        _watchdog.stop();
    }
    _group = SwarmGroup::Group();
    _legs.clear();
    _authorizationNote.clear();
    _status.clear();
    emit changed();
}

void SwarmGroupPull::pullGroup(int groupId)
{
    const QString why = _notReady();
    if (!why.isEmpty()) {
        _status = why;
        emit changed();
        return;
    }
    // A new pull replaces the last one here. Rows already assigned keep the
    // plan they were given until the crew assigns again.
    const int gen = ++_gen;
    _pending = 0;
    _group = SwarmGroup::Group();
    _legs.clear();
    _authorizationNote.clear();
    _status = tr("Pulling the mission group from RotorLab");
    _started();
    _readGroup(gen, groupId);
}

void SwarmGroupPull::_readGroup(int gen, int groupId)
{
    ++_pending;
    emit changed();
    const QPointer<SwarmGroupPull> self(this);
    _client->getMissionGroup(groupId, [self, gen](const HttpReply &r) {
        if (!self || self->_gen != gen) {
            return;
        }
        if (r.status != 200) {
            self->_status = SwarmGroup::refusalText(SwarmGroup::Read::Group, r.netOk, r.status, r.error);
            self->_done();
            return;
        }
        SwarmGroup::Group g = SwarmGroup::parseGroup(r.body);
        if (!g.ok) {
            self->_status = g.error;
            self->_done();
            return;
        }
        self->_group = g;
        self->_legs.clear();
        for (const SwarmGroup::Slot &s : g.slotList) {
            Leg leg;
            leg.slot = s;
            self->_legs << leg;
        }
        self->_status = tr("Pulled \"%1\". Assign each leg to an aircraft by hand.").arg(g.name);
        qCInfo(SwarmGroupPullLog) << "group" << g.id << "slots" << g.slotList.size();
        if (g.authorisationId > 0) {
            self->_readAuthorization(gen, g.authorisationId);
        }
        for (const SwarmGroup::Slot &s : g.slotList) {
            self->_readPlan(gen, s.id);
        }
        self->_done();
    });
}

void SwarmGroupPull::_readAuthorization(int gen, int authorisationId)
{
    ++_pending;
    const QPointer<SwarmGroupPull> self(this);
    _client->getAuthorization(authorisationId, [self, gen](const HttpReply &r) {
        if (!self || self->_gen != gen) {
            return;
        }
        if (r.status == 200) {
            const SwarmGroup::Authorization a =
                SwarmGroup::parseAuthorization(r.body.value(QStringLiteral("authorization")).toObject());
            if (a.present) {
                self->_group.authorization = a;
                self->_authorizationNote.clear();
            }
        } else {
            // The group's own reading of it stays.
            self->_authorizationNote =
                SwarmGroup::refusalText(SwarmGroup::Read::Authorization, r.netOk, r.status, r.error);
        }
        self->_done();
    });
}

void SwarmGroupPull::_readPlan(int gen, int slotId)
{
    Leg *leg = nullptr;
    for (Leg &l : _legs) {
        if (l.slot.id == slotId) {
            leg = &l;
        }
    }
    if (!leg) {
        return;
    }
    if (leg->slot.legState != QLatin1String("shared")) {
        leg->state = PlanState::None;
        leg->detail = SwarmGroup::legStateText(leg->slot);
        return;
    }
    // Only today's .plan route, and only for the mission the slot names.
    const int missionId = SwarmGroup::planPathMissionId(leg->slot.planPath);
    if (missionId <= 0 || missionId != leg->slot.missionId) {
        leg->state = PlanState::Failed;
        leg->detail = tr("RotorLab sent no plan route GC reads for this leg. Not pulled.");
        return;
    }
    leg->state = PlanState::Pulling;
    leg->detail.clear();
    ++_pending;
    const QPointer<SwarmGroupPull> self(this);
    _client->getMissionPlan(missionId, [self, gen, slotId](const HttpReply &r) {
        if (!self || self->_gen != gen) {
            return;
        }
        Leg *l = nullptr;
        for (Leg &x : self->_legs) {
            if (x.slot.id == slotId) {
                l = &x;
            }
        }
        if (!l) {
            self->_done();
            return;
        }
        if (r.status != 200) {
            l->state = PlanState::Failed;
            l->detail = SwarmGroup::refusalText(SwarmGroup::Read::Plan, r.netOk, r.status, r.error);
            self->_done();
            return;
        }
        // The same envelope as the library: {id, name, owner_id, plan}.
        QJsonObject plan = r.body.value(QStringLiteral("plan")).toObject();
        if (plan.isEmpty() && r.body.contains(QStringLiteral("fileType"))) {
            plan = r.body;
        }
        const SwarmPlan::PlanInfo info = SwarmPlan::readPlan(plan);
        if (plan.isEmpty() || !info.ok) {
            l->state = PlanState::Failed;
            l->detail = plan.isEmpty() ? tr("The leg's mission came back without a plan in it.") : info.error;
        } else {
            l->state = PlanState::Ready;
            l->detail.clear();
            l->plan = plan;
        }
        self->_done();
    });
}

const SwarmGroupPull::Leg *SwarmGroupPull::_leg(int slotId) const
{
    for (const Leg &l : _legs) {
        if (l.slot.id == slotId) {
            return &l;
        }
    }
    return nullptr;
}

QString SwarmGroupPull::_planName(const Leg &leg) const
{
    return leg.slot.missionName.isEmpty() ? leg.slot.label
                                          : tr("%1: %2").arg(leg.slot.label, leg.slot.missionName);
}

QVariantMap SwarmGroupPull::group() const
{
    QVariantMap out;
    if (!_group.ok) {
        return out;
    }
    out[QStringLiteral("id")] = _group.id;
    out[QStringLiteral("name")] = _group.name;
    out[QStringLiteral("jobTitle")] = _group.jobTitle;
    out[QStringLiteral("notes")] = _group.notes;
    out[QStringLiteral("authorization")] = SwarmGroup::authorizationLines(_group.authorization);
    out[QStringLiteral("authorizationNote")] = _authorizationNote;
    out[QStringLiteral("pilots")] = _group.pilots;
    out[QStringLiteral("facts")] = _group.facts;
    out[QStringLiteral("note")] = _group.note;
    out[QStringLiteral("info")] = tr("Shown as information from RotorLab. GC does not check these numbers "
                                     "and holds nothing on them.");
    QVariantList legs;
    for (const Leg &l : _legs) {
        QVariantMap m;
        m[QStringLiteral("slotId")] = l.slot.id;
        m[QStringLiteral("position")] = l.slot.position;
        m[QStringLiteral("label")] = l.slot.label;
        m[QStringLiteral("legState")] = l.slot.legState;
        m[QStringLiteral("stateText")] = SwarmGroup::legStateText(l.slot);
        m[QStringLiteral("missionName")] = l.slot.missionName;
        m[QStringLiteral("waypoints")] = l.slot.waypoints;
        m[QStringLiteral("aircraftText")] = SwarmGroup::plannedAircraftText(l.slot);
        m[QStringLiteral("sortieText")] = SwarmGroup::sortieText(l.slot);
        m[QStringLiteral("sortieId")] = l.slot.sortieId;
        m[QStringLiteral("ready")] = l.state == PlanState::Ready;
        QString planStatus;
        switch (l.state) {
        case PlanState::None:
            planStatus = l.detail;
            break;
        case PlanState::Pulling:
            planStatus = tr("Pulling the plan");
            break;
        case PlanState::Ready:
            planStatus = l.slot.waypoints >= 0
                ? tr("Plan pulled: %1, %n waypoint(s)", nullptr, l.slot.waypoints).arg(l.slot.missionName)
                : tr("Plan pulled: %1").arg(l.slot.missionName);
            break;
        case PlanState::Failed:
            planStatus = tr("Plan not pulled: %1").arg(l.detail);
            break;
        }
        m[QStringLiteral("planStatus")] = planStatus;
        QString assignedTo;
        if (_planning) {
            const int sysid = _planning->rowWithLeg(legKey(_group.id, l.slot.id));
            if (sysid > 0) {
                assignedTo = _planning->legRowName(sysid);
                if (l.state == PlanState::Ready && !_planning->rowHoldsPlan(sysid, l.plan,
                                                                          l.slot.sortieId > 0 ? QString::number(l.slot.sortieId) : QString())) {
                    assignedTo = tr("%1 (an earlier pull of this leg)").arg(assignedTo);
                }
            }
        }
        m[QStringLiteral("assignedTo")] = assignedTo;
        legs << m;
    }
    out[QStringLiteral("legs")] = legs;
    return out;
}

QString SwarmGroupPull::assignLeg(int sysid, int slotId)
{
    const Leg *leg = _leg(slotId);
    if (!_group.ok || !leg) {
        return tr("That leg is not in the pulled group.");
    }
    if (leg->state != PlanState::Ready) {
        return tr("Leg %1 has no pulled plan.").arg(leg->slot.label);
    }
    if (!_planning) {
        return tr("Plan assignments are not available.");
    }
    const QString error = _planning->assignPlan(
        sysid, leg->plan, _planName(*leg), QStringLiteral("group"),
        leg->slot.sortieId > 0 ? QString::number(leg->slot.sortieId) : QString(),
        leg->slot.label, legKey(_group.id, leg->slot.id));
    emit changed();
    return error;
}

QList<SwarmPlan::Leg> SwarmGroupPull::legs() const
{
    QList<SwarmPlan::Leg> out;
    for (const Leg &l : _legs) {
        if (l.state != PlanState::Ready) {
            continue;
        }
        SwarmPlan::Leg leg;
        leg.slotLabel = l.slot.label;
        leg.planName = _planName(l);
        leg.plan = l.plan;
        leg.sortieId = l.slot.sortieId > 0 ? QString::number(l.slot.sortieId) : QString();
        out << leg;
    }
    return out;
}
