#include "SwarmRelayTest.h"

#include "FleetLiveTransport.h"
#include "LiveSession.h"
#include "RelayTestSupport.h"
#include "SwarmRelay.h"
#include "VideoRelay.h"

#include "fleet/FleetStore.h"

#include "VideoPacketTap.h"
#include "VideoReceiver.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <algorithm>
#include <functional>
#include <memory>

using namespace RelayTest;

namespace {

const QString kToken = QStringLiteral("rlgs_swarmtest_51c8a0d2f7b4");
const QString kRefA = QStringLiteral("flightref_alpha_0001");
const QString kRefB = QStringLiteral("flightref_bravo_0002");

/// One receiver's tap with synthetic H.264 at 15 frames a second, a keyframe
/// a second; every slice byte is `fill`, so what a stream carries shows.
struct Cam
{
    VideoPacketTap tap;
    QString source;
    char fill = 0;
    VideoTapCodec codec = VideoTapCodec::H264;
    quint64 generation = 0;
    int n = 0;

    Cam(const QString &s, char f) : source(s), fill(f), generation(1) {}

    void switchTo(const QString &s, char f)
    {
        source = s;
        fill = f;
        n = 0;
        VideoTapEvent e;
        e.type = VideoTapEvent::Type::SourceChanged;
        e.generation = ++generation;
        e.source = s;
        tap.publishEvent(e);
    }

    void frames(int count)
    {
        const QByteArray sps = makeSps(640, 360);
        const QByteArray ps = startCode() + sps + startCode() + makePps();
        for (int i = 0; i < count; ++i, ++n) {
            VideoTapPacket p;
            p.codec = codec;
            p.keyFrame = (n % 15) == 0;
            QByteArray slice(300, fill);
            slice[0] = p.keyFrame ? '\x65' : '\x41';
            p.data = (p.keyFrame ? ps : QByteArray()) + startCode() + slice;
            p.parameterSets = ps;
            p.pts90k = p.dts90k = qint64(n) * 6000;
            p.receiveSteadyNs = relaySteadyNowNs();
            p.generation = generation;
            tap.publishPacket(p);
        }
    }
};

SwarmRelay::Feed feed(int key, const QString &vehicle, Cam *cam)
{
    SwarmRelay::Feed f;
    f.key = key;
    f.sysid = key;
    f.name = vehicle;
    f.vehicle = vehicle;
    if (cam) {
        f.tap = &cam->tap;
        f.source = cam->source;
    }
    return f;
}

/// No encoder: every stream is Full, which needs no codec in the test.
SwarmRelay::Settings fullSettings()
{
    SwarmRelay::Settings s;
    s.budgetMbps = 100;
    return s;
}

/// Syncs and feeds the cameras until `done`.
bool drive(SwarmRelay &relay, const QList<SwarmRelay::Feed> &feeds, const SwarmRelay::Settings &settings,
           const QList<Cam *> &cams, const std::function<bool()> &done, int timeoutMs = 15000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        relay.sync(feeds, settings);
        for (Cam *c : cams) {
            c->frames(5);
        }
        QTest::qWait(40);
        if (done()) {
            return true;
        }
    }
    return false;
}

QList<QJsonObject> opens(const MockFleetServer &server)
{
    QList<QJsonObject> out;
    for (const MockRequest &r : server.requests) {
        if (r.method == "POST" && r.path() == "/api/gc/v1/live") {
            out << QJsonDocument::fromJson(r.body).object();
        }
    }
    return out;
}

int opensFor(const MockFleetServer &server, const QString &vehicle)
{
    const QList<QJsonObject> all = opens(server);
    return int(std::count_if(all.cbegin(), all.cend(), [&vehicle](const QJsonObject &o) {
        return o.value(QStringLiteral("vehicle")).toString() == vehicle;
    }));
}

int fragmentsOf(const MockFleetServer &server, const QString &id)
{
    int n = 0;
    for (const MockRequest &r : server.fragments()) {
        n += r.path() == "/api/gc/v1/live/" + id.toLatin1() + "/frag" ? 1 : 0;
    }
    return n;
}

/// True when no fragment of stream `id` holds video filled with `fill`.
bool neverCarries(const MockFleetServer &server, const QString &id, char fill)
{
    for (const MockRequest &r : server.fragments()) {
        if (r.path() == "/api/gc/v1/live/" + id.toLatin1() + "/frag" && r.body.contains(QByteArray(64, fill))) {
            return false;
        }
    }
    return true;
}

bool deleted(const MockFleetServer &server, const QString &id)
{
    return server.count("DELETE", "/api/gc/v1/live/" + id.toLatin1()) > 0;
}

QString idOf(const SwarmRelay &relay, int key)
{
    LiveSession *const s = relay.session(key);
    return s ? s->liveId() : QString();
}

bool sending(const SwarmRelay &relay, const MockFleetServer &server, int key)
{
    const QString id = idOf(relay, key);
    return !id.isEmpty() && fragmentsOf(server, id) > 0;
}

LiveFragment fragment()
{
    LiveFragment f;
    f.bytes = QByteArray(2000, 'K');
    f.initId = 1;
    f.init = QByteArray("INIT-1") + QByteArray(100, 'i');
    f.format.codec = QStringLiteral("avc1.42c01f");
    f.format.width = 640;
    f.format.height = 360;
    f.format.fps = 15;
    f.keyframeStart = true;
    f.duration90k = 30000;
    f.samples = 5;
    f.lastReceiveSteadyNs = relaySteadyNowNs();
    return f;
}

