/****************************************************************************
 *
 * RotorLab GC (G116): swarm control on QGC's own multi-vehicle model.
 *
 ****************************************************************************/

#include "SwarmControl.h"

#include <cmath>

#include <QtCore/QApplicationStatic>
#include <QtCore/QDateTime>

#include "AppSettings.h"
#include "AudioOutput.h"
#include "LinkConfiguration.h"
#include "LinkInterface.h"
#include "Fact.h"
#include "FactGroup.h"
#include "MultiVehicleManager.h"
#include "ParameterManager.h"
#include "QGCLoggingCategory.h"
#include "QmlObjectListModel.h"
#include "SettingsManager.h"
#include "Vehicle.h"
#include "SysidLinkGuard.h"
#include "VehicleLinkManager.h"
#include "fleet/GuidedDispatch.h"
#include "tak/TakManager.h"

QGC_LOGGING_CATEGORY(SwarmControlLog, "gcs.custom.swarm")

Q_APPLICATION_STATIC(SwarmControl, _swarmControlInstance);

namespace {

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

double factValue(FactGroup *group, const char *name, double fallback)
{
    if (!group) {
        return fallback;
    }
    if (Fact *f = group->getFact(QLatin1String(name))) {
        return f->rawValue().toDouble();
    }
    return fallback;
}

/// Commands the swarm path waits for answers on, per verb.
bool commandMatches(Swarm::Verb verb, int cmd)
{
    switch (verb) {
    case Swarm::Verb::Rtl:
        return cmd == MAV_CMD_DO_SET_MODE || cmd == MAV_CMD_NAV_RETURN_TO_LAUNCH;
    case Swarm::Verb::Land:
        return cmd == MAV_CMD_DO_SET_MODE || cmd == MAV_CMD_NAV_LAND;
    case Swarm::Verb::Hold:
        return cmd == MAV_CMD_DO_SET_MODE || cmd == MAV_CMD_DO_REPOSITION || cmd == MAV_CMD_DO_PAUSE_CONTINUE;
    case Swarm::Verb::Arm:
    case Swarm::Verb::Disarm:
        return cmd == MAV_CMD_COMPONENT_ARM_DISARM;
    case Swarm::Verb::StartMission:
        return cmd == MAV_CMD_MISSION_START || cmd == MAV_CMD_DO_SET_MODE;
    }
    return false;
}

} // namespace

SwarmControl::SwarmControl(QObject *parent)
    : QObject(parent)
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    (void) connect(mvm, &MultiVehicleManager::vehicleAdded, this, &SwarmControl::_vehicleAdded);
    (void) connect(mvm, &MultiVehicleManager::vehicleRemoved, this, &SwarmControl::_vehicleRemoved);
    (void) connect(mvm, &MultiVehicleManager::sysidDuplicateChanged, this, &SwarmControl::_sysidDuplicateChanged);
    (void) connect(mvm, &MultiVehicleManager::activeVehicleReplaced, this, &SwarmControl::_activeVehicleReplaced);
    (void) connect(mvm, &MultiVehicleManager::manualControlHeldChanged, this, &SwarmControl::manualControlHeldChanged);
    _heightAboveHome = [](Vehicle *v) {
        return v ? factValue(v->vehicleFactGroup(), "altitudeRelative", std::nan("")) : std::nan("");
    };
    for (Vehicle *v : _connectedVehicles()) {
        _vehicleAdded(v);
    }
    _lastCount = int(_connectedVehicles().size());

    _ticker.setInterval(1000);
    (void) connect(&_ticker, &QTimer::timeout, this, &SwarmControl::_tick);
    _ticker.start();
}

SwarmControl::~SwarmControl()
{
    for (Watch &w : _watches) {
        for (const QMetaObject::Connection &c : w.connections) {
            disconnect(c);
        }
    }
}

SwarmControl *SwarmControl::instance()
{
    return _swarmControlInstance();
}

// ---------------------------------------------------------------- helpers

QList<Vehicle *> SwarmControl::_connectedVehicles()
{
    QList<Vehicle *> out;
    QmlObjectListModel *const list = MultiVehicleManager::instance()->vehicles();
    for (int i = 0; list && i < list->count(); ++i) {
        if (Vehicle *v = qobject_cast<Vehicle *>(list->get(i))) {
            out << v;
        }
    }
    return out;
}

Vehicle *SwarmControl::_activeVehicle()
{
    return MultiVehicleManager::instance()->activeVehicle();
}

bool SwarmControl::stripVisible() const
{
    return Swarm::stripVisible(int(_connectedVehicles().size()));
}

bool SwarmControl::_multiVehicle() const
{
    return _connectedVehicles().size() >= 2;
}

bool SwarmControl::_isStale(Vehicle *vehicle) const
{
    if (!vehicle) {
        return true;
    }
    if (vehicle->vehicleLinkManager() && vehicle->vehicleLinkManager()->communicationLost()) {
        return true;
    }
    // HIGH_LATENCY2 comes far less often than the clock allows: on a high
    // latency link only QGC's own comm-lost state counts.
    const SharedLinkInterfacePtr primary = vehicle->vehicleLinkManager()
        ? vehicle->vehicleLinkManager()->primaryLink().lock() : SharedLinkInterfacePtr();
    if (primary && primary->linkConfiguration() && primary->linkConfiguration()->isHighLatency()) {
        return false;
    }
    const auto it = _watches.constFind(vehicle->id());
    if (it == _watches.constEnd() || it->vehicle != vehicle || !it->lastMessage.isValid()) {
        return true;
    }
    return it->lastMessage.elapsed() > Swarm::kStaleLinkMs;
}

