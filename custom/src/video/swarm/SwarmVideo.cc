/****************************************************************************
 *
 * RotorLab GC (G118): per-aircraft video feeds and the Fly view grid.
 *
 ****************************************************************************/

#include "SwarmVideo.h"

#include <algorithm>
#include <iterator>

#include <QtCore/QApplicationStatic>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSettings>
#include <QtQuick/QQuickItem>

#include "Fact.h"
#include "MultiVehicleManager.h"
#include "QGCCameraManager.h"
#include "QGCCorePlugin.h"
#include "QGCLoggingCategory.h"
#include "QmlObjectListModel.h"
#include "SettingsManager.h"
#include "Vehicle.h"
#include "VideoManager.h"
#include "VideoReceiver.h"
#include "VideoSettings.h"
#include "swarm/SwarmControl.h"

QGC_LOGGING_CATEGORY(SwarmVideoLog, "gcs.custom.swarmvideo")

Q_APPLICATION_STATIC(SwarmVideo, _swarmVideoInstance);

namespace {

constexpr const char *kGroup       = "RotorLabSwarmVideo";
constexpr const char *kEnabledKey  = "enabled";
constexpr const char *kCapKey      = "decodeCap";
constexpr const char *kBindingsKey = "bindings";

QString idText(const QString &uid, const QString &uid2)
{
    if (!uid2.isEmpty()) {
        return QStringLiteral("uid2 %1").arg(uid2);
    }
    if (!uid.isEmpty()) {
        return QStringLiteral("uid %1").arg(uid);
    }
    return QString();
}

} // namespace

SwarmVideo::SwarmVideo(QObject *parent, bool persist)
    : QObject(parent)
    , _persist(persist)
{
    if (_persist) {
        _load();
    }

    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    (void) connect(mvm, &MultiVehicleManager::vehicleAdded, this, &SwarmVideo::_vehicleAdded);
    (void) connect(mvm, &MultiVehicleManager::vehicleRemoved, this, &SwarmVideo::_vehicleRemoved);
    (void) connect(mvm, &MultiVehicleManager::activeVehicleChanged, this, [this](Vehicle *) { refresh(); });
    (void) connect(mvm, &MultiVehicleManager::sysidDuplicateChanged, this, [this](int, bool, const QString &) { refresh(); });
    // M3: whether the active aircraft's own stream is in use decides the recording name
    (void) connect(VideoManager::instance(), &VideoManager::autoStreamConfiguredChanged, this, &SwarmVideo::refresh, Qt::QueuedConnection);
    // M5: the saved source; stream on or off, low latency
    VideoSettings *const vs = SettingsManager::instance()->videoSettings();
    for (Fact *f : { vs->videoSource(), vs->udpUrl(), vs->rtspUrl(), vs->tcpUrl() }) {
        (void) connect(f, &Fact::rawValueChanged, this, [this](const QVariant &) { refresh(); });
    }
    for (Fact *f : { vs->streamEnabled(), vs->lowLatencyMode() }) {
        (void) connect(f, &Fact::rawValueChanged, this, [this](const QVariant &) { _videoSettingsChanged(); });
    }

    // Hardware IDs (AUTOPILOT_VERSION) and names arrive after the connection.
    _tick.setInterval(1000);
    (void) connect(&_tick, &QTimer::timeout, this, &SwarmVideo::refresh);
    _tick.start();

    QmlObjectListModel *const list = mvm->vehicles();
    for (int i = 0; list && i < list->count(); ++i) {
        if (Vehicle *v = qobject_cast<Vehicle *>(list->get(i))) {
            _keys.append(qMakePair(QPointer<Vehicle>(v), _nextKey++));
        }
    }
}

SwarmVideo::~SwarmVideo()
{
    _tick.stop();
    // No call into the core plugin here: at exit it may be gone already. A
    // receiver is stopped (its thread joined) before it is deleted.
    QList<QPointer<VideoReceiver>> all = _idle + _stopping;
    for (auto it = _feeds.begin(); it != _feeds.end(); ++it) {
        if (_stopHook) {
            _stopHook(it->key);
        }
        emit relayFeedReleasing(it->key);
        all.append(it->receiver);
    }
    _feeds.clear();
    for (const QPointer<VideoReceiver> &r : std::as_const(all)) {
        if (!r) {
            continue;
        }
        r->disconnect(this);
        if (r->started()) {
            r->stop();
        }
        r->setSink(nullptr);
        delete r.data();
    }
    _idle.clear();
    _stopping.clear();
}

SwarmVideo *SwarmVideo::instance()
{
    return _swarmVideoInstance();
}

// ---------------------------------------------------------------- settings