class PublishingReceiver : public VideoReceiver
{
public:
    VideoPacketTap tap;
    QString publishing;
    VideoPacketTap *packetTap() override { return &tap; }
    bool publishesFrom(const QString &uri) const override { return uri == publishing; }
    void start(uint32_t) override {}
    void stop() override {}
    void startDecoding(void *) override {}
    void stopDecoding() override {}
    void startRecording(const QString &, FILE_FORMAT) override {}
    void stopRecording() override {}
    void takeScreenshot(const QString &) override {}
};

} // namespace

#define START_SERVER(server)                    \
    MockFleetServer server;                     \
    QVERIFY(server.listen());                   \
    FleetStore::setBaseUrl(server.url());       \
    FleetStore::setToken(kToken);               \
    FleetStore::setServerPin({})

void SwarmRelayTest::init()
{
    UnitTest::init();
    FleetStore::clearAll();
}

void SwarmRelayTest::cleanup()
{
    FleetStore::clearAll();
    UnitTest::cleanup();
}

// A server without "video_vehicle" keeps today's one stream, and its requests
// carry neither `vehicle` nor `aircraft_id`.
// G129: VideoRelay makes the transport first and the session second, both as its children, and Qt deletes children in that
// order, so at close the transport is gone when the session's destructor runs. The session must not call into it then
// (this crashed GC while closing).
void SwarmRelayTest::_sessionSurvivesItsTransportBeingDeletedFirst()
{
    QObject owner;
    FleetLiveTransport *const transport = new FleetLiveTransport(&owner);
    LiveSession *const session = new LiveSession(transport, &owner);
    QVERIFY(session != nullptr);
    delete transport;                                // what ~QObject does first, to the owner's children
    QVERIFY(session->serverLabel().isEmpty());       // no call into the deleted transport
    // and the whole teardown, in the owner's order, ends cleanly
    QObject *owner2 = new QObject;
    new LiveSession(new FleetLiveTransport(owner2), owner2);
    delete owner2;
}

void SwarmRelayTest::_withoutCapabilityOneStreamAsBefore()
{
    const QStringList can = {QStringLiteral("video_vehicle")};
    QVERIFY(VideoRelay::usePerAircraft(true, can));
    QVERIFY(!VideoRelay::usePerAircraft(true, {}));
    QVERIFY(!VideoRelay::usePerAircraft(true, {QStringLiteral("something_else")}));
    QVERIFY(!VideoRelay::usePerAircraft(false, can));       // off, or one aircraft

    START_SERVER(server);
    FleetLiveTransport transport;
    LiveSession session(&transport);
    session.setAircraftId(7);                               // nothing without a vehicle
    session.start();
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 1, 5000);
    QStringList keys = opens(server).value(0).keys();
    keys.sort();
    QCOMPARE(keys, QStringList({QStringLiteral("camera"), QStringLiteral("codec"), QStringLiteral("flight_ref"),
                                QStringLiteral("fps"), QStringLiteral("height"), QStringLiteral("quality"),
                                QStringLiteral("width")}));
    QCOMPARE(server.count("PATCH", "/api/gc/v1/live/"), 0);
    session.stop();
}

void SwarmRelayTest::_streamPerAircraftWithVehicleAndFlight()
{
    START_SERVER(server);
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    Cam b(QStringLiteral("udp://0.0.0.0:5602"), '\xB2');
    SwarmRelay relay;
    SwarmRelay::Feed fa = feed(1, QStringLiteral("ALPHA-1"), &a);
    fa.active = true;
    fa.armed = true;
    fa.flightActive = true;
    fa.flightRef = kRefA;
    fa.aircraftId = 41;
    SwarmRelay::Feed fb = feed(2, QStringLiteral("ALPHA-2"), &b);
    fb.flightRef = kRefB;               // an earlier flight's ref: not armed, not named
    QList<SwarmRelay::Feed> feeds = {fa, fb};

    QVERIFY(drive(relay, feeds, fullSettings(), {&a, &b},
                  [&] { return sending(relay, server, 1) && sending(relay, server, 2); }));
    QCOMPARE(relay.streamCount(), 2);
    QCOMPARE(relay.wantedKeys(), QSet<int>({1, 2}));
    const QString idA = idOf(relay, 1);
    const QString idB = idOf(relay, 2);
    QVERIFY(idA != idB);
    QCOMPARE(opens(server).size(), 2);          // one stream each, never a third
    for (const QJsonObject &o : opens(server)) {
        const bool isA = o.value(QStringLiteral("vehicle")).toString() == QStringLiteral("ALPHA-1");
        QCOMPARE(o.value(QStringLiteral("vehicle")).toString(), isA ? QStringLiteral("ALPHA-1") : QStringLiteral("ALPHA-2"));
        QCOMPARE(o.value(QStringLiteral("flight_ref")).toString(), isA ? kRefA : QString());
        QCOMPARE(o.contains(QStringLiteral("aircraft_id")), isA);
        if (isA) {
            QCOMPARE(o.value(QStringLiteral("aircraft_id")).toInt(), 41);
        }
    }
    QVERIFY(neverCarries(server, idA, '\xB2'));
    QVERIFY(neverCarries(server, idB, '\xB1'));

    // Both armed (the one stream's "exactly one armed" limit is gone)
    feeds[1].armed = true;
    feeds[1].flightActive = true;
    QVERIFY(drive(relay, feeds, fullSettings(), {&a, &b}, [&] { return server.flightRefs.value(idB) == kRefB; }));
    QCOMPARE(server.flightRefs.value(idA), kRefA);
    QCOMPARE(idOf(relay, 2), idB);              // named on the same stream
    QVERIFY(relay.forwarding());
    QVERIFY(relay.statusText().contains(QStringLiteral("ALPHA-1")));
    QVERIFY(relay.statusText().contains(QStringLiteral("ALPHA-2")));
    relay.stopAll();
    QTRY_VERIFY_WITH_TIMEOUT(deleted(server, idA) && deleted(server, idB), 5000);
}

