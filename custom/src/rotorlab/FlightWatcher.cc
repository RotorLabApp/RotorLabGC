/****************************************************************************
 *
 * RotorLab GC RotorLab Connector - flight detection.
 *
 ****************************************************************************/

#include "FlightWatcher.h"

#include <algorithm>
#include <cmath>
#include <memory>

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>
#include <QtCore/QStandardPaths>
#include <QtCore/QTimeZone>
#include <QtPositioning/QGeoCoordinate>

#include "Fact.h"
#include "FactGroup.h"
#include "MultiVehicleManager.h"
#include "QGCLoggingCategory.h"
#include "QmlObjectListModel.h"
#include "Vehicle.h"

QGC_LOGGING_CATEGORY(FlightWatcherLog, "gcs.custom.rotorlab.flight")

namespace {

/// Another arm inside this window is the same flight. A touch-and-go, a
/// battery swap that turns out to be a false start, or a bounce on landing
/// should not become two records in somebody's logbook.
constexpr int kSettleMs = 30 * 1000;

/// Fast enough to catch the top of a climb, slow enough to be free.
constexpr int kSampleMs = 1000;

/// A flight this short is a motor test on the bench, not a sortie.
constexpr double kMinFlightS = 5.0;

double factDouble(FactGroup *fg, const char *name)
{
    if (!fg) {
        return std::nan("");
    }
    if (Fact *f = fg->getFact(QLatin1String(name))) {
        return f->rawValue().toDouble();
    }
    return std::nan("");
}

bool sane(double v) { return !std::isnan(v) && !std::isinf(v); }

FlightWatcher::SortieSource &sortieSourceSlot()
{
    static FlightWatcher::SortieSource source;
    return source;
}

} // namespace

void FlightWatcher::setSortieSource(SortieSource source)
{
    sortieSourceSlot() = std::move(source);
}

FlightWatcher::SortieSource FlightWatcher::currentSortieSource()
{
    return sortieSourceSlot();
}

FlightWatcher::FlightWatcher(QObject *parent)
    : QObject(parent)
{
    _sampler.setInterval(kSampleMs);
    connect(&_sampler, &QTimer::timeout, this, &FlightWatcher::_sample);

    _settleTimer.setSingleShot(true);
    _settleTimer.setInterval(kSettleMs);
    connect(&_settleTimer, &QTimer::timeout, this, &FlightWatcher::_settle);

    _lostTimer.setInterval(60 * 1000);
    connect(&_lostTimer, &QTimer::timeout, this, &FlightWatcher::_checkLost);

    // Before anything else: a sortie the last run saw land but never settled.
    _restorePending();

    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    if (!mvm) {
        return;
    }
    connect(mvm, &MultiVehicleManager::vehicleAdded, this, &FlightWatcher::_watch);
    // QGC removes a vehicle when its last link closes, which happens in
    // flight: an armed vehicle removed is "lost while armed" and still
    // counts as armed until it is back, confirmed landed, or two hours pass.
    connect(mvm, &MultiVehicleManager::vehicleRemoved, this, [this](Vehicle *vehicle) {
        if (vehicle) {
            // Nothing more from the object that is going: an edge it sends
            // on its way out is not news about the aircraft.
            disconnect(vehicle, nullptr, this, nullptr);
            _vehicleGone(vehicle->id());
        }
    });
    // Vehicles can already be connected before this object exists.
    if (QmlObjectListModel *list = mvm->vehicles()) {
        for (int i = 0; i < list->count(); ++i) {
            _watch(qobject_cast<Vehicle *>((*list)[i]));
        }
    }
}