// ---------------------------------------------------------------- names

QString SwarmControl::nameFor(int sysid)
{
    // The station's TAK manager holds the registry and the prefix; asking it
    // keeps the strip, the confirmations, the alerts, TAK and Fleet on one name.
    if (TakManager *tak = TakManager::instance()) {
        return tak->vehicleName(sysid);
    }
    Swarm::NameSources s;
    s.sysid = sysid;
    s.assetName = Swarm::lookupAssetName(sysid);
    return Swarm::resolveName(s);
}

QString SwarmControl::vehicleName(int sysid) const
{
    const auto it = _names.constFind(sysid);
    return it != _names.constEnd() ? it.value() : nameFor(sysid);
}

QString SwarmControl::vehicleNameNote(int sysid) const
{
    if (TakManager *tak = TakManager::instance()) {
        return tak->vehicleNameNote(sysid);
    }
    return QString();
}

void SwarmControl::_refreshNames()
{
    for (Vehicle *v : _connectedVehicles()) {
        _names.insert(v->id(), nameFor(v->id()));
    }
}

// ---------------------------------------------------------------- strip

QString SwarmControl::linkAgeText(int sysid) const
{
    const auto it = _watches.constFind(sysid);
    if (it == _watches.constEnd() || !it->vehicle) {
        return QString();
    }
    const bool lost = it->vehicle->vehicleLinkManager() && it->vehicle->vehicleLinkManager()->communicationLost();
    const qint64 age = it->lastMessage.isValid() ? it->lastMessage.elapsed() : 0;
    return Swarm::linkAgeText(age, lost);
}

bool SwarmControl::linkStale(int sysid) const
{
    const auto it = _watches.constFind(sysid);
    return it == _watches.constEnd() || _isStale(it->vehicle);
}

QString SwarmControl::batteryText(QObject *object) const
{
    Vehicle *const v = qobject_cast<Vehicle *>(object);
    QmlObjectListModel *const batteries = v ? v->batteries() : nullptr;
    if (batteries && batteries->count() > 0) {
        const double pct = factValue(qobject_cast<FactGroup *>(batteries->get(0)), "percentRemaining", std::nan(""));
        if (std::isfinite(pct) && pct > 0.0 && pct <= 100.0) {
            return tr("Battery %1%").arg(qRound(pct));
        }
    }
    return tr("Battery not reported");
}

// ---------------------------------------------------------------- applicability

QString SwarmControl::_notApplicable(Swarm::Verb verb, Vehicle *v)
{
    switch (verb) {
    case Swarm::Verb::Hold:
        if (!v->pauseVehicleSupported()) {
            return tr("hold not supported");
        }
        return v->armed() ? QString() : tr("not armed");
    case Swarm::Verb::Rtl:
    case Swarm::Verb::Land:
    case Swarm::Verb::StartMission:
        return v->armed() ? QString() : tr("not armed");
    case Swarm::Verb::Arm:
        return v->armed() ? tr("already armed") : QString();
    case Swarm::Verb::Disarm:
        if (!v->armed()) {
            return tr("not armed");
        }
        return v->flying() ? tr("flying") : QString();
    }
    return tr("not supported");
}

bool SwarmControl::_inTargetState(Swarm::Verb verb, Vehicle *v)
{
    if (!v) {
        return false;
    }
    const QString mode = v->flightMode();
    switch (verb) {
    case Swarm::Verb::Rtl:
        return !mode.isEmpty() && (mode == v->rtlFlightMode() || mode == v->smartRTLFlightMode());
    case Swarm::Verb::Land:
        return !mode.isEmpty() && mode == v->landFlightMode();
    case Swarm::Verb::Hold:
        return !mode.isEmpty() && mode == v->pauseFlightMode();
    case Swarm::Verb::StartMission:
        return !mode.isEmpty() && mode == v->missionFlightMode();
    case Swarm::Verb::Arm:
        return v->armed();
    case Swarm::Verb::Disarm:
        return !v->armed();
    }
    return false;
}

bool SwarmControl::_verbUsesCommand(Swarm::Verb verb, int mavCmd)
{
    return commandMatches(verb, mavCmd);
}

// ---------------------------------------------------------------- failsafes

QList<Swarm::FailsafeReading> SwarmControl::_failsafeReadings(Vehicle *v) const
{
    QList<Swarm::FailsafeReading> out;
    if (!v) {
        return out;
    }
    ParameterManager *const pm = v->parameterManager();
    for (const Swarm::FailsafeParam &fp : Swarm::failsafeParams(v->px4Firmware(), v->apmFirmware())) {
        Swarm::FailsafeReading r;
        r.what = fp.what;
        for (const QString &name : fp.candidates) {
            if (pm && pm->parameterExists(ParameterManager::defaultComponentId, name)) {
                if (Fact *f = pm->getParameter(ParameterManager::defaultComponentId, name)) {
                    r.param = name;
                    r.value = f->enumOrValueString();
                    break;
                }
            }
        }
        out << r;
    }
    return out;
}