void SwarmRelayTest::_aircraftIdPatchedNeverVehicle()
{
    START_SERVER(server);
    FleetLiveTransport transport;
    LiveSession session(&transport);
    session.setVehicle(QStringLiteral("HAWK-3"));
    session.start();
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 1, 5000);
    QCOMPARE(opens(server).value(0).value(QStringLiteral("vehicle")).toString(), QStringLiteral("HAWK-3"));
    QVERIFY(!opens(server).value(0).contains(QStringLiteral("aircraft_id")));
    session.setAircraftId(7);
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 2, 5000);
    QCOMPARE(server.count("PATCH", "/api/gc/v1/live/L1"), 1);
    for (const MockRequest &r : server.requests) {
        if (r.method == "PATCH") {
            QCOMPARE(QJsonDocument::fromJson(r.body).object(), QJsonObject({{QStringLiteral("aircraft_id"), 7}}));
        }
    }
    session.stop();
}

void SwarmRelayTest::_nameChangeWhileDisarmedRestarts()
{
    START_SERVER(server);
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    SwarmRelay relay;
    QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a)};
    QVERIFY(drive(relay, feeds, fullSettings(), {&a}, [&] { return sending(relay, server, 1); }));
    const QString first = idOf(relay, 1);

    // Armed, before the flight has taken a name: the stream's name is held
    feeds[0].vehicle = QStringLiteral("HAWK");
    feeds[0].armed = true;
    QVERIFY(drive(relay, feeds, fullSettings(), {&a}, [&] { return fragmentsOf(server, first) >= 3; }));
    QCOMPARE(idOf(relay, 1), first);
    QCOMPARE(relay.session(1)->vehicle(), QStringLiteral("ALPHA-1"));
    QCOMPARE(server.flightRefs.value(first), QString());

    // Disarmed under a new name: that stream ends, a new one starts
    feeds[0].armed = false;
    QVERIFY(drive(relay, feeds, fullSettings(), {&a},
                  [&] { return sending(relay, server, 1) && idOf(relay, 1) != first; }));
    QCOMPARE(relay.session(1)->vehicle(), QStringLiteral("HAWK"));
    QTRY_VERIFY_WITH_TIMEOUT(deleted(server, first), 5000);
    QCOMPARE(opensFor(server, QStringLiteral("HAWK")), 1);
    for (const MockRequest &r : server.requests) {
        if (r.method == "PATCH") {
            QVERIFY(!r.body.contains("vehicle"));
        }
    }
}

void SwarmRelayTest::_heldRemovedOrReplacedEnds()
{
    START_SERVER(server);
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    Cam b(QStringLiteral("udp://0.0.0.0:5602"), '\xB2');
    SwarmRelay relay;
    QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a), feed(2, QStringLiteral("ALPHA-2"), &b)};
    QVERIFY(drive(relay, feeds, fullSettings(), {&a, &b},
                  [&] { return sending(relay, server, 1) && sending(relay, server, 2); }));
    const QString idA = idOf(relay, 1);
    const QString idB = idOf(relay, 2);

    // Held (two aircraft report its system ID): its stream ends and says why
    feeds[1].skip = SwarmRelay::skipReason(SwarmFeed::State::Held, 2, 4);
    feeds[1].tap = nullptr;
    relay.sync(feeds, fullSettings());
    QCOMPARE(relay.streamCount(), 1);
    QVERIFY(!relay.wantedKeys().contains(2));
    QVERIFY(relay.statusText().contains(QStringLiteral("Not forwarding ALPHA-2: two aircraft report system ID 2.")));
    QTRY_VERIFY_WITH_TIMEOUT(deleted(server, idB), 5000);
    QCOMPARE(idOf(relay, 1), idA);

    // Replaced: a new connection is a new stream
    Cam a2(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    feeds[0] = feed(7, QStringLiteral("ALPHA-1"), &a2);
    QVERIFY(drive(relay, feeds, fullSettings(), {&a2}, [&] { return sending(relay, server, 7); }));
    QVERIFY(idOf(relay, 7) != idA);
    QTRY_VERIFY_WITH_TIMEOUT(deleted(server, idA), 5000);
    const QString idC = idOf(relay, 7);

    // Removed
    relay.sync({}, fullSettings());
    QCOMPARE(relay.streamCount(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(deleted(server, idC), 5000);
}

// The main receiver carries the active aircraft: when it moves on, the first
// aircraft's stream never takes the second one's video.
void SwarmRelayTest::_sharedReceiverNeverCarriesOtherAircraft()
{
    START_SERVER(server);
    const QString uriA = QStringLiteral("udp://0.0.0.0:5601");
    const QString uriB = QStringLiteral("udp://0.0.0.0:5602");
    Cam mainCam(uriA, '\xB1');
    Cam tile(uriB, '\xB2');
    SwarmRelay relay;
    QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &mainCam), feed(2, QStringLiteral("ALPHA-2"), &tile)};
    QVERIFY(drive(relay, feeds, fullSettings(), {&mainCam, &tile},
                  [&] { return sending(relay, server, 1) && sending(relay, server, 2); }));
    const QString idA = idOf(relay, 1);
    const QString idB = idOf(relay, 2);

    // Even without a release, the pipeline stops at the new source
    mainCam.switchTo(uriB, '\xB2');
    mainCam.frames(45);
    QTest::qWait(500);
    QVERIFY(neverCarries(server, idA, '\xB2'));

    // The switch as SwarmVideo makes it: both let go, then they cross over
    relay.release(1);
    relay.release(2);
    tile.switchTo(uriA, '\xB1');
    feeds = {feed(1, QStringLiteral("ALPHA-1"), &tile), feed(2, QStringLiteral("ALPHA-2"), &mainCam)};
    const int beforeA = fragmentsOf(server, idA);
    const int beforeB = fragmentsOf(server, idB);
    QVERIFY(drive(relay, feeds, fullSettings(), {&mainCam, &tile},
                  [&] { return fragmentsOf(server, idA) >= beforeA + 2 && fragmentsOf(server, idB) >= beforeB + 2; }));
    QCOMPARE(idOf(relay, 1), idA);          // the same aircraft keeps its stream
    QCOMPARE(idOf(relay, 2), idB);
    QVERIFY(neverCarries(server, idA, '\xB2'));
    QVERIFY(neverCarries(server, idB, '\xB1'));

    // Released: nothing more is read from the tap
    relay.release(1);
    QTest::qWait(500);
    const int still = fragmentsOf(server, idA);
    tile.frames(45);
    QTest::qWait(500);
    QCOMPARE(fragmentsOf(server, idA), still);
    QCOMPARE(tile.tap.consumerCount(), 0);
}

