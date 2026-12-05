/****************************************************************************
 *
 * RotorLab GC - G118: the per-aircraft live relay.
 *
 ****************************************************************************/

#include "SwarmRelay.h"

#include "BitrateGuard.h"
#include "FleetLiveTransport.h"
#include "LiveSession.h"
#include "RelayPipeline.h"
#include "VideoRelay.h"

#include "fleet/FleetStore.h"
#include "fleet/FleetTelemetry.h"

#include "VideoReceiver.h"

#include <QtCore/QPointer>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QVariantMap>

#include <algorithm>
#include <memory>

namespace {

/// An ended stream's session and transport live this long, so its DELETE can
/// leave (LiveSession gives it 5 s).
constexpr int kRetireMs = 6000;

/// The session goes before the transport it uses.
class Wire : public QObject
{
public:
    explicit Wire(LiveTransport *t)
        : transport(t)
        , session(std::make_unique<LiveSession>(t))
    {
    }
    std::unique_ptr<LiveTransport> transport;
    std::unique_ptr<LiveSession> session;
};

QString levelName(RelayQuality q)
{
    switch (q) {
    case RelayQuality::Low:    return VideoRelay::tr("Low");
    case RelayQuality::Medium: return VideoRelay::tr("Medium");
    case RelayQuality::Full:   break;
    }
    return VideoRelay::tr("Full");
}

} // namespace

/// One aircraft's stream. A QObject so that what is queued for it goes with it.
struct SwarmRelay::Stream : public QObject
{
    int key = 0;
    QString name;
    QString vehicle;                ///< fixed for the stream's life
    QString flightRef;
    QThread thread;
    RelayPipeline *pipeline = nullptr;
    Wire *wire = nullptr;
    LiveSession *session = nullptr;
    VideoPacketTap *tap = nullptr;  ///< attached while not null
    QString source;
    RelayQuality quality = RelayQuality::Low;
    EncoderChoice encoder;
    BitrateGuard guard;
    bool videoSeen = false;
    bool active = false;            ///< the active aircraft's, at the last sync
    qint64 overSinceMs = -1;        ///< Full: over the budget since
};

SwarmRelay::SwarmRelay(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<LiveFragment>("LiveFragment");
    _factory = []() -> LiveTransport * { return new FleetLiveTransport(); };
    _clock.start();
    _capTimer.setSingleShot(true);
    connect(&_capTimer, &QTimer::timeout, this, [this]() {
        // Another station's streams, or ones the server still holds, may be gone by now.
        if (!_capped.isEmpty()) {
            ++_capRetryIndex;
            _capped.clear();
            _requestSync();
        }
    });
}

SwarmRelay::~SwarmRelay()
{
    const QList<int> keys = _streams.keys();
    for (const int key : keys) {
        _end(key, false);
    }
}

// ---------------------------------------------------------------- the feeds

int SwarmRelay::rosterId(const QVariantList &roster, const QString &name)
{
    // Only a name that is exactly one aircraft of the roster: a wrong label is
    // worse than none. The station's crew screen names one aircraft for every
    // flight, which says nothing about which of several this is.
    int found = 0;
    for (const QVariant &v : roster) {
        const QVariantMap m = v.toMap();
        if (!name.isEmpty() && m.value(QStringLiteral("name")).toString().compare(name, Qt::CaseInsensitive) == 0) {
            if (found != 0) {
                return 0;
            }
            found = m.value(QStringLiteral("id")).toInt();
        }
    }
    return std::max(0, found);
}

QString SwarmRelay::skipReason(SwarmFeed::State state, int sysid, int decodeCap)
{
    switch (state) {
    case SwarmFeed::State::Main:
    case SwarmFeed::State::Decode:
        return QString();
    case SwarmFeed::State::OverCap:
        return tr("it is over the %1 feed decode limit").arg(decodeCap);
    case SwarmFeed::State::Held:
        return tr("two aircraft report system ID %1").arg(sysid);
    case SwarmFeed::State::Waiting:
        return tr("it has not reported its hardware ID yet");
    case SwarmFeed::State::Uncertain:
        return tr("GC cannot confirm that its feed is its own");
    case SwarmFeed::State::OtherAircraft:
        return tr("the feed on system ID %1 belongs to another aircraft").arg(sysid);
    case SwarmFeed::State::NoFeed:
        break;
    }
    return tr("no feed is bound to it");
}

