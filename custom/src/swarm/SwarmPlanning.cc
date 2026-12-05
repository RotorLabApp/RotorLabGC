/****************************************************************************
 *
 * RotorLab GC (G117): swarm planning, the local part.
 *
 ****************************************************************************/

#include "SwarmPlanning.h"

#include <algorithm>
#include <cmath>

#include <QtCore/QApplicationStatic>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QSettings>
#include <QtCore/QUrl>
#include <QtPositioning/QGeoCoordinate>

#include "AppSettings.h"
#include "Fact.h"
#include "FirmwarePlugin.h"
#include "GeoFenceManager.h"
#include "LinkConfiguration.h"
#include "LinkInterface.h"
#include "MissionItem.h"
#include "MissionManager.h"
#include "MultiVehicleManager.h"
#include "ParameterManager.h"
#include "PlanMasterController.h"
#include "QGCLoggingCategory.h"
#include "QGCMAVLink.h"
#include "QmlObjectListModel.h"
#include "RallyPointManager.h"
#include "SettingsManager.h"
#include "SwarmControl.h"
#include "SysidLinkGuard.h"
#include "Vehicle.h"
#include "VehicleLinkManager.h"
#include "VisualMissionItem.h"

QGC_LOGGING_CATEGORY(SwarmPlanningLog, "gcs.custom.swarm.planning")

Q_APPLICATION_STATIC(SwarmPlanning, _swarmPlanningInstance);

namespace {

constexpr const char *kSettingsGroup = "RotorLabSwarmPlanning";
constexpr const char *kHorizontalKey = "spacingHorizontalM";
constexpr const char *kVerticalKey   = "spacingVerticalM";

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

/// As MissionController::sendToVehiclePreCheck: an ArduPlane QuadPlane
/// reports a fixed wing type, and Q_ENABLE > 0 says it can fly a VTOL plan.
bool vtolCapable(Vehicle *v)
{
    if (!v) {
        return false;
    }
    if (v->vtol()) {
        return true;
    }
    if (v->apmFirmware() && QGCMAVLink::isFixedWing(v->vehicleType())) {
        static const QString qEnable = QStringLiteral("Q_ENABLE");
        ParameterManager *const pm = v->parameterManager();
        if (pm && pm->parameterExists(ParameterManager::defaultComponentId, qEnable)) {
            return pm->getParameter(ParameterManager::defaultComponentId, qEnable)->rawValue().toInt() > 0;
        }
    }
    return false;
}

SwarmPlan::Upload outcomeForPlanError(int code)
{
    switch (code) {
    case PlanManager::VehicleAckError:
        return SwarmPlan::Upload::Refused;
    case PlanManager::AckTimeoutError:
    case PlanManager::MaxRetryExceeded:
        return SwarmPlan::Upload::NoAnswer;
    default:
        return SwarmPlan::Upload::Failed;
    }
}

/// The app-wide offline editing settings a started PlanMasterController and a
/// plan load change: firmware and vehicle class, cruise and hover speed.
/// Saved when made, put back when it goes out of scope.
class OfflineSettingsGuard
{
public:
    OfflineSettingsGuard()
    {
        AppSettings *const app = SettingsManager::instance()->appSettings();
        _facts = { app->offlineEditingFirmwareClass(), app->offlineEditingVehicleClass(),
                   app->offlineEditingCruiseSpeed(), app->offlineEditingHoverSpeed() };
        for (Fact *f : _facts) {
            _values << f->rawValue();
        }
    }
    ~OfflineSettingsGuard()
    {
        for (int i = 0; i < _facts.size(); ++i) {
            if (_facts.at(i) && _facts.at(i)->rawValue() != _values.at(i)) {
                _facts.at(i)->setRawValue(_values.at(i));
            }
        }
    }
    OfflineSettingsGuard(const OfflineSettingsGuard &) = delete;
    OfflineSettingsGuard &operator=(const OfflineSettingsGuard &) = delete;
private:
    QList<Fact *>    _facts;
    QList<QVariant>  _values;
};

} // namespace

SwarmPlanning::SwarmPlanning(SwarmControl *control, QObject *parent)
    : QObject(parent)
    , _control(control ? control : SwarmControl::instance())
{
    _loadSettings();
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    (void) connect(mvm, &MultiVehicleManager::vehicleAdded, this, &SwarmPlanning::_vehicleAdded);
    (void) connect(mvm, &MultiVehicleManager::vehicleRemoved, this, &SwarmPlanning::_vehicleRemoved);
    (void) connect(mvm, &MultiVehicleManager::sysidDuplicateChanged, this, &SwarmPlanning::_evaluate);
    _ticker.setInterval(1000);
    (void) connect(&_ticker, &QTimer::timeout, this, &SwarmPlanning::_evaluate);
    _ticker.start();
}

SwarmPlanning::~SwarmPlanning()
{
    for (Assignment &a : _assignments) {
        for (const QMetaObject::Connection &c : a.uploadConnections) {
            disconnect(c);
        }
        for (const QMetaObject::Connection &c : a.watchConnections) {
            disconnect(c);
        }
    }
}

SwarmPlanning *SwarmPlanning::instance()
{
    return _swarmPlanningInstance();
}

// ---------------------------------------------------------------- helpers

QList<Vehicle *> SwarmPlanning::_connectedVehicles()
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

QString SwarmPlanning::_nameFor(int sysid) const
{
    return _control ? _control->vehicleName(sysid) : SwarmControl::nameFor(sysid);
}

QString SwarmPlanning::_rowName(const Assignment &a) const
{
    // The one name, as the confirmation shows it (G116), while connected.
    if (a.vehicle && MultiVehicleManager::instance()->getVehicleById(a.sysid) == a.vehicle.data()) {
        return _nameFor(a.sysid);
    }
    return a.name;
}

void SwarmPlanning::_bumpRow(Assignment &a)
{
    ++a.rowGen;
}

QString SwarmPlanning::_liveMark(const Assignment &a) const
{
    if (!a.vehicle) {
        return tr("%1 was removed since the plan was assigned").arg(a.name);
    }
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    // Pointer identity: the very Vehicle the plan was assigned to, not another
    // aircraft that came in under the same system ID.
    if (mvm->getVehicleById(a.sysid) != a.vehicle.data()) {
        return tr("%1 is no longer connected as the aircraft the plan was assigned to").arg(a.name);
    }
    if (mvm->sysidDuplicate(a.sysid)) {
        return SysidLinkGuard::holdReason(a.sysid);
    }
    if (_control && _control->linkStale(a.sysid)) {
        return tr("%1 link lost").arg(_rowName(a));
    }
    return QString();
}