void SwarmRelayTest::_streamCapWaitsForAnotherToEnd()
{
    START_SERVER(server);
    bool capped = true;
    server.override = [&capped](const MockRequest &r, MockResponse &out) {
        if (capped && r.method == "POST" && r.path() == "/api/gc/v1/live" && r.body.contains("ALPHA-2")) {
            out.status = 429;
            out.body = "{\"error\":\"A station may run 16 live streams.\",\"code\":\"stream_cap\"}";
            return true;
        }
        return false;
    };
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    Cam b(QStringLiteral("udp://0.0.0.0:5602"), '\xB2');
    SwarmRelay relay;
    const QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a), feed(2, QStringLiteral("ALPHA-2"), &b)};
    QVERIFY(drive(relay, feeds, fullSettings(), {&a, &b}, [&] {
        return sending(relay, server, 1) && relay.reasonFor(2) == SwarmRelay::streamCapReason();
    }));
    QVERIFY(relay.canRetry());
    QVERIFY(relay.statusText().contains(QStringLiteral("Not forwarding ALPHA-2:")));

    // Final for that stream: no asking again while nothing ended
    capped = false;
    (void) drive(relay, feeds, fullSettings(), {&a, &b}, [] { return false; }, 700);
    QCOMPARE(opensFor(server, QStringLiteral("ALPHA-2")), 1);
    QCOMPARE(relay.streamCount(), 1);

    // Another stream ends: it starts
    const QList<SwarmRelay::Feed> only = {feeds[1]};
    QVERIFY(drive(relay, only, fullSettings(), {&b}, [&] { return sending(relay, server, 2); }));
    QCOMPARE(opensFor(server, QStringLiteral("ALPHA-2")), 2);
    QVERIFY(relay.reasonFor(2).isEmpty());
}

void SwarmRelayTest::_memoryBudgetDropsOneFragment()
{
    START_SERVER(server);
    int refused = 0;
    server.override = [&refused](const MockRequest &r, MockResponse &out) {
        if (r.method == "POST" && r.target.contains("/frag?seq=0") && refused == 0) {
            ++refused;
            out.status = 429;
            out.body = "{\"error\":\"The live memory is full.\",\"code\":\"memory_budget\"}";
            return true;
        }
        return false;
    };
    FleetLiveTransport transport;
    LiveSession session(&transport);
    session.setVehicle(QStringLiteral("HAWK-3"));
    session.start();
    session.push(fragment());
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 2, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(session.sentFragments(), quint64(1), 5000);
    QCOMPARE(session.budgetDrops(), quint64(1));
    QCOMPARE(session.state(), LiveSession::State::Live);
    QCOMPARE(server.fragments().value(1).seq(), 1);     // the next one, on the same stream
    QCOMPARE(opens(server).size(), 1);
    QVERIFY(!session.streamCapped());
    session.stop();
}