QString SwarmControl::failsafeText(QObject *object) const
{
    Vehicle *const v = qobject_cast<Vehicle *>(object);
    if (!v) {
        return QString();
    }
    return Swarm::failsafeLine(vehicleName(v->id()), _failsafeReadings(v))
           + QLatin1Char('\n') + tr("GC shows these and changes no failsafe.");
}

// ---------------------------------------------------------------- single target

QString SwarmControl::singleTargetLine(QObject *object, const QString &title) const
{
    Vehicle *const v = qobject_cast<Vehicle *>(object);
    if (!v) {
        return Swarm::targetLine(title, {}, 0, 0);
    }
    int others = 0;
    int othersFlying = 0;
    for (Vehicle *o : _connectedVehicles()) {
        if (o != v) {
            ++others;
            if (o->flying()) {
                ++othersFlying;
            }
        }
    }
    return Swarm::targetLine(title, { vehicleName(v->id()) }, others, othersFlying);
}

QString SwarmControl::singleTargetRefusal(QObject *object, const QString &verbName) const
{
    Vehicle *const v = qobject_cast<Vehicle *>(object);
    if (!v) {
        return tr("No aircraft. Command not sent.");
    }
    // Pointer identity: the very Vehicle the confirmation named, not a new
    // aircraft that came in under the same system ID.
    if (MultiVehicleManager::instance()->getVehicleById(v->id()) != v) {
        return tr("%1 is no longer connected. Command not sent.").arg(vehicleName(v->id()));
    }
    // Two aircraft on this system ID: held whatever else is connected (M1),
    // except RTL, LAND and HOLD, which go to both (R1).
    if (MultiVehicleManager::instance()->sysidDuplicate(v->id())) {
        Swarm::Verb verb = Swarm::Verb::Arm;
        if (!Swarm::verbFromName(verbName, verb) || !Swarm::isRecoveryVerb(verb)) {
            return MultiVehicleManager::instance()->sysidDuplicateText(v->id());
        }
    }
    if (_multiVehicle() && _isStale(v)) {
        return tr("%1 link lost. Command not sent.").arg(vehicleName(v->id()));
    }
    return QString();
}

QStringList SwarmControl::_linksOf(int sysid) const
{
    // Names only; the links themselves stay with MultiVehicleManager.
    QStringList names;
    Vehicle *const v = MultiVehicleManager::instance()->getVehicleById(sysid);
    if (v && v->vehicleLinkManager()) {
        names = v->vehicleLinkManager()->linkNames();
    }
    return names;
}

QStringList SwarmControl::_sendRecoveryEveryLink(int sysid, Swarm::Verb verb)
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Swarm::noteGcCommand(sysid, nowMs());
    // Plain MAVLink commands every autopilot reads the same way, since the two
    // aircraft may not share a firmware or its mode numbers.
    switch (verb) {
    case Swarm::Verb::Rtl:
        return mvm->sendCommandOnEveryLink(sysid, MAV_CMD_NAV_RETURN_TO_LAUNCH, 0, 0, 0, 0, 0, 0, 0);
    case Swarm::Verb::Land:
        // Land where it is: no position.
        return mvm->sendCommandOnEveryLink(sysid, MAV_CMD_NAV_LAND, 0, 0, 0, NAN, NAN, NAN, NAN);
    case Swarm::Verb::Hold: {
        // PX4 holds on a DO_REPOSITION with no position; ArduPilot pauses on DO_PAUSE_CONTINUE.
        const QStringList links = mvm->sendCommandOnEveryLink(sysid, MAV_CMD_DO_REPOSITION, -1.0f,
                                                              float(MAV_DO_REPOSITION_FLAGS_CHANGE_MODE),
                                                              0, NAN, NAN, NAN, NAN);
        (void) mvm->sendCommandOnEveryLink(sysid, MAV_CMD_DO_PAUSE_CONTINUE, 0, 0, 0, 0, 0, 0, 0);
        return links;
    }
    default:
        break;
    }
    return {};
}

QString SwarmControl::sendRecoveryOnEveryLink(QObject *object, const QString &verbName)
{
    Vehicle *const v = qobject_cast<Vehicle *>(object);
    Swarm::Verb verb = Swarm::Verb::Arm;
    if (!v || !Swarm::verbFromName(verbName, verb) || !Swarm::isRecoveryVerb(verb)
        || !MultiVehicleManager::instance()->sysidDuplicate(v->id())) {
        return QString();
    }
    const QStringList links = _sendRecoveryEveryLink(v->id(), verb);
    if (links.isEmpty()) {
        return tr("%1: no link to system ID %2 is open. Not sent.").arg(Swarm::verbTitle(verb)).arg(v->id());
    }
    return tr("%1 was sent to every aircraft on system ID %2 (links %3). Answers are not shown per aircraft.")
        .arg(Swarm::verbTitle(verb)).arg(v->id()).arg(links.join(QStringLiteral(", ")));
}

QString SwarmControl::everyLinkNote(QObject *object, const QString &verbName) const
{
    Vehicle *const v = qobject_cast<Vehicle *>(object);
    Swarm::Verb verb = Swarm::Verb::Arm;
    if (!v || !Swarm::verbFromName(verbName, verb) || !Swarm::isRecoveryVerb(verb)
        || !MultiVehicleManager::instance()->sysidDuplicate(v->id())) {
        return QString();
    }
    return Swarm::everyLinkLine(Swarm::verbTitle(verb), v->id(), _linksOf(v->id()));
}