QString SwarmPlanning::_uploadRefusal(const Assignment &a) const
{
    const QString name = _rowName(a);
    if (a.plan.isEmpty()) {
        return tr("No plan is assigned to %1.").arg(name);
    }
    if (!a.mark.isEmpty()) {
        return tr("%1. Assign the plan again before uploading.").arg(a.mark);
    }
    const QString live = _liveMark(a);
    if (!live.isEmpty()) {
        return tr("%1. Assign the plan again before uploading.").arg(live);
    }
    if (!a.info.ok) {
        return a.info.error;
    }
    Vehicle *const v = a.vehicle.data();
    const QString mismatch = SwarmPlan::typeMismatch(name, a.info.firmware, a.info.vehicleType,
                                                     v->firmwareType(), v->vehicleType(), vtolCapable(v));
    if (!mismatch.isEmpty()) {
        return mismatch;
    }
    if (a.attempt == SwarmPlan::Upload::Uploading) {
        return tr("An upload to %1 is in progress.").arg(name);
    }
    if (v->armed() && !v->flightMode().isEmpty() && v->flightMode() == v->missionFlightMode()) {
        return tr("%1 is flying a mission. Pause it before uploading a new plan.").arg(name);
    }
    const SharedLinkInterfacePtr link = v->vehicleLinkManager() ? v->vehicleLinkManager()->primaryLink().lock()
                                                                : SharedLinkInterfacePtr();
    if (!link) {
        return tr("%1 has no open link.").arg(name);
    }
    if (link->linkConfiguration() && link->linkConfiguration()->isHighLatency()) {
        return tr("Upload to %1 is not supported on a high latency link.").arg(name);
    }
    if (v->missionManager()->inProgress() || v->geoFenceManager()->inProgress() || v->rallyPointManager()->inProgress()) {
        return tr("A plan transfer with %1 is already in progress. Try again when it ends.").arg(name);
    }
    return QString();
}

QList<SwarmPlan::Item> SwarmPlanning::_itemsOf(Vehicle *v)
{
    QList<SwarmPlan::Item> out;
    if (!v) {
        return out;
    }
    const bool sendsHome = v->firmwarePlugin() && v->firmwarePlugin()->sendHomePositionToVehicle();
    const QList<MissionItem *> &items = v->missionManager()->missionItems();
    for (int k = 0; k < items.size(); ++k) {
        const MissionItem *mi = items.at(k);
        if (sendsHome && k == 0) {
            continue;       // the home position, not a place to fly
        }
        SwarmPlan::Item it;
        // The Plan view numbers the planned home 0; without home on the
        // vehicle, the vehicle's numbers are one lower.
        it.seq = sendsHome ? mi->sequenceNumber() : mi->sequenceNumber() + 1;
        it.command = int(mi->command());
        it.frame = int(mi->frame());
        it.lat = mi->param5();
        it.lon = mi->param6();
        it.alt = mi->param7();
        out << it;
    }
    return out;
}

QList<SwarmPlanning::RawItem> SwarmPlanning::_rawOf(Vehicle *v)
{
    QList<RawItem> out;
    if (!v) {
        return out;
    }
    for (const MissionItem *mi : v->missionManager()->missionItems()) {
        RawItem r;
        r.command = int(mi->command());
        r.frame = int(mi->frame());
        r.params[0] = mi->param1();
        r.params[1] = mi->param2();
        r.params[2] = mi->param3();
        r.params[3] = mi->param4();
        r.params[4] = mi->param5();
        r.params[5] = mi->param6();
        r.params[6] = mi->param7();
        r.autoContinue = mi->autoContinue();
        out << r;
    }
    return out;
}

QString SwarmPlanning::_aircraftMismatch(const Assignment &a) const
{
    // Both sides are GC's own in-memory items: compared exactly.
    const QList<RawItem> now = _rawOf(a.vehicle.data());
    const QList<RawItem> &sent = a.onAircraft.raw;
    bool same = now.size() == sent.size();
    for (int i = 0; same && i < now.size(); ++i) {
        const RawItem &x = now.at(i);
        const RawItem &y = sent.at(i);
        same = x.command == y.command && x.frame == y.frame && x.autoContinue == y.autoContinue;
        for (int k = 0; same && k < 7; ++k) {
            same = (x.params[k] == y.params[k]) || (std::isnan(x.params[k]) && std::isnan(y.params[k]));
        }
    }
    return same ? QString() : tr("the mission on %1 is not the one uploaded").arg(_rowName(a));
}

QString SwarmPlanning::_transferInProgress(const Assignment &a) const
{
    Vehicle *const v = a.vehicle.data();
    if (v && (v->missionManager()->inProgress() || v->geoFenceManager()->inProgress()
              || v->rallyPointManager()->inProgress())) {
        return tr("a plan transfer with %1 is in progress").arg(_rowName(a));
    }
    return QString();
}

QString SwarmPlanning::_startRefusal(const Assignment &a, bool gate) const
{
    if (a.plan.isEmpty()) {
        return tr("no plan assigned");
    }
    if (!a.mark.isEmpty()) {
        return tr("%1; assign again").arg(a.mark);
    }
    const QString live = _liveMark(a);
    if (!live.isEmpty()) {
        return tr("%1; assign again").arg(live);
    }
    if (a.attempt == SwarmPlan::Upload::Uploading) {
        return tr("an upload is in progress");
    }
    // Any plan write or read with the aircraft now, by anyone (M2-2).
    const QString transfer = _transferInProgress(a);
    if (!transfer.isEmpty()) {
        return transfer;
    }
    // A planned start sets the first item: never in the air (round 3).
    const QString air = SwarmControl::inAirRefusal(a.vehicle.data(), _rowName(a));
    if (!air.isEmpty()) {
        return air;
    }
    const QString slow = SwarmControl::highLatencyRefusal(a.vehicle.data(), _rowName(a));
    if (!slow.isEmpty()) {
        return slow;
    }
    if (!a.onAircraft.valid) {
        if (!a.changedNote.isEmpty()) {
            return a.changedNote;
        }
        return a.attempt == SwarmPlan::Upload::None ? tr("not uploaded")
                                                    : tr("upload %1").arg(SwarmPlan::uploadWord(a.attempt));
    }
    if (a.onAircraft.vehicle.data() != a.vehicle.data()) {
        return tr("not uploaded to this aircraft");
    }
    // The plan assigned is the plan that would fly (M2-3).
    if (a.onAircraft.plan != a.plan) {
        return tr("%1 holds \"%2\"; \"%3\" is assigned and not uploaded")
            .arg(_rowName(a), a.onAircraft.planName, a.planName);
    }
    const QString mismatch = _aircraftMismatch(a);
    if (!mismatch.isEmpty()) {
        return mismatch;
    }
    if (gate && !_gate.current()) {
        return tr("upload summary not read since the last change");
    }
    return QString();
}

void SwarmPlanning::_changed()
{
    _gate.changed();
    emit rowsChanged();
}

// ---------------------------------------------------------------- settings

void SwarmPlanning::_loadSettings()
{
    QSettings s;
    s.beginGroup(QLatin1String(kSettingsGroup));
    _limits.horizontalM = qBound(1.0, s.value(QLatin1String(kHorizontalKey), SwarmPlan::kDefaultHorizontalM).toDouble(), 1000.0);
    _limits.verticalM = qBound(1.0, s.value(QLatin1String(kVerticalKey), SwarmPlan::kDefaultVerticalM).toDouble(), 500.0);
}

void SwarmPlanning::setSpacingHorizontalM(double meters)
{
    if (!std::isfinite(meters)) {
        return;
    }
    meters = qBound(1.0, meters, 1000.0);
    if (meters == _limits.horizontalM) {
        return;
    }
    _limits.horizontalM = meters;
    QSettings s;
    s.beginGroup(QLatin1String(kSettingsGroup));
    s.setValue(QLatin1String(kHorizontalKey), meters);
    emit spacingChanged();
    // Every row's spacing check changed.
    for (Assignment &a : _assignments) {
        _bumpRow(a);
    }
    _recheckSpacing();
    _changed();
}