void SwarmVideo::_load()
{
    QSettings s;
    s.beginGroup(QLatin1String(kGroup));
    _enabled = s.value(QLatin1String(kEnabledKey), false).toBool();
    _cap = SwarmFeed::clampCap(s.value(QLatin1String(kCapKey), SwarmFeed::kDefaultCap).toInt());
    const QJsonArray array = QJsonDocument::fromJson(s.value(QLatin1String(kBindingsKey)).toByteArray()).array();
    _bindings.clear();
    for (const QJsonValue &v : array) {
        _bindings << SwarmFeed::Binding::fromMap(v.toObject().toVariantMap());
    }
    s.endGroup();
    // M1: saved feeds on one address are kept (the operator fixes them) but
    // never decoded; the plan marks them and the settings list says why.
    for (int i = 0; i < _bindings.size(); ++i) {
        const int other = SwarmFeed::conflictingBinding(_bindings, i);
        if (other >= 0) {
            qCWarning(SwarmVideoLog) << "saved feeds" << SwarmFeed::bindingName(_bindings[i]) << "and"
                                     << SwarmFeed::bindingName(_bindings[other]) << "use one address; neither is decoded";
        }
    }
}

void SwarmVideo::_save()
{
    if (!_persist) {
        return;
    }
    QJsonArray array;
    for (const SwarmFeed::Binding &b : std::as_const(_bindings)) {
        array.append(QJsonObject::fromVariantMap(b.toMap()));
    }
    QSettings s;
    s.beginGroup(QLatin1String(kGroup));
    s.setValue(QLatin1String(kEnabledKey), _enabled);
    s.setValue(QLatin1String(kCapKey), _cap);
    s.setValue(QLatin1String(kBindingsKey), QJsonDocument(array).toJson(QJsonDocument::Compact));
    s.endGroup();
}

void SwarmVideo::setEnabled(bool on)
{
    if (on == _enabled) {
        return;
    }
    _enabled = on;
    _save();
    emit settingsChanged();
    refresh();
}

void SwarmVideo::setDecodeCap(int cap)
{
    cap = SwarmFeed::clampCap(cap);
    if (cap == _cap) {
        return;
    }
    _cap = cap;
    _save();
    emit settingsChanged();
    refresh();
}

QVariantList SwarmVideo::bindings() const
{
    QVariantList out;
    for (const SwarmFeed::Binding &b : _bindings) {
        QVariantMap m = b.toMap();
        m[QStringLiteral("idText")] = b.hasHardwareId() ? idText(b.uid, b.uid2)
                                                        : tr("system ID %1 (no hardware ID yet)").arg(b.sysid);
        m[QStringLiteral("name")] = b.label.isEmpty() ? tr("System ID %1").arg(b.sysid) : b.label;
        const int other = SwarmFeed::conflictingBinding(_bindings, static_cast<int>(out.size()));
        m[QStringLiteral("conflict")] = other >= 0
            ? SwarmFeed::conflictText(SwarmFeed::bindingName(b), SwarmFeed::bindingName(_bindings[other]),
                                      SwarmFeed::endpointOf(SwarmFeed::receiverUri(b)))
            : QString();
        out << m;
    }
    return out;
}

QString SwarmVideo::addBinding(int sysid, const QString &source, const QString &url, const QString &expectedId)
{
    if (sysid < 1 || sysid > 255) {
        return tr("Choose an aircraft or enter a system ID from 1 to 255.");
    }
    const QString problem = SwarmFeed::checkSource(source, url);
    if (!problem.isEmpty()) {
        return problem;
    }

    SwarmFeed::Binding b;
    b.source = source;
    b.url = url.trimmed();
    b.sysid = sysid;
    b.label = SwarmControl::nameFor(sysid);

    // The connected aircraft on this system ID gives its hardware ID, unless
    // two aircraft report it: then the system ID is not one aircraft.
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const v = mvm->getVehicleById(sysid);
    if (v) {
        if (mvm->sysidDuplicate(sysid)) {
            return SwarmFeed::heldText(sysid);
        }
        const SwarmFeed::Aircraft a = _describe(v, _keyFor(v));
        b.uid = a.uid;
        b.uid2 = a.uid2;
        b.label = a.name;
    }
    // The picker's list may be stale; the aircraft must still be the one shown.
    if (!expectedId.isEmpty()) {
        const QString now = !b.uid2.isEmpty() ? b.uid2 : b.uid;
        if (!v || now.compare(expectedId, Qt::CaseInsensitive) != 0) {
            return tr("The aircraft on system ID %1 is not the one shown in the list any more. Choose it again.").arg(sysid);
        }
    }

    for (const SwarmFeed::Binding &other : std::as_const(_bindings)) {
        const bool sameAircraft = b.hasHardwareId() && other.hasHardwareId()
                                  ? (SysidLinkGuard::sameHardware(b.uid, b.uid2, other.uid, other.uid2) == SysidLinkGuard::Same::Yes)
                                  : (!b.hasHardwareId() && !other.hasHardwareId() && other.sysid == b.sysid);
        if (sameAircraft) {
            return tr("%1 already has a feed. Remove that one first.").arg(b.label);
        }
        // M1: by kind and port (UDP, h.265, MPEG-TS) or host and port (TCP, RTSP), not by text
        const SwarmFeed::Endpoint mine = SwarmFeed::endpointOf(SwarmFeed::receiverUri(b));
        if (SwarmFeed::conflicts(mine, SwarmFeed::endpointOf(SwarmFeed::receiverUri(other)))) {
            return SwarmFeed::addressTakenText(SwarmFeed::bindingName(other), mine);
        }
    }

    _bindings << b;
    _save();
    emit settingsChanged();
    refresh();
    return QString();
}