void SwarmControl::noteCommanded(int sysid)
{
    Swarm::noteGcCommand(sysid, nowMs());
}

qint64 SwarmControl::_lastGcCommandMs(Vehicle *v) const
{
    if (!v) {
        return 0;
    }
    return qMax(Swarm::lastGcCommandMs(v->id()), v->lastFlightModeRequestMs());
}

// ---------------------------------------------------------------- group commands

QVariantMap SwarmControl::prepare(const QString &verbName, const QString &scopeName)
{
    QVariantMap out;
    out[QStringLiteral("ok")] = false;
    Swarm::Verb verb = Swarm::Verb::Rtl;
    Swarm::Scope scope = Swarm::Scope::Active;
    if (!Swarm::verbFromName(verbName, verb) || !Swarm::scopeFromName(scopeName, scope)) {
        out[QStringLiteral("reason")] = tr("Unknown command.");
        return out;
    }

    QList<Vehicle *> scoped;
    switch (scope) {
    case Swarm::Scope::Active:
        if (Vehicle *v = _activeVehicle()) {
            scoped << v;
        }
        break;
    case Swarm::Scope::Selected: {
        QmlObjectListModel *const sel = MultiVehicleManager::instance()->selectedVehicles();
        const QList<Vehicle *> connected = _connectedVehicles();
        for (int i = 0; sel && i < sel->count(); ++i) {
            Vehicle *v = qobject_cast<Vehicle *>(sel->get(i));
            // Only a selected vehicle that is still connected.
            if (v && connected.contains(v) && !scoped.contains(v)) {
                scoped << v;
            }
        }
        break;
    }
    case Swarm::Scope::All:
        scoped = _connectedVehicles();
        break;
    }

    Plan plan;
    plan.token = _nextToken++;
    plan.verb = verb;
    plan.scope = scope;
    plan.createdMs = nowMs();
    for (Vehicle *v : scoped) {
        const QString name = vehicleName(v->id());
        QString why;
        const bool duplicated = MultiVehicleManager::instance()->sysidDuplicate(v->id());
        if (duplicated && !Swarm::isRecoveryVerb(verb)) {
            why = SysidLinkGuard::holdReason(v->id());
        }
        // On a shared system ID the merged telemetry says little about either
        // aircraft: RTL, LAND and HOLD go to both whatever it says (R1).
        if (why.isEmpty() && !duplicated) {
            why = _notApplicable(verb, v);
        }
        if (why.isEmpty() && _isStale(v)) {
            why = tr("link lost");
        }
        if (!why.isEmpty()) {
            plan.excluded << tr("%1 (%2)").arg(name, why);
            continue;
        }
        Target t;
        t.sysid = v->id();
        t.name = name;
        t.vehicle = v;
        plan.targets << t;
    }

    const QString title = Swarm::verbTitle(verb);
    out[QStringLiteral("title")] = title;
    if (plan.targets.isEmpty()) {
        out[QStringLiteral("reason")] = plan.excluded.isEmpty()
            ? tr("%1: no aircraft to command.").arg(title)
            : tr("%1: no aircraft to command. Not included: %2.").arg(title, plan.excluded.join(QStringLiteral(", ")));
        return out;
    }
    plan.needsSecond = Swarm::needsSecondConfirmation(verb, int(plan.targets.size()));

    QStringList names;
    for (const Target &t : plan.targets) {
        names << t.name;
    }
    out[QStringLiteral("ok")]          = true;
    out[QStringLiteral("token")]       = plan.token;
    out[QStringLiteral("names")]       = names;
    out[QStringLiteral("count")]       = int(plan.targets.size());
    out[QStringLiteral("needsSecond")] = plan.needsSecond;
    out[QStringLiteral("message")]     = _planMessage(plan, false);
    _plans.insert(plan.token, plan);
    return out;
}

QString SwarmControl::_planMessage(const Plan &plan, bool second) const
{
    QStringList names;
    QList<Vehicle *> targetVehicles;
    for (const Target &t : plan.targets) {
        names << t.name;
        targetVehicles << t.vehicle.data();
    }
    int others = 0;
    int othersFlying = 0;
    for (Vehicle *o : _connectedVehicles()) {
        if (!targetVehicles.contains(o)) {
            ++others;
            if (o->flying()) {
                ++othersFlying;
            }
        }
    }
    QStringList lines;
    const QString title = Swarm::verbTitle(plan.verb);
    if (second) {
        lines << tr("Second confirmation.");
    }
    lines << Swarm::targetLine(title, names, others, othersFlying);
    if (!plan.excluded.isEmpty()) {
        lines << tr("Not included: %1.").arg(plan.excluded.join(QStringLiteral(", ")));
    }
    if (Swarm::isRecoveryVerb(plan.verb)) {
        for (const Target &t : plan.targets) {
            if (MultiVehicleManager::instance()->sysidDuplicate(t.sysid)) {
                lines << Swarm::everyLinkLine(title, t.sysid, _linksOf(t.sysid));
            }
        }
    }
    if (plan.verb == Swarm::Verb::Arm) {
        for (const Target &t : plan.targets) {
            lines << Swarm::failsafeLine(t.name, _failsafeReadings(t.vehicle.data()));
        }
        lines << tr("GC shows these and changes no failsafe.");
    }
    if (plan.needsSecond && !second) {
        lines << tr("A second confirmation follows.");
    }
    return lines.join(QLatin1Char('\n'));
}