void FlightWatcher::_watch(Vehicle *vehicle)
{
    if (!vehicle) {
        return;
    }
    const auto lost = _live.constFind(vehicle->id());
    if (lost != _live.cend() && lost->lost) {
        // Back, but QGC adds a vehicle before it reads the heartbeat that
        // made it: armed() is false here even for an aircraft still flying.
        // It stays lost while armed until that first heartbeat is read
        // (Vehicle emits mavlinkMessageReceived after handling it).
        auto first = std::make_shared<QMetaObject::Connection>();
        *first = connect(vehicle, &Vehicle::mavlinkMessageReceived, this,
                         [this, vehicle, first](const mavlink_message_t &message) {
            if (message.msgid != MAVLINK_MSG_ID_HEARTBEAT) {
                return;
            }
            if (_heartbeatBack(vehicle->id(), message.sysid, message.compid,
                               vehicle->defaultComponentId(), vehicle->armed())) {
                QObject::disconnect(*first);
            }
        });
    }
    connect(vehicle, &Vehicle::armedChanged, this, [this, vehicle](bool armed) {
        _onArmed(vehicle, armed);
    });
    // A vehicle that appears already armed is a GC that started mid-sortie.
    if (vehicle->armed()) {
        _onArmed(vehicle, true);
    }
}

qint64 FlightWatcher::_nowMs() const
{
    return _clockMs != 0 ? _clockMs : QDateTime::currentMSecsSinceEpoch();
}

void FlightWatcher::_vehicleGone(int sysid)
{
    auto it = _live.find(sysid);
    if (it == _live.end() || !it->armed || it->lost) {
        return;
    }
    // Still armed as far as anyone here knows: the aircraft may well be
    // flying with no link. It keeps counting until it is back, the operator
    // confirms it landed, or kLostHoldMs pass.
    it->lost = true;
    it->lostAtMs = _nowMs();
    if (!_lostTimer.isActive()) {
        _lostTimer.start();
    }
    qCDebug(FlightWatcherLog) << "vehicle" << sysid << "lost while armed";
    emit logMessage(QStringLiteral("vehicle %1 lost while armed; still counted as armed").arg(sysid));
    emit lostChanged();
}

bool FlightWatcher::_heartbeatBack(int sysid, int fromSysid, int fromCompid, int autopilotCompid,
                                   bool armedNow)
{
    // Only the flight controller's own heartbeat says whether it is armed.
    // A camera, gimbal or companion computer on the same system sends its
    // own, which says nothing about the aircraft: ending a sortie on one
    // would end it while the aircraft flies.
    if (fromSysid != sysid || fromCompid != autopilotCompid) {
        return false;
    }
    _vehicleBack(sysid, armedNow);
    return true;
}

void FlightWatcher::_vehicleBack(int sysid, bool armedNow)
{
    auto it = _live.find(sysid);
    if (it == _live.end() || !it->lost) {
        return;
    }
    if (armedNow) {
        // Still flying: the same sortie carries on (it never stopped counting).
        it->lost = false;
        it->lostAtMs = 0;
        if (lostWhileArmed().isEmpty()) {
            _lostTimer.stop();
        }
        emit logMessage(QStringLiteral("vehicle %1 is back, still armed").arg(sysid));
        emit lostChanged();
        return;
    }
    // It landed while GC could not see it. When is not known: never the
    // reconnect time.
    _endUnseen(sysid, QStringLiteral("it came back disarmed"));
}

void FlightWatcher::_releaseLost(int sysid, const QString &why)
{
    auto it = _live.constFind(sysid);
    if (it == _live.cend() || !it->lost) {
        return;
    }
    _endUnseen(sysid, why);
}

void FlightWatcher::_endUnseen(int sysid, const QString &why)
{
    const auto it = _live.constFind(sysid);
    if (it == _live.cend() || !it->armed) {
        return;
    }
    const Live live = *it;
    // The next arm of this vehicle is a new sortie: nothing of this one is
    // carried into it (no merged ground time).
    _live.remove(sysid);
    _armedCount = qMax(0, _armedCount - 1);
    if (_armedCount == 0) {
        _sampler.stop();
    }
    if (lostWhileArmed().isEmpty()) {
        _lostTimer.stop();
    }
    // Not in the pending file either: it is not a completed sortie.
    _persistPending();

    emit logMessage(QStringLiteral("vehicle %1, lost while armed, no longer counted as armed: %2; "
                                   "its landing was not seen").arg(sysid).arg(why));
    if (live.lost) {
        emit lostChanged();
    }
    if (live.takeoffAt.isValid()) {
        Flight f;
        f.sysid          = sysid;
        f.takeoffAt      = live.takeoffAt;
        f.landingUnknown = true;
        if (live.lostAtMs > 0) {
            f.lastSeenAt = QDateTime::fromMSecsSinceEpoch(live.lostAtMs, QTimeZone::UTC);
        }
        f.maxHeightM     = live.maxHeightM;
        f.maxDistanceM   = live.maxDistanceM;
        f.lat            = live.lat;
        f.lon            = live.lon;
        f.hasPosition    = live.hasPosition;
        f.sortieId       = live.sortieId;
        emit landingUnseen(f);
    }
    emit armedChanged(_armedCount > 0);
}