void SwarmRelayTest::_bandwidthBudgetAndQuality()
{
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    Cam b(QStringLiteral("udp://0.0.0.0:5602"), '\xB2');
    Cam c(QStringLiteral("udp://0.0.0.0:5603"), '\xB3');
    SwarmRelay::Settings s;
    s.encoder.name = QStringLiteral("h264_mf");
    s.encoder.ok = true;                                // Low is offered; no frame is sent
    s.stationQuality = RelayQuality::Medium;
    s.stationQualitySet = true;
    QCOMPARE(s.budgetMbps, 4);                          // the stated default
    SwarmRelay relay;
    QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a), feed(2, QStringLiteral("ALPHA-2"), &b),
                                     feed(3, QStringLiteral("ALPHA-3"), &c)};
    feeds[2].active = true;

    // Several streams: Low unless the operator chose otherwise for several
    relay.sync(feeds, s);
    QCOMPARE(relay.streamCount(), 3);
    for (int key = 1; key <= 3; ++key) {
        QCOMPARE(relay.qualityOf(key), RelayQuality::Low);
    }

    // 2 Mb/s holds two streams at Low: the active aircraft first, then by system ID
    s.budgetMbps = 2;
    relay.stopAll();
    relay.sync(feeds, s);
    QCOMPARE(relay.wantedKeys(), QSet<int>({3, 1}));
    QCOMPARE(relay.reasonFor(2), SwarmRelay::budgetReason(2));
    QVERIFY(relay.statusText().contains(QStringLiteral("Not forwarding ALPHA-2: it does not fit the 2 Mb/s bandwidth budget.")));

    // A stream already forwarded is not given up for another of the same rank
    feeds[2].active = false;
    relay.sync(feeds, s);
    QCOMPARE(relay.wantedKeys(), QSet<int>({3, 1}));

    // The operator's choice for several: Medium, one fits in 4 Mb/s
    s.budgetMbps = 4;
    s.swarmQuality = RelayQuality::Medium;
    relay.sync(feeds, s);
    QCOMPARE(relay.wantedKeys().size(), 1);

    // One stream alone: the station's quality
    s.swarmQuality = RelayQuality::Low;
    relay.sync({feeds[0]}, s);
    QCOMPARE(relay.qualityOf(1), RelayQuality::Medium);

    // Full costs 4 Mb/s until measured
    relay.stopAll();
    s = SwarmRelay::Settings();
    relay.sync(feeds, s);
    QCOMPARE(relay.wantedKeys().size(), 1);
    QCOMPARE(SwarmRelay::clampBudget(0), 1);
    QCOMPARE(SwarmRelay::clampBudget(1000), 100);
}

void SwarmRelayTest::_sameNameForwardedOnce()
{
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    Cam b(QStringLiteral("udp://0.0.0.0:5602"), '\xB2');
    SwarmRelay relay;
    relay.sync({feed(1, QStringLiteral("HAWK"), &a), feed(2, QStringLiteral("HAWK"), &b)}, fullSettings());
    QCOMPARE(relay.streamCount(), 1);
    QCOMPARE(relay.reasonFor(2), SwarmRelay::sameNameReason(QStringLiteral("HAWK"), 1, QStringLiteral("HAWK")));
    // The status line says which of the two is forwarded
    QVERIFY(relay.statusText().contains(QStringLiteral(
        "Not forwarding HAWK on system ID 2: HAWK on system ID 1 is forwarded under the same name, HAWK.")));
}

void SwarmRelayTest::_feedsFromRows()
{
    const QVariantList roster = {QVariantMap{{QStringLiteral("id"), 5}, {QStringLiteral("name"), QStringLiteral("Hawk-3")}},
                                 QVariantMap{{QStringLiteral("id"), 6}, {QStringLiteral("name"), QStringLiteral("Twin")}},
                                 QVariantMap{{QStringLiteral("id"), 7}, {QStringLiteral("name"), QStringLiteral("twin")}}};
    QCOMPARE(SwarmRelay::rosterId(roster, QStringLiteral("HAWK-3")), 5);
    QCOMPARE(SwarmRelay::rosterId(roster, QStringLiteral("Twin")), 0);      // two: no label
    QCOMPARE(SwarmRelay::rosterId(roster, QStringLiteral("Other")), 0);

    FleetStore::setFlightState(231, {{QStringLiteral("active"), true}, {QStringLiteral("ref"), kRefA},
                                     {QStringLiteral("vehicle"), QStringLiteral("HAWK-3")}});
    PublishingReceiver mainCam;
    PublishingReceiver tile;
    mainCam.publishing = QStringLiteral("udp://0.0.0.0:5601");
    tile.publishing = QStringLiteral("udp://0.0.0.0:5699");         // still the earlier feed
    SwarmVideo::RelayRow a;
    a.key = 1;
    a.sysid = 231;
    a.name = QStringLiteral("HAWK-3");
    a.armed = true;
    a.state = SwarmFeed::State::Main;
    a.uri = QStringLiteral("udp://0.0.0.0:5601");
    SwarmVideo::RelayRow b = a;
    b.key = 2;
    b.sysid = 232;
    b.state = SwarmFeed::State::Decode;
    b.uri = QStringLiteral("udp://0.0.0.0:5602");
    b.receiver = &tile;
    SwarmVideo::RelayRow c = a;
    c.key = 3;
    c.sysid = 233;
    c.state = SwarmFeed::State::OverCap;

    const QList<SwarmRelay::Feed> f = SwarmRelay::feedsFrom({a, b, c}, &mainCam, 2, roster);
    QCOMPARE(f.size(), 3);
    QCOMPARE(f[0].vehicle, QStringLiteral("HAWK-3"));
    QCOMPARE(f[0].aircraftId, 5);
    QVERIFY(f[0].flightActive && f[0].armed);
    QCOMPARE(f[0].flightRef, kRefA);
    QCOMPARE(f[0].tap, &mainCam.tap);
    QVERIFY(f[1].skip.isEmpty());
    QVERIFY(f[1].tap == nullptr);                   // not publishing this feed
    QVERIFY(f[1].flightRef.isEmpty());              // only its own flight
    QCOMPARE(f[2].skip, QStringLiteral("it is over the 2 feed decode limit"));
    QVERIFY(f[2].tap == nullptr);

    // The active aircraft with no bound feed, its own camera stream in the
    // main view: forwarded under its own name, from the main receiver
    SwarmVideo::RelayRow own;
    own.key = 4;
    own.sysid = 231;
    own.name = QStringLiteral("HAWK-3");
    own.active = true;
    own.state = SwarmFeed::State::NoFeed;
    own.ownStream = true;
    own.uri = mainCam.publishing;
    SwarmRelay::Feed o = SwarmRelay::feedsFrom({own}, &mainCam, 2, roster).value(0);
    QVERIFY(o.skip.isEmpty());
    QCOMPARE(o.vehicle, QStringLiteral("HAWK-3"));
    QCOMPARE(o.tap, &mainCam.tap);
    QCOMPARE(o.source, mainCam.publishing);

    own.mustBind = true;                                    // may be another aircraft's
    o = SwarmRelay::feedsFrom({own}, &mainCam, 2, roster).value(0);
    QCOMPARE(o.skip, QStringLiteral("bind this feed to forward it"));
    QVERIFY(o.tap == nullptr);
    SwarmRelay relay;
    relay.sync({o}, fullSettings());
    QCOMPARE(relay.streamCount(), 0);
    QVERIFY(relay.statusText().contains(QStringLiteral("HAWK-3: bind this feed to forward it.")));

    own.ownStream = false;
    own.mustBind = false;
    own.uri.clear();
    o = SwarmRelay::feedsFrom({own}, &mainCam, 2, roster).value(0);
    QCOMPARE(o.skip, SwarmRelay::noStreamReason());
    QVERIFY(o.tap == nullptr);
}

