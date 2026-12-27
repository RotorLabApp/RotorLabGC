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
#include "MAVLinkProtocol.h"
#include "MissionManager.h"
#include "FirmwarePlugin.h"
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

/// What a planned start's DO_SET_MISSION_CURRENT is waiting on. Kept by id,
/// not allocated per request: the handler is given only the id, so nothing
/// is left to free when an answer never comes, and a late answer for an
/// entry already removed finds nothing.
struct FirstItemRequest {
    QPointer<SwarmControl> control;
    int                    token = 0;
    int                    sysid = 0;
};

QHash<quintptr, FirstItemRequest> &firstItemRequests()
{
    static QHash<quintptr, FirstItemRequest> requests;
    return requests;
}

quintptr nextFirstItemRequestId()
{
    static quintptr next = 1;
    return next++;
}

void firstItemAck(void *data, int /*compId*/, const mavlink_command_ack_t &ack, Vehicle::MavCmdResultFailureCode_t failureCode)
{
    const quintptr id = reinterpret_cast<quintptr>(data);
    const FirstItemRequest request = firstItemRequests().take(id);
    if (request.control) {
        request.control->firstItemAnswered(request.token, request.sysid, int(ack.result), int(failureCode));
    }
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
    return _finishPrepare(plan, scoped);
}

QVariantMap SwarmControl::prepareTargets(Swarm::Verb verb, const QList<Vehicle *> &vehicles, const QStringList &excluded,
                                         bool secondForGroup, const Recheck &recheck, bool plannedStart,
                                         const QHash<int, QString> &targetLines)
{
    // Only vehicles still connected, each once.
    QList<Vehicle *> scoped;
    const QList<Vehicle *> connected = _connectedVehicles();
    QStringList left = excluded;
    for (Vehicle *v : vehicles) {
        if (!v || scoped.contains(v)) {
            continue;
        }
        if (!connected.contains(v)) {
            left << tr("%1 (%2)").arg(vehicleName(v->id()), tr("disconnected"));
            continue;
        }
        scoped << v;
    }
    Plan plan;
    plan.token = _nextToken++;
    plan.verb = verb;
    plan.scope = Swarm::Scope::Selected;
    plan.createdMs = nowMs();
    plan.excluded = left;
    plan.recheck = recheck;
    plan.plannedStart = plannedStart && verb == Swarm::Verb::StartMission;
    plan.targetLines = targetLines;
    QVariantMap out = _finishPrepare(plan, scoped);
    if (out.value(QStringLiteral("ok")).toBool() && secondForGroup && !out.value(QStringLiteral("needsSecond")).toBool()
        && out.value(QStringLiteral("count")).toInt() >= 2) {
        auto it = _plans.find(out.value(QStringLiteral("token")).toInt());
        if (it != _plans.end()) {
            it->needsSecond = true;
            out[QStringLiteral("needsSecond")] = true;
            out[QStringLiteral("message")] = _planMessage(*it, false);
        }
    }
    return out;
}

QString SwarmControl::inAirRefusal(Vehicle *v, const QString &name)
{
    // A planned start sets the first item: never for an aircraft already
    // flying its plan or another (G117 round 3). No resume-in-flight path.
    if (v && (v->flying() || (v->armed() && !v->flightMode().isEmpty() && v->flightMode() == v->missionFlightMode()))) {
        return name.isEmpty() ? tr("in the air; resume it from the Fly view")
                              : tr("%1 is in the air; resume it from the Fly view").arg(name);
    }
    return QString();
}

QString SwarmControl::highLatencyRefusal(Vehicle *v, const QString &name)
{
    const SharedLinkInterfacePtr link = (v && v->vehicleLinkManager()) ? v->vehicleLinkManager()->primaryLink().lock()
                                                                        : SharedLinkInterfacePtr();
    if (link && link->linkConfiguration() && link->linkConfiguration()->isHighLatency()) {
        return name.isEmpty() ? tr("on a high latency link; start it from the Fly view")
                              : tr("%1 is on a high latency link; start it from the Fly view").arg(name);
    }
    return QString();
}