SwarmControl::Plan *SwarmControl::_livePlan(int token, QString &reason)
{
    auto it = _plans.find(token);
    if (it == _plans.end()) {
        reason = tr("This confirmation is no longer open. Nothing was sent.");
        return nullptr;
    }
    const qint64 life = (it->scope == Swarm::Scope::All) ? kAllPlanLifeMs : kPlanLifeMs;
    if ((nowMs() - it->createdMs) > life) {
        _plans.erase(it);
        reason = tr("This confirmation is too old. Nothing was sent. Choose the command again.");
        return nullptr;
    }
    return &it.value();
}

QVariantMap SwarmControl::confirm(int token)
{
    QVariantMap out;
    QString reason;
    Plan *plan = _livePlan(token, reason);
    if (!plan) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("reason")] = reason;
        return out;
    }
    if (plan->needsSecond) {
        if (!plan->consent.confirmFirst()) {
            out[QStringLiteral("ok")] = false;
            out[QStringLiteral("reason")] = tr("This confirmation was already used. Nothing was sent.");
            return out;
        }
        out[QStringLiteral("ok")] = true;
        out[QStringLiteral("needsSecond")] = true;
        out[QStringLiteral("token")] = token;
        out[QStringLiteral("title")] = tr("%1, second confirmation").arg(Swarm::verbTitle(plan->verb));
        out[QStringLiteral("message")] = _planMessage(*plan, true);
        return out;
    }
    const Plan copy = *plan;
    _plans.remove(token);
    return _execute(copy);
}

QVariantMap SwarmControl::confirmSecond(int token)
{
    QVariantMap out;
    QString reason;
    Plan *plan = _livePlan(token, reason);
    if (!plan) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("reason")] = reason;
        return out;
    }
    if (!plan->needsSecond || !plan->consent.confirmSecond()) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("reason")] = tr("The first confirmation is missing. Nothing was sent.");
        return out;
    }
    const Plan copy = *plan;
    _plans.remove(token);
    return _execute(copy);
}

void SwarmControl::cancel(int token)
{
    _plans.remove(token);
}

QVariantMap SwarmControl::_execute(Plan plan)
{
    // Results for this command replace the last ones on screen.
    _resultsToken = plan.token;
    _resultsTitle = Swarm::verbTitle(plan.verb);
    QStringList names;
    for (const Target &t : plan.targets) {
        names << t.name;
    }
    _resultsLine = Swarm::targetLine(_resultsTitle, names, 0, 0);
    // Answers still due for an earlier command are no longer shown.
    _pending.clear();

    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    int sent = 0;
    // The plan's targets, and nothing else.
    for (const Target &t : plan.targets) {
        Pending p;
        p.token = plan.token;
        p.sysid = t.sysid;
        p.verb = plan.verb;
        p.sentMs = nowMs();

        Vehicle *const current = mvm->getVehicleById(t.sysid);
        if (!t.vehicle || current != t.vehicle.data()) {
            p.outcome = Swarm::Outcome::NotSent;
            p.detail = tr("disconnected since the confirmation");
            _pending << p;
            continue;
        }
        if (MultiVehicleManager::instance()->sysidDuplicate(t.sysid)) {
            if (Swarm::isRecoveryVerb(plan.verb) && !_isStale(current)) {
                const QStringList links = _sendRecoveryEveryLink(t.sysid, plan.verb);
                p.outcome = links.isEmpty() ? Swarm::Outcome::NotSent : Swarm::Outcome::SentEveryLink;
                p.detail = links.isEmpty()
                    ? tr("no open link to system ID %1").arg(t.sysid)
                    : tr("system ID %1 is shared by two aircraft; sent on links %2, answers not shown per aircraft")
                          .arg(t.sysid).arg(links.join(QStringLiteral(", ")));
                sent += links.isEmpty() ? 0 : 1;
            } else {
                p.outcome = Swarm::Outcome::NotSent;
                p.detail = _isStale(current) ? tr("link lost") : SysidLinkGuard::holdReason(t.sysid);
            }
            _pending << p;
            continue;
        }
        if (_isStale(current)) {
            p.outcome = Swarm::Outcome::NotSent;
            p.detail = tr("link lost");
            _pending << p;
            continue;
        }
        const QString why = _notApplicable(plan.verb, current);
        if (!why.isEmpty()) {
            p.outcome = Swarm::Outcome::NotSent;
            p.detail = why;
            _pending << p;
            continue;
        }

        p.vehicle = current;
        p.outcome = Swarm::Outcome::Waiting;
        const bool alreadyThere = _inTargetState(plan.verb, current);
        // Listed before it is sent: QGC's PX4 mode change waits for the answer
        // while it processes events, and an answer must find its entry.
        _pending << p;
        const int index = int(_pending.size()) - 1;
        noteCommanded(t.sysid);
        const QPointer<Vehicle> target(current);
        Guided::Result r;
        switch (plan.verb) {
        case Swarm::Verb::Rtl:
            r = Guided::dispatch(current, Guided::Verb::Rtl, NAN, NAN, Guided::Alt::none(), NAN);
            break;
        case Swarm::Verb::Land:
            r = Guided::dispatch(current, Guided::Verb::Land, NAN, NAN, Guided::Alt::none(), NAN);
            break;
        case Swarm::Verb::Hold:
            r = Guided::dispatch(current, Guided::Verb::Hold, NAN, NAN, Guided::Alt::none(), NAN);
            break;
        case Swarm::Verb::Arm:
            r = Guided::dispatch(current, Guided::Verb::Arm, NAN, NAN, Guided::Alt::none(), NAN);
            break;
        case Swarm::Verb::Disarm:
            r = Guided::dispatch(current, Guided::Verb::Disarm, NAN, NAN, Guided::Alt::none(), NAN);
            break;
        case Swarm::Verb::StartMission:
            current->startMission();
            r = { true, QString() };
            break;
        }
        // The list may have been emptied while the send processed events.
        if (index < _pending.size() && _pending[index].token == plan.token && _pending[index].sysid == t.sysid) {
            Pending &q = _pending[index];
            if (!r.ok) {
                q.outcome = Swarm::Outcome::NotSent;
                q.detail = r.detail;
            } else {
                ++sent;
                if (alreadyThere && q.outcome == Swarm::Outcome::Waiting) {
                    q.outcome = Swarm::Outcome::AlreadyThere;
                }
            }
        } else if (r.ok) {
            ++sent;
        }
        if (!target) {
            qCDebug(SwarmControlLog) << "target went away while sending" << t.sysid;
        }
        qCDebug(SwarmControlLog) << "sent" << _resultsTitle << "to" << t.name << "sysid" << t.sysid << r.detail;
    }
    _publishResults();

    QVariantMap out;
    out[QStringLiteral("ok")] = true;
    out[QStringLiteral("sent")] = sent;
    out[QStringLiteral("count")] = int(plan.targets.size());
    return out;
}