// M2: an H.265 camera stays known as one over Try again (a quality or budget
// change), and a pipeline that takes another receiver learns it again.
void SwarmRelayTest::_codecKeptOverRetryAndRelearned()
{
    Cam a(QStringLiteral("udp265://0.0.0.0:5601"), '\xB1');
    a.codec = VideoTapCodec::H265;
    Cam b(QStringLiteral("udp://0.0.0.0:5602"), '\xB2');
    SwarmRelay::Settings s;
    s.encoder.name = QStringLiteral("h264_mf");
    s.encoder.ok = true;
    s.swarmQuality = RelayQuality::Full;            // what setSwarmQuality("full") sets
    s.budgetMbps = 100;
    SwarmRelay relay;
    QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a), feed(2, QStringLiteral("ALPHA-2"), &b)};
    // Full needs H.264: once the codec is seen, this feed is sent re-encoded
    QVERIFY(drive(relay, feeds, s, {&a}, [&] { return relay.qualityOf(1) == RelayQuality::Low; }));
    QCOMPARE(relay.qualityOf(2), RelayQuality::Full);

    relay.retry();                                  // as setSwarmQuality and setBudgetMbps do
    relay.sync(feeds, s);
    QCOMPARE(relay.qualityOf(1), RelayQuality::Low);

    // The feed moves to another receiver and address: learned again from its units
    relay.release(1);
    Cam moved(QStringLiteral("udp265://0.0.0.0:5609"), '\xB1');
    moved.codec = VideoTapCodec::H265;
    feeds[0] = feed(1, QStringLiteral("ALPHA-1"), &moved);
    relay.sync(feeds, s);
    QCOMPARE(relay.qualityOf(1), RelayQuality::Full);       // nothing known of this address yet
    QVERIFY(drive(relay, feeds, s, {&moved}, [&] { return relay.qualityOf(1) == RelayQuality::Low; }));
}

void SwarmRelayTest::_activeAttachedOnlyForTheActiveAircraft()
{
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    Cam b(QStringLiteral("udp://0.0.0.0:5602"), '\xB2');
    SwarmRelay relay;
    QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), nullptr), feed(2, QStringLiteral("ALPHA-2"), &b)};
    feeds[0].active = true;
    relay.sync(feeds, fullSettings());
    QCOMPARE(relay.streamCount(), 1);
    QVERIFY(!relay.activeAttached());               // only another aircraft is sent: nothing to hide
    feeds[0] = feed(1, QStringLiteral("ALPHA-1"), &a);
    feeds[0].active = true;
    relay.sync(feeds, fullSettings());
    QVERIFY(relay.activeAttached());
    relay.release(1);
    QVERIFY(!relay.activeAttached());
}

void SwarmRelayTest::_streamCapRetriedSlowly()
{
    START_SERVER(server);
    bool capped = true;
    server.override = [&capped](const MockRequest &r, MockResponse &out) {
        if (capped && r.method == "POST" && r.path() == "/api/gc/v1/live") {
            out.status = 429;
            out.body = "{\"error\":\"A station may run 16 live streams.\",\"code\":\"stream_cap\"}";
            return true;
        }
        return false;
    };
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    SwarmRelay relay;
    relay.setCapRetryScheduleMs({300, 600});
    const QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a)};
    QVERIFY(drive(relay, feeds, fullSettings(), {&a}, [&] { return opens(server).size() >= 2; }));
    capped = false;                                 // none of ours ended: the retry alone finds out
    QVERIFY(drive(relay, feeds, fullSettings(), {&a}, [&] { return sending(relay, server, 1); }));
    QVERIFY(relay.reasonFor(1).isEmpty());
}