QString SwarmControl::_notApplicableFor(const Plan &plan, Vehicle *v)
{
    if (plan.plannedStart) {
        // QGC's start arms an aircraft on the ground, so a planned start
        // applies armed or not, but never in the air or on a high latency link.
        const QString air = inAirRefusal(v, QString());
        return air.isEmpty() ? highLatencyRefusal(v, QString()) : air;
    }
    return _notApplicable(plan.verb, v);
}

QVariantMap SwarmControl::_finishPrepare(Plan &plan, const QList<Vehicle *> &scoped)
{
    QVariantMap out;
    out[QStringLiteral("ok")] = false;
    const Swarm::Verb verb = plan.verb;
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
            why = _notApplicableFor(plan, v);
        }
        if (why.isEmpty() && _isStale(v)) {
            why = tr("link lost");
        }
        if (why.isEmpty() && plan.recheck) {
            why = plan.recheck(v->id(), v);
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
    for (const Target &t : plan.targets) {
        const QString line = plan.targetLines.value(t.sysid);
        if (!line.isEmpty()) {
            lines << line;
        }
    }
    if (plan.plannedStart) {
        lines << tr("Each plan starts from its first item.");
        lines << tr("Another Swarm command cancels starts still waiting for their first item.");
        // QGC's start arms an aircraft on the ground: say so by name.
        for (const Target &t : plan.targets) {
            if (t.vehicle && !t.vehicle->armed()) {
                lines << tr("Arms %1 if it is on the ground.").arg(t.name);
            }
        }
    }
    if (plan.verb == Swarm::Verb::Arm || plan.plannedStart) {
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
    // A confirm that reaches here from inside QGC's start (a slider accepted
    // by its animation, not a user-input event) is refused, and the
    // confirmation stays open: the start could otherwise undo it (re-arm after
    // a Disarm, mission mode again after a Hold).
    if (_startRunning > 0) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("reason")] = tr("A start is still running; confirm again.");
        return out;
    }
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
    if (_startRunning > 0) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("reason")] = tr("A start is still running; confirm again.");
        return out;
    }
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
    // Answers still due for an earlier command are no longer shown, except
    // starts still setting their first item: they end, named as cancelled.
    const QList<Pending> cancelled = _cancelWaitingStarts(Swarm::verbTitle(plan.verb));
    _pending.clear();
    _startPlans.clear();
    // Kept with their own token, so a later request for the same aircraft
    // never matches one of them.
    _pending << cancelled;
    if (plan.plannedStart) {
        _startPlans.insert(plan.token, plan);
    }
    // A newer command for each target: a start still running sees it.
    for (const Target &t : plan.targets) {
        _sysidGen[t.sysid] = _sysidGen.value(t.sysid) + 1;
        _lastToken[t.sysid] = plan.token;
    }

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
        QString why = _notApplicableFor(plan, current);
        // G117: the caller's own rule, straight before the send.
        if (why.isEmpty() && plan.recheck) {
            why = plan.recheck(t.sysid, current);
        }
        if (!why.isEmpty()) {
            p.outcome = Swarm::Outcome::NotSent;
            p.detail = why;
            _pending << p;
            continue;
        }

        p.vehicle = current;
        p.outcome = Swarm::Outcome::Waiting;
        if (plan.plannedStart) {
            // Step 1 of a planned start: the first item. The start itself
            // goes only once the aircraft reports it (_startAfterFirstItem).
            p.settingItem = true;
            p.firstSeq = (current->firmwarePlugin() && current->firmwarePlugin()->sendHomePositionToVehicle()) ? 1 : 0;
            p.confirmMs = nowMs();
            p.armedAtConfirm = current->armed();
            p.modeAtConfirm = current->flightMode();
            _pending << p;
            _setFirstItem(plan.token, t.sysid, current);
            ++sent;
            continue;
        }
        // A planned start on a disarmed aircraft is not there yet, whatever its mode.
        const bool alreadyThere = _inTargetState(plan.verb, current)
                                  && (!plan.plannedStart || current->armed());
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
            if (current->firmwarePlugin()->modeWaitRunning(current)) {
                r = { false, tr("a takeoff or start was already waiting on this aircraft") };
                break;
            }
            ++_startRunning;
            current->startMission();
            --_startRunning;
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