QList<SwarmRelay::Feed> SwarmRelay::feedsFrom(const QList<SwarmVideo::RelayRow> &rows, VideoReceiver *mainReceiver,
                                              int decodeCap, const QVariantList &roster)
{
    QList<Feed> out;
    for (const SwarmVideo::RelayRow &row : rows) {
        Feed f;
        f.key = row.key;
        f.sysid = row.sysid;
        f.name = row.name;
        f.active = row.active;
        f.armed = row.armed;
        f.skip = skipReason(row.state, row.sysid, decodeCap);
        const bool unbound = row.state == SwarmFeed::State::NoFeed || row.state == SwarmFeed::State::OtherAircraft;
        if (row.ownStream) {
            // The main view shows the active aircraft's own camera stream.
            f.skip = row.mustBind ? bindReason() : QString();
        } else if (row.active && unbound) {
            f.skip = noStreamReason();
        }
        f.vehicle = FleetTelemetry::reportedVehicle(row.sysid);
        f.aircraftId = rosterId(roster, f.vehicle);
        const QJsonObject state = FleetStore::flightState(row.sysid);
        f.flightActive = state.value(QStringLiteral("active")).toBool();
        f.flightRef = state.value(QStringLiteral("ref")).toString();
        if (f.skip.isEmpty()) {
            f.source = VideoReceiver::redactedUri(row.uri);
            VideoReceiver *const r = (row.state == SwarmFeed::State::Main || row.ownStream) ? mainReceiver
                                                                                          : row.receiver.data();
            if (r && !row.uri.isEmpty() && r->publishesFrom(row.uri)) {
                f.tap = r->packetTap();
            }
        }
        out << f;
    }
    return out;
}

// ---------------------------------------------------------------- sync

QString SwarmRelay::budgetReason(int budgetMbps)
{
    return tr("it does not fit the %1 Mb/s bandwidth budget").arg(budgetMbps);
}

QString SwarmRelay::streamCapReason()
{
    return tr("the Fleet Server allows no more live streams from this station; GC tries again when another one ends, and about once a minute");
}

QString SwarmRelay::sameNameReason(const QString &other, int otherSysid, const QString &vehicle)
{
    return tr("%1 on system ID %2 is forwarded under the same name, %3").arg(other).arg(otherSysid).arg(vehicle);
}

QString SwarmRelay::bindReason()
{
    return tr("bind this feed to forward it");
}

QString SwarmRelay::noStreamReason()
{
    return tr("no feed is bound to it and the main view shows no camera stream of its own");
}

QString SwarmRelay::encoderReason()
{
    return tr("this computer cannot encode fast enough");
}