void FlightWatcher::confirmLanded(int sysid)
{
    _releaseLost(sysid, QStringLiteral("the operator confirmed it has landed"));
}

void FlightWatcher::_checkLost()
{
    const qint64 now = _nowMs();
    QList<int> due;
    for (auto it = _live.cbegin(); it != _live.cend(); ++it) {
        if (it->lost && now - it->lostAtMs >= kLostHoldMs) {
            due << it.key();
        }
    }
    for (int sysid : due) {
        _releaseLost(sysid, QStringLiteral("two hours since it was lost"));
    }
}

QList<int> FlightWatcher::lostWhileArmed() const
{
    QList<QPair<qint64, int>> lost;
    for (auto it = _live.cbegin(); it != _live.cend(); ++it) {
        if (it->lost) {
            lost << qMakePair(it->lostAtMs, it.key());
        }
    }
    std::sort(lost.begin(), lost.end());
    QList<int> out;
    for (const auto &l : lost) {
        out << l.second;
    }
    return out;
}

void FlightWatcher::_onArmed(Vehicle *vehicle, bool armed)
{
    // Lost while armed: only its first heartbeat back decides (_watch), not
    // an edge from a vehicle object whose state is not known yet.
    const auto it = _live.constFind(vehicle->id());
    if (it != _live.cend() && it->lost) {
        return;
    }
    // armedPosition is captured by QGC on the arming edge and is NOT cleared
    // on disarm, so it is still the right answer on the disarm.
    _setArmed(vehicle->id(), armed, armed ? QGeoCoordinate() : vehicle->armedPosition());
}

void FlightWatcher::_setArmed(int sysid, bool armed, const QGeoCoordinate &armedAt)
{
    Live &live = _live[sysid];

    if (armed == live.armed) {
        return;
    }
    live.armed = armed;

    if (armed) {
        ++_armedCount;
        _settleTimer.stop();            // this is the same flight continuing

        // G117 (review M1): a re-arm inside the window is the same flight
        // only when the aircraft flies the same RotorLab sortie. With another
        // pulled leg on board now (another aircraft may hold the window open
        // for any length of time), the earlier flight ends here and a new
        // one begins. Without a sortie on either side nothing changes.
        if (live.takeoffAt.isValid() && live.landingAt.isValid()) {
            const SortieSource &source = sortieSourceSlot();
            const QString now = source ? source(sysid) : QString();
            if (now != live.sortieId) {
                emit logMessage(QStringLiteral("vehicle %1 re-armed with another RotorLab sortie (%2, was %3): "
                                               "a new flight")
                                    .arg(sysid).arg(now.isEmpty() ? QStringLiteral("none") : now,
                                                    live.sortieId.isEmpty() ? QStringLiteral("none") : live.sortieId));
                _closeFlight(sysid, live);
                _persistPending(/*closed*/ true);
            }
        }

        if (!live.takeoffAt.isValid()) {
            // A fresh sortie. QGC stores no takeoff time anywhere, so this is
            // the only record of it.
            live.takeoffAt    = QDateTime::currentDateTimeUtc();
            live.maxHeightM   = 0;
            live.maxDistanceM = 0;
            live.accumulatedS = 0;
            live.hasPosition  = false;
            // G117: the pulled leg on board as the flight begins, if any.
            const SortieSource &source = sortieSourceSlot();
            live.sortieId     = source ? source(sysid) : QString();
            if (!live.sortieId.isEmpty()) {
                emit logMessage(QStringLiteral("vehicle %1 flies RotorLab sortie %2").arg(sysid).arg(live.sortieId));
            }
        }
        live.landingAt = {};
        if (!_sampler.isActive()) {
            _sampler.start();
        }
        emit armedChanged(true);
        return;
    }

    // Disarmed.
    _armedCount = qMax(0, _armedCount - 1);
    live.landingAt = QDateTime::currentDateTimeUtc();
    if (live.takeoffAt.isValid()) {
        live.accumulatedS = live.takeoffAt.msecsTo(live.landingAt) / 1000.0;
    }

    // The armed position is a better operating-area position than
    // homePosition, which the vehicle may re-set in flight.
    if (armedAt.isValid()
        && !(qFuzzyIsNull(armedAt.latitude()) && qFuzzyIsNull(armedAt.longitude()))) {
        live.lat = armedAt.latitude();
        live.lon = armedAt.longitude();
        live.hasPosition = true;
    }

    if (_armedCount == 0) {
        _sampler.stop();
        // Do not file yet. Another arm inside the window is the same flight.
        _settleTimer.start();
    }
    // On disk now, not when the window closes: the station may be shut inside it.
    _persistPending();
    emit armedChanged(_armedCount > 0);
}