SwarmControl::Pending *SwarmControl::_pendingFor(int token, int sysid)
{
    for (Pending &p : _pending) {
        if (p.token == token && p.sysid == sysid && !p.cancelled) {
            return &p;
        }
    }
    return nullptr;
}

void SwarmControl::_stopFirstItemWatch(Pending &p)
{
    if (p.currentWatch) {
        disconnect(p.currentWatch);
    }
    p.currentWatch = QMetaObject::Connection();
    if (p.requestId != 0) {
        // A late answer to this request now finds nothing.
        firstItemRequests().remove(p.requestId);
        p.requestId = 0;
    }
}

void SwarmControl::_endSettingItem(Pending &p, Swarm::Outcome outcome, const QString &detail)
{
    _stopFirstItemWatch(p);
    p.settingItem = false;
    p.outcome = outcome;
    p.detail = detail;
    _publishResults();
}

QString SwarmControl::_startCheck(Pending &p)
{
    // The same checks before the fallback message and before the start (MUST-A).
    const auto planIt = _startPlans.constFind(p.token);
    Vehicle *const current = MultiVehicleManager::instance()->getVehicleById(p.sysid);
    if (planIt == _startPlans.constEnd()) {
        return tr("this confirmation is no longer open");
    }
    if (!p.vehicle || current != p.vehicle.data()) {
        return tr("disconnected before the start was sent");
    }
    if (MultiVehicleManager::instance()->sysidDuplicate(p.sysid)) {
        return SysidLinkGuard::holdReason(p.sysid);
    }
    if (_isStale(current)) {
        return tr("link lost");
    }
    const QString air = inAirRefusal(current, vehicleName(p.sysid));
    if (!air.isEmpty()) {
        return air;
    }
    const QString slow = highLatencyRefusal(current, vehicleName(p.sysid));
    if (!slow.isEmpty()) {
        return slow;
    }
    // Bounded, and nothing changed on the aircraft since the confirmation.
    if ((nowMs() - p.confirmMs) > kStartTotalCapMs) {
        return tr("took too long to set the first item");
    }
    if (current->armed() != p.armedAtConfirm || current->flightMode() != p.modeAtConfirm) {
        return tr("flight mode or armed state changed since the confirmation");
    }
    if (planIt->recheck) {
        return planIt->recheck(p.sysid, current);
    }
    return QString();
}

void SwarmControl::_setFirstItem(int token, int sysid, Vehicle *vehicle)
{
    Pending *const p = _pendingFor(token, sysid);
    if (!p) {
        return;
    }
    const SharedLinkInterfacePtr link = vehicle->vehicleLinkManager() ? vehicle->vehicleLinkManager()->primaryLink().lock()
                                                                      : SharedLinkInterfacePtr();
    if (!link) {
        _endSettingItem(*p, Swarm::Outcome::NotSent, tr("could not set the first item: no link"));
        return;
    }
    // Only a MISSION_CURRENT from this aircraft, after this request, with the
    // first item counts; not a value GC kept from before.
    const int firstSeq = p->firstSeq;
    const int compId = vehicle->defaultComponentId();
    p->firstItemSeen = false;
    p->currentWatch = connect(vehicle, &Vehicle::mavlinkMessageReceived, this,
                              [this, token, sysid, compId, firstSeq](const mavlink_message_t &message) {
        // The autopilot's own MISSION_CURRENT only; the latest one decides.
        if (message.sysid != sysid || message.compid != compId || message.msgid != MAVLINK_MSG_ID_MISSION_CURRENT) {
            return;
        }
        mavlink_mission_current_t current;
        mavlink_msg_mission_current_decode(&message, &current);
        if (Pending *const q = _pendingFor(token, sysid)) {
            q->firstItemSeen = int(current.seq) == firstSeq;
        }
    });
    noteCommanded(sysid);
    const quintptr id = nextFirstItemRequestId();
    FirstItemRequest request;
    request.control = this;
    request.token = token;
    request.sysid = sysid;
    firstItemRequests().insert(id, request);
    p->requestId = id;
    const Vehicle::MavCmdAckHandlerInfo_t handler { &firstItemAck, reinterpret_cast<void *>(id), nullptr, nullptr };
    qCDebug(SwarmControlLog) << "planned start: first item" << firstSeq << "for sysid" << sysid;
    vehicle->sendMavCommandWithHandler(&handler, vehicle->defaultComponentId(), MAV_CMD_DO_SET_MISSION_CURRENT,
                                       float(firstSeq));
}