void SwarmRelayTest::_fullMeasurementSustainedAndExpiring()
{
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    SwarmRelay relay;
    relay._fullSustainMs = 300;
    relay._fullExpiryMs = 900;
    const QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a)};
    SwarmRelay::Settings s;                         // Full, 4 Mb/s
    relay.sync(feeds, s);
    QCOMPARE(relay.streamCount(), 1);

    // The first half second, mostly a keyframe: the average starts at 4 Mb/s
    relay._measureFull(1, 10e6);
    QVERIFY(relay._fullCost(1) < 5.3e6);
    relay._measureFull(1, 40e6);
    relay.sync(feeds, s);
    QCOMPARE(relay.streamCount(), 1);               // over, but not for long
    QTest::qWait(400);
    relay.sync(feeds, s);
    QCOMPARE(relay.streamCount(), 0);               // sustained: given up
    QCOMPARE(relay.reasonFor(1), SwarmRelay::budgetReason(4));
    relay.sync(feeds, s);
    QCOMPARE(relay.streamCount(), 0);
    QTest::qWait(700);
    relay.sync(feeds, s);
    QCOMPARE(relay.streamCount(), 1);               // the measurement is forgotten: tried again
}

void SwarmRelayTest::_startRatePausesThenStarts()
{
    START_SERVER(server);
    int refused = 0;
    server.override = [&refused](const MockRequest &r, MockResponse &out) {
        if (r.method == "POST" && r.path() == "/api/gc/v1/live" && refused == 0) {
            ++refused;
            out.status = 429;
            out.body = "{\"error\":\"This station started 32 live streams in 10 seconds.\",\"code\":\"start_rate\"}";
            return true;
        }
        return false;
    };
    FleetLiveTransport transport;
    LiveSession session(&transport);
    session.setVehicle(QStringLiteral("HAWK-3"));
    session.setStartRatePauseMs(300);
    session.start();
    session.push(fragment());
    QTRY_VERIFY_WITH_TIMEOUT(session.startRateLimited(), 5000);
    QCOMPARE(session.state(), LiveSession::State::Paused);
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 1, 5000);
    QCOMPARE(opens(server).size(), 2);
    QVERIFY(!session.startRateLimited());
    QVERIFY(!session.streamCapped());
    session.stop();
}

void SwarmRelayTest::_initMemoryBudgetRetriedOnSameStream()
{
    START_SERVER(server);
    int refused = 0;
    server.override = [&refused](const MockRequest &r, MockResponse &out) {
        if (r.method == "PUT" && refused < 2) {
            ++refused;
            out.status = 429;
            out.body = "{\"error\":\"Live video on this server is at its memory budget.\",\"code\":\"memory_budget\"}";
            return true;
        }
        return false;
    };
    FleetLiveTransport transport;
    LiveSession session(&transport);
    session.setInitRetryScheduleMs({100, 200});
    session.start();
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 1, 5000);
    QCOMPARE(server.count("PUT", "/init"), 3);
    QCOMPARE(opens(server).size(), 1);                  // the same stream
    QCOMPARE(session.state(), LiveSession::State::Live);
    session.stop();
}

void SwarmRelayTest::_repeatedMemoryRefusalsShown()
{
    START_SERVER(server);
    bool full = true;
    server.override = [&full](const MockRequest &r, MockResponse &out) {
        if (full && r.method == "POST" && r.target.contains("/frag?")) {
            out.status = 429;
            out.body = "{\"error\":\"The live memory is full.\",\"code\":\"memory_budget\"}";
            return true;
        }
        return false;
    };
    FleetLiveTransport transport;
    LiveSession session(&transport);
    QSignalSpy keyframes(&session, &LiveSession::keyframeWanted);
    session.start();
    for (int i = 0; i < 5; ++i) {
        session.push(fragment());
    }
    QTRY_COMPARE_WITH_TIMEOUT(session.budgetDrops(), quint64(5), 5000);
    QVERIFY(session.memoryFull());
    QCOMPARE(keyframes.count(), 2);                     // the start's, then one for all the drops
    full = false;
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(session.sentFragments(), quint64(1), 5000);
    QVERIFY(!session.memoryFull());
    QVERIFY(!LiveSession::memoryFullText().isEmpty());
    session.stop();
}

// Server 2.3.0: another station's flight on POST /live is 400. The ref is left
// out and the picture goes on.
void SwarmRelayTest::_refusedFlightRefLeftOut()
{
    START_SERVER(server);
    server.override = [](const MockRequest &r, MockResponse &out) {
        if (r.method == "POST" && r.path() == "/api/gc/v1/live" && r.body.contains(kRefB.toLatin1())) {
            out.status = 400;
            out.body = "{\"error\":\"That flight belongs to another station. Name one of this station's own flights.\"}";
            return true;
        }
        return false;
    };
    FleetLiveTransport transport;
    LiveSession session(&transport);
    session.setVehicle(QStringLiteral("HAWK-3"));
    session.setFlightRefProvider([] { return kRefB; });
    session.start();
    session.push(fragment());
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 2, 5000);
    QCOMPARE(opens(server).size(), 2);
    QCOMPARE(opens(server).value(1).value(QStringLiteral("flight_ref")).toString(), QString());
    QCOMPARE(server.count("PATCH", "/api/gc/v1/live/"), 0);
    QCOMPARE(session.state(), LiveSession::State::Live);
    session.stop();
}