void FlightWatcher::_sample()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    QmlObjectListModel *const list = mvm ? mvm->vehicles() : nullptr;
    for (int i = 0; list && i < list->count(); ++i) {
        Vehicle *const v = qobject_cast<Vehicle *>((*list)[i]);
        if (!v || !v->armed()) {
            continue;
        }
        Live &live = _live[v->id()];
        FactGroup *const fg = v->vehicleFactGroup();

        // Height above the launch point, which is what an operator means by
        // "how high did it get".
        const double agl = factDouble(fg, "altitudeRelative");
        if (sane(agl)) {
            live.maxHeightM = qMax(live.maxHeightM, agl);
        }
        // Instantaneous, and NaN whenever either coordinate is invalid - hence
        // the gate rather than a bare qMax.
        const double dist = factDouble(fg, "distanceToHome");
        if (sane(dist)) {
            live.maxDistanceM = qMax(live.maxDistanceM, dist);
        }
    }
}

void FlightWatcher::_settle()
{
    // The window closed with nothing re-armed. Everything that flew is now a
    // completed sortie.
    for (auto it = _live.begin(); it != _live.end(); ++it) {
        Live &live = it.value();
        if (live.armed || !live.takeoffAt.isValid() || !live.landingAt.isValid()) {
            continue;
        }
        _closeFlight(it.key(), live);
    }
    _persistPending();
}

void FlightWatcher::_closeFlight(int sysid, Live &live)
{
    const double durationS = live.accumulatedS;
    if (durationS >= kMinFlightS) {
        Flight f;
        f.sysid        = sysid;
        f.takeoffAt    = live.takeoffAt;
        f.landingAt    = live.landingAt;
        f.durationS    = durationS;
        f.maxHeightM   = live.maxHeightM;
        f.maxDistanceM = live.maxDistanceM;
        f.lat          = live.lat;
        f.lon          = live.lon;
        f.hasPosition  = live.hasPosition;
        f.sortieId     = live.sortieId;
        qCDebug(FlightWatcherLog) << "flight complete on sysid" << f.sysid
                                  << durationS << "s";
        emit flightComplete(f);
    } else {
        qCDebug(FlightWatcherLog) << "ignoring a" << durationS
                                  << "s arm on sysid" << sysid;
    }

    // Reset for the next sortie.
    live.takeoffAt = {};
    live.landingAt = {};
    live.accumulatedS = 0;
    live.sortieId.clear();
}

// ------------------------------------------------------- the re-arm window on disk

QString FlightWatcher::pendingPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
           + QStringLiteral("/rotorlab-pending-flights.json");
}