void SwarmControl::firstItemAnswered(int token, int sysid, int result, int failureCode)
{
    Pending *const p = _pendingFor(token, sysid);
    // A late answer, after the entry ended or was replaced, is not read.
    if (!p || !p->settingItem || p->outcome != Swarm::Outcome::Waiting) {
        return;
    }
    p->requestId = 0;       // answered: the registry entry is gone
    if (failureCode == Vehicle::MavCmdResultFailureNoResponseToCommand) {
        _endSettingItem(*p, Swarm::Outcome::NotSent, tr("could not set the first item: no answer"));
        return;
    }
    if (failureCode == Vehicle::MavCmdResultFailureDuplicateCommand) {
        _endSettingItem(*p, Swarm::Outcome::NotSent, tr("could not set the first item: a request was already waiting"));
        return;
    }
    if (result == MAV_RESULT_ACCEPTED) {
        _waitFirstItem(token, sysid);
        return;
    }
    if (result == MAV_RESULT_UNSUPPORTED) {
        // Older autopilots (PX4 before 1.14) take the MISSION_SET_CURRENT
        // message instead. This answer can come seconds after the request:
        // every check again before anything more is sent (MUST-A).
        const QString why = _startCheck(*p);
        if (!why.isEmpty()) {
            _endSettingItem(*p, Swarm::Outcome::NotSent, why);
            return;
        }
        Vehicle *const v = p->vehicle.data();
        const SharedLinkInterfacePtr link = v->vehicleLinkManager() ? v->vehicleLinkManager()->primaryLink().lock()
                                                                    : SharedLinkInterfacePtr();
        if (!link) {
            _endSettingItem(*p, Swarm::Outcome::NotSent, tr("could not set the first item: no link"));
            return;
        }
        mavlink_message_t msg;
        (void) mavlink_msg_mission_set_current_pack_chan(
            static_cast<uint8_t>(MAVLinkProtocol::instance()->getSystemId()),
            static_cast<uint8_t>(MAVLinkProtocol::getComponentId()),
            link->mavlinkChannel(), &msg,
            static_cast<uint8_t>(v->id()), static_cast<uint8_t>(v->defaultComponentId()),
            static_cast<uint16_t>(p->firstSeq));
        (void) v->sendMessageOnLinkThreadSafe(link.get(), msg);
        _waitFirstItem(token, sysid);
        return;
    }
    _endSettingItem(*p, Swarm::Outcome::NotSent, tr("could not set the first item: refused (result %1)").arg(result));
}

void SwarmControl::_waitFirstItem(int token, int sysid)
{
    // Wait, a bounded time, for the aircraft to report the first item.
    QElapsedTimer *const elapsed = new QElapsedTimer;
    elapsed->start();
    QTimer *const poll = new QTimer(this);
    poll->setInterval(100);
    (void) connect(poll, &QTimer::timeout, this, [this, poll, elapsed, token, sysid]() {
        Pending *const p = _pendingFor(token, sysid);
        bool done = !p || !p->settingItem || p->outcome != Swarm::Outcome::Waiting || !p->vehicle;
        if (!done && p->firstItemSeen) {
            done = true;
            // Deferred: QGC's start waits for answers while it processes events.
            QTimer::singleShot(0, this, [this, token, sysid]() { _startAfterFirstItem(token, sysid); });
        } else if (!done && elapsed->elapsed() > kFirstItemWaitMs) {
            done = true;
            _endSettingItem(*p, Swarm::Outcome::NotSent,
                            tr("could not set the first item: the aircraft did not report it within %1 s")
                                .arg(kFirstItemWaitMs / 1000));
        }
        if (done) {
            poll->stop();
            poll->deleteLater();
            delete elapsed;
        }
    });
    poll->start();
}