void SwarmRelay::sync(const QList<Feed> &feeds, const Settings &settings)
{
    _syncPosted = false;
    const int budgetMbps = clampBudget(settings.budgetMbps);

    // Sessions that stopped for good since the last look.
    QList<int> keys = _streams.keys();
    for (const int key : std::as_const(keys)) {
        Stream *const s = _streams.value(key);
        if (s->session->state() != LiveSession::State::Stopped) {
            continue;
        }
        const bool capped = s->session->streamCapped();
        const QString why = s->session->stopReason();
        _end(key, false);
        if (capped) {
            _addCapped(key);
        } else {
            _failed.insert(key, why);
        }
    }

    QHash<int, Feed> byKey;
    for (const Feed &f : feeds) {
        byKey.insert(f.key, f);
    }
    _total = int(feeds.size());
    _names.clear();
    for (const Feed &f : feeds) {
        _names.insert(f.key, f.name);
    }
    for (auto it = _failed.begin(); it != _failed.end();) {
        it = byKey.contains(it.key()) ? std::next(it) : _failed.erase(it);
    }
    const QList<int> capped = _capped.values();
    for (const int key : capped) {
        if (!byKey.contains(key)) {
            _capped.remove(key);
        }
    }
    // A departed aircraft never goes live again here: it does not hold the
    // cap retry back-off up (relay review round 2).
    const QList<int> wasCapped = _wasCapped.values();
    for (const int key : wasCapped) {
        if (!byKey.contains(key)) {
            _wasCapped.remove(key);
        }
    }
    if (_wasCapped.isEmpty() && _capped.isEmpty()) {
        _capRetryIndex = 0;
    }

    // A gone, held or replaced aircraft's stream ends; so does one whose report
    // name changed, unless it is armed and its flight has not taken a name yet.
    keys = _streams.keys();
    for (const int key : std::as_const(keys)) {
        const auto it = byKey.constFind(key);
        if (it == byKey.constEnd() || !it->skip.isEmpty()) {
            _end(key, false);
        } else if (it->vehicle != _streams.value(key)->vehicle && !(it->armed && !it->flightActive)) {
            qCInfo(VideoRelayLog) << "aircraft" << it->sysid << "is reported under a new name: a new live stream";
            _end(key, false);
        }
    }

    QList<Feed> order = feeds;
    std::stable_sort(order.begin(), order.end(), [this](const Feed &a, const Feed &b) {
        if (a.active != b.active) {
            return a.active;
        }
        if (_streams.contains(a.key) != _streams.contains(b.key)) {
            return _streams.contains(a.key);
        }
        if (a.sysid != b.sysid) {
            return a.sysid < b.sysid;
        }
        return a.key < b.key;
    });

    // Who can be forwarded at all, under which name.
    struct Candidate
    {
        Feed feed;
        QString vehicle;
        QualityOffer offer;
    };
    QList<Candidate> candidates;
    QList<Note> notes;
    QHash<QString, Feed> takenNames;     ///< report name: the aircraft forwarded under it
    for (const Feed &f : std::as_const(order)) {
        const auto note = [&notes, &f](const QString &why) { notes << Note{f.key, f.name, why}; };
        if (!f.skip.isEmpty()) {
            note(f.skip);
            continue;
        }
        Stream *const s = _streams.value(f.key);
        const QString vehicle = s ? s->vehicle : f.vehicle;
        if (vehicle.isEmpty()) {
            note(tr("it has no name yet"));
            continue;
        }
        const auto codec = _codecs.constFind(f.key);
        const bool known = codec != _codecs.constEnd() && codec->first == f.source;
        const QualityOffer offer = QualityOffer::compute(known ? codec->second : VideoTapCodec::H264, known,
                                                         settings.encoder.ok);
        QString why;
        if (!offer.relayAllowed) {
            why = offer.reason;
        } else if (_failed.contains(f.key)) {
            why = _failed.value(f.key);
        } else if (takenNames.contains(vehicle)) {
            // One name is one stream on the server: a second would end the first.
            const Feed &first = takenNames.value(vehicle);
            why = sameNameReason(first.name, first.sysid, vehicle);
        }
        if (!why.isEmpty()) {
            _end(f.key, false);
            if (takenNames.contains(vehicle)) {
                // The two may share a name: say which aircraft is meant.
                notes << Note{f.key, tr("%1 on system ID %2").arg(f.name).arg(f.sysid), why};
            } else {
                note(why);
            }
            continue;
        }
        takenNames.insert(vehicle, f);
        candidates << Candidate{f, vehicle, offer};
    }

    const bool several = candidates.size() > 1;
    const double budget = budgetMbps * 1e6;
    double used = 0;
    QSet<int> wanted;
    for (const Candidate &c : std::as_const(candidates)) {
        const Feed &f = c.feed;
        RelayQuality q = several ? settings.swarmQuality
                                 : (settings.stationQualitySet ? settings.stationQuality : c.offer.lowest());
        if (!c.offer.offers(q)) {
            q = c.offer.lowest();
        }
        if (q == RelayQuality::Medium && _steppedDown.contains(f.key) && c.offer.offers(RelayQuality::Low)) {
            q = RelayQuality::Low;
        }
        Stream *s = _streams.value(f.key);
        if (_capped.contains(f.key)) {
            wanted.insert(f.key);
            notes << Note{f.key, f.name, streamCapReason()};
            continue;
        }
        const double cost = q == RelayQuality::Full ? _fullCost(f.key) : double(VideoRelay::guardCap(q));
        // A measured Full stream already running gets the guard's 10 percent of
        // room, and is given up only when it stays over.
        const bool runningFull = s && q == RelayQuality::Full;
        const double room = runningFull ? budget * BitrateGuard::kTripFactor : budget;
        if (used + cost > room) {
            if (runningFull && s->overSinceMs < 0) {
                s->overSinceMs = _clock.elapsed();
            }
            if (!runningFull || _clock.elapsed() - s->overSinceMs >= _fullSustainMs) {
                _end(f.key, false);
                notes << Note{f.key, f.name, budgetReason(budgetMbps)};
                continue;
            }
        } else if (s) {
            s->overSinceMs = -1;
        }
        used += cost;
        wanted.insert(f.key);

        const bool nameHeld = c.vehicle != f.vehicle;
        const QString ref = (f.armed && f.flightActive && !nameHeld) ? f.flightRef : QString();
        if (!s) {
            if (!f.tap) {
                continue;       // the receiver is not publishing the feed yet
            }
            s = _create(f, c.vehicle, q, settings);
            s->flightRef = ref;
        }
        s->name = f.name;
        s->active = f.active;
        s->flightRef = ref;
        s->session->setFlightRef(ref);
        s->session->setAircraftId(f.aircraftId);
        _setQuality(s, q, settings.encoder);
        if (!f.tap) {
            _detach(s);
        } else if (f.tap != s->tap || f.source != s->source) {
            _attach(s, f, settings);
        }
    }

    for (const Note &n : std::as_const(notes)) {
        const bool before = std::any_of(_notes.cbegin(), _notes.cend(), [&n](const Note &o) {
            return o.key == n.key && o.reason == n.reason;
        });
        if (!before) {
            qCInfo(VideoRelayLog) << "live relay is not forwarding" << n.name << ":" << n.reason;
        }
    }
    _notes = notes;
    _wanted = wanted;
    emit changed();
}