void SwarmPlanning::setSpacingVerticalM(double meters)
{
    if (!std::isfinite(meters)) {
        return;
    }
    meters = qBound(1.0, meters, 500.0);
    if (meters == _limits.verticalM) {
        return;
    }
    _limits.verticalM = meters;
    QSettings s;
    s.beginGroup(QLatin1String(kSettingsGroup));
    s.setValue(QLatin1String(kVerticalKey), meters);
    emit spacingChanged();
    for (Assignment &a : _assignments) {
        _bumpRow(a);
    }
    _recheckSpacing();
    _changed();
}

// ---------------------------------------------------------------- watching

void SwarmPlanning::_vehicleAdded(Vehicle *)
{
    _evaluate();
    emit rowsChanged();
}

void SwarmPlanning::_vehicleRemoved(Vehicle *vehicle)
{
    for (Assignment &a : _assignments) {
        if (a.vehicle.data() != vehicle) {
            continue;
        }
        if (a.attempt == SwarmPlan::Upload::Uploading) {
            a.attempt = SwarmPlan::Upload::NoAnswer;
            a.attemptDetail = tr("disconnected during the upload");
            _endUpload(a);
        }
        _clearOnAircraft(a, tr("%1 was removed").arg(a.name));
        if (a.mark.isEmpty()) {
            a.mark = tr("%1 was removed since the plan was assigned").arg(a.name);
        }
        _bumpRow(a);
        _gate.changed();
    }
    if (_libraryFor != 0 && _connectedVehicles().size() < 2) {
        _libraryFor = 0;
    }
    _recheckSpacing();
    emit rowsChanged();
}

void SwarmPlanning::_evaluate()
{
    bool changed = false;
    for (Assignment &a : _assignments) {
        if (a.vehicle && MultiVehicleManager::instance()->getVehicleById(a.sysid) == a.vehicle.data()) {
            a.name = _nameFor(a.sysid);         // kept for when it is gone
        }
        if (a.plan.isEmpty() || !a.mark.isEmpty()) {
            continue;
        }
        const QString live = _liveMark(a);
        if (!live.isEmpty()) {
            // Kept until the crew assigns again, even if the aircraft comes back.
            a.mark = live;
            _bumpRow(a);
            changed = true;
            qCInfo(SwarmPlanningLog) << "row held:" << a.sysid << live;
        }
    }
    if (_libraryFor != 0 && _connectedVehicles().size() < 2) {
        _libraryFor = 0;
        _libraryVehicle.clear();
    }
    // A name that resolved since the check: the warnings use the one name.
    QStringList names;
    QList<int> ids = _assignments.keys();
    std::sort(ids.begin(), ids.end());
    for (int sysid : ids) {
        names << _rowName(*_assignments.constFind(sysid));
    }
    if (changed || names != _spacingNames) {
        _recheckSpacing();
    }
    if (changed) {
        _changed();
    }
}

void SwarmPlanning::_watchAircraft(Assignment &a)
{
    _unwatchAircraft(a);
    Vehicle *const v = a.onAircraft.vehicle.data();
    if (!v || !a.onAircraft.valid) {
        return;
    }
    const int sysid = a.sysid;
    // Any plan transaction on the aircraft that is not this row's own upload
    // means what was uploaded may no longer be what it holds (M1).
    const auto changedBy = [this, sysid](const QString &what) {
        auto i = _assignments.find(sysid);
        if (i == _assignments.end() || !i->onAircraft.valid || i->attempt == SwarmPlan::Upload::Uploading) {
            return;
        }
        _aircraftChanged(sysid, what);
    };
    a.watchConnections << connect(v->missionManager(), &PlanManager::sendComplete, this,
                                  [changedBy, this](bool) { changedBy(tr("mission changed on the aircraft since upload")); });
    a.watchConnections << connect(v->missionManager(), &PlanManager::removeAllComplete, this,
                                  [changedBy, this](bool) { changedBy(tr("mission removed from the aircraft since upload")); });
    a.watchConnections << connect(v->missionManager(), &PlanManager::newMissionItemsAvailable, this,
                                  [changedBy, this](bool) { changedBy(tr("mission read again from the aircraft since upload")); });
    a.watchConnections << connect(v->geoFenceManager(), &GeoFenceManager::sendComplete, this,
                                  [changedBy, this](bool) { changedBy(tr("geofence changed on the aircraft since upload")); });
    a.watchConnections << connect(v->geoFenceManager(), &GeoFenceManager::removeAllComplete, this,
                                  [changedBy, this](bool) { changedBy(tr("geofence removed from the aircraft since upload")); });
    a.watchConnections << connect(v->rallyPointManager(), &RallyPointManager::sendComplete, this,
                                  [changedBy, this](bool) { changedBy(tr("rally points changed on the aircraft since upload")); });
    a.watchConnections << connect(v->rallyPointManager(), &RallyPointManager::removeAllComplete, this,
                                  [changedBy, this](bool) { changedBy(tr("rally points removed from the aircraft since upload")); });
    // A transfer starting is enough: what it writes is not known yet (M2-2).
    const auto started = [changedBy, this, sysid](bool inProgress) {
        if (inProgress) {
            changedBy(tr("a plan transfer with %1 started since upload").arg(_nameFor(sysid)));
        }
    };
    a.watchConnections << connect(v->missionManager(), &PlanManager::inProgressChanged, this, started);
    a.watchConnections << connect(v->geoFenceManager(), &GeoFenceManager::inProgressChanged, this, started);
    a.watchConnections << connect(v->rallyPointManager(), &RallyPointManager::inProgressChanged, this, started);
    // The plan ids the autopilot reports, where it does: a change made by
    // another ground station shows here and nowhere else.
    a.watchConnections << connect(v, &Vehicle::mavlinkMessageReceived, this,
                                  [this, sysid, changedBy](const mavlink_message_t &message) {
        if (message.sysid != sysid || message.msgid != MAVLINK_MSG_ID_MISSION_CURRENT) {
            return;
        }
        auto i = _assignments.find(sysid);
        if (i == _assignments.end() || !i->onAircraft.valid || i->attempt == SwarmPlan::Upload::Uploading) {
            return;
        }
        mavlink_mission_current_t current;
        mavlink_msg_mission_current_decode(&message, &current);
        const auto check = [](quint32 &kept, quint32 reported) {
            if (reported == 0) {
                return false;           // not reported: says nothing
            }
            if (kept == 0) {
                kept = reported;        // the first id after the upload
                return false;
            }
            return kept != reported;
        };
        if (check(i->onAircraft.missionId, current.mission_id)
            || check(i->onAircraft.fenceId, current.fence_id)
            || check(i->onAircraft.rallyId, current.rally_points_id)) {
            changedBy(tr("plan id on the aircraft changed since upload"));
        }
    });
}

void SwarmPlanning::_unwatchAircraft(Assignment &a)
{
    for (const QMetaObject::Connection &c : a.watchConnections) {
        disconnect(c);
    }
    a.watchConnections.clear();
}

void SwarmPlanning::_clearOnAircraft(Assignment &a, const QString &why)
{
    _unwatchAircraft(a);
    const bool had = a.onAircraft.valid;
    a.onAircraft = OnAircraft();
    if (had || a.changedNote.isEmpty()) {
        a.changedNote = why;
    }
}