bool FlightWatcher::savePending(const QString &path, const QList<Flight> &flights)
{
    if (flights.isEmpty()) {
        return !QFileInfo::exists(path) || QFile::remove(path);
    }
    QJsonArray arr;
    for (const Flight &f : flights) {
        QJsonObject o;
        o[QStringLiteral("sysid")]          = f.sysid;
        o[QStringLiteral("takeoff_at")]     = f.takeoffAt.toString(Qt::ISODateWithMs);
        o[QStringLiteral("landing_at")]     = f.landingAt.toString(Qt::ISODateWithMs);
        o[QStringLiteral("duration_s")]     = f.durationS;
        o[QStringLiteral("max_height_m")]   = f.maxHeightM;
        o[QStringLiteral("max_distance_m")] = f.maxDistanceM;
        o[QStringLiteral("lat")]            = f.lat;
        o[QStringLiteral("lon")]            = f.lon;
        o[QStringLiteral("has_position")]   = f.hasPosition;
        if (!f.sortieId.isEmpty()) {
            o[QStringLiteral("sortie_id")]  = f.sortieId;
        }
        arr.append(o);
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) {
        qCWarning(FlightWatcherLog) << "cannot write" << path << out.errorString();
        return false;
    }
    out.write(QJsonDocument(arr).toJson(QJsonDocument::Compact));
    return out.commit();
}

QList<FlightWatcher::Flight> FlightWatcher::loadPending(const QString &path)
{
    QList<Flight> out;
    QFile in(path);
    if (!in.open(QIODevice::ReadOnly)) {
        return out;
    }
    const QJsonArray arr = QJsonDocument::fromJson(in.readAll()).array();
    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        Flight f;
        f.sysid        = o.value(QStringLiteral("sysid")).toInt();
        f.takeoffAt    = QDateTime::fromString(o.value(QStringLiteral("takeoff_at")).toString(),
                                               Qt::ISODateWithMs);
        f.landingAt    = QDateTime::fromString(o.value(QStringLiteral("landing_at")).toString(),
                                               Qt::ISODateWithMs);
        f.durationS    = o.value(QStringLiteral("duration_s")).toDouble();
        f.maxHeightM   = o.value(QStringLiteral("max_height_m")).toDouble();
        f.maxDistanceM = o.value(QStringLiteral("max_distance_m")).toDouble();
        f.lat          = o.value(QStringLiteral("lat")).toDouble();
        f.lon          = o.value(QStringLiteral("lon")).toDouble();
        f.hasPosition  = o.value(QStringLiteral("has_position")).toBool();
        f.sortieId     = o.value(QStringLiteral("sortie_id")).toString();
        f.recovered    = true;
        if (f.takeoffAt.isValid() && f.landingAt.isValid()) {
            out << f;
        }
    }
    return out;
}

void FlightWatcher::_persistPending(bool closed)
{
    QList<Flight> pending;
    for (auto it = _live.cbegin(); it != _live.cend(); ++it) {
        const Live &live = it.value();
        // Disarmed and waiting for the window to close. A sortie re-armed in
        // the window keeps its last saved landing until it disarms again.
        if (live.armed || !live.takeoffAt.isValid() || !live.landingAt.isValid()) {
            continue;
        }
        Flight f;
        f.sysid        = it.key();
        f.takeoffAt    = live.takeoffAt;
        f.landingAt    = live.landingAt;
        f.durationS    = live.accumulatedS;
        f.maxHeightM   = live.maxHeightM;
        f.maxDistanceM = live.maxDistanceM;
        f.lat          = live.lat;
        f.lon          = live.lon;
        f.hasPosition  = live.hasPosition;
        f.sortieId     = live.sortieId;
        pending << f;
    }
    if (pending.isEmpty() && _armedCount > 0 && !closed) {
        return;     // flying again inside the window: keep what is on disk
    }
    savePending(pendingPath(), pending);
}

void FlightWatcher::_restorePending()
{
    const QList<Flight> left = loadPending(pendingPath());
    if (left.isEmpty()) {
        return;
    }
    // Queued: this runs inside the constructor, before anyone has connected.
    QTimer::singleShot(0, this, [this, left]() {
        for (const Flight &f : left) {
            if (f.durationS >= kMinFlightS) {
                qCDebug(FlightWatcherLog) << "flight recovered from the last run on sysid"
                                          << f.sysid << f.durationS << "s";
                emit flightComplete(f);
            }
        }
        _persistPending();
    });
}