// ---------------------------------------------------------------- one stream

SwarmRelay::Stream *SwarmRelay::_create(const Feed &feed, const QString &vehicle, RelayQuality quality,
                                        const Settings &settings)
{
    auto *s = new Stream;
    s->setParent(this);
    s->key = feed.key;
    s->name = feed.name;
    s->vehicle = vehicle;
    s->quality = quality;
    s->encoder = settings.encoder;
    s->guard.setStartGrace90k(BitrateGuard::kStartGrace90k);
    s->guard.setCap(VideoRelay::guardCap(quality));

    s->wire = new Wire(_factory());
    s->wire->setParent(this);
    s->session = s->wire->session.get();
    s->session->setCamera(settings.camera);
    s->session->setVehicle(vehicle);
    s->session->setQualityKey(relayQualityKey(quality));
    if (!_backoffMs.isEmpty()) {
        s->session->setBackoffScheduleMs(_backoffMs);
    }
    s->session->setFlightRefProvider([s]() { return s->flightRef; });

    s->thread.setObjectName(QStringLiteral("VideoRelay-%1").arg(feed.key));
    s->pipeline = new RelayPipeline();
    s->pipeline->moveToThread(&s->thread);
    QObject::connect(&s->thread, &QThread::finished, s->pipeline, &QObject::deleteLater);
    s->thread.start(QThread::LowPriority);

    RelayPipeline *const p = s->pipeline;
    connect(p, &RelayPipeline::fragmentReady, s, [s](const LiveFragment &f) {
        s->videoSeen = true;
        if (s->guard.paused()) {
            return;
        }
        if (s->session->state() == LiveSession::State::Idle) {
            s->session->start();
        }
        s->session->push(f);
    }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::contentMeasured, s, [this, s](qint64 bytes, qint64 duration90k) {
        if (s->quality == RelayQuality::Full && duration90k > 0) {
            _measureFull(s->key, BitrateGuard::rateBps(bytes, duration90k));
        }
        if (s->guard.onContent(bytes, duration90k)) {
            _applyGuard(s);
        }
    }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::encoderRestarted, s, [s]() { s->guard.restartGrace(); }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::codecSeen, s, [this, s](int codec) {
        s->videoSeen = true;
        _codecs.insert(s->key, {s->source, VideoTapCodec(codec)});
        _requestSync();
    }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::streamStarted, s, [this, s](int codec, bool known) {
        if (known) {
            _codecs.insert(s->key, {s->source, VideoTapCodec(codec)});
        }
        if (!s->guard.paused() && s->session->state() == LiveSession::State::Idle) {
            s->session->start();
        }
        _requestSync();
    }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::streamStopped, s, [this, s]() {
        s->videoSeen = false;
        if (!s->session->liveId().isEmpty()) {
            _slotFreed();
        }
        s->session->stop();     // DELETE, best effort
        emit changed();
    }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::sourceLeft, s, [this, s]() {
        _detach(s);
        _requestSync();
    }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::encoderOverloaded, s, [this, s]() { _onOverloaded(s, false); }, Qt::QueuedConnection);
    connect(p, &RelayPipeline::encoderFailed, s, [this, s](const QString &detail) {
        qCWarning(VideoRelayLog) << "relay encoder produced nothing:" << detail;
        _onOverloaded(s, true);
    }, Qt::QueuedConnection);

    LiveSession *const session = s->session;
    connect(session, &LiveSession::keyframeWanted, s, [p]() {
        QMetaObject::invokeMethod(p, [p]() { p->requestKeyframe(); }, Qt::QueuedConnection);
    });
    connect(session, &LiveSession::fragmentSent, s, [this, s](qint64 bytes, qint64 duration90k) {
        if (s->guard.onSent(bytes, duration90k)) {
            _applyGuard(s);
        }
    }, Qt::QueuedConnection);
    connect(session, &LiveSession::stateChanged, s, [this, s]() { _onSession(s); });
    connect(session, &LiveSession::statsChanged, s, [this, s]() {
        const QString server = s->session->serverLabel();
        if (!server.isEmpty()) {
            _server = server;
        }
        emit changed();
    });

    _streams.insert(feed.key, s);
    session->setAircraftId(feed.aircraftId);
    session->start();
    qCInfo(VideoRelayLog) << "live stream for" << s->name << "quality" << relayQualityKey(quality);
    return s;
}