void SwarmPlanning::_aircraftChanged(int sysid, const QString &why)
{
    auto i = _assignments.find(sysid);
    if (i == _assignments.end()) {
        return;
    }
    qCInfo(SwarmPlanningLog) << _rowName(*i) << why;
    _clearOnAircraft(*i, why);
    _bumpRow(*i);
    _recheckSpacing();
    _changed();
}

// ---------------------------------------------------------------- assign

QString SwarmPlanning::assignPlan(int sysid, const QJsonObject &plan, const QString &planName, const QString &source,
                                  const QString &sortieId, const QString &slotLabel, const QString &legKey)
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const v = mvm->getVehicleById(sysid);
    if (!v) {
        return tr("No aircraft on system ID %1 is connected. Not assigned.").arg(sysid);
    }
    const QString name = _nameFor(sysid);
    if (mvm->sysidDuplicate(sysid)) {
        return tr("%1 Not assigned.").arg(SysidLinkGuard::holdReason(sysid));
    }
    if (_control && _control->linkStale(sysid)) {
        return tr("%1 link lost. Not assigned.").arg(name);
    }
    const SwarmPlan::PlanInfo info = SwarmPlan::readPlan(plan);
    if (!info.ok) {
        return tr("%1 Not assigned.").arg(info.error);
    }
    {
        // One pulled leg, and one sortie, to one aircraft.
        const QString held = legHeldElsewhere(sysid, legKey, sortieId);
        if (!held.isEmpty()) {
            return held;
        }
    }
    Assignment a;
    auto it = _assignments.find(sysid);
    if (it != _assignments.end()) {
        if (it->attempt == SwarmPlan::Upload::Uploading) {
            return tr("An upload to %1 is in progress. Wait for it to end.").arg(_rowName(*it));
        }
        _endUpload(*it);
        a.rowGen = it->rowGen;
        // What this same aircraft holds from an earlier upload stays until a
        // new upload succeeds. Another aircraft object holds nothing of it.
        if (it->vehicle.data() == v && it->mark.isEmpty() && it->onAircraft.valid
            && it->onAircraft.vehicle.data() == v) {
            a.onAircraft = it->onAircraft;
            a.watchConnections = it->watchConnections;
            it->watchConnections.clear();
        } else {
            _unwatchAircraft(*it);
        }
    }
    a.sysid = sysid;
    a.vehicle = v;
    a.name = name;
    a.plan = plan;
    a.planName = planName.isEmpty() ? tr("Unnamed plan") : planName;
    a.source = source;
    a.sortieId = sortieId;
    a.slotLabel = slotLabel;
    a.legKey = legKey;
    a.info = info;
    _bumpRow(a);
    _assignments.insert(sysid, a);
    qCInfo(SwarmPlanningLog) << "assigned" << a.planName << "to" << name << "sysid" << sysid << source;
    _recheckSpacing();
    _changed();
    return QString();
}

QString SwarmPlanning::assignFile(int sysid, const QString &pathIn)
{
    QString path = pathIn;
    if (path.startsWith(QStringLiteral("file:"))) {
        path = QUrl(path).toLocalFile();
    }
    const QFileInfo fi(path);
    if (fi.suffix().compare(QStringLiteral("plan"), Qt::CaseInsensitive) != 0) {
        return tr("Only .plan files can be assigned here.");
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return tr("Could not open %1: %2").arg(fi.fileName(), f.errorString());
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return tr("%1 is not a readable plan file.").arg(fi.fileName());
    }
    return assignPlan(sysid, doc.object(), fi.completeBaseName(), QStringLiteral("file"));
}

QString SwarmPlanning::assignEditor(int sysid, QObject *object)
{
    PlanMasterController *const pmc = qobject_cast<PlanMasterController *>(object);
    if (!pmc) {
        return tr("There is no plan in the editor.");
    }
    if (!pmc->containsItems()) {
        return tr("The plan in the editor is empty.");
    }
    if (pmc->readyForSaveState() != VisualMissionItem::ReadyForSave) {
        return tr("The plan in the editor has incomplete items or is waiting on terrain data.");
    }
    const QString file = pmc->currentPlanFile();
    const QString name = file.isEmpty() ? tr("Plan in the editor") : QFileInfo(file).completeBaseName();
    return assignPlan(sysid, pmc->saveToJson().object(), name, QStringLiteral("editor"));
}

void SwarmPlanning::expectLibraryPlan(int sysid, int missionId)
{
    _libraryFor = sysid;
    _libraryMission = missionId;
    _libraryVehicle = MultiVehicleManager::instance()->getVehicleById(sysid);
    _libraryAtMs = nowMs();
}

void SwarmPlanning::libraryFailed(int missionId, const QString &why)
{
    if (_libraryFor == 0 || missionId != _libraryMission) {
        return;
    }
    const QString name = _nameFor(_libraryFor);
    _libraryFor = 0;
    _libraryVehicle.clear();
    emit message(tr("The library mission for %1 did not download: %2").arg(name, why));
}

bool SwarmPlanning::takeLibraryPlan(const QString &path, const QString &missionName)
{
    if (_libraryFor == 0 || (nowMs() - _libraryAtMs) > kLibraryWaitMs || _connectedVehicles().size() < 2) {
        _libraryFor = 0;
        return false;
    }
    // Only the mission asked for: the library writes each plan as <name>-<id>.plan.
    const QString base = QFileInfo(path).completeBaseName();
    if (!base.endsWith(QStringLiteral("-%1").arg(_libraryMission))) {
        return false;
    }
    const int sysid = _libraryFor;
    const QPointer<Vehicle> asked = _libraryVehicle;
    _libraryFor = 0;
    _libraryVehicle.clear();
    if (!asked || MultiVehicleManager::instance()->getVehicleById(sysid) != asked.data()) {
        emit message(tr("%1 changed since the library plan was asked for. \"%2\" was not assigned.")
                         .arg(_nameFor(sysid), missionName));
        return true;
    }
    const QString error = assignFile(sysid, path);
    if (error.isEmpty()) {
        auto it = _assignments.find(sysid);
        if (it != _assignments.end()) {
            it->planName = missionName;
            it->source = QStringLiteral("library");
            emit rowsChanged();
        }
        emit message(tr("\"%1\" assigned to %2.").arg(missionName, _nameFor(sysid)));
    } else {
        emit message(error);
    }
    return true;
}

void SwarmPlanning::clearAssignment(int sysid)
{
    auto it = _assignments.find(sysid);
    if (it == _assignments.end() || it->attempt == SwarmPlan::Upload::Uploading) {
        return;
    }
    _endUpload(*it);
    _unwatchAircraft(*it);
    _assignments.erase(it);
    _selected.remove(sysid);
    _recheckSpacing();
    _changed();
}

QString SwarmPlanning::reassign(int sysid)
{
    auto it = _assignments.find(sysid);
    if (it == _assignments.end() || it->plan.isEmpty()) {
        return tr("No plan to assign again.");
    }
    const QJsonObject plan = it->plan;
    const QString planName = it->planName;
    const QString source = it->source;
    const QString sortieId = it->sortieId;
    const QString slotLabel = it->slotLabel;
    const QString legKey = it->legKey;
    const bool wasMarked = !it->mark.isEmpty();
    if (wasMarked) {
        // A held aircraft may not be the airframe the plan went to (a battery
        // or airframe swap on the same radio): nothing it held counts.
        _clearOnAircraft(*it, tr("assigned again; upload again"));
    }
    // The same checks as a new assignment, on the aircraft connected now.
    return assignPlan(sysid, plan, planName, source, sortieId, slotLabel, legKey);
}