void SwarmControl::_setOutcome(int sysid, Swarm::Outcome outcome, const QString &detail, int mavCmd, bool fromAck)
{
    bool changed = false;
    for (Pending &p : _pending) {
        if (p.sysid != sysid) {
            continue;
        }
        // Reaching the target state is the strongest answer: it corrects a
        // refusal or a missing answer from a retried mode change.
        const bool correctable = !fromAck && outcome == Swarm::Outcome::Accepted
                                 && (p.outcome == Swarm::Outcome::Refused || p.outcome == Swarm::Outcome::NoAnswer);
        if (p.outcome != Swarm::Outcome::Waiting && !correctable) {
            continue;
        }
        if (fromAck && !_verbUsesCommand(p.verb, mavCmd)) {
            continue;
        }
        if (outcome == Swarm::Outcome::Waiting) {
            continue;
        }
        p.outcome = outcome;
        p.detail = detail;
        changed = true;
    }
    if (changed) {
        _publishResults();
    }
}

void SwarmControl::_publishResults()
{
    QVariantList rows;
    for (const Pending &p : _pending) {
        if (p.token != _resultsToken) {
            continue;
        }
        QVariantMap row;
        row[QStringLiteral("sysid")]  = p.sysid;
        row[QStringLiteral("name")]   = vehicleName(p.sysid);
        row[QStringLiteral("word")]   = Swarm::outcomeWord(p.outcome);
        row[QStringLiteral("detail")] = p.detail;
        row[QStringLiteral("final")]  = p.outcome != Swarm::Outcome::Waiting;
        row[QStringLiteral("outcome")] = int(p.outcome);
        const QString text = p.detail.isEmpty()
            ? tr("%1: %2").arg(vehicleName(p.sysid), Swarm::outcomeWord(p.outcome))
            : tr("%1: %2, %3").arg(vehicleName(p.sysid), Swarm::outcomeWord(p.outcome), p.detail);
        row[QStringLiteral("text")]   = text;
        rows << row;
    }
    QVariantMap results;
    if (!rows.isEmpty()) {
        results[QStringLiteral("title")] = _resultsTitle;
        results[QStringLiteral("line")]  = _resultsLine;
        results[QStringLiteral("rows")]  = rows;
    }
    _results = results;
    emit resultsChanged();
}

void SwarmControl::dismissResults()
{
    _resultsToken = 0;
    _pending.clear();
    _results.clear();
    emit resultsChanged();
}

// ---------------------------------------------------------------- watching