void SwarmRelay::_attach(Stream *s, const Feed &feed, const Settings &settings)
{
    s->tap = feed.tap;
    s->source = feed.source;
    s->videoSeen = false;
    s->encoder = settings.encoder;
    RelayPipeline *const p = s->pipeline;
    VideoPacketTap *const tap = feed.tap;
    const QString source = feed.source;
    const int q = int(s->quality);
    const EncoderChoice choice = s->encoder;
    const int pass = VideoRelay::guardPass(s->guard.state());
    // Blocking: the receiver the caller just looked at cannot change before the
    // consumer is on its tap.
    QMetaObject::invokeMethod(p, [p, tap, q, choice, source, pass]() {
        p->start(tap, q, choice, source);
        p->setPass(pass);
    }, Qt::BlockingQueuedConnection);
    if (!s->guard.paused() && s->session->state() == LiveSession::State::Idle) {
        s->session->start();
    }
}

void SwarmRelay::_detach(Stream *s)
{
    if (!s->tap) {
        return;
    }
    RelayPipeline *const p = s->pipeline;
    QMetaObject::invokeMethod(p, [p]() { p->stop(); }, Qt::BlockingQueuedConnection);
    s->tap = nullptr;
    s->source.clear();
    s->videoSeen = false;
}

void SwarmRelay::release(int key)
{
    if (Stream *const s = _streams.value(key)) {
        _detach(s);
        emit changed();
    }
}

bool SwarmRelay::activeAttached() const
{
    return std::any_of(_streams.cbegin(), _streams.cend(), [](const Stream *s) { return s->active && s->tap; });
}

void SwarmRelay::_measureFull(int key, double bps)
{
    // The average starts at the assumed rate: the first half second of a
    // stream is mostly its keyframe.
    const double before = _fullCost(key);
    _fullBps.insert(key, Measure{before * 0.8 + bps * 0.2, _clock.elapsed()});
}

double SwarmRelay::_fullCost(int key)
{
    const auto it = _fullBps.constFind(key);
    if (it == _fullBps.constEnd()) {
        return double(kFullAssumedBps);
    }
    if (_clock.elapsed() - it->atMs > _fullExpiryMs) {
        _fullBps.remove(key);
        return double(kFullAssumedBps);
    }
    return it->bps;
}

void SwarmRelay::_addCapped(int key)
{
    _capped.insert(key);
    _wasCapped.insert(key);
    if (!_capTimer.isActive() && !_capRetryMs.isEmpty()) {
        _capTimer.start(_capRetryMs.at(std::min(_capRetryIndex, int(_capRetryMs.size()) - 1)));
    }
}

void SwarmRelay::_end(int key, bool abort)
{
    Stream *const s = _streams.take(key);
    if (!s) {
        return;
    }
    s->session->disconnect(s);
    s->session->setFlightRefProvider({});
    _detach(s);
    const bool onServer = !s->session->liveId().isEmpty();
    if (abort) {
        s->session->revoke();
    } else {
        s->session->stop();     // DELETE, best effort
    }
    if (onServer) {
        _slotFreed();
    }
    qCInfo(VideoRelayLog) << "live stream for" << s->name << "ended";
    s->pipeline->disconnect(s);
    s->thread.quit();
    s->thread.wait();
    QTimer::singleShot(kRetireMs, s->wire, &QObject::deleteLater);
    // At once, not later: what its pipeline already queued for it goes with it,
    // so an ended stream can never be started again by a late fragment.
    delete s;
}