// ---------------------------------------------------------------- upload

QString SwarmPlanning::upload(int sysid)
{
    _evaluate();
    auto it = _assignments.find(sysid);
    if (it == _assignments.end()) {
        return tr("No plan is assigned to %1.").arg(_nameFor(sysid));
    }
    Assignment &a = it.value();
    QString why = _uploadRefusal(a);
    const auto notSent = [this, &a](const QString &reason) {
        // A refusal is recorded on its own; what the aircraft holds stays.
        a.attempt = SwarmPlan::Upload::NotSent;
        a.attemptDetail = reason;
        _bumpRow(a);
        _changed();
        return reason;
    };
    if (!why.isEmpty()) {
        if (a.attempt == SwarmPlan::Upload::Uploading) {
            return why;
        }
        return notSent(why);
    }

    Vehicle *const v = a.vehicle.data();
    const QString name = _rowName(a);
    // One controller for this assignment, started on its own Vehicle object.
    // Starting it sets the app-wide offline firmware and vehicle class; they
    // are put back so the Plan view's own offline editing is not changed.
    // Loading the plan sets the offline cruise and hover speeds. All four are
    // put back on every way out of this function.
    const OfflineSettingsGuard settingsGuard;
    PlanMasterController *const pmc = new PlanMasterController(this);
    pmc->startStaticActiveVehicle(v, false);
    QString error;
    if (pmc->managerVehicle() != v || !pmc->loadFromJson(a.plan, error)) {
        delete pmc;
        return notSent(error.isEmpty() ? tr("the plan could not be loaded") : error);
    }
    if (pmc->syncInProgress()) {
        delete pmc;
        return notSent(tr("%1 is still sending its plan to GC. Try again in a moment.").arg(name));
    }
    // The last look, straight before the send: still the same Vehicle object,
    // same identity, current link.
    why = _uploadRefusal(a);
    if (!why.isEmpty()) {
        delete pmc;
        return notSent(why);
    }

    const int gen = _nextUploadGen++;
    a.uploadGen = gen;
    a.attempt = SwarmPlan::Upload::Uploading;
    a.attemptDetail.clear();
    a.missionDone = false;
    a.missionSent = false;
    a.partsSent = false;
    a.partResult = SwarmPlan::Upload::Uploaded;
    a.partDetail.clear();
    a.pendingItems.clear();
    a.controller = pmc;
    _bumpRow(a);

    // The plan parts this send runs through: the mission, then the fence and
    // rally points where the aircraft takes them (PlanMasterController).
    const bool fence = pmc->geoFenceController()->supported();
    const bool rally = pmc->rallyPointController()->supported();
    const QPointer<Vehicle> target(v);

    // No progress from the aircraft for kUploadQuietMs: no answer.
    QTimer *const quiet = new QTimer(this);
    quiet->setSingleShot(true);
    quiet->setInterval(kUploadQuietMs);
    a.uploadTimer = quiet;
    (void) connect(quiet, &QTimer::timeout, this, [this, sysid, gen]() {
        auto i = _assignments.find(sysid);
        if (i == _assignments.end() || i->uploadGen != gen || i->attempt != SwarmPlan::Upload::Uploading) {
            return;
        }
        i->attempt = SwarmPlan::Upload::NoAnswer;
        i->attemptDetail = tr("no progress from %1 for %2 s").arg(_rowName(*i)).arg(kUploadQuietMs / 1000);
        _clearOnAircraft(*i, tr("the upload stopped part way; the aircraft may hold part of the new plan"));
        _endUpload(*i);
        _bumpRow(*i);
        _recheckSpacing();
        _changed();
    });
    const auto progress = [sysid, gen, this](double) {
        auto i = _assignments.find(sysid);
        if (i != _assignments.end() && i->uploadGen == gen && i->uploadTimer) {
            i->uploadTimer->start();
        }
    };
    a.uploadConnections << connect(v->missionManager(), &PlanManager::progressPctChanged, this, progress);
    a.uploadConnections << connect(v->geoFenceManager(), &PlanManager::progressPctChanged, this, progress);
    a.uploadConnections << connect(v->rallyPointManager(), &PlanManager::progressPctChanged, this, progress);

    const auto recordError = [this, sysid, gen](const QString &part, int code, const QString &msg) {
        auto i = _assignments.find(sysid);
        if (i == _assignments.end() || i->uploadGen != gen || i->attempt != SwarmPlan::Upload::Uploading) {
            return;
        }
        if (i->partResult == SwarmPlan::Upload::Uploaded) {
            i->partResult = outcomeForPlanError(code);
            i->partDetail = part.isEmpty() ? msg : tr("%1: %2").arg(part, msg);
        }
    };
    a.uploadConnections << connect(v->missionManager(), &PlanManager::error, this,
                                   [recordError](int code, const QString &msg) { recordError(QString(), code, msg); });
    a.uploadConnections << connect(v->geoFenceManager(), &GeoFenceManager::error, this,
                                   [recordError, this](int code, const QString &msg) { recordError(tr("geofence"), code, msg); });
    a.uploadConnections << connect(v->rallyPointManager(), &RallyPointManager::error, this,
                                   [recordError, this](int code, const QString &msg) { recordError(tr("rally points"), code, msg); });
    a.uploadConnections << connect(v->missionManager(), &PlanManager::sendComplete, this,
                                   [this, sysid, gen, target, fence, rally](bool failed) {
        auto i = _assignments.find(sysid);
        if (i == _assignments.end() || i->uploadGen != gen || i->attempt != SwarmPlan::Upload::Uploading || i->missionDone) {
            return;
        }
        i->missionDone = true;
        if (failed) {
            if (i->partResult == SwarmPlan::Upload::Uploaded) {
                i->partResult = SwarmPlan::Upload::Failed;
            }
        } else if (target && target.data() == i->vehicle.data()) {
            i->missionSent = true;
            i->pendingItems = _itemsOf(target.data());
            i->pendingRaw = _rawOf(target.data());
            const QGeoCoordinate home = target->homePosition();
            i->pendingHomeValid = home.isValid();
            i->pendingHomeLat = home.latitude();
            i->pendingHomeLon = home.longitude();
            i->pendingHomeAltAmsl = (home.isValid() && home.type() == QGeoCoordinate::Coordinate3D)
                                        ? home.altitude() : std::nan("");
        }
        if (!fence && !rally) {
            _finishUpload(sysid, gen);
        }
    });
    if (fence) {
        a.uploadConnections << connect(v->geoFenceManager(), &GeoFenceManager::sendComplete, this,
                                       [this, sysid, gen, rally](bool failed) {
            auto i = _assignments.find(sysid);
            if (i == _assignments.end() || i->uploadGen != gen || !i->missionDone) {
                return;
            }
            if (failed && i->partResult == SwarmPlan::Upload::Uploaded) {
                i->partResult = SwarmPlan::Upload::Failed;
                i->partDetail = tr("geofence not sent");
            }
            i->partsSent = i->partsSent || !failed;
            if (!rally) {
                _finishUpload(sysid, gen);
            }
        });
    }
    if (rally) {
        a.uploadConnections << connect(v->rallyPointManager(), &RallyPointManager::sendComplete, this,
                                       [this, sysid, gen](bool failed) {
            auto i = _assignments.find(sysid);
            if (i == _assignments.end() || i->uploadGen != gen || !i->missionDone) {
                return;
            }
            if (failed && i->partResult == SwarmPlan::Upload::Uploaded) {
                i->partResult = SwarmPlan::Upload::Failed;
                i->partDetail = tr("rally points not sent");
            }
            i->partsSent = i->partsSent || !failed;
            _finishUpload(sysid, gen);
        });
    }
    quiet->start();

    qCInfo(SwarmPlanningLog) << SwarmPlan::uploadingText(name) << "sysid" << sysid << a.planName;
    _changed();
    pmc->sendToVehicle();

    // The send may have ended (or never begun) inside sendToVehicle.
    auto i = _assignments.find(sysid);
    if (i != _assignments.end() && i->uploadGen == gen && i->attempt == SwarmPlan::Upload::Uploading
        && !i->missionDone && target && !target->missionManager()->inProgress()) {
        i->attempt = SwarmPlan::Upload::NotSent;
        i->attemptDetail = tr("GC could not start the upload");
        _endUpload(*i);
        _bumpRow(*i);
        _changed();
        return i->attemptDetail;
    }
    return QString();
}