void SwarmControl::_vehicleAdded(Vehicle *v)
{
    if (!v) {
        return;
    }
    const int sysid = v->id();
    Watch w;
    w.vehicle = v;
    w.lastMessage.start();
    w.armed = v->armed();
    w.flying = v->flying();
    w.lastFlyingMs = w.flying ? nowMs() : 0;
    w.mode = v->flightMode();

    w.connections << connect(v, &Vehicle::mavlinkMessageReceived, this, [this, sysid](const mavlink_message_t &message) {
        // Only the aircraft's own messages; never a ground radio's RADIO_STATUS.
        if (message.sysid != sysid || message.msgid == MAVLINK_MSG_ID_RADIO_STATUS) {
            return;
        }
        auto it = _watches.find(sysid);
        if (it != _watches.end()) {
            it->lastMessage.restart();
        }
    });
    w.connections << connect(v->vehicleLinkManager(), &VehicleLinkManager::communicationLostChanged, this,
                             [this, sysid](bool lost) {
        _raise(sysid, lost ? Swarm::AlertKind::LinkLost : Swarm::AlertKind::LinkRegained);
    });
    w.connections << connect(v, &Vehicle::mavCommandResult, this,
                             [this](int vehicleId, int, int command, int ackResult, int failureCode) {
        if (failureCode == Vehicle::MavCmdResultFailureDuplicateCommand) {
            return;     // the same command is still waiting for its answer
        }
        const bool noResponse = failureCode == Vehicle::MavCmdResultFailureNoResponseToCommand;
        const Swarm::Outcome o = Swarm::outcomeForAck(ackResult, noResponse);
        QString detail;
        if (o == Swarm::Outcome::Refused) {
            detail = tr("result %1").arg(ackResult);
        }
        _setOutcome(vehicleId, o, detail, command, true);
    });
    w.connections << connect(v, &Vehicle::flightModeChanged, this, [this, sysid](const QString &mode) {
        auto it = _watches.find(sysid);
        if (it == _watches.end() || !it->vehicle) {
            return;
        }
        Vehicle *const vv = it->vehicle;
        const QString before = it->mode;
        it->mode = mode;
        for (const Pending &p : _pending) {
            if (p.sysid == sysid && (p.outcome == Swarm::Outcome::Waiting || p.outcome == Swarm::Outcome::Refused
                                     || p.outcome == Swarm::Outcome::NoAnswer)
                && _inTargetState(p.verb, vv)) {
                _setOutcome(sysid, Swarm::Outcome::Accepted, QString(), 0, false);
                break;
            }
        }
        if (!before.isEmpty() && before != mode && vv->armed()
            && Swarm::modeChangeWasOwn(_lastGcCommandMs(vv), nowMs())) {
            _raise(sysid, Swarm::AlertKind::ModeChangedOnItsOwn, mode);
        }
    });
    w.connections << connect(v, &Vehicle::armedChanged, this, [this, sysid](bool armed) {
        auto it = _watches.find(sysid);
        if (it == _watches.end() || !it->vehicle) {
            return;
        }
        Vehicle *const vv = it->vehicle;
        // The state just before this disarm (M5). ArduPilot clears flying in
        // the same heartbeat, before the armed state, so "flying" includes
        // having been flying within the last moments.
        const bool flyingBefore = it->flying || (it->lastFlyingMs > 0 && (nowMs() - it->lastFlyingMs) <= Swarm::kFlyingRecentMs);
        it->armed = armed;
        for (const Pending &p : _pending) {
            if (p.sysid == sysid && p.outcome == Swarm::Outcome::Waiting && _inTargetState(p.verb, vv)) {
                _setOutcome(sysid, Swarm::Outcome::Accepted, QString(), 0, false);
                break;
            }
        }
        if (!armed && Swarm::disarmedInFlight(flyingBefore, _heightAboveHome(vv))) {
            it->disarmedInFlightMs = nowMs();
            _raise(sysid, Swarm::AlertKind::DisarmedInFlight);
        }
    });
    w.connections << connect(v, &Vehicle::flyingChanged, this, [this, sysid](bool flying) {
        auto it = _watches.find(sysid);
        if (it == _watches.end() || !it->vehicle) {
            return;
        }
        Vehicle *const vv = it->vehicle;
        const bool was = it->flying;
        it->flying = flying;
        if (was && !flying) {
            it->lastFlyingMs = nowMs();
        }
        if (was && !flying && vv != _activeVehicle()) {
            // Held a moment: on ArduPilot a disarm in flight also clears flying
            // first, and then it is not a landing (M5).
            const QPointer<Vehicle> guard(vv);
            QTimer::singleShot(kLandedHoldMs, this, [this, sysid, guard]() {
                auto w = _watches.find(sysid);
                if (!guard || w == _watches.end() || w->vehicle.data() != guard.data() || guard->flying()) {
                    return;
                }
                if (w->disarmedInFlightMs > 0 && (nowMs() - w->disarmedInFlightMs) <= kLandedHoldMs * 2) {
                    return;
                }
                _raise(sysid, Swarm::AlertKind::Landed);
            });
        }
    });
    w.connections << connect(v, &Vehicle::landingChanged, this, [this, sysid](bool landing) {
        auto it = _watches.find(sysid);
        if (it == _watches.end() || !it->vehicle) {
            return;
        }
        if (landing && it->vehicle.data() != _activeVehicle()) {
            _raise(sysid, Swarm::AlertKind::Landing);
        }
    });

    _watches.insert(sysid, w);
    _names.insert(sysid, nameFor(sysid));
    _lastCount = int(_connectedVehicles().size());
    emit vehicleCountChanged();
}

void SwarmControl::_vehicleRemoved(Vehicle *v)
{
    if (!v) {
        return;
    }
    const int sysid = v->id();
    auto it = _watches.find(sysid);
    if (it != _watches.end() && it->vehicle == v) {
        for (const QMetaObject::Connection &c : it->connections) {
            disconnect(c);
        }
        const bool wasArmed = it->armed;
        _watches.erase(it);
        if (wasArmed && _lastCount >= 2) {
            _raise(sysid, Swarm::AlertKind::LinkLost, QString(), true);
        }
    }
    // A command waiting on it will get no answer now.
    bool changed = false;
    for (Pending &p : _pending) {
        if (p.sysid == sysid && p.outcome == Swarm::Outcome::Waiting) {
            p.outcome = Swarm::Outcome::NoAnswer;
            p.detail = tr("disconnected");
            changed = true;
        }
    }
    // Any open confirmation that names it can no longer reach it; _execute
    // refuses it by pointer, and the plan keeps its other targets.
    if (changed) {
        _publishResults();
    }
    _lastCount = int(_connectedVehicles().size());
    emit vehicleCountChanged();
}