void SwarmRelay::_slotFreed()
{
    // "stream_cap" is final only until another of this station's streams ends.
    if (!_capped.isEmpty()) {
        _capTimer.stop();
        _capped.clear();
        _requestSync();
    }
}

void SwarmRelay::_setQuality(Stream *s, RelayQuality quality, const EncoderChoice &encoder)
{
    if (quality == s->quality) {
        return;
    }
    s->quality = quality;
    s->encoder = encoder;
    s->guard.setCap(VideoRelay::guardCap(quality));
    s->session->changeQuality(relayQualityKey(quality));
    if (s->tap) {
        RelayPipeline *const p = s->pipeline;
        const int q = int(quality);
        QMetaObject::invokeMethod(p, [p, q, encoder]() { p->setQuality(q, encoder); }, Qt::QueuedConnection);
        if (s->session->state() == LiveSession::State::Idle) {
            s->session->start();
        }
    }
}

void SwarmRelay::_applyGuard(Stream *s)
{
    const BitrateGuard::State state = s->guard.state();
    RelayPipeline *const p = s->pipeline;
    const int pass = VideoRelay::guardPass(state);
    QMetaObject::invokeMethod(p, [p, pass]() { p->setPass(pass); }, Qt::QueuedConnection);
    if (state == BitrateGuard::State::Paused) {
        qCWarning(VideoRelayLog) << "bitrate guard: forwarding of" << s->name << "paused";
        if (!s->session->liveId().isEmpty()) {
            _slotFreed();
        }
        s->session->stop();
    } else if (state == BitrateGuard::State::Normal && s->tap && s->session->state() == LiveSession::State::Idle) {
        s->session->start();
    }
    emit changed();
}

void SwarmRelay::_onSession(Stream *s)
{
    // Never end a stream from inside its own session's signal.
    const LiveSession::State state = s->session->state();
    if (state == LiveSession::State::Live && _wasCapped.remove(s->key) && _wasCapped.isEmpty()) {
        _capRetryIndex = 0;
    }
    if (state == LiveSession::State::Revoked) {
        QTimer::singleShot(0, this, &SwarmRelay::revoked);
    } else if (state == LiveSession::State::Stopped) {
        _requestSync();
    }
    emit changed();
}

void SwarmRelay::_onOverloaded(Stream *s, bool failed)
{
    if (!failed && VideoRelay::capAction(s->quality, _steppedDown.contains(s->key)) == VideoRelay::CapAction::StepToLow) {
        _steppedDown.insert(s->key);
        qCWarning(VideoRelayLog) << "live stream for" << s->name << "stepped down from Medium to Low (CPU cap)";
    } else {
        _failed.insert(s->key, encoderReason());
    }
    _requestSync();
}

void SwarmRelay::_requestSync()
{
    if (_syncPosted) {
        return;
    }
    _syncPosted = true;
    QTimer::singleShot(0, this, [this]() {
        _syncPosted = false;
        emit syncWanted();
    });
}

void SwarmRelay::stopAll()
{
    const bool had = !_streams.isEmpty() || !_notes.isEmpty() || !_wanted.isEmpty();
    const QList<int> keys = _streams.keys();
    for (const int key : keys) {
        _end(key, false);
    }
    _failed.clear();
    _capped.clear();
    _wasCapped.clear();
    _capTimer.stop();
    _capRetryIndex = 0;
    _steppedDown.clear();
    _fullBps.clear();
    _codecs.clear();
    _notes.clear();
    _wanted.clear();
    _total = 0;
    if (had) {
        emit changed();
    }
}

void SwarmRelay::revoke()
{
    const QList<int> keys = _streams.keys();
    for (const int key : keys) {
        _end(key, true);
    }
    stopAll();
}

void SwarmRelay::retry()
{
    _failed.clear();
    _capped.clear();
    _wasCapped.clear();
    _capTimer.stop();
    _capRetryIndex = 0;
    _steppedDown.clear();
    _fullBps.clear();
    // What each camera sends is not the operator's choice: the learned codecs stay.
    _requestSync();
}

// ---------------------------------------------------------------- status

LiveSession *SwarmRelay::session(int key) const
{
    const Stream *const s = _streams.value(key);
    return s ? s->session : nullptr;
}