void SwarmVideo::removeBinding(int index)
{
    if (index < 0 || index >= _bindings.size()) {
        return;
    }
    _bindings.removeAt(index);
    _save();
    emit settingsChanged();
    refresh();
}

QVariantList SwarmVideo::connectedAircraft() const
{
    QVariantList out;
    QmlObjectListModel *const list = MultiVehicleManager::instance()->vehicles();
    for (int i = 0; list && i < list->count(); ++i) {
        Vehicle *const v = qobject_cast<Vehicle *>(list->get(i));
        if (!v) {
            continue;
        }
        const SwarmFeed::Aircraft a = _describe(v, _keyFor(v));
        QVariantMap m;
        m[QStringLiteral("sysid")] = a.sysid;
        m[QStringLiteral("name")] = a.name;
        m[QStringLiteral("idText")] = idText(a.uid, a.uid2);
        m[QStringLiteral("hwId")] = !a.uid2.isEmpty() ? a.uid2 : a.uid;
        out << m;
    }
    return out;
}

// ---------------------------------------------------------------- vehicles

void SwarmVideo::_vehicleAdded(Vehicle *vehicle)
{
    if (vehicle && _keyFor(vehicle) == 0) {
        _keys.append(qMakePair(QPointer<Vehicle>(vehicle), _nextKey++));
    }
    refresh();
}

void SwarmVideo::_vehicleRemoved(Vehicle *vehicle)
{
    // This connection is over: its key is never used again, so its receiver
    // stops in refresh and a reconnect starts a new one.
    for (int i = _keys.size() - 1; i >= 0; --i) {
        if (!_keys[i].first || _keys[i].first == vehicle) {
            _keys.removeAt(i);
        }
    }
    refresh();
}

int SwarmVideo::_keyFor(Vehicle *vehicle) const
{
    for (const auto &k : _keys) {
        if (k.first && k.first == vehicle) {
            return k.second;
        }
    }
    return 0;
}

Vehicle *SwarmVideo::_vehicleForKey(int key) const
{
    for (const auto &k : _keys) {
        if (k.second == key) {
            return k.first.data();
        }
    }
    return nullptr;
}

SwarmFeed::Aircraft SwarmVideo::_describe(Vehicle *vehicle, int key) const
{
    if (_describeHook) {
        return _describeHook(vehicle, key);
    }
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmFeed::Aircraft a;
    a.key = key;
    a.sysid = vehicle->id();
    const SysidLinkGuard::Identity id = mvm->sysidIdentity(a.sysid);
    a.uid = id.uid;
    a.uid2 = id.uid2;
    a.name = SwarmControl::nameFor(a.sysid);
    a.held = mvm->sysidDuplicate(a.sysid);
    a.active = (mvm->activeVehicle() == vehicle);
    return a;
}

QList<SwarmFeed::Aircraft> SwarmVideo::_aircraft() const
{
    QList<SwarmFeed::Aircraft> out;
    QmlObjectListModel *const list = MultiVehicleManager::instance()->vehicles();
    for (int i = 0; list && i < list->count(); ++i) {
        Vehicle *const v = qobject_cast<Vehicle *>(list->get(i));
        const int key = v ? _keyFor(v) : 0;
        if (key > 0) {
            out << _describe(v, key);
        }
    }
    return out;
}

// ---------------------------------------------------------------- the plan