void SwarmControl::_startAfterFirstItem(int token, int sysid)
{
    Pending *p = _pendingFor(token, sysid);
    if (!p || !p->settingItem || p->outcome != Swarm::Outcome::Waiting) {
        return;
    }
    // Every check again, straight before the start.
    const QString why = _startCheck(*p);
    if (!why.isEmpty()) {
        _endSettingItem(*p, Swarm::Outcome::NotSent, why);
        return;
    }
    Vehicle *const current = p->vehicle.data();
    // Step 2: the start.
    _stopFirstItemWatch(*p);
    p->settingItem = false;
    p->sentMs = nowMs();
    noteCommanded(sysid);
    const int genBefore = _sysidGen.value(sysid);
    const QPointer<Vehicle> target(current);
    qCDebug(SwarmControlLog) << "planned start: first item set, starting sysid" << sysid;
    if (current->firmwarePlugin()->modeWaitRunning(current)) {
        _endSettingItem(*p, Swarm::Outcome::NotSent, tr("a takeoff or start was already waiting on this aircraft"));
        return;
    }
    ++_startRunning;
    current->startMission();
    --_startRunning;
    p = nullptr;        // the list may have changed while the start waited for answers
    // A newer command for this aircraft ran while the start was running:
    // its result says so. It is not sent again here: a send from here would
    // skip the target checks every command goes through. QGC's start waits
    // for answers excluding user input, but timers, network events and a
    // slider accepted by its animation can still run in between; confirm()
    // refuses while _startRunning is set, so no Swarm command is sent then.
    if (target && _sysidGen.value(sysid) != genBefore) {
        if (Pending *const q = _pendingFor(_lastToken.value(sysid), sysid)) {
            const QString note = tr("a start was still running for this aircraft when this was sent");
            q->detail = q->detail.isEmpty() ? note : tr("%1; %2").arg(q->detail, note);
        }
        qCInfo(SwarmControlLog) << "sysid" << sysid << "newer command while its start was running";
    }
    _publishResults();
}

void SwarmControl::_setOutcome(int sysid, Swarm::Outcome outcome, const QString &detail, int mavCmd, bool fromAck)
{
    bool changed = false;
    for (Pending &p : _pending) {
        if (p.sysid != sysid || p.settingItem) {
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
        if (p.token != _resultsToken && !p.cancelled) {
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
    // A start still setting its first item ends and stays shown.
    const QList<Pending> cancelled = _cancelWaitingStarts(tr("closing the results"));
    _pending.clear();
    _startPlans.clear();
    if (!cancelled.isEmpty()) {
        _pending = cancelled;
        _publishResults();
        return;
    }
    _resultsToken = 0;
    _results.clear();
    emit resultsChanged();
}

QList<SwarmControl::Pending> SwarmControl::_cancelWaitingStarts(const QString &by)
{
    QList<Pending> out;
    for (Pending &p : _pending) {
        if (p.settingItem && p.outcome == Swarm::Outcome::Waiting) {
            _stopFirstItemWatch(p);
            p.settingItem = false;
            p.cancelled = true;
            p.outcome = Swarm::Outcome::NotSent;
            p.detail = tr("start cancelled by %1").arg(by);
            out << p;
        }
    }
    return out;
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
            if (p.sysid == sysid && !p.settingItem
                && (p.outcome == Swarm::Outcome::Waiting || p.outcome == Swarm::Outcome::Refused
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
            if (p.sysid == sysid && !p.settingItem && p.outcome == Swarm::Outcome::Waiting && _inTargetState(p.verb, vv)) {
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
            const bool beforeStart = p.settingItem;
            _stopFirstItemWatch(p);
            p.settingItem = false;
            // A planned start still setting its first item never sent the start.
            p.outcome = beforeStart ? Swarm::Outcome::NotSent : Swarm::Outcome::NoAnswer;
            p.detail = beforeStart ? tr("disconnected before the start was sent") : tr("disconnected");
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
        // A planned start setting its first item has its own bounded wait,
        // and never outlives the whole cap.
        if (p.settingItem && p.outcome == Swarm::Outcome::Waiting && (now - p.confirmMs) > kStartTotalCapMs) {
            _stopFirstItemWatch(p);
            p.settingItem = false;
            p.outcome = Swarm::Outcome::NotSent;
            p.detail = tr("took too long to set the first item");
            changed = true;
            continue;
        }
        if (!p.settingItem && p.outcome == Swarm::Outcome::Waiting && (now - p.sentMs) > kResultTimeoutMs) {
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