void SwarmPlanning::uploadAll()
{
    // Each row to its own aircraft; a row that cannot go says why on itself.
    // A row whose aircraft already holds its plan, unchanged, is left alone.
    QList<int> ids = _assignments.keys();
    std::sort(ids.begin(), ids.end());
    for (int sysid : ids) {
        const auto it = _assignments.constFind(sysid);
        if (it == _assignments.constEnd()) {
            continue;
        }
        const Assignment &a = it.value();
        if (a.mark.isEmpty() && a.onAircraft.valid && a.onAircraft.vehicle.data() == a.vehicle.data()
            && a.onAircraft.plan == a.plan && _aircraftMismatch(a).isEmpty()) {
            continue;
        }
        (void) upload(sysid);
    }
}

void SwarmPlanning::_finishUpload(int sysid, int gen)
{
    auto i = _assignments.find(sysid);
    if (i == _assignments.end() || i->uploadGen != gen || i->attempt != SwarmPlan::Upload::Uploading || !i->missionDone) {
        return;
    }
    i->attempt = i->partResult;
    i->attemptDetail = i->partDetail;
    if (i->missionSent && i->partResult == SwarmPlan::Upload::Uploaded) {
        // A successful upload replaces what the aircraft held.
        _unwatchAircraft(*i);
        OnAircraft held;
        held.valid = true;
        held.vehicle = i->vehicle;
        held.plan = i->plan;
        held.planName = i->planName;
        held.sortieId = i->sortieId;
        held.legKey = i->legKey;
        held.items = i->pendingItems;
        held.raw = i->pendingRaw;
        held.homeValid = i->pendingHomeValid;
        held.homeLat = i->pendingHomeLat;
        held.homeLon = i->pendingHomeLon;
        held.homeAltAmsl = i->pendingHomeAltAmsl;
        held.gen = gen;
        i->onAircraft = held;
        i->changedNote.clear();
        _watchAircraft(*i);
    } else {
        // Any write was begun: an autopilot may have truncated or overwritten
        // part of its plan (ArduPilot writes in place), and GC's copy of the
        // old items does not show that. Nothing it held counts (M2-1).
        _clearOnAircraft(*i, tr("the upload stopped part way; the aircraft may hold part of the new plan"));
    }
    i->pendingItems.clear();
    i->pendingRaw.clear();
    qCInfo(SwarmPlanningLog) << _rowName(*i) << "upload" << SwarmPlan::uploadWord(i->attempt) << i->attemptDetail;
    _endUpload(*i);
    _bumpRow(*i);
    _recheckSpacing();
    _changed();
}

void SwarmPlanning::_endUpload(Assignment &a)
{
    for (const QMetaObject::Connection &c : a.uploadConnections) {
        disconnect(c);
    }
    a.uploadConnections.clear();
    if (a.controller) {
        a.controller->deleteLater();
    }
    a.controller.clear();
    if (a.uploadTimer) {
        a.uploadTimer->stop();
        a.uploadTimer->deleteLater();
    }
    a.uploadTimer.clear();
}

// ---------------------------------------------------------------- spacing and summary

void SwarmPlanning::_recheckSpacing()
{
    QList<SwarmPlan::Track> tracks;
    QList<int> trackSysids;
    QStringList names;
    QList<int> ids = _assignments.keys();
    std::sort(ids.begin(), ids.end());
    for (int sysid : ids) {
        const Assignment &a = *_assignments.constFind(sysid);
        names << _rowName(a);
        if (!a.onAircraft.valid || !a.mark.isEmpty() || !a.vehicle || a.onAircraft.vehicle.data() != a.vehicle.data()) {
            continue;
        }
        SwarmPlan::Track t;
        t.name = _rowName(a);
        t.items = a.onAircraft.items;
        t.homeValid = a.onAircraft.homeValid;
        t.homeLat = a.onAircraft.homeLat;
        t.homeLon = a.onAircraft.homeLon;
        t.homeAltAmsl = a.onAircraft.homeAltAmsl;
        tracks << t;
        trackSysids << sysid;
    }
    _spacingNames = names;
    _findings = SwarmPlan::checkSpacing(tracks, _limits);
    // New warnings change the summary (the gate), not another row's own
    // generation: one aircraft's change never cancels another's start.
    QHash<int, QStringList> warnings;
    for (const SwarmPlan::Finding &f : _findings) {
        warnings[trackSysids.value(f.a)] << f.text;
        warnings[trackSysids.value(f.b)] << f.text;
    }
    _warnings = warnings;
}

QVariantMap SwarmPlanning::openSummary()
{
    _evaluate();
    _recheckSpacing();
    _gate.read();
    emit rowsChanged();
    return summary();
}