void SwarmVideo::refresh()
{
    // Every vehicle in the list has a key (one added before this object).
    QmlObjectListModel *const list = MultiVehicleManager::instance()->vehicles();
    for (int i = 0; list && i < list->count(); ++i) {
        Vehicle *const v = qobject_cast<Vehicle *>(list->get(i));
        if (v && _keyFor(v) == 0) {
            _keys.append(qMakePair(QPointer<Vehicle>(v), _nextKey++));
        }
    }

    const QList<SwarmFeed::Aircraft> aircraft = _aircraft();
    const QString savedUri = _savedUri();
    SwarmFeed::Plan p = SwarmFeed::plan(_bindings, aircraft, _cap, _enabled, savedUri);
    if (SwarmFeed::learnHardwareIds(_bindings, aircraft, p)) {
        _save();
        emit settingsChanged();
        p = SwarmFeed::plan(_bindings, aircraft, _cap, _enabled, savedUri);
    }

    // Round 2, item 4: the recorder learns the new aircraft BEFORE the main
    // view changes source, so its part is closed and its identity set before
    // any packet of the new stream. The gate is asked for only when the main
    // source actually changes.
    const int count = static_cast<int>(aircraft.size());
    auto vehicleStream = [this]() {
        return _vehicleStreamHook ? _vehicleStreamHook() : VideoManager::instance()->autoStreamConfigured();
    };
    const bool follow = p.mainOverride;
    const int recordSysid = follow ? p.activeSysid : 0;      // follow with 0: no aircraft (item 3)
    const bool sourceChanges = (p.mainOverride != _plan.mainOverride) || (p.mainUri != _plan.mainUri)
                               || (p.allowVehicleStream && p.activeSysid != _plan.activeSysid);
    // Round 4, MUST-A: VideoManager's restarts are counted from here, so a
    // restart it makes for the same change in a later slot of the same signal
    // (its own activeVehicleChanged handler) counts too.
    const quint64 restartsBefore = _restartCount();
    _setRecordingTarget(follow, recordSysid, count >= 2, SwarmFeed::recordingTag(p, count, vehicleStream()), sourceChanges);
    const bool gateAsked = _recordingGateAsked;
    _recordingGateAsked = false;

    // The relay lets go of the main receiver's tap before the main view moves:
    // from a bound feed, and from the active aircraft's own stream.
    for (const SwarmFeed::Tile &old : std::as_const(_plan.tiles)) {
        const bool ownStream = old.active && _plan.allowVehicleStream;
        if (old.state != SwarmFeed::State::Main && !ownStream) {
            continue;
        }
        const bool stays = std::any_of(p.tiles.cbegin(), p.tiles.cend(), [&old, &p, ownStream](const SwarmFeed::Tile &t) {
            if (t.key != old.key || t.state != old.state || t.uri != old.uri) {
                return false;
            }
            return !ownStream || (t.active && p.allowVehicleStream);
        });
        if (!stays) {
            emit relayFeedReleasing(old.key);
        }
    }

    _apply(p);
    // Round 3 MUST-1 and round 4 MUST-A: decided once every slot of the
    // change has run. If the main video went on as it was (no restart), the
    // gate is released so the next keyframe of the same stream opens the new
    // part; after a restart the old stream stays dropped.
    // Round 5, MUST-1: an undecided gate keeps the EARLIEST restart count
    // (a restart since any undecided ask keeps the old stream dropped), and is
    // decided only once no active change is owed: while the active aircraft
    // was removed but MultiVehicleManager has not named the next one (its
    // phase 2, 20 ms later), VideoManager still holds the departed aircraft.
    if (gateAsked && !_gateWaiting) {
        _gateWaiting = true;
        _gateRestartsBefore = restartsBefore;
    }
    if (_gateWaiting && _activeSettled()) {
        const quint64 ask = ++_gateAsk;
        QTimer::singleShot(0, this, [this, ask]() {
            if (ask != _gateAsk || !_gateWaiting || !_activeSettled()) {
                return;         // a newer refresh decides
            }
            _gateWaiting = false;
            emit recordingGateDecided(_restartCount() == _gateRestartsBefore);
        });
    }

    // Item 4 (M3): the name only while the main view shows that aircraft's own
    // video; the aircraft's own stream is known in use only now.
    _setRecordingTarget(follow, recordSysid, count >= 2, SwarmFeed::recordingTag(p, count, vehicleStream()), false);
    emit relayChanged();
}

// ---------------------------------------------------------------- the relay

QList<SwarmVideo::RelayRow> SwarmVideo::relayRows() const
{
    QList<RelayRow> rows;
    for (const SwarmFeed::Tile &t : std::as_const(_plan.tiles)) {
        RelayRow row;
        row.key = t.key;
        row.sysid = t.sysid;
        row.name = t.name;
        row.active = t.active;
        Vehicle *const v = _vehicleForKey(t.key);
        row.armed = v && v->armed();
        row.state = t.state;
        row.uri = t.uri;
        if (t.state == SwarmFeed::State::Decode) {
            row.receiver = _feeds.value(t.key).receiver;
        }
        if (t.active && _plan.allowVehicleStream && v) {
            // No bound feed: the main view may show the aircraft's own stream.
            const QString own = _ownStream(v);
            if (!own.isEmpty()) {
                row.ownStream = true;
                row.uri = own;
                row.mustBind = !_ownStreamIsItsOwn(t.key, own);
            }
        }
        rows << row;
    }
    return rows;
}

bool SwarmVideo::_ownStreamIsItsOwn(int key, const QString &uri) const
{
    // UDP and MPEG-TS listen on a port: a silent aircraft's packets can take
    // the stream over. Only an address GC connects to can be one aircraft's.
    const SwarmFeed::Endpoint mine = SwarmFeed::endpointOf(uri);
    if (!mine.valid() || (mine.kind != SwarmFeed::Endpoint::Kind::Rtsp && mine.kind != SwarmFeed::Endpoint::Kind::Tcp)) {
        return false;
    }
    for (const SwarmFeed::Tile &other : std::as_const(_plan.tiles)) {
        if (other.key == key) {
            continue;
        }
        if (other.state == SwarmFeed::State::Held) {
            return false;       // two aircraft behind one system ID: one is unseen
        }
        QStringList theirs;
        if (other.binding >= 0 && other.binding < _bindings.size()) {
            theirs << SwarmFeed::receiverUri(_bindings[other.binding]);
        }
        if (Vehicle *const v = _vehicleForKey(other.key)) {
            theirs << _announcedStream(v);
        }
        theirs.removeAll(QString());
        if (theirs.isEmpty()) {
            return false;       // not accounted for: it may use this very camera
        }
        for (const QString &address : std::as_const(theirs)) {
            const SwarmFeed::Endpoint e = SwarmFeed::endpointOf(address);
            if (!e.valid() || address == uri || SwarmFeed::conflicts(mine, e)) {
                return false;
            }
        }
    }
    return true;
}