RelayQuality SwarmRelay::qualityOf(int key) const
{
    const Stream *const s = _streams.value(key);
    return s ? s->quality : RelayQuality::Full;
}

QString SwarmRelay::reasonFor(int key) const
{
    for (const Note &n : _notes) {
        if (n.key == key) {
            return n.reason;
        }
    }
    return QString();
}

bool SwarmRelay::forwarding() const
{
    return std::any_of(_streams.cbegin(), _streams.cend(), [](const Stream *s) {
        return s->session->state() == LiveSession::State::Live && s->session->sentFragments() > 0;
    });
}

QString SwarmRelay::statusText() const
{
    QStringList live;
    QStringList noVideo;
    QStringList noFleet;
    QStringList lines;
    double mbps = 0;
    int retry = 0;
    QStringList paused;
    QStringList full;
    QStringList held;
    int heldRetry = 0;
    QList<int> keys = _wanted.values();
    std::sort(keys.begin(), keys.end());
    for (const int key : std::as_const(keys)) {
        if (_capped.contains(key)) {
            continue;
        }
        const Stream *const s = _streams.value(key);
        const QString name = s ? s->name : _names.value(key);
        if (!s) {
            noVideo << name;
        } else if (s->guard.paused()) {
            lines << tr("Not forwarding %1: the picture needs more bandwidth than %2 allows.").arg(name, levelName(s->quality));
        } else if (s->session->startRateLimited()) {
            held << name;
            heldRetry = std::max(heldRetry, s->session->retryInSeconds());
        } else if (s->session->state() == LiveSession::State::Paused) {
            // Paused wins over memory full: the stream is not being sent at all.
            paused << name;
            retry = std::max(retry, s->session->retryInSeconds());
        } else if (s->session->memoryFull()) {
            full << name;
        } else if (s->session->state() == LiveSession::State::Live && s->session->sentFragments() > 0) {
            QString level = levelName(s->quality);
            if (s->guard.keyframesOnly()) {
                level = tr("%1, keyframes only").arg(level);
            }
            live << tr("%1 (%2)").arg(name, level);
            mbps += s->session->sentMbps();
        } else if (!s->videoSeen) {
            noVideo << name;
        } else {
            noFleet << name;
        }
    }
    QStringList out;
    if (!live.isEmpty()) {
        out << tr("Forwarding %1 to %2, %3 Mb/s sent.").arg(live.join(QStringLiteral(", ")), _server).arg(mbps, 0, 'f', 1);
    }
    if (!paused.isEmpty()) {
        out << tr("Paused: Fleet unreachable, retrying in %1 s (%2).").arg(retry).arg(paused.join(QStringLiteral(", ")));
    }
    if (!held.isEmpty()) {
        out << LiveSession::startRateText(heldRetry) + QStringLiteral(" (%1).").arg(held.join(QStringLiteral(", ")));
    }
    if (!full.isEmpty()) {
        out << QStringLiteral("%1: %2").arg(full.join(QStringLiteral(", ")), LiveSession::memoryFullText());
    }
    if (!noFleet.isEmpty()) {
        out << tr("Waiting for Fleet: %1.").arg(noFleet.join(QStringLiteral(", ")));
    }
    if (!noVideo.isEmpty()) {
        out << tr("Waiting for video: %1.").arg(noVideo.join(QStringLiteral(", ")));
    }
    out << lines;
    for (const Note &n : _notes) {
        QString why = n.reason;
        while (why.endsWith(QLatin1Char('.'))) {
            why.chop(1);
        }
        out << tr("Not forwarding %1: %2.").arg(n.name, why);
    }
    return out.join(QLatin1Char(' '));
}

QString SwarmRelay::chipText() const
{
    int live = 0;
    bool paused = false;
    for (const Stream *s : _streams) {
        if (s->guard.paused() || s->session->state() == LiveSession::State::Paused) {
            paused = true;
        } else if (s->session->memoryFull()) {
            paused = true;
        } else if (s->session->state() == LiveSession::State::Live && s->session->sentFragments() > 0) {
            ++live;
        }
    }
    if (live > 0) {
        return live == _total ? tr("LIVE %1 aircraft").arg(live) : tr("LIVE %1 of %2 aircraft").arg(live).arg(_total);
    }
    if (paused) {
        return tr("Relay paused");
    }
    return _wanted.size() > _capped.size() ? tr("Relay waiting") : tr("Relay off");
}