QVariantMap SwarmPlanning::summary() const
{
    QVariantList rowsOut;
    QList<int> ids = _assignments.keys();
    std::sort(ids.begin(), ids.end());
    for (int sysid : ids) {
        const Assignment &a = *_assignments.constFind(sysid);
        const OnAircraft &held = a.onAircraft;
        QVariantMap r;
        r[QStringLiteral("sysid")] = sysid;
        r[QStringLiteral("name")] = _rowName(a);
        QString planName = held.valid ? held.planName : a.planName;
        if (held.valid && held.plan != a.plan) {
            planName = tr("%1 (assigned: %2, not uploaded)").arg(held.planName, a.planName);
        }
        r[QStringLiteral("planName")] = planName;
        r[QStringLiteral("waypoints")] = held.valid ? QString::number(SwarmPlan::waypointCount(held.items)) : QStringLiteral("-");
        r[QStringLiteral("takeoff")] = held.valid ? SwarmPlan::takeoffWords(held.items) : QStringLiteral("-");
        r[QStringLiteral("end")] = held.valid ? SwarmPlan::endWords(held.items) : QStringLiteral("-");
        QString result;
        if (!a.mark.isEmpty()) {
            result = tr("held: %1").arg(a.mark);
        } else if (a.attempt == SwarmPlan::Upload::Uploading) {
            result = SwarmPlan::uploadWord(SwarmPlan::Upload::Uploading);
        } else if (held.valid) {
            result = SwarmPlan::uploadWord(SwarmPlan::Upload::Uploaded);
            if (a.attempt != SwarmPlan::Upload::Uploaded && a.attempt != SwarmPlan::Upload::None) {
                result += a.attemptDetail.isEmpty()
                    ? tr("; last upload %1").arg(SwarmPlan::uploadWord(a.attempt))
                    : tr("; last upload %1: %2").arg(SwarmPlan::uploadWord(a.attempt), a.attemptDetail);
            }
        } else if (!a.changedNote.isEmpty()) {
            result = a.changedNote;
        } else {
            const SwarmPlan::Upload last = a.attempt == SwarmPlan::Upload::Uploaded ? SwarmPlan::Upload::None : a.attempt;
            result = a.attemptDetail.isEmpty()
                ? SwarmPlan::uploadWord(last)
                : tr("%1: %2").arg(SwarmPlan::uploadWord(last), a.attemptDetail);
        }
        r[QStringLiteral("result")] = result;
        r[QStringLiteral("mark")] = a.mark;
        const QStringList warnings = a.mark.isEmpty() ? _warnings.value(sysid) : QStringList();
        r[QStringLiteral("warnings")] = warnings;
        QString spacing;
        if (!a.mark.isEmpty()) {
            spacing = tr("not checked: held");
        } else if (!held.valid) {
            spacing = tr("not checked: not uploaded");
        } else {
            spacing = warnings.isEmpty() ? tr("None") : warnings.join(QLatin1Char(' '));
        }
        r[QStringLiteral("spacing")] = spacing;
        rowsOut << r;
    }
    QStringList all;
    for (const SwarmPlan::Finding &f : _findings) {
        all << f.text;
    }
    QVariantMap out;
    out[QStringLiteral("rows")]     = rowsOut;
    out[QStringLiteral("warnings")] = all;
    out[QStringLiteral("note")]     = tr("Spacing is checked on the plans as uploaded, %1 m horizontally and %2 m vertically. "
                                         "Timing is not known from the plans, so a warning says the paths come close, "
                                         "not that the aircraft will. Home altitudes are from GPS at upload; for two plans "
                                         "relative to home the vertical distance is widened by the difference of the home "
                                         "altitudes. Warnings only.")
                                          .arg(qRound(_limits.horizontalM)).arg(qRound(_limits.verticalM));
    return out;
}

// ---------------------------------------------------------------- rows

QVariantList SwarmPlanning::rows() const
{
    QVariantList out;
    QList<int> seen;
    const auto rowFor = [this](int sysid, Vehicle *connected) {
        QVariantMap r;
        r[QStringLiteral("sysid")] = sysid;
        r[QStringLiteral("connected")] = connected != nullptr;
        r[QStringLiteral("selected")] = _selected.contains(sysid);
        const auto it = _assignments.constFind(sysid);
        if (it == _assignments.constEnd()) {
            r[QStringLiteral("name")] = _nameFor(sysid);
            r[QStringLiteral("hasPlan")] = false;
            r[QStringLiteral("planName")] = QString();
            r[QStringLiteral("status")] = tr("No plan assigned");
            r[QStringLiteral("canUpload")] = false;
            r[QStringLiteral("canStart")] = false;
            r[QStringLiteral("startRefusal")] = tr("no plan assigned");
            r[QStringLiteral("mark")] = QString();
            r[QStringLiteral("mismatch")] = QString();
            r[QStringLiteral("warnings")] = QStringList();
            r[QStringLiteral("uploadState")] = int(SwarmPlan::Upload::None);
            return r;
        }
        const Assignment &a = it.value();
        const QString name = _rowName(a);
        r[QStringLiteral("name")] = name;
        r[QStringLiteral("hasPlan")] = true;
        r[QStringLiteral("planName")] = a.planName;
        r[QStringLiteral("source")] = a.source;
        r[QStringLiteral("slotLabel")] = a.slotLabel;
        r[QStringLiteral("sortieId")] = a.sortieId;
        // The plan that would fly, named first (M2-3).
        QString headline;
        if (a.onAircraft.valid && a.onAircraft.plan == a.plan) {
            headline = tr("Flies: %1").arg(a.planName);
        } else if (a.onAircraft.valid) {
            headline = tr("On the aircraft: %1. Assigned: %2, not uploaded").arg(a.onAircraft.planName, a.planName);
        } else {
            headline = tr("Assigned: %1, not uploaded").arg(a.planName);
        }
        r[QStringLiteral("headline")] = headline;
        QString mark = a.mark;
        if (mark.isEmpty()) {
            mark = _liveMark(a);
        }
        r[QStringLiteral("mark")] = mark;
        QString mismatch;
        if (a.vehicle) {
            mismatch = SwarmPlan::typeMismatch(name, a.info.firmware, a.info.vehicleType, a.vehicle->firmwareType(),
                                               a.vehicle->vehicleType(), vtolCapable(a.vehicle.data()));
        }
        r[QStringLiteral("mismatch")] = mismatch;
        QString status;
        // The row's state is what the aircraft holds, not the last attempt:
        // an upload that succeeded and was then changed on the aircraft is no
        // longer uploaded (M1).
        SwarmPlan::Upload state = (a.attempt == SwarmPlan::Upload::Uploaded && !a.onAircraft.valid)
                                      ? SwarmPlan::Upload::None : a.attempt;
        if (a.attempt == SwarmPlan::Upload::Uploading) {
            status = SwarmPlan::uploadingText(name);
        } else if (a.onAircraft.valid) {
            state = SwarmPlan::Upload::Uploaded;
            status = tr("%1: uploaded (%2)").arg(name, a.onAircraft.planName);
            if (a.attempt != SwarmPlan::Upload::Uploaded && a.attempt != SwarmPlan::Upload::None) {
                status += a.attemptDetail.isEmpty()
                    ? tr("; last upload %1").arg(SwarmPlan::uploadWord(a.attempt))
                    : tr("; last upload %1: %2").arg(SwarmPlan::uploadWord(a.attempt), a.attemptDetail);
            }
            if (a.onAircraft.plan != a.plan) {
                status += tr("; the plan assigned now is not uploaded");
            }
        } else if (!a.changedNote.isEmpty()) {
            status = tr("%1: %2").arg(name, a.changedNote);
        } else if (a.attemptDetail.isEmpty()) {
            status = tr("%1: %2").arg(name, SwarmPlan::uploadWord(state));
        } else {
            status = tr("%1: %2, %3").arg(name, SwarmPlan::uploadWord(state), a.attemptDetail);
        }
        r[QStringLiteral("status")] = status;
        r[QStringLiteral("uploadState")] = int(state);
        r[QStringLiteral("attemptState")] = int(a.attempt);
        const QString upWhy = _uploadRefusal(a);
        r[QStringLiteral("canUpload")] = upWhy.isEmpty();
        r[QStringLiteral("uploadRefusal")] = upWhy;
        const QString startWhy = _startRefusal(a, true);
        r[QStringLiteral("canStart")] = startWhy.isEmpty();
        r[QStringLiteral("startRefusal")] = startWhy;
        r[QStringLiteral("warnings")] = mark.isEmpty() ? _warnings.value(sysid) : QStringList();
        return r;
    };
    for (Vehicle *v : _connectedVehicles()) {
        out << rowFor(v->id(), v);
        seen << v->id();
    }
    QList<int> ids = _assignments.keys();
    std::sort(ids.begin(), ids.end());
    for (int sysid : ids) {
        if (!seen.contains(sysid)) {
            out << rowFor(sysid, nullptr);
        }
    }
    return out;
}