QString SwarmVideo::_ownStream(Vehicle *vehicle) const
{
    if (_ownStreamHook) {
        return _ownStreamHook(vehicle);
    }
    return VideoManager::instance()->ownStreamUri(vehicle);
}

QString SwarmVideo::_announcedStream(Vehicle *vehicle) const
{
    if (_announcedStreamHook) {
        return _announcedStreamHook(vehicle);
    }
    QGCCameraManager *const cameras = vehicle->cameraManager();
    return cameras ? VideoManager::streamUri(cameras->currentStreamInstance()) : QString();
}

void SwarmVideo::setRelayDemand(const QSet<int> &keys)
{
    if (keys == _relayDemand) {
        return;
    }
    const QSet<int> before = _relayDemand;
    _relayDemand = keys;
    if (_startHook) {
        return;
    }
    for (auto it = _feeds.begin(); it != _feeds.end(); ++it) {
        const bool wanted = _relayDemand.contains(it.key());
        if (wanted && !it->receiver) {
            _startFeed(*it);
        } else if (!wanted && before.contains(it.key()) && it->receiver && !it->item) {
            _releaseView(*it);      // only the relay kept it running
        }
    }
    _publishTiles();
}

void SwarmVideo::_setRecordingTarget(bool follow, int sysid, bool swarm, const QString &tag, bool gate)
{
    if (!_mainHook) {
        VideoManager::instance()->setRecordingTag(tag);
    }
    if (follow == _recordingFollow && sysid == _recordingSysid && swarm == _recordingSwarm && tag == _recordingTag) {
        return;
    }
    const bool aircraftChanged = (follow != _recordingFollow) || (sysid != _recordingSysid);
    _recordingFollow = follow;
    _recordingSysid = sysid;
    _recordingSwarm = swarm;
    _recordingTag = tag;
    _recordingGate = gate && aircraftChanged;
    _recordingGateAsked = _recordingGate;
    emit recordingTargetChanged();
    _recordingGate = false;
}

bool SwarmVideo::_activeSettled() const
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const active = mvm->activeVehicle();
    if (!active) {
        return true;
    }
    QmlObjectListModel *const list = mvm->vehicles();
    for (int i = 0; list && i < list->count(); ++i) {
        if (list->get(i) == active) {
            return true;
        }
    }
    return false;               // removed, the next active vehicle not named yet
}

quint64 SwarmVideo::_restartCount() const
{
    return _restartCountHook ? _restartCountHook() : VideoManager::instance()->restartCount();
}

QString SwarmVideo::_savedUri() const
{
    if (_savedUriHook) {
        return _savedUriHook();
    }
    VideoSettings *const vs = SettingsManager::instance()->videoSettings();
    return SwarmFeed::savedSourceUri(vs->videoSource()->rawValue().toString(), vs->udpUrl()->rawValue().toString(),
                                     vs->rtspUrl()->rawValue().toString(), vs->tcpUrl()->rawValue().toString());
}

bool SwarmVideo::_streamEnabled() const
{
    return SettingsManager::instance()->videoSettings()->streamEnabled()->rawValue().toBool();
}

void SwarmVideo::_videoSettingsChanged()
{
    // Stream off stops every tile; low latency is read when a receiver
    // binds, so running tiles start again with the new setting.
    for (auto it = _feeds.begin(); it != _feeds.end(); ++it) {
        if (_startHook) {
            continue;
        }
        _releaseView(*it);
        _startFeed(*it);
    }
    _publishTiles();
    emit relayChanged();
}

QString SwarmVideo::_portInUseText(const Feed &feed) const
{
    // Say so when GC itself holds the address, naming who.
    const SwarmFeed::Endpoint mine = SwarmFeed::endpointOf(feed.uri);
    if (!_plan.mainUri.isEmpty() && SwarmFeed::conflicts(mine, SwarmFeed::endpointOf(_plan.mainUri))) {
        return tr("%1 is in use by the main video in GC (%2)").arg(SwarmFeed::endpointText(mine), _plan.activeName);
    }
    for (auto it = _feeds.constBegin(); it != _feeds.constEnd(); ++it) {
        if (it->key != feed.key && SwarmFeed::conflicts(mine, SwarmFeed::endpointOf(it->uri))) {
            for (const SwarmFeed::Tile &t : _plan.tiles) {
                if (t.key == it->key) {
                    return tr("%1 is in use by %2's feed in GC").arg(SwarmFeed::endpointText(mine), t.name);
                }
            }
        }
    }
    return QString();
}