void SwarmRelayTest::_vehicleStrippedAndAircraftIdOnlyWithIt()
{
    START_SERVER(server);
    FleetLiveTransport transport;
    LiveSession session(&transport);
    session.setVehicle(QStringLiteral("HA") + QChar(0x202E) + QStringLiteral("WK\n") + QChar(0x200B));
    QCOMPARE(session.vehicle(), QStringLiteral("HAWK"));
    session.start();
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 1, 5000);
    QCOMPARE(opens(server).value(0).value(QStringLiteral("vehicle")).toString(), QStringLiteral("HAWK"));
    session.stop();

    FleetLiveTransport other;
    LiveSession nameless(&other);
    nameless.setVehicle(QString(QChar(0x200B)));
    nameless.setAircraftId(7);
    nameless.start();
    nameless.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(opens(server).size(), 2, 5000);
    QVERIFY(!opens(server).value(1).contains(QStringLiteral("vehicle")));
    QVERIFY(!opens(server).value(1).contains(QStringLiteral("aircraft_id")));
    nameless.stop();
}

// Relay review round 2: a stream that is paused (Fleet unreachable)
// says so, even when the server had refused it for memory just before.
void SwarmRelayTest::_memoryFullYieldsToPaused()
{
    START_SERVER(server);
    int refused = 0;
    server.override = [&refused](const MockRequest &r, MockResponse &out) {
        if (r.method == "POST" && r.target.contains("/frag?")) {
            if (refused < LiveSession::kMemoryFullAfter) {
                ++refused;
                out.status = 429;
                out.body = "{\"error\":\"The live memory is full.\",\"code\":\"memory_budget\"}";
            } else {
                out.status = 503;
                out.body = "{\"error\":\"unavailable\"}";
            }
            return true;
        }
        if (refused >= LiveSession::kMemoryFullAfter && r.method == "POST" && r.path() == "/api/gc/v1/live") {
            out.status = 503;
            out.body = "{\"error\":\"unavailable\"}";
            return true;
        }
        return false;
    };
    Cam a(QStringLiteral("udp://0.0.0.0:5601"), '\xB1');
    SwarmRelay relay;
    relay.setBackoffScheduleMs({60000});
    const QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), &a)};
    QVERIFY(drive(relay, feeds, fullSettings(), {&a}, [&] {
        LiveSession *const s = relay.session(1);
        return s && s->memoryFull() && s->state() == LiveSession::State::Paused;
    }));
    const QString text = relay.statusText();
    QVERIFY2(text.contains(QStringLiteral("Paused: Fleet unreachable")), qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("ALPHA-1")), qPrintable(text));
    QVERIFY2(!text.contains(LiveSession::memoryFullText()), qPrintable(text));
    QCOMPARE(relay.chipText(), QStringLiteral("Relay paused"));
    relay.stopAll();
}

// Relay review round 2: init refusals on one stream do not carry
// their back-off over to the next stream.
void SwarmRelayTest::_initRetryRestartsPerStream()
{
    START_SERVER(server);
    int putCount = 0;
    server.override = [&putCount](const MockRequest &r, MockResponse &out) {
        if (r.method != "PUT") {
            return false;
        }
        ++putCount;
        if (putCount == 1 || putCount == 3) {
            out.status = 429;
            out.body = "{\"error\":\"Live video on this server is at its memory budget.\",\"code\":\"memory_budget\"}";
            return true;
        }
        if (putCount == 2) {
            out.status = 404;                           // the server ended the stream: a new one
            out.body = "{\"error\":\"No such live stream.\"}";
            return true;
        }
        return false;
    };
    FleetLiveTransport transport;
    LiveSession session(&transport);
    // Without the reset, the new stream's first init retry would wait 20 s.
    session.setInitRetryScheduleMs({100, 20000});
    session.start();
    session.push(fragment());
    QTRY_COMPARE_WITH_TIMEOUT(server.fragCount(), 1, 5000);
    QCOMPARE(putCount, 4);
    QCOMPARE(opens(server).size(), 2);
    QCOMPARE(session.state(), LiveSession::State::Live);
    session.stop();
}

// Relay review round 2: an aircraft that was capped and then left
// does not keep the cap retry slow for the aircraft still here.
void SwarmRelayTest::_departedAircraftLeavesCapBackoff()
{
    SwarmRelay relay;
    relay.setCapRetryScheduleMs({300, 600, 1200});
    QList<SwarmRelay::Feed> feeds = {feed(1, QStringLiteral("ALPHA-1"), nullptr), feed(2, QStringLiteral("ALPHA-2"), nullptr)};
    relay.sync(feeds, fullSettings());
    relay._wasCapped.insert(2);
    relay._capRetryIndex = 2;
    relay.sync(feeds, fullSettings());
    QVERIFY(relay._wasCapped.contains(2));              // still here: kept
    QCOMPARE(relay._capRetryIndex, 2);
    feeds.removeLast();
    relay.sync(feeds, fullSettings());
    QVERIFY(relay._wasCapped.isEmpty());
    QCOMPARE(relay._capRetryIndex, 0);
    relay.stopAll();
}