// ---------------------------------------------------------------- start

void SwarmPlanning::setSelected(int sysid, bool selected)
{
    if (selected) {
        _selected.insert(sysid);
    } else {
        _selected.remove(sysid);
    }
    emit rowsChanged();
}

QVariantMap SwarmPlanning::prepareStart(int sysid)
{
    return _prepareStart({ sysid });
}

QVariantMap SwarmPlanning::prepareStartSelected()
{
    QList<int> ids = _selected.values();
    std::sort(ids.begin(), ids.end());
    return _prepareStart(ids);
}

QVariantMap SwarmPlanning::_prepareStart(const QList<int> &sysids)
{
    _evaluate();
    QList<Vehicle *> targets;
    QStringList excluded;
    QHash<int, QString> flies;
    QHash<int, int> rowGens;
    QHash<int, QStringList> warningsSeen;
    for (int sysid : sysids) {
        const auto it = _assignments.constFind(sysid);
        if (it == _assignments.constEnd()) {
            excluded << tr("%1 (%2)").arg(_nameFor(sysid), tr("no plan assigned"));
            continue;
        }
        const QString why = _startRefusal(it.value(), true);
        if (!why.isEmpty()) {
            excluded << tr("%1 (%2)").arg(_rowName(it.value()), why);
            continue;
        }
        targets << it->vehicle.data();
        rowGens.insert(sysid, it->rowGen);
        warningsSeen.insert(sysid, _warnings.value(sysid));
        // The plan that will fly, by name (M2-3).
        flies.insert(sysid, tr("%1 flies \"%2\".").arg(_rowName(it.value()), it->onAircraft.planName));
    }
    if (!_control) {
        QVariantMap out;
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("reason")] = tr("Start is not available.");
        return out;
    }
    if (targets.isEmpty()) {
        QVariantMap out;
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("title")] = Swarm::verbTitle(Swarm::Verb::StartMission);
        out[QStringLiteral("reason")] = excluded.isEmpty()
            ? tr("Start mission: no aircraft selected.")
            : tr("Start mission: no aircraft to start. Not included: %1.").arg(excluded.join(QStringLiteral(", ")));
        return out;
    }
    // Checked again for each target straight before its start: the same
    // Vehicle object, nothing changed on its own row since this confirmation,
    // and the aircraft's mission still the one uploaded. Another row's change
    // does not hold this one.
    const QPointer<SwarmPlanning> guard(this);
    const SwarmControl::Recheck recheck = [guard, rowGens, warningsSeen](int sysid, Vehicle *vehicle) -> QString {
        if (!guard) {
            return SwarmPlanning::tr("plan assignments closed");
        }
        const auto it = guard->_assignments.constFind(sysid);
        if (it == guard->_assignments.constEnd() || it->vehicle.data() != vehicle) {
            return SwarmPlanning::tr("not the aircraft the plan was assigned to");
        }
        if (!rowGens.contains(sysid) || it->rowGen != rowGens.value(sysid)) {
            return SwarmPlanning::tr("plan or upload changed since this confirmation");
        }
        // A spacing warning for this aircraft that the confirmation did not show (M2-4).
        const QStringList seen = warningsSeen.value(sysid);
        for (const QString &w : guard->_warnings.value(sysid)) {
            if (!seen.contains(w)) {
                return SwarmPlanning::tr("spacing warnings for %1 changed since this confirmation")
                    .arg(guard->_rowName(it.value()));
            }
        }
        return guard->_startRefusal(it.value(), false);
    };
    return _control->prepareTargets(Swarm::Verb::StartMission, targets, excluded, true, recheck, true, flies);
}

// ---------------------------------------------------------------- group seam

QList<SwarmPlan::Leg> SwarmPlanning::legs() const
{
    QList<SwarmPlan::Leg> out;
    QList<int> ids = _assignments.keys();
    std::sort(ids.begin(), ids.end());
    for (int sysid : ids) {
        const Assignment &a = *_assignments.constFind(sysid);
        SwarmPlan::Leg leg;
        leg.slotLabel = a.slotLabel.isEmpty() ? _rowName(a) : a.slotLabel;
        leg.planName = a.planName;
        leg.plan = a.plan;
        leg.sortieId = a.sortieId;
        out << leg;
    }
    return out;
}

// ---------------------------------------------------------------- pulled group legs

int SwarmPlanning::rowWithLeg(const QString &legKey) const
{
    if (legKey.isEmpty()) {
        return 0;
    }
    for (auto it = _assignments.constBegin(); it != _assignments.constEnd(); ++it) {
        if (it->legKey == legKey) {
            return it.key();
        }
    }
    return 0;
}

QString SwarmPlanning::legRowName(int sysid) const
{
    const auto it = _assignments.constFind(sysid);
    return it == _assignments.constEnd() ? _nameFor(sysid) : _rowName(it.value());
}

bool SwarmPlanning::rowHoldsPlan(int sysid, const QJsonObject &plan, const QString &sortieId) const
{
    const auto it = _assignments.constFind(sysid);
    return it != _assignments.constEnd() && it->plan == plan && it->sortieId == sortieId;
}

QString SwarmPlanning::legHeldElsewhere(int sysid, const QString &legKey, const QString &sortieId) const
{
    if (legKey.isEmpty() && sortieId.isEmpty()) {
        return QString();
    }
    QList<int> ids = _assignments.keys();
    std::sort(ids.begin(), ids.end());
    for (int other : ids) {
        if (other == sysid) {
            continue;
        }
        const Assignment &a = *_assignments.constFind(other);
        const QString name = _rowName(a);
        if ((!legKey.isEmpty() && a.legKey == legKey) || (!sortieId.isEmpty() && a.sortieId == sortieId)) {
            return tr("This leg or its sortie is already assigned to %1. Remove it there first.").arg(name);
        }
        if (a.onAircraft.valid
            && ((!legKey.isEmpty() && a.onAircraft.legKey == legKey)
                || (!sortieId.isEmpty() && a.onAircraft.sortieId == sortieId))) {
            return tr("%1 still holds the upload of this leg or its sortie. Upload another plan to it first.")
                .arg(name);
        }
    }
    return QString();
}

QString SwarmPlanning::sortieOnAircraft(int sysid) const
{
    const auto it = _assignments.constFind(sysid);
    if (it == _assignments.constEnd()) {
        return QString();
    }
    const Assignment &a = it.value();
    // The very aircraft the leg was uploaded to, not held, still holding it.
    Vehicle *const now = MultiVehicleManager::instance()->getVehicleById(sysid);
    if (!now || a.vehicle.data() != now || !a.mark.isEmpty() || !_liveMark(a).isEmpty()
        || !a.onAircraft.valid || a.onAircraft.vehicle.data() != now) {
        return QString();
    }
    return a.onAircraft.sortieId;
}