void SwarmVideo::_apply(const SwarmFeed::Plan &p)
{
    const bool wasAvailable = gridAvailable();
    _plan = p;

    // The tiles' receivers: one per wanted feed, none for anything else.
    QHash<int, QString> wanted;
    for (const SwarmFeed::Tile &t : std::as_const(p.tiles)) {
        if (t.state == SwarmFeed::State::Decode && !t.uri.isEmpty()) {
            wanted.insert(t.key, t.uri);
        }
    }
    const QList<int> running = _feeds.keys();
    for (const int key : running) {
        const auto it = wanted.constFind(key);
        if (it == wanted.constEnd() || it.value() != _feeds.value(key).uri) {
            qCDebug(SwarmVideoLog) << "feed stops" << key;
            _stopFeed(_feeds.take(key));
        }
    }
    // The main view: the active aircraft's own feed, or exactly as before.
    // After the stops above and before the starts below, so a feed moving
    // between a tile and the main view never has two receivers on its port.
    if (_mainHook) {
        _mainHook(p);
    } else {
        // M2: the active aircraft's own stream never on an address bound to another aircraft
        const QList<SwarmFeed::Binding> bindings = _bindings;
        const int own = p.activeBinding;
        const QString name = p.activeName;
        QStringList key;
        for (const SwarmFeed::Binding &b : bindings) {
            key << SwarmFeed::receiverUri(b);
        }
        key << QString::number(own) << name;
        (void) VideoManager::instance()->setFeedOverride(
            p.mainOverride, p.mainUri, p.mainText, p.allowVehicleStream,
            [bindings, own, name](const QString &uri) { return SwarmFeed::vehicleStreamRefusal(bindings, own, name, uri); },
            key.join(QLatin1Char('|')));
    }

    for (auto it = wanted.constBegin(); it != wanted.constEnd(); ++it) {
        if (_feeds.contains(it.key())) {
            continue;
        }
        Feed f;
        f.key = it.key();
        f.uri = it.value();
        f.item = _views.value(it.key());     // the tile may show already
        for (const SwarmFeed::Tile &t : std::as_const(p.tiles)) {
            if (t.key == f.key) {
                f.sysid = t.sysid;
            }
        }
        qCDebug(SwarmVideoLog) << "feed starts" << f.key << "system ID" << f.sysid << VideoReceiver::redactedUri(f.uri);
        _feeds.insert(f.key, f);
        _startFeed(_feeds[f.key]);
    }

    // Views of tiles that are gone (their QML goes with them).
    for (auto v = _views.begin(); v != _views.end();) {
        bool shown = false;
        for (const SwarmFeed::Tile &t : std::as_const(p.tiles)) {
            shown |= (t.key == v.key());
        }
        v = (shown && !v->isNull()) ? std::next(v) : _views.erase(v);
    }

    if (wasAvailable && !gridAvailable() && _gridShown) {
        _gridShown = false;
        emit gridShownChanged();
    }
    _publishTiles();
}

void SwarmVideo::_publishTiles()
{
    QVariantList rows;
    for (const SwarmFeed::Tile &t : std::as_const(_plan.tiles)) {
        QVariantMap m;
        m[QStringLiteral("key")] = t.key;
        m[QStringLiteral("sysid")] = t.sysid;
        m[QStringLiteral("name")] = t.name;
        m[QStringLiteral("active")] = t.active;
        m[QStringLiteral("state")] = SwarmFeed::stateKey(t.state);
        m[QStringLiteral("text")] = t.text;
        m[QStringLiteral("note")] = t.note;
        bool decoding = false;
        QString status = t.text;
        if (t.state == SwarmFeed::State::Decode) {
            const Feed f = _feeds.value(t.key);
            decoding = f.decoding;
            QString why = f.receiver ? f.receiver->receiveStatusText() : QString();
            if (f.receiver && f.receiver->receiveStatus() == VideoReceiver::RECEIVE_STATUS_PORT_IN_USE) {
                const QString inGc = _portInUseText(f);
                why = inGc.isEmpty() ? why : inGc;
            }
            if (!_streamEnabled()) {
                status = tr("Video disabled");
            } else {
                status = decoding ? tr("Live") : (why.isEmpty() ? tr("No video") : why);
            }
        }
        m[QStringLiteral("decoding")] = decoding;
        m[QStringLiteral("status")] = status;
        rows << m;
    }
    // Sorted by connection, not active first: a change of the active
    // aircraft must not rebuild the grid and restart every tile's receiver.
    QList<int> sorted;
    for (const SwarmFeed::Tile &t : std::as_const(_plan.tiles)) {
        sorted << t.key;
    }
    std::sort(sorted.begin(), sorted.end());
    QVariantList keys;
    for (const int k : std::as_const(sorted)) {
        keys << k;
    }
    if (keys != _tileKeys) {
        _tileKeys = keys;
        emit tileKeysChanged();
    }
    if (rows != _tileRows) {
        _tileRows = rows;
        ++_revision;
        emit tilesChanged();
    }
}

QVariantMap SwarmVideo::tile(int key) const
{
    for (const QVariant &row : _tileRows) {
        const QVariantMap m = row.toMap();
        if (m.value(QStringLiteral("key")).toInt() == key) {
            return m;
        }
    }
    return QVariantMap();
}

void SwarmVideo::setGridShown(bool shown)
{
    shown = shown && gridAvailable();
    if (shown != _gridShown) {
        _gridShown = shown;
        emit gridShownChanged();
    }
}