void SwarmControl::_tick()
{
    ++_clock;
    emit clockChanged();

    _refreshNames();

    const qint64 now = nowMs();
    bool changed = false;
    for (Pending &p : _pending) {
        if (p.outcome == Swarm::Outcome::Waiting && (now - p.sentMs) > kResultTimeoutMs) {
            p.outcome = Swarm::Outcome::NoAnswer;
            changed = true;
        }
    }
    if (changed) {
        _publishResults();
    }

    for (auto it = _plans.begin(); it != _plans.end(); ) {
        if ((now - it->createdMs) > kPlanLifeMs) {
            it = _plans.erase(it);
        } else {
            ++it;
        }
    }

    for (Watch &w : _watches) {
        _checkBattery(w);
    }
    _lastCount = int(_connectedVehicles().size());
}

void SwarmControl::_checkBattery(Watch &w)
{
    Vehicle *const v = w.vehicle;
    QmlObjectListModel *const batteries = v ? v->batteries() : nullptr;
    if (!batteries || batteries->count() == 0) {
        return;
    }
    FactGroup *const group = qobject_cast<FactGroup *>(batteries->get(0));
    const int chargeState = int(factValue(group, "chargeState", 0));
    const double pct = factValue(group, "percentRemaining", std::nan(""));
    double lowPct = 0;
    if (SettingsManager *sm = SettingsManager::instance()) {
        if (AppSettings *app = sm->appSettings()) {
            lowPct = app->batteryPercentRemainingAnnounce()->rawValue().toDouble();
        }
    }
    const int level = Swarm::batteryLevel(chargeState, pct, lowPct);
    if (level > w.batteryLevel) {
        const QString detail = (std::isfinite(pct) && pct > 0.0) ? tr("%1%").arg(qRound(pct)) : QString();
        _raise(v->id(), level >= 2 ? Swarm::AlertKind::BatteryCritical : Swarm::AlertKind::BatteryLow, detail);
    }
    w.batteryLevel = level;
}

// ---------------------------------------------------------------- alerts

bool SwarmControl::manualControlHeld() const
{
    return MultiVehicleManager::instance()->manualControlHeld();
}

void SwarmControl::confirmActiveVehicle()
{
    MultiVehicleManager::instance()->confirmActiveVehicle();
    for (int i = _alerts.size() - 1; i >= 0; --i) {
        if (_alerts.at(i).toMap().value(QStringLiteral("kind")).toInt() == int(Swarm::AlertKind::ActiveReplaced)) {
            _alerts.removeAt(i);
        }
    }
    emit alertsChanged();
}

void SwarmControl::_sysidDuplicateChanged(int sysid, bool duplicate, const QString &text)
{
    // Shown with any number of aircraft: a duplicate is one Vehicle in QGC.
    _raise(sysid, duplicate ? Swarm::AlertKind::DuplicateSysid : Swarm::AlertKind::DuplicateCleared, text, true);
}

void SwarmControl::_activeVehicleReplaced(int removedSysid, Vehicle *newActive)
{
    if (!newActive) {
        return;
    }
    _raise(newActive->id(), Swarm::AlertKind::ActiveReplaced, vehicleName(removedSysid), true);
}

void SwarmControl::_raise(int sysid, Swarm::AlertKind kind, const QString &detail, bool evenIfSingle)
{
    // A single-vehicle Fly view is unchanged: QGC's own messages cover it.
    if (!evenIfSingle && !_multiVehicle()) {
        return;
    }
    const QString text = Swarm::alertText(kind, vehicleName(sysid), detail);
    if (!_alerts.isEmpty() && _alerts.last().toMap().value(QStringLiteral("text")).toString() == text) {
        return;
    }
    QVariantMap row;
    row[QStringLiteral("id")]    = _nextAlertId++;
    row[QStringLiteral("sysid")] = sysid;
    row[QStringLiteral("kind")]  = int(kind);
    row[QStringLiteral("text")]  = text;
    row[QStringLiteral("confirmActive")] = kind == Swarm::AlertKind::ActiveReplaced;
    _alerts << row;
    // Oldest first, but never the active-vehicle banner while joystick output
    // is held: it carries a way to release the hold (R3).
    for (int i = 0; _alerts.size() > kMaxAlerts && i < _alerts.size(); ) {
        if (_protectedAlert(_alerts.at(i))) {
            ++i;
        } else {
            _alerts.removeAt(i);
        }
    }
    emit alertsChanged();
    emit alertRaised(sysid, int(kind), text);
    qCInfo(SwarmControlLog) << "alert:" << text;
    // The banner comes with a sound. It never changes the active vehicle.
    AudioOutput::instance()->say(text.toLower());
}

bool SwarmControl::_protectedAlert(const QVariant &row) const
{
    return manualControlHeld()
           && row.toMap().value(QStringLiteral("kind")).toInt() == int(Swarm::AlertKind::ActiveReplaced);
}

void SwarmControl::dismissAlert(int id)
{
    for (int i = 0; i < _alerts.size(); ++i) {
        if (_alerts.at(i).toMap().value(QStringLiteral("id")).toInt() == id) {
            if (_protectedAlert(_alerts.at(i))) {
                return;     // only Confirm, or picking an aircraft, ends it
            }
            _alerts.removeAt(i);
            emit alertsChanged();
            return;
        }
    }
}