bool SwarmVideo::activateTile(int key)
{
    // Only the very same connection the tile shows; never a replacement.
    Vehicle *const v = _vehicleForKey(key);
    if (!v) {
        return false;
    }
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    bool connected = false;
    QmlObjectListModel *const list = mvm->vehicles();
    for (int i = 0; list && i < list->count(); ++i) {
        if (list->get(i) == v) {
            connected = true;
        }
    }
    if (!connected) {
        return false;
    }
    // G116's active-vehicle change: choosing the aircraft is the operator's
    // confirmation, so a joystick hold after a removal is released here too.
    mvm->setActiveVehicle(v);
    return true;
}

// ---------------------------------------------------------------- receivers

void SwarmVideo::attachTileView(int key, QQuickItem *item)
{
    if (!item) {
        return;
    }
    // The view is kept by key, so a feed made later for this tile finds it.
    _views.insert(key, QPointer<QQuickItem>(item));
    (void) connect(item, &QObject::destroyed, this, [this, key, raw = static_cast<QObject *>(item)]() {
        // The item and its video sink are gone: never decode into it again.
        const auto v = _views.constFind(key);
        if (v != _views.constEnd() && (v->isNull() || static_cast<QObject *>(v->data()) == raw)) {
            _views.remove(key);
        }
        auto it = _feeds.find(key);
        if (it != _feeds.end() && (it->item.isNull() || static_cast<QObject *>(it->item.data()) == raw)) {
            if (_relayDemand.contains(key)) {
                _detachSink(*it);       // the relay goes on receiving
            } else {
                _releaseView(*it);
            }
            it->item = nullptr;
            _publishTiles();
        }
    });
    auto it = _feeds.find(key);
    if (it == _feeds.end()) {
        return;     // not decoded now; the tile shows its text
    }
    if (it->item == item) {
        return;
    }
    if (_relayDemand.contains(key) && it->receiver) {
        _detachSink(*it);
    } else if (it->item || it->receiver) {
        _releaseView(*it);
    }
    it->item = item;
    _startFeed(*it);
}

void SwarmVideo::detachTileView(int key, QQuickItem *item)
{
    const auto v = _views.constFind(key);
    if (v != _views.constEnd() && (!item || v->data() == item || v->isNull())) {
        _views.remove(key);
    }
    auto it = _feeds.find(key);
    if (it == _feeds.end() || (item && it->item && it->item != item)) {
        return;
    }
    if (_relayDemand.contains(key)) {
        _detachSink(*it);
    } else {
        _releaseView(*it);
    }
    it->item = nullptr;
    _publishTiles();
}

uint32_t SwarmVideo::_timeoutFor(const QString &uri) const
{
    if (uri.startsWith(QStringLiteral("rtsp"), Qt::CaseInsensitive)) {
        return SettingsManager::instance()->videoSettings()->rtspTimeout()->rawValue().toUInt();
    }
    return 3;
}

void SwarmVideo::_startFeed(Feed &feed)
{
    if (_startHook) {
        _startHook(feed.key, feed.uri);
        return;
    }
    // Nothing to decode into until the grid shows the tile, unless the relay
    // forwards this feed; nothing at all while video is turned off in the
    // settings.
    if (feed.receiver) {
        _attachSink(feed);      // a receiver kept for the relay gets its tile
        return;
    }
    if ((!feed.item && !_relayDemand.contains(feed.key)) || !_streamEnabled()) {
        return;
    }
    _bindView(feed);
}

void SwarmVideo::_stopFeed(Feed feed)
{
    if (_stopHook) {
        emit relayFeedReleasing(feed.key);
        _stopHook(feed.key);
        return;
    }
    _releaseView(feed);
}

void SwarmVideo::_bindView(Feed &feed)
{
    VideoReceiver *const r = _takeReceiver();
    if (!r) {
        qCWarning(SwarmVideoLog) << "no video receiver in this build";
        return;
    }
    r->setName(QStringLiteral("swarmFeed%1").arg(feed.key));
    r->setUri(feed.uri);
    r->setLowLatency(SettingsManager::instance()->videoSettings()->lowLatencyMode()->rawValue().toBool());
    void *sink = nullptr;
    if (feed.item) {
        r->setWidget(feed.item);
        sink = QGCCorePlugin::instance()->createVideoSink(feed.item, r);
        if (!sink) {
            qCWarning(SwarmVideoLog) << "tile" << feed.key << "has no video sink";
            r->setWidget(nullptr);
            if (!_relayDemand.contains(feed.key)) {
                _returnReceiver(r);
                return;
            }
        } else {
            r->setSink(sink);
        }
    }
    feed.receiver = r;
    feed.sink = sink;
    feed.starting = true;
    r->start(_timeoutFor(feed.uri));
}

void SwarmVideo::_attachSink(Feed &feed)
{
    VideoReceiver *const r = feed.receiver.data();
    if (!r || feed.sink || !feed.item) {
        return;
    }
    r->setWidget(feed.item);
    void *const sink = QGCCorePlugin::instance()->createVideoSink(feed.item, r);
    if (!sink) {
        qCWarning(SwarmVideoLog) << "tile" << feed.key << "has no video sink";
        r->setWidget(nullptr);
        return;
    }
    r->setSink(sink);
    feed.sink = sink;
    if (r->started()) {
        r->startDecoding(sink);
    }
}

void SwarmVideo::_detachSink(Feed &feed)
{
    VideoReceiver *const r = feed.receiver.data();
    feed.decoding = false;
    if (!feed.sink) {
        return;
    }
    if (r) {
        r->stopDecoding();
    }
    QGCCorePlugin::instance()->releaseVideoSink(feed.sink);
    feed.sink = nullptr;
    if (r) {
        r->setSink(nullptr);
        r->setWidget(nullptr);
    }
}

void SwarmVideo::_releaseView(Feed &feed)
{
    VideoReceiver *const r = feed.receiver.data();
    if (r) {
        emit relayFeedReleasing(feed.key);      // before the receiver stops
    }
    feed.receiver = nullptr;
    feed.decoding = false;
    const bool running = r && (r->started() || feed.starting);
    feed.starting = false;
    if (feed.sink) {
        QGCCorePlugin::instance()->releaseVideoSink(feed.sink);
        feed.sink = nullptr;
    }
    if (!r) {
        return;
    }
    if (running) {
        _stopping.append(QPointer<VideoReceiver>(r));
        r->stop();      // onStopComplete returns it to the pool
    } else {
        _returnReceiver(r);
    }
}

VideoReceiver *SwarmVideo::_takeReceiver()
{
    while (!_idle.isEmpty()) {
        const QPointer<VideoReceiver> r = _idle.takeLast();
        if (r) {
            return r.data();
        }
    }
    VideoReceiver *const r = _receiverFactory ? _receiverFactory() : QGCCorePlugin::instance()->createVideoReceiver(nullptr);
    if (r) {
        _wireReceiver(r);
    }
    return r;
}

void SwarmVideo::_returnReceiver(VideoReceiver *r)
{
    if (!r) {
        return;
    }
    _stopping.removeAll(QPointer<VideoReceiver>(r));
    r->setSink(nullptr);
    r->setWidget(nullptr);
    r->setUri(QString());
    r->setStarted(false);
    if (_idle.size() >= _cap) {
        r->deleteLater();       // stopped: no thread left behind
        return;
    }
    _idle.append(QPointer<VideoReceiver>(r));
}

SwarmVideo::Feed *SwarmVideo::_feedFor(VideoReceiver *r)
{
    for (auto it = _feeds.begin(); it != _feeds.end(); ++it) {
        if (it->receiver == r) {
            return &it.value();
        }
    }
    return nullptr;
}

void SwarmVideo::_wireReceiver(VideoReceiver *r)
{
    (void) connect(r, &VideoReceiver::onStartComplete, this, [this, r](VideoReceiver::STATUS status) {
        Feed *const f = _feedFor(r);
        if (!f) {
            // Released while it was starting: stop it now if it did start.
            if (status == VideoReceiver::STATUS_OK) {
                r->setStarted(true);
                if (!_stopping.contains(QPointer<VideoReceiver>(r))) {
                    _stopping.append(QPointer<VideoReceiver>(r));
                }
                r->stop();
            }
            return;
        }
        f->starting = false;
        if (status == VideoReceiver::STATUS_OK) {
            r->setStarted(true);
            if (f->sink) {
                r->startDecoding(f->sink);
            }
        } else if (status != VideoReceiver::STATUS_INVALID_URL && status != VideoReceiver::STATUS_NOT_IMPLEMENTED
                   && status != VideoReceiver::STATUS_INVALID_STATE) {
            // Try again in a second while the feed is still wanted.
            const int key = f->key;
            QTimer::singleShot(1000, this, [this, key, r = QPointer<VideoReceiver>(r)]() {
                auto it = _feeds.find(key);
                if (r && it != _feeds.end() && it->receiver == r && !r->started() && (it->sink || _relayDemand.contains(key))) {
                    it->starting = true;
                    r->start(_timeoutFor(it->uri));
                }
            });
        }
    });
    (void) connect(r, &VideoReceiver::onStopComplete, this, [this, r](VideoReceiver::STATUS) {
        r->setStarted(false);
        if (_stopping.contains(QPointer<VideoReceiver>(r))) {
            _returnReceiver(r);
            return;
        }
        // Stopped by itself (end of stream, timeout): restart while wanted.
        Feed *const f = _feedFor(r);
        if (f) {
            f->decoding = false;
            const int key = f->key;
            QTimer::singleShot(1000, this, [this, key, r = QPointer<VideoReceiver>(r)]() {
                auto it = _feeds.find(key);
                if (r && it != _feeds.end() && it->receiver == r && !r->started() && (it->sink || _relayDemand.contains(key))) {
                    it->starting = true;
                    r->start(_timeoutFor(it->uri));
                }
            });
            _publishTiles();
        }
    });
    (void) connect(r, &VideoReceiver::decodingChanged, this, [this, r](bool active) {
        if (Feed *const f = _feedFor(r)) {
            f->decoding = active;
            _publishTiles();
        }
    });
    (void) connect(r, &VideoReceiver::receiveStatusChanged, this, [this, r](VideoReceiver::RECEIVE_STATUS, const QString &) {
        if (_feedFor(r)) {
            _publishTiles();
        }
    });
}
