#include "SwarmVideoTest.h"

#include "video/swarm/SwarmFeedPolicy.h"
#include "video/swarm/SwarmVideo.h"
#include "video/record/VideoRecorder.h"
#include "video/record/RecordingRecovery.h"
#ifdef QGC_FFMPEG_STREAMING
#include "video/record/RecordingWriter.h"
#include "Fmp4Muxer.h"
#include "VideoTestStreams.h"
#endif

#include "MAVLinkLib.h"
#include "QGCVideoStreamInfo.h"

#include "LinkManager.h"
#include "MockConfiguration.h"
#include "MockLink.h"
#include "MultiVehicleManager.h"
#include "ParameterManager.h"
#include "QGCCorePlugin.h"
#include "QmlObjectListModel.h"
#include "SettingsManager.h"
#include "Vehicle.h"
#include "VideoManager.h"
#include "VideoReceiver.h"
#include "VideoSettings.h"

#include <functional>

#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>
#include <QtTest/QSignalSpy>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>
#include <QtCore/QRegularExpression>
#include <QtMultimediaQuick/private/qquickvideooutput_p.h>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtTest/QTest>

using namespace SwarmFeed;

namespace {

bool waitFor(const std::function<bool()> &condition, int timeoutMs)
{
    QElapsedTimer t;
    t.start();
    while (!condition()) {
        if (t.elapsed() > timeoutMs) {
            return false;
        }
        QTest::qWait(50);
    }
    return true;
}

/// What the connection looks like right now, for a failing wait: the vehicle count, and for each mock link its system ID,
/// MAVLink channel, whether its Vehicle exists, whether the initial connect finished and how far the parameters are.
QString connectState(const QList<SharedLinkInterfacePtr> &links)
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    QStringList ids;
    for (int i = 0; i < mvm->vehicles()->count(); i++) {
        if (const Vehicle *const v = qobject_cast<const Vehicle *>(mvm->vehicles()->get(i))) {
            ids << QString::number(v->id());
        }
    }
    QStringList parts;
    parts << QStringLiteral("vehicles=%1 [%2]").arg(mvm->vehicles()->count()).arg(ids.join(QLatin1Char(',')));
    parts << QStringLiteral("links in LinkManager=%1").arg(LinkManager::instance()->links().size());
    for (const SharedLinkInterfacePtr &l : links) {
        const MockLink *const mock = qobject_cast<const MockLink *>(l.get());
        const int sysid = mock ? mock->vehicleId() : -1;
        Vehicle *const v = mvm->getVehicleById(sysid);
        QString s = QStringLiteral("link sysid=%1 channel=%2 vehicle=%3")
                        .arg(sysid).arg(l ? int(l->mavlinkChannel()) : -1).arg(v ? QStringLiteral("yes") : QStringLiteral("none"));
        if (v) {
            s += QStringLiteral(" initialConnectComplete=%1 parametersReady=%2 parameterProgress=%3")
                     .arg(v->isInitialConnectComplete()).arg(v->parameterManager()->parametersReady())
                     .arg(v->parameterManager()->loadProgress(), 0, 'f', 2);
        }
        parts << s;
    }
    return parts.join(QStringLiteral("; "));
}

bool plainWording(const QString &text)
{
    static const QRegularExpression banned(QStringLiteral("\\b(safe|approved|cleared|compliant)\\b"),
                                           QRegularExpression::CaseInsensitiveOption);
    return !text.contains(banned) && !text.contains(QChar(0x2014));
}

QString udp264()
{
    return QString::fromLatin1(VideoSettings::videoSourceUDPH264);
}

Binding bindTo(int sysid, const QString &uid2 = QString(), int port = 0, const QString &uid = QString())
{
    Binding b;
    b.source = udp264();
    b.url = QStringLiteral("0.0.0.0:%1").arg(port > 0 ? port : 5600 + sysid);
    b.sysid = sysid;
    b.uid2 = uid2;
    b.uid = uid;
    b.label = QStringLiteral("ALPHA-%1").arg(sysid);
    return b;
}

Aircraft air(int key, int sysid, const QString &uid2 = QString(), bool active = false, bool held = false,
             const QString &uid = QString())
{
    Aircraft a;
    a.key = key;
    a.sysid = sysid;
    a.uid2 = uid2;
    a.uid = uid;
    a.name = QStringLiteral("ALPHA-%1").arg(sysid);
    a.active = active;
    a.held = held;
    return a;
}

Tile tileFor(const Plan &p, int key)
{
    for (const Tile &t : p.tiles) {
        if (t.key == key) {
            return t;
        }
    }
    return Tile();
}

int countState(const Plan &p, State s)
{
    int n = 0;
    for (const Tile &t : p.tiles) {
        n += (t.state == s) ? 1 : 0;
    }
    return n;
}

void resetVideoSettings()
{
    VideoSettings *const vs = SettingsManager::instance()->videoSettings();
    vs->videoSource()->setRawValue(vs->videoSource()->rawDefaultValue());
    vs->udpUrl()->setRawValue(vs->udpUrl()->rawDefaultValue());
    vs->streamEnabled()->setRawValue(vs->streamEnabled()->rawDefaultValue());
    vs->lowLatencyMode()->setRawValue(vs->lowLatencyMode()->rawDefaultValue());
}

/// A receiver that only counts, and answers start and stop at once as GC's
/// FFmpeg receiver does.
class CountingReceiver : public VideoReceiver
{
public:
    CountingReceiver() { ++created; }
    ~CountingReceiver() override { ++destroyed; }

    void start(uint32_t timeout) override { Q_UNUSED(timeout); ++starts; emit onStartComplete(STATUS_OK); }
    void stop() override { ++stops; emit onStopComplete(STATUS_OK); }
    void startDecoding(void *sink) override { Q_UNUSED(sink); ++decodes; }
    void stopDecoding() override {}
    void startRecording(const QString &videoFile, FILE_FORMAT format) override { Q_UNUSED(videoFile); Q_UNUSED(format); }
    void stopRecording() override {}
    void takeScreenshot(const QString &imageFile) override { Q_UNUSED(imageFile); }

    int starts = 0;
    int stops = 0;
    int decodes = 0;
    static inline int created = 0;
    static inline int destroyed = 0;
};

} // namespace

// ---------------------------------------------------------------- set up

void SwarmVideoTest::cleanup()
{
    for (const SharedLinkInterfacePtr &link : _links) {
        if (link) {
            link->disconnect();
        }
    }
    _links.clear();
    QVERIFY(waitFor([] { return MultiVehicleManager::instance()->vehicles()->count() == 0; }, 10000));
    resetVideoSettings();
    UnitTest::cleanup();
}

SharedLinkInterfacePtr SwarmVideoTest::_startMock(const QString &name)
{
    MockConfiguration *const c = new MockConfiguration(name);
    SharedLinkConfigurationPtr cfg(c);
    c->setDynamic(true);
    c->setFirmwareType(MAV_AUTOPILOT_PX4);
    c->setVehicleType(MAV_TYPE_QUADROTOR);
    c->setIncrementVehicleId(true);     // one aircraft per link, each its own system ID
    SharedLinkInterfacePtr link;
    if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
        link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
    }
    return link;
}

MockLink *SwarmVideoTest::_mock(const SharedLinkInterfacePtr &link) const
{
    return qobject_cast<MockLink *>(link.get());
}

Vehicle *SwarmVideoTest::_vehicleFor(const SharedLinkInterfacePtr &link) const
{
    MockLink *const mock = _mock(link);
    return mock ? MultiVehicleManager::instance()->getVehicleById(mock->vehicleId()) : nullptr;
}

bool SwarmVideoTest::_startAircraft(int count)
{
    while (_links.size() < count) {
        const SharedLinkInterfacePtr link = _startMock(QStringLiteral("G118 mock %1").arg(_links.size() + 1));
        if (!link) {
            return false;
        }
        _links << link;
    }
    return waitFor([this, count] {
        if (MultiVehicleManager::instance()->vehicles()->count() != count) {
            return false;
        }
        for (const SharedLinkInterfacePtr &l : _links) {
            Vehicle *v = _vehicleFor(l);
            if (!v || !v->isInitialConnectComplete()) {
                return false;
            }
        }
        return true;
    }, 20000);
}

// ---------------------------------------------------------------- pure rules

// The hardware ID is the key: the bound aircraft keeps its feed under a new
// system ID, and the comparison ignores case.
void SwarmVideoTest::_bindingByHardwareId()
{
    const QList<Binding> bindings = { bindTo(2, QStringLiteral("aa"), 5602) };
    QVERIFY(match(bindings[0], air(2, 7, QStringLiteral("AA"))) == Match::Yes);

    const Plan p = plan(bindings, { air(1, 1, QStringLiteral("11"), true), air(2, 7, QStringLiteral("aa")) }, 4, true);
    QCOMPARE(p.tiles.size(), 2);
    const Tile t = tileFor(p, 2);
    QVERIFY(t.state == State::Decode);
    QCOMPARE(t.uri, QStringLiteral("udp://0.0.0.0:5602"));
    QCOMPARE(t.name, QStringLiteral("ALPHA-7"));
    QVERIFY(t.note.isEmpty());
    QCOMPARE(p.tiles.first().key, 1);           // the active aircraft first
}

// No hardware ID: the system ID is the key, the tile says so, and the binding
// takes the aircraft's hardware ID the first time it reports one.
void SwarmVideoTest::_bindingFallsBackToSysid()
{
    QList<Binding> bindings = { bindTo(2) };
    QList<Aircraft> aircraft = { air(1, 1, QString(), true), air(2, 2) };
    Plan p = plan(bindings, aircraft, 4, true);
    Tile t = tileFor(p, 2);
    QVERIFY(t.state == State::Decode);
    QCOMPARE(t.note, sysidOnlyNote(2));
    QVERIFY(!learnHardwareIds(bindings, aircraft, p));     // nothing reported yet

    aircraft[1].uid2 = QStringLiteral("bb");
    p = plan(bindings, aircraft, 4, true);
    QVERIFY(learnHardwareIds(bindings, aircraft, p));
    QCOMPARE(bindings[0].uid2, QStringLiteral("bb"));
    QVERIFY(!learnHardwareIds(bindings, aircraft, plan(bindings, aircraft, 4, true)));
    t = tileFor(plan(bindings, aircraft, 4, true), 2);
    QVERIFY(t.state == State::Decode);
    QVERIFY(t.note.isEmpty());
}

// A different aircraft on the bound system ID never inherits the feed, and
// the main view never shows it under that aircraft's name.
void SwarmVideoTest::_otherAircraftDoesNotInherit()
{
    QList<Binding> bindings = { bindTo(2, QStringLiteral("aa")) };

    // Another hardware ID on system ID 2
    Plan p = plan(bindings, { air(1, 1), air(3, 2, QStringLiteral("cc"), true) }, 4, true);
    Tile t = tileFor(p, 3);
    QVERIFY(t.state == State::OtherAircraft);
    QVERIFY(t.uri.isEmpty());
    QCOMPARE(p.decoded, 1);                     // its own stream in the main view takes a slot
    QVERIFY(p.mainOverride);
    QVERIFY(p.mainUri.isEmpty());
    QVERIFY(p.allowVehicleStream);              // only its own stream, never the saved one
    QCOMPARE(p.mainText, noFeedMainText(QStringLiteral("ALPHA-2")));

    // No hardware ID reported yet: waiting, nothing decoded, not even its own stream
    p = plan(bindings, { air(1, 1), air(4, 2, QString(), true) }, 4, true);
    t = tileFor(p, 4);
    QVERIFY(t.state == State::Waiting);
    QVERIFY(t.uri.isEmpty());
    QVERIFY(p.mainOverride);
    QVERIFY(p.mainUri.isEmpty());
    QVERIFY(!p.allowVehicleStream);
    QCOMPARE(p.mainText, waitingText(QStringLiteral("ALPHA-2")));

    // A binding by system ID that learned the first aircraft's ID
    bindings = { bindTo(2) };
    QList<Aircraft> first = { air(1, 1, QString(), true), air(5, 2, QStringLiteral("aa")) };
    QVERIFY(learnHardwareIds(bindings, first, plan(bindings, first, 4, true)));
    p = plan(bindings, { air(1, 1, QString(), true), air(6, 2, QStringLiteral("cc")) }, 4, true);
    QVERIFY(tileFor(p, 6).state == State::OtherAircraft);
    QCOMPARE(p.decoded, 1);                     // the active aircraft's own stream only
}

// uid on one side and uid2 on the other cannot be compared: say so, decode nothing.
void SwarmVideoTest::_hardwareIdKindsNotCompared()
{
    const QList<Binding> bindings = { bindTo(2, QStringLiteral("aa")) };
    QVERIFY(match(bindings[0], air(2, 2, QString(), false, false, QStringLiteral("0102"))) == Match::Uncertain);
    QVERIFY(match(bindings[0], air(2, 9, QString(), false, false, QStringLiteral("0102"))) == Match::No);
    const Plan p = plan(bindings, { air(1, 1, QString(), true), air(2, 2, QString(), false, false, QStringLiteral("0102")) }, 4, true);
    QVERIFY(tileFor(p, 2).state == State::Uncertain);
    QCOMPARE(tileFor(p, 2).text, uncertainText(QStringLiteral("ALPHA-2")));
    QCOMPARE(p.decoded, 1);                     // the active aircraft's own stream only
}

// G116 SysidLinkGuard holds the system ID: the tile says so and nothing is
// decoded for it, in a tile or in the main view.
void SwarmVideoTest::_duplicateSysidHeldDecodesNothing()
{
    QList<Binding> bindings = { bindTo(1), bindTo(2) };
    QList<Aircraft> aircraft = { air(1, 1, QString(), true), air(2, 2, QStringLiteral("aa"), false, true) };
    Plan p = plan(bindings, aircraft, 4, true);
    const Tile t = tileFor(p, 2);
    QVERIFY(t.state == State::Held);
    QCOMPARE(t.text, QStringLiteral("Feed held: two aircraft report system ID 2"));
    QVERIFY(t.uri.isEmpty());
    QCOMPARE(p.decoded, 1);                     // the active aircraft's main feed only
    QVERIFY(!learnHardwareIds(bindings, aircraft, p));     // never learned while held
    QVERIFY(bindings[1].uid2.isEmpty());

    // The active aircraft held: the main view decodes nothing and says why
    aircraft = { air(1, 1), air(2, 2, QString(), true, true) };
    p = plan(bindings, aircraft, 4, true);
    QVERIFY(p.mainOverride);
    QVERIFY(p.mainUri.isEmpty());
    QVERIFY(!p.allowVehicleStream);
    QCOMPARE(p.mainText, heldText(2));

    // The hold ends: decoded again
    aircraft[1].held = false;
    p = plan(bindings, aircraft, 4, true);
    QVERIFY(tileFor(p, 2).state == State::Main);
    QCOMPARE(p.mainUri, QStringLiteral("udp://0.0.0.0:5602"));
}

// Six bound aircraft, cap 4: the active one is the main view, three tiles
// decode, two are named placeholders.
void SwarmVideoTest::_decodeCapPlaceholders()
{
    QList<Binding> bindings;
    QList<Aircraft> aircraft;
    for (int s = 1; s <= 6; ++s) {
        bindings << bindTo(s);
        aircraft << air(s, s, QString(), s == 3);
    }
    QCOMPARE(kDefaultCap, 4);
    const Plan p = plan(bindings, aircraft, kDefaultCap, true);
    QCOMPARE(p.tiles.size(), 6);
    QCOMPARE(p.tiles.first().key, 3);
    QVERIFY(p.tiles.first().state == State::Main);
    QCOMPARE(p.decoded, 4);
    QCOMPARE(countState(p, State::Decode), 3);
    QCOMPARE(countState(p, State::OverCap), 2);
    QCOMPARE(tileFor(p, 5).text, QStringLiteral("ALPHA-5: not decoded, over the 4 feed limit"));
    QVERIFY(tileFor(p, 6).state == State::OverCap);
    QVERIFY(tileFor(p, 5).uri.isEmpty());
    QCOMPARE(p.mainUri, QStringLiteral("udp://0.0.0.0:5603"));
}

void SwarmVideoTest::_decodeCapChangeApplies()
{
    QList<Binding> bindings;
    QList<Aircraft> aircraft;
    for (int s = 1; s <= 6; ++s) {
        bindings << bindTo(s);
        aircraft << air(s, s, QString(), s == 1);
    }
    Plan p = plan(bindings, aircraft, 2, true);
    QCOMPARE(p.decoded, 2);
    QCOMPARE(countState(p, State::OverCap), 4);
    QCOMPARE(tileFor(p, 6).text, overCapText(QStringLiteral("ALPHA-6"), 2));

    QCOMPARE(clampCap(0), kMinCap);
    QCOMPARE(clampCap(99), kMaxCap);
    p = plan(bindings, aircraft, 0, true);
    QCOMPARE(p.decoded, 1);                     // the main view always keeps its feed
    p = plan(bindings, aircraft, 16, true);
    QCOMPARE(p.decoded, 6);
    QCOMPARE(countState(p, State::OverCap), 0);

    // The setting itself: clamped, and a change is applied straight away
    SwarmVideo sv(nullptr, false);
    sv._mainHook = [](const Plan &) {};
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    QCOMPARE(sv.decodeCap(), kDefaultCap);
    sv.setDecodeCap(0);
    QCOMPARE(sv.decodeCap(), kMinCap);
    sv.setDecodeCap(100);
    QCOMPARE(sv.decodeCap(), kMaxCap);
}

// Feature off, one vehicle, or no feeds bound: no plan and no override, so
// VideoManager is exactly as before.
void SwarmVideoTest::_offOrSingleVehicleIsToday()
{
    const QList<Binding> bindings = { bindTo(1), bindTo(2) };
    Plan p = plan(bindings, { air(1, 1, QString(), true), air(2, 2) }, 4, false);
    QVERIFY(p.tiles.isEmpty());
    QVERIFY(!p.mainOverride);
    p = plan(bindings, { air(1, 1, QString(), true) }, 4, true);
    QVERIFY(p.tiles.isEmpty());
    QVERIFY(!p.mainOverride);
    p = plan({}, { air(1, 1, QString(), true), air(2, 2) }, 4, true);
    QVERIFY(p.tiles.isEmpty());
    QVERIFY(!p.mainOverride);

    // Off by default
    SwarmVideo sv(nullptr, false);
    QVERIFY(!sv.enabled());
    QVERIFY(!sv.gridAvailable());
    QVERIFY(sv.tiles().isEmpty());
}

void SwarmVideoTest::_receiverUriAndChecks()
{
    Binding b = bindTo(2);
    QCOMPARE(receiverUri(b), QStringLiteral("udp://0.0.0.0:5602"));
    b.source = QString::fromLatin1(VideoSettings::videoSourceUDPH265);
    QCOMPARE(receiverUri(b), QStringLiteral("udp265://0.0.0.0:5602"));
    b.source = QString::fromLatin1(VideoSettings::videoSourceMPEGTS);
    QCOMPARE(receiverUri(b), QStringLiteral("mpegts://0.0.0.0:5602"));
    b.source = QString::fromLatin1(VideoSettings::videoSourceTCP);
    b.url = QStringLiteral("192.0.2.5:5000");
    QCOMPARE(receiverUri(b), QStringLiteral("tcp://192.0.2.5:5000"));
    b.source = QString::fromLatin1(VideoSettings::videoSourceRTSP);
    b.url = QStringLiteral("rtsp://192.0.2.5:8554/live");
    QCOMPARE(receiverUri(b), QStringLiteral("rtsp://192.0.2.5:8554/live"));
    b.source = QString::fromLatin1(VideoSettings::videoDisabled);
    QVERIFY(receiverUri(b).isEmpty());

    QVERIFY(checkSource(udp264(), QStringLiteral("0.0.0.0:5601")).isEmpty());
    QVERIFY(!checkSource(udp264(), QStringLiteral("udp://0.0.0.0:5601")).isEmpty());
    QVERIFY(!checkSource(udp264(), QStringLiteral("0.0.0.0")).isEmpty());
    QVERIFY(!checkSource(udp264(), QString()).isEmpty());
    QVERIFY(checkSource(QString::fromLatin1(VideoSettings::videoSourceRTSP), QStringLiteral("rtsp://h:554/x")).isEmpty());
    QVERIFY(!checkSource(QString::fromLatin1(VideoSettings::videoSourceRTSP), QStringLiteral("h:554")).isEmpty());
    QVERIFY(!checkSource(QStringLiteral("Video Stream Disabled"), QStringLiteral("0.0.0.0:5601")).isEmpty());

    // Round trip through the saved form
    Binding r = bindTo(3, QStringLiteral("aa"), 5610, QStringLiteral("0102"));
    QVERIFY(Binding::fromMap(r.toMap()) == r);
}

// Item 4: with two or more vehicles the file names carry the active aircraft's name.
void SwarmVideoTest::_recordingFileNames()
{
    QCOMPARE(VideoManager::recordingFileBase(QStringLiteral("2026-12-03_10.00.00"), QString()),
             QStringLiteral("2026-12-03_10.00.00"));
    QCOMPARE(VideoManager::recordingFileBase(QStringLiteral("2026-12-03_10.00.00"), QStringLiteral("ALPHA-2")),
             QStringLiteral("2026-12-03_10.00.00_ALPHA-2"));
    // The guardrail and M3: the name only while the main view shows the
    // active aircraft's own video, with two or more vehicles
    const QList<Binding> two = { bindTo(1), bindTo(2) };
    const QList<Aircraft> both = { air(1, 1, QString(), true), air(2, 2) };
    QCOMPARE(recordingTag(plan(two, both, 4, true), 2, false), QStringLiteral("ALPHA-1"));
    QVERIFY(recordingTag(plan(two, both, 4, false), 2, false).isEmpty());          // feature off
    QVERIFY(recordingTag(plan({}, both, 4, true), 2, true).isEmpty());             // on, no bindings
    QVERIFY(recordingTag(plan(two, both, 4, true), 1, false).isEmpty());           // one vehicle
    const QList<Binding> onlyTwo = { bindTo(2) };
    const Plan ownStream = plan(onlyTwo, both, 4, true);                            // ALPHA-1 has no feed bound
    QVERIFY(ownStream.allowVehicleStream);
    QVERIFY(recordingTag(ownStream, 2, false).isEmpty());                           // its own stream not in use
    QCOMPARE(recordingTag(ownStream, 2, true), QStringLiteral("ALPHA-1"));         // its own stream shown
    QCOMPARE(VideoManager::recordingFileBase(QStringLiteral("s"), QStringLiteral("Survey 1/A")),
             QStringLiteral("s_Survey_1_A"));
#ifdef QGC_FFMPEG_STREAMING
    QCOMPARE(RecordingWriter::partBase(QStringLiteral("st"), QStringLiteral("main"), QString(), QStringLiteral("20261203T100000Z")),
             QStringLiteral("st-main-20261203T100000Z"));
    QCOMPARE(RecordingWriter::partBase(QStringLiteral("st"), QStringLiteral("main"), QStringLiteral("ALPHA-2"), QStringLiteral("20261203T100000Z")),
             QStringLiteral("st-main-ALPHA-2-20261203T100000Z"));
#endif
}

void SwarmVideoTest::_plainWording()
{
    const QStringList texts = {
        heldText(2), overCapText(QStringLiteral("ALPHA-5"), 4), waitingText(QStringLiteral("ALPHA-2")),
        uncertainText(QStringLiteral("ALPHA-2")), otherAircraftText(2), noFeedText(), mainShownText(),
        noFeedMainText(QStringLiteral("ALPHA-2")), noActiveText(), sysidOnlyNote(2),
        checkSource(QString(), QString()), checkSource(udp264(), QStringLiteral("x")),
        conflictText(QStringLiteral("ALPHA-1"), QStringLiteral("ALPHA-2"), endpointOf(QStringLiteral("udp://0.0.0.0:5601"))),
        addressTakenText(QStringLiteral("ALPHA-2"), endpointOf(QStringLiteral("tcp://192.0.2.5:5000"))),
        streamRefusedText(QStringLiteral("BRAVO-2"), QStringLiteral("ALPHA-1")),
        savedSourceHeldText(QStringLiteral("ALPHA-1"), QStringLiteral("BRAVO-2")),
    };
    for (const QString &t : texts) {
        QVERIFY2(!t.isEmpty() && plainWording(t), qPrintable(t));
    }
}

// ---------------------------------------------------------------- VideoManager

namespace {

/// A VIDEO_STREAM_INFORMATION as the aircraft's camera sends it.
QGCVideoStreamInfo *makeStreamInfo(uint8_t type, const QString &uri, uint8_t encoding, QObject *parent)
{
    QByteArray nameBA = QByteArrayLiteral("STREAM 1");
    nameBA.resize(MAVLINK_MSG_VIDEO_STREAM_INFORMATION_FIELD_NAME_LEN);
    QByteArray uriBA = uri.toUtf8();
    uriBA.resize(MAVLINK_MSG_VIDEO_STREAM_INFORMATION_FIELD_URI_LEN);
    mavlink_message_t msg{};
    (void) mavlink_msg_video_stream_information_pack_chan(1, MAV_COMP_ID_CAMERA, 0, &msg, 1, 1, type,
                                                          VIDEO_STREAM_STATUS_FLAGS_RUNNING, 30, 1920, 1080, 1000, 0, 70,
                                                          nameBA.constData(), uriBA.constData(), encoding, 0);
    mavlink_video_stream_information_t info{};
    mavlink_msg_video_stream_information_decode(&msg, &info);
    return new QGCVideoStreamInfo(info, parent);
}

VideoRecorder::Target target(int sysid, const QString &ref)
{
    VideoRecorder::Target t;
    t.sysid = sysid;
    t.name = QStringLiteral("%1-%2").arg(sysid == 1 ? QStringLiteral("ALPHA") : QStringLiteral("BRAVO")).arg(sysid);
    t.ref = ref;
    t.vehicleKey = t.name;
    t.following = true;
    t.keepWithoutRef = true;
    return t;
}

QJsonObject firstLine(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readLine()).object() : QJsonObject();
}

#ifdef QGC_FFMPEG_STREAMING
RecordingConfig recordingConfig(const QString &folder)
{
    RecordingConfig c;
    c.folder = folder;
    c.station = QStringLiteral("st");
    c.camera = QStringLiteral("main");
    c.freeBytes = [](const QString &) { return qint64(100) * 1024 * 1024 * 1024; };
    return c;
}

void feedPackets(RecordingWriter &w, int from, int to, quint64 generation)
{
    for (int i = from; i < to; ++i) {
        w.handleItem(VideoTapItem(VideoTest::packet(false, quint64(i), (i % 30) == 0, 2000, generation)));
    }
}
#endif

class FakeMainReceiver : public VideoReceiver
{
public:
    explicit FakeMainReceiver(const QString &name) { setName(name); }
    void start(uint32_t timeout) override { Q_UNUSED(timeout); ++starts; }
    void stop() override { ++stops; }
    void startDecoding(void *sink) override { Q_UNUSED(sink); }
    void stopDecoding() override {}
    void startRecording(const QString &videoFile, FILE_FORMAT format) override { Q_UNUSED(videoFile); Q_UNUSED(format); }
    void stopRecording() override {}
    void takeScreenshot(const QString &imageFile) override { Q_UNUSED(imageFile); }
    int starts = 0;
    int stops = 0;
};

} // namespace

// The main receiver follows the active aircraft's bound feed while the
// override is on, decodes nothing when held, and is back on the saved
// source as soon as it is off.
void SwarmVideoTest::_mainOverrideOnVideoManager()
{
    if (!VideoManager::videoOutputBackend()) {
        QSKIP("Needs a VideoOutput video backend (GStreamer off, FFmpeg receiver or Qt Multimedia)");
    }
    VideoSettings *const vs = SettingsManager::instance()->videoSettings();
    vs->udpUrl()->setRawValue(QStringLiteral("127.0.0.1:56999"));
    vs->streamEnabled()->setRawValue(true);
    vs->videoSource()->setRawValue(udp264());
    const QString saved = QStringLiteral("udp://127.0.0.1:56999");

    QQuickWindow window;
    QQuickVideoOutput *const output = new QQuickVideoOutput(window.contentItem());
    output->setObjectName(QStringLiteral("videoContent"));
    FakeMainReceiver *const receiver = new FakeMainReceiver(QStringLiteral("videoContent"));

    {
        VideoManager vm;
        vm._initVideoReceiver(receiver, &window);
        QCOMPARE(receiver->uri(), saved);
        QVERIFY(vm.feedNoteText().isEmpty());

        // Off: nothing changes
        vm.setFeedOverride(false, QString(), QString(), false);
        QCOMPARE(receiver->uri(), saved);

        vm.setFeedOverride(true, QStringLiteral("udp://0.0.0.0:5602"), QString(), false);
        QCOMPARE(receiver->uri(), QStringLiteral("udp://0.0.0.0:5602"));
        QVERIFY(vm.hasVideo());
        QVERIFY(vm.isStreamSource());

        vm.setFeedOverride(true, QString(), heldText(2), false);
        QVERIFY(receiver->uri().isEmpty());
        QCOMPARE(vm.feedNoteText(), heldText(2));

        // None bound and the aircraft offers no stream: still never the saved source
        vm.setFeedOverride(true, QString(), noFeedMainText(QStringLiteral("ALPHA-3")), true);
        QVERIFY(receiver->uri().isEmpty());

        vm.setFeedOverride(false, QString(), QString(), false);
        QCOMPARE(receiver->uri(), saved);
        QVERIFY(vm.feedNoteText().isEmpty());

        // The recording tag is kept for the default file name
        vm.setRecordingTag(QStringLiteral("ALPHA-2"));
        QCOMPARE(vm.recordingTag(), QStringLiteral("ALPHA-2"));
    }
    delete receiver;
}

// ---------------------------------------------------------------- MockLink

// A receiver runs for each bound, non-active aircraft within the cap; it
// stops when its aircraft is removed and a new connection of the same
// aircraft (same hardware ID, here under a new system ID) gets one again.
void SwarmVideoTest::_receiversStopOnRemovalAndRestart()
{
    QVERIFY(_startAircraft(3));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();

    QHash<int, QString> ids;
    for (const SharedLinkInterfacePtr &l : _links) {
        const int sysid = _vehicleFor(l)->id();
        ids.insert(sysid, QStringLiteral("hw%1").arg(sysid));
    }
    QList<QPair<int, QString>> starts;
    QList<int> stops;
    Plan lastMain;

    SwarmVideo sv(nullptr, false);
    sv._describeHook = [&ids, mvm](Vehicle *v, int key) {
        Aircraft a = air(key, v->id(), ids.value(v->id()), mvm->activeVehicle() == v);
        return a;
    };
    sv._startHook = [&starts](int key, const QString &uri) { starts << qMakePair(key, uri); };
    sv._stopHook = [&stops](int key) { stops << key; };
    sv._mainHook = [&lastMain](const Plan &p) { lastMain = p; };
    int port = 5610;
    QHash<int, QString> uriOf;
    for (auto it = ids.constBegin(); it != ids.constEnd(); ++it) {
        sv._bindings << bindTo(it.key(), it.value(), port);
        uriOf.insert(it.key(), QStringLiteral("udp://0.0.0.0:%1").arg(port));
        ++port;
    }
    sv.setEnabled(true);

    Vehicle *const active = mvm->activeVehicle();
    QVERIFY(active);
    QCOMPARE(starts.size(), 2);
    for (const auto &s : std::as_const(starts)) {
        QVERIFY(s.first != sv._keyFor(active));
    }
    QVERIFY(lastMain.mainOverride);
    QCOMPARE(lastMain.mainUri, uriOf.value(active->id()));
    QVERIFY(sv.gridAvailable());
    QCOMPARE(sv.tileKeys().size(), 3);

    // Cap 2: the main view plus one tile
    sv.setDecodeCap(2);
    QCOMPARE(stops.size(), 1);
    sv.setDecodeCap(4);
    QCOMPARE(starts.size(), 3);
    starts.clear();
    stops.clear();

    // Remove a non-active aircraft: its receiver stops
    SharedLinkInterfacePtr gone;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) != active) {
            gone = l;
            break;
        }
    }
    Vehicle *const goneVehicle = _vehicleFor(gone);
    const int goneKey = sv._keyFor(goneVehicle);
    const int goneSysid = goneVehicle->id();
    QVERIFY(goneKey > 0);
    const QPointer<Vehicle> goneGuard(goneVehicle);
    _links.removeAll(gone);
    gone->disconnect();
    gone.reset();
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 2; }, 10000));
    // The Vehicle object is deleted a little later (a 20 ms timer, then a deferred delete). The aircraft comes back only
    // after the old object is really gone, so nothing of the old one is still around while the new one connects.
    QVERIFY2(waitFor([&goneGuard] { return goneGuard.isNull(); }, 10000),
             qPrintable(QStringLiteral("the removed Vehicle object was not deleted: ") + connectState(_links)));
    QVERIFY(stops.contains(goneKey));
    QVERIFY(starts.isEmpty());
    for (const QVariant &k : sv.tileKeys()) {
        QVERIFY(k.toInt() != goneKey);
    }

    // The same aircraft comes back (same hardware ID): a new receiver for it
    const SharedLinkInterfacePtr back = _startMock(QStringLiteral("G118 mock back"));
    QVERIFY(back);
    _links << back;
    QVERIFY2(waitFor([this, mvm] {
        return mvm->vehicles()->count() == 3 && _vehicleFor(_links.last()) && _vehicleFor(_links.last())->isInitialConnectComplete();
    }, 20000), qPrintable(QStringLiteral("the aircraft that came back did not finish its initial connect: ") + connectState(_links)));
    Vehicle *const backVehicle = _vehicleFor(back);
    ids.insert(backVehicle->id(), ids.value(goneSysid));
    sv.refresh();
    const int backKey = sv._keyFor(backVehicle);
    QVERIFY(backKey > 0 && backKey != goneKey);
    bool restarted = false;
    for (const auto &s : std::as_const(starts)) {
        restarted |= (s.first == backKey && s.second == uriOf.value(goneSysid));
    }
    QVERIFY(restarted);
    QCOMPARE(sv.currentPlan().decoded, 3);

    // Feature off: every receiver stops and the main view is as before
    stops.clear();
    sv.setEnabled(false);
    QCOMPARE(stops.size(), 2);
    QVERIFY(!lastMain.mainOverride);
    QVERIFY(!sv.gridAvailable());
}

// A tile tap is G116's active-vehicle change: the aircraft becomes active and
// a joystick hold is released. A tile of a removed aircraft does nothing.
void SwarmVideoTest::_tileTapChangesActiveThroughG116()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();

    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    sv._mainHook = [](const Plan &) {};
    for (const SharedLinkInterfacePtr &l : _links) {
        sv._bindings << bindTo(_vehicleFor(l)->id());
    }
    sv.setEnabled(true);

    Vehicle *const active = mvm->activeVehicle();
    Vehicle *other = nullptr;
    SharedLinkInterfacePtr otherLink;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) != active) {
            other = _vehicleFor(l);
            otherLink = l;
        }
    }
    QVERIFY(active && other);
    const int otherKey = sv._keyFor(other);
    QVERIFY(otherKey > 0);
    QVERIFY(!sv.activateTile(9999));

    mvm->_setManualControlHeld(true);
    QVERIFY(mvm->manualControlHeld());
    QVERIFY(sv.activateTile(otherKey));
    QVERIFY(!mvm->manualControlHeld());
    QVERIFY(waitFor([mvm, other] { return mvm->activeVehicle() == other; }, 5000));
    QVERIFY(waitFor([&sv, otherKey] { return sv.tile(otherKey).value(QStringLiteral("active")).toBool(); }, 5000));
    QCOMPARE(sv.tile(otherKey).value(QStringLiteral("state")).toString(), QStringLiteral("main"));

    // The aircraft is removed: its tile can no longer make anything active
    _links.removeAll(otherLink);
    otherLink->disconnect();
    otherLink.reset();
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    QVERIFY(!sv.activateTile(otherKey));
    mvm->confirmActiveVehicle();
}

// The real receiver path with a counting receiver: one receiver while the
// tile shows, stopped and kept for reuse when the tile goes or the aircraft
// is removed, reused on the next connection, never more than needed.
void SwarmVideoTest::_receiversReusedNotLeaked()
{
    if (!VideoManager::videoOutputBackend()) {
        QSKIP("Needs a VideoOutput video backend (GStreamer off, FFmpeg receiver or Qt Multimedia)");
    }
    {
        QQuickVideoOutput probe;
        if (!QGCCorePlugin::instance()->createVideoSink(&probe, nullptr)) {
            QSKIP("No video sink in this build");
        }
    }

    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    QHash<int, QString> ids;
    for (const SharedLinkInterfacePtr &l : _links) {
        ids.insert(_vehicleFor(l)->id(), QStringLiteral("hw%1").arg(_vehicleFor(l)->id()));
    }

    CountingReceiver::created = 0;
    CountingReceiver::destroyed = 0;
    QList<QPointer<CountingReceiver>> made;
    QQuickWindow window;

    {
        SwarmVideo sv(nullptr, false);
        sv._describeHook = [&ids, mvm](Vehicle *v, int key) { return air(key, v->id(), ids.value(v->id()), mvm->activeVehicle() == v); };
        sv._mainHook = [](const Plan &) {};
        sv._receiverFactory = [&made]() {
            CountingReceiver *r = new CountingReceiver();
            made << QPointer<CountingReceiver>(r);
            return static_cast<VideoReceiver *>(r);
        };
        Vehicle *const active = mvm->activeVehicle();
        SharedLinkInterfacePtr otherLink;
        for (const SharedLinkInterfacePtr &l : _links) {
            if (_vehicleFor(l) != active) {
                otherLink = l;
            }
        }
        Vehicle *const other = _vehicleFor(otherLink);
        const int otherSysid = other->id();
        sv._bindings << bindTo(active->id(), ids.value(active->id()), 5620) << bindTo(otherSysid, ids.value(otherSysid), 5621);
        sv.setEnabled(true);

        const int key = sv._keyFor(other);
        QCOMPARE(sv.tile(key).value(QStringLiteral("state")).toString(), QStringLiteral("decode"));
        QCOMPARE(CountingReceiver::created, 0);     // nothing until the grid shows the tile

        // The tile shows: one receiver, started, decoding into the tile
        QQuickVideoOutput *item = new QQuickVideoOutput(window.contentItem());
        sv.attachTileView(key, item);
        QCOMPARE(CountingReceiver::created, 1);
        QVERIFY(made.first());
        QCOMPARE(made.first()->starts, 1);
        QCOMPARE(made.first()->decodes, 1);
        QCOMPARE(made.first()->uri(), QStringLiteral("udp://0.0.0.0:5621"));

        // The grid closes: stopped, kept for reuse
        sv.detachTileView(key, item);
        QCOMPARE(made.first()->stops, 1);
        QCOMPARE(sv._idle.size(), 1);
        QVERIFY(made.first()->sink() == nullptr);

        // Shown again: the same receiver
        sv.attachTileView(key, item);
        QCOMPARE(CountingReceiver::created, 1);
        QCOMPARE(made.first()->starts, 2);

        // The video item is destroyed while decoding: stopped, never decodes into it again
        delete item;
        item = nullptr;
        QCOMPARE(made.first()->stops, 2);
        QVERIFY(made.first()->sink() == nullptr);
        item = new QQuickVideoOutput(window.contentItem());
        sv.attachTileView(key, item);
        QCOMPARE(CountingReceiver::created, 1);
        QCOMPARE(made.first()->starts, 3);

        // The aircraft is removed: stopped and kept for reuse
        _links.removeAll(otherLink);
        otherLink->disconnect();
        otherLink.reset();
        QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
        QCOMPARE(made.first()->stops, 3);
        QCOMPARE(sv._idle.size(), 1);
        QVERIFY(sv._feeds.isEmpty());

        // It comes back: the kept receiver is reused for its new connection
        const SharedLinkInterfacePtr back = _startMock(QStringLiteral("G118 mock back"));
        QVERIFY(back);
        _links << back;
        QVERIFY2(waitFor([this, mvm] {
            return mvm->vehicles()->count() == 2 && _vehicleFor(_links.last()) && _vehicleFor(_links.last())->isInitialConnectComplete();
        }, 20000), qPrintable(QStringLiteral("the aircraft that came back did not finish its initial connect: ") + connectState(_links)));
        Vehicle *const backVehicle = _vehicleFor(back);
        ids.insert(backVehicle->id(), ids.value(otherSysid));
        sv.refresh();
        const int backKey = sv._keyFor(backVehicle);
        QCOMPARE(sv.tile(backKey).value(QStringLiteral("state")).toString(), QStringLiteral("decode"));
        QQuickVideoOutput *const backItem = new QQuickVideoOutput(window.contentItem());
        sv.attachTileView(backKey, backItem);
        QCOMPARE(CountingReceiver::created, 1);
        QCOMPARE(made.first()->starts, 4);
        QCOMPARE(made.first()->uri(), QStringLiteral("udp://0.0.0.0:5621"));
        delete item;
    }
    // Everything the feeds made is gone with SwarmVideo
    QCOMPARE(CountingReceiver::destroyed, CountingReceiver::created);
}

// The per-aircraft live relay (part 2): a feed it forwards is received while
// no grid tile shows it, the tile's video comes and goes without restarting
// that receiver, and every receiver says so before its video leaves it.
void SwarmVideoTest::_relayKeepsAndReleasesReceivers()
{
    if (!VideoManager::videoOutputBackend()) {
        QSKIP("Needs a VideoOutput video backend (GStreamer off, FFmpeg receiver or Qt Multimedia)");
    }
    {
        QQuickVideoOutput probe;
        if (!QGCCorePlugin::instance()->createVideoSink(&probe, nullptr)) {
            QSKIP("No video sink in this build");
        }
    }

    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    CountingReceiver::created = 0;
    CountingReceiver::destroyed = 0;
    QList<QPointer<CountingReceiver>> made;
    QQuickWindow window;

    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._mainHook = [](const Plan &) {};
    sv._receiverFactory = [&made]() {
        CountingReceiver *r = new CountingReceiver();
        made << QPointer<CountingReceiver>(r);
        return static_cast<VideoReceiver *>(r);
    };
    Vehicle *const active = mvm->activeVehicle();
    Vehicle *other = nullptr;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) != active) {
            other = _vehicleFor(l);
        }
    }
    QVERIFY(active && other);
    QVERIFY(!sv.relaySwarm());
    sv._bindings << bindTo(active->id(), QString(), 5630) << bindTo(other->id(), QString(), 5631);
    sv.setEnabled(true);
    QVERIFY(sv.relaySwarm());
    const int activeKey = sv._keyFor(active);
    const int key = sv._keyFor(other);

    QSignalSpy releasing(&sv, &SwarmVideo::relayFeedReleasing);
    QCOMPARE(CountingReceiver::created, 0);
    sv.setRelayDemand({key});
    QCOMPARE(CountingReceiver::created, 1);
    QCOMPARE(made.first()->starts, 1);
    QCOMPARE(made.first()->decodes, 0);         // received, no tile to decode into
    bool found = false;
    for (const SwarmVideo::RelayRow &row : sv.relayRows()) {
        if (row.key == key) {
            found = row.state == State::Decode && row.receiver == made.first().data()
                    && row.uri == QStringLiteral("udp://0.0.0.0:5631");
        }
    }
    QVERIFY(found);

    // The grid shows and hides the tile: the receiver goes on
    QQuickVideoOutput *const item = new QQuickVideoOutput(window.contentItem());
    sv.attachTileView(key, item);
    QCOMPARE(made.first()->starts, 1);
    QCOMPARE(made.first()->decodes, 1);
    QVERIFY(made.first()->sink() != nullptr);
    sv.detachTileView(key, item);
    QCOMPARE(made.first()->stops, 0);
    QVERIFY(made.first()->sink() == nullptr);
    QCOMPARE(releasing.count(), 0);

    // No longer forwarded: released, then stopped
    sv.setRelayDemand({});
    QCOMPARE(releasing.count(), 1);
    QCOMPARE(releasing.takeFirst().at(0).toInt(), key);
    QCOMPARE(made.first()->stops, 1);

    // The active aircraft changes: the main view's aircraft lets go first
    QVERIFY(sv.activateTile(key));
    QVERIFY(waitFor([&releasing, activeKey] {
        for (const QList<QVariant> &args : releasing) {
            if (args.at(0).toInt() == activeKey) {
                return true;
            }
        }
        return false;
    }, 5000));
    delete item;
}

// The per-aircraft live relay: the active aircraft's own camera stream is
// forwarded only when what arrives there can be no other aircraft's: never a
// UDP or MPEG-TS port; RTSP or TCP only while every other aircraft is bound or
// announces a stream on another address. It lets go before the view moves on.
void SwarmVideoTest::_relayOwnStreamOfActiveAircraft()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const active = mvm->activeVehicle();
    Vehicle *other = nullptr;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) != active) {
            other = _vehicleFor(l);
        }
    }
    QVERIFY(active && other);

    QString shown = QStringLiteral("udp://0.0.0.0:5605");
    QString announced;
    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    sv._mainHook = [](const Plan &) {};
    sv._ownStreamHook = [&shown, active](Vehicle *v) { return v == active ? shown : QString(); };
    sv._announcedStreamHook = [&announced](Vehicle *) { return announced; };
    sv._bindings << bindTo(other->id(), QString(), 5641);
    sv.setEnabled(true);
    const int activeKey = sv._keyFor(active);
    auto row = [&sv, activeKey]() {
        for (const SwarmVideo::RelayRow &r : sv.relayRows()) {
            if (r.key == activeKey) {
                return r;
            }
        }
        return SwarmVideo::RelayRow();
    };

    // A port takes any sender: bind it first
    QVERIFY(row().ownStream);
    QCOMPARE(row().uri, shown);
    QVERIFY(row().mustBind);
    shown = QStringLiteral("mpegts://0.0.0.0:5605");
    QVERIFY(row().mustBind);
    shown = QStringLiteral("udp265://0.0.0.0:5605");
    QVERIFY(row().mustBind);

    // RTSP and TCP, the other aircraft accounted for by its binding
    shown = QStringLiteral("rtsp://192.0.2.5:554/live");
    QVERIFY(row().ownStream);
    QVERIFY(!row().mustBind);
    shown = QStringLiteral("tcp://192.0.2.5:5000");
    QVERIFY(!row().mustBind);
    // ... unless it also announces that very address
    announced = shown;
    QVERIFY(row().mustBind);
    announced = QStringLiteral("tcp://192.0.2.6:5000");
    QVERIFY(!row().mustBind);

    // A silent aircraft (the one feed is bound to an aircraft not connected)
    announced.clear();
    sv._bindings = { bindTo(200, QString(), 5642) };
    sv.refresh();
    QVERIFY(row().ownStream);
    QVERIFY(row().mustBind);
    announced = QStringLiteral("rtsp://192.0.2.6:554/live");        // it says where it is
    QVERIFY(!row().mustBind);
    shown = QStringLiteral("rtsp://192.0.2.5:554/live");
    QVERIFY(!row().mustBind);
    announced = QStringLiteral("rtsp://192.0.2.5:554/live");
    QVERIFY(row().mustBind);

    shown.clear();                                              // no stream of its own shown
    QVERIFY(!row().ownStream);
    shown = QStringLiteral("rtsp://192.0.2.5:554/live");

    sv._bindings = { bindTo(other->id(), QString(), 5641) };
    sv.refresh();
    QSignalSpy releasing(&sv, &SwarmVideo::relayFeedReleasing);
    sv.refresh();
    QCOMPARE(releasing.count(), 0);                             // nothing moves, nothing let go
    QVERIFY(sv.activateTile(sv._keyFor(other)));
    QVERIFY(waitFor([&releasing, activeKey] {
        for (const QList<QVariant> &args : releasing) {
            if (args.at(0).toInt() == activeKey) {
                return true;
            }
        }
        return false;
    }, 5000));
}

// Decision on item 4: with per-aircraft video off, recording file names are
// exactly as before even with two aircraft; on, they carry the active name.
void SwarmVideoTest::_recordingNameOnlyWhenOn()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();

    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    sv._mainHook = [](const Plan &) {};
    for (const SharedLinkInterfacePtr &l : _links) {
        sv._bindings << bindTo(_vehicleFor(l)->id());
    }

    sv._vehicleStreamHook = []() { return false; };

    // M3: on, but no feeds bound: the shared saved source is not named
    const QList<Binding> bound = sv._bindings;
    sv._bindings.clear();
    sv.setEnabled(true);
    QVERIFY(sv.recordingTag().isEmpty());
    QCOMPARE(sv.recordingSysid(), 0);
    sv.setEnabled(false);
    sv._bindings = bound;

    sv.refresh();
    QVERIFY(!sv.enabled());
    QVERIFY(sv.recordingTag().isEmpty());

    sv.setEnabled(true);
    QCOMPARE(sv.recordingTag(), QStringLiteral("ALPHA-%1").arg(mvm->activeVehicle()->id()));
    QCOMPARE(sv.recordingSysid(), mvm->activeVehicle()->id());     // M4: the recorder follows it

    sv.setEnabled(false);
    QVERIFY(sv.recordingTag().isEmpty());
}

// ---------------------------------------------------------------- review round 1

// M1: one address written another way is the same address. UDP, h.265 and
// MPEG-TS conflict on the port whatever the host; TCP and RTSP on host and port.
void SwarmVideoTest::_addressConflictsByPort()
{
    const Endpoint a = endpointOf(QStringLiteral("udp://0.0.0.0:5601"));
    QVERIFY(conflicts(a, endpointOf(QStringLiteral("udp://192.168.1.10:5601"))));
    QVERIFY(conflicts(a, endpointOf(QStringLiteral("udp265://0.0.0.0:5601"))));
    QVERIFY(conflicts(a, endpointOf(QStringLiteral("mpegts://127.0.0.1:5601"))));
    QVERIFY(!conflicts(a, endpointOf(QStringLiteral("udp://0.0.0.0:5602"))));
    QVERIFY(!conflicts(a, endpointOf(QStringLiteral("tcp://0.0.0.0:5601"))));
    QVERIFY(conflicts(endpointOf(QStringLiteral("tcp://Cam.local:5000")), endpointOf(QStringLiteral("tcp://cam.local:5000"))));
    QVERIFY(!conflicts(endpointOf(QStringLiteral("tcp://192.0.2.5:5000")), endpointOf(QStringLiteral("tcp://192.0.2.6:5000"))));
    // RTSP is host, port and path, without user info or query
    QVERIFY(!conflicts(endpointOf(QStringLiteral("rtsp://192.0.2.5/live")), endpointOf(QStringLiteral("rtsp://192.0.2.5:554/other"))));
    QVERIFY(conflicts(endpointOf(QStringLiteral("rtsp://192.0.2.5/live")), endpointOf(QStringLiteral("rtsp://user:pw@192.0.2.5:554/live"))));
    // The query counts
    QVERIFY(!conflicts(endpointOf(QStringLiteral("rtsp://192.0.2.5/live")), endpointOf(QStringLiteral("rtsp://192.0.2.5/live?cam=2"))));
    QVERIFY(conflicts(endpointOf(QStringLiteral("rtsp://192.0.2.5/live?cam=2")), endpointOf(QStringLiteral("rtsp://u@192.0.2.5:554/live?cam=2"))));
    QVERIFY(!conflicts(endpointOf(QStringLiteral("rtsp://192.0.2.5:8554/live")), endpointOf(QStringLiteral("tcp://192.0.2.5:8554"))));
    QVERIFY(!endpointOf(QStringLiteral("garbage")).valid());

    // The plan: neither feed on one address is decoded, and the tile says which
    QList<Binding> bindings = { bindTo(1, QString(), 5601), bindTo(2, QString(), 5601), bindTo(3, QString(), 5603) };
    bindings[1].url = QStringLiteral("192.168.1.10:5601");
    const Plan p = plan(bindings, { air(1, 1, QString(), true), air(2, 2), air(3, 3) }, 4, true);
    QVERIFY(tileFor(p, 1).state == State::Uncertain);
    QVERIFY(tileFor(p, 2).state == State::Uncertain);
    QVERIFY(tileFor(p, 2).text.contains(QStringLiteral("ALPHA-1")));
    QVERIFY(tileFor(p, 2).text.contains(QStringLiteral("port 5601")));
    QVERIFY(tileFor(p, 3).state == State::Decode);
    QVERIFY(p.mainUri.isEmpty());               // the active aircraft's feed is held too
    QCOMPARE(conflictingBinding(bindings, 0), 1);
    QCOMPARE(conflictingBinding(bindings, 2), -1);

    // addBinding refuses the same port written another way
    SwarmVideo sv(nullptr, false);
    sv._mainHook = [](const Plan &) {};
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    QVERIFY(sv.addBinding(201, udp264(), QStringLiteral("0.0.0.0:5601")).isEmpty());
    QVERIFY(!sv.addBinding(202, udp264(), QStringLiteral("192.168.1.10:5601")).isEmpty());
    QVERIFY(!sv.addBinding(203, QString::fromLatin1(VideoSettings::videoSourceUDPH265), QStringLiteral("0.0.0.0:5601")).isEmpty());
    QVERIFY(!sv.addBinding(204, QString::fromLatin1(VideoSettings::videoSourceMPEGTS), QStringLiteral("10.0.0.1:5601")).isEmpty());
    QVERIFY(sv.addBinding(205, QString::fromLatin1(VideoSettings::videoSourceTCP), QStringLiteral("192.0.2.5:5601")).isEmpty());
    QVERIFY(!sv.addBinding(206, QString::fromLatin1(VideoSettings::videoSourceTCP), QStringLiteral("192.0.2.5:5601")).isEmpty());
    QCOMPARE(sv._bindings.size(), 2);
    // The aircraft shown in the picker is gone (or changed): refused
    QVERIFY(!sv.addBinding(207, udp264(), QStringLiteral("0.0.0.0:5607"), QStringLiteral("abcd")).isEmpty());
    QCOMPARE(sv._bindings.size(), 2);
}

// M2: the active aircraft's own camera reports a port bound to another
// aircraft: not shown, and the main view says why. Another port is shown.
void SwarmVideoTest::_vehicleStreamOnBoundPortRefused()
{
    if (!VideoManager::videoOutputBackend()) {
        QSKIP("Needs a VideoOutput video backend (GStreamer off, FFmpeg receiver or Qt Multimedia)");
    }
    VideoSettings *const vs = SettingsManager::instance()->videoSettings();
    vs->udpUrl()->setRawValue(QStringLiteral("127.0.0.1:56999"));
    vs->streamEnabled()->setRawValue(true);
    vs->videoSource()->setRawValue(udp264());

    QQuickWindow window;
    QQuickVideoOutput *const output = new QQuickVideoOutput(window.contentItem());
    output->setObjectName(QStringLiteral("videoContent"));
    FakeMainReceiver *const receiver = new FakeMainReceiver(QStringLiteral("videoContent"));
    {
        VideoManager vm;
        vm._initVideoReceiver(receiver, &window);

        const QList<Binding> bindings = { bindTo(1, QString(), 5600) };     // ALPHA-1 on 5600
        vm.setFeedOverride(true, QString(), noFeedMainText(QStringLiteral("BRAVO-2")), true,
                           [bindings](const QString &uri) { return vehicleStreamRefusal(bindings, -1, QStringLiteral("BRAVO-2"), uri); },
                           QStringLiteral("k1"));
        QVERIFY(receiver->uri().isEmpty());

        // BRAVO's camera reports udp 5600, ALPHA's port
        QGCVideoStreamInfo *const bound = makeStreamInfo(VIDEO_STREAM_TYPE_RTPUDP, QStringLiteral("5600"), VIDEO_STREAM_ENCODING_H264, &vm);
        receiver->setVideoStreamInfo(bound);
        QVERIFY(!vm.autoStreamConfigured());
        QVERIFY(receiver->uri().isEmpty());
        QCOMPARE(vm.feedNoteText(), streamRefusedText(QStringLiteral("BRAVO-2"), QStringLiteral("ALPHA-1")));
        // The plan sent again (the 1 s refresh) keeps the refusal's text
        vm.setFeedOverride(true, QString(), noFeedMainText(QStringLiteral("BRAVO-2")), true,
                           [bindings](const QString &uri) { return vehicleStreamRefusal(bindings, -1, QStringLiteral("BRAVO-2"), uri); },
                           QStringLiteral("k1"));
        QCOMPARE(vm.feedNoteText(), streamRefusedText(QStringLiteral("BRAVO-2"), QStringLiteral("ALPHA-1")));

        // Its camera on a port of its own is shown
        QGCVideoStreamInfo *const own = makeStreamInfo(VIDEO_STREAM_TYPE_RTPUDP, QStringLiteral("5605"), VIDEO_STREAM_ENCODING_H264, &vm);
        receiver->setVideoStreamInfo(own);
        QVERIFY(vm.autoStreamConfigured());
        QCOMPARE(receiver->uri(), QStringLiteral("udp://0.0.0.0:5605"));
        // The relay is told so only for the vehicle VideoManager holds as active
        Vehicle *const bravo = reinterpret_cast<Vehicle *>(&window);     // compared only, never used
        QVERIFY(vm.ownStreamUri(bravo).isEmpty());
        vm._activeVehicle = bravo;
        QCOMPARE(vm.ownStreamUri(bravo), QStringLiteral("udp://0.0.0.0:5605"));
        vm._activeVehicle = nullptr;

        receiver->setVideoStreamInfo(nullptr);
        vm.setFeedOverride(false, QString(), QString(), false);
        QCOMPARE(receiver->uri(), QStringLiteral("udp://127.0.0.1:56999"));
    }
    delete receiver;
}

// M4: after an active change the recorder closes the part; each part's file
// name, header sysid and flight ref belong to the aircraft whose video it holds,
// and another aircraft's arm mark does not add its ref.
void SwarmVideoTest::_partFollowsActiveAircraft()
{
#ifndef QGC_FFMPEG_STREAMING
    QSKIP("Needs GC's own FFmpeg receiver build");
#else
    if (!Fmp4Muxer::available()) {
        QSKIP("this FFmpeg has no MP4 muxer");
    }
    QTemporaryDir dir;
    RecordingWriter w(recordingConfig(dir.path()));
    QSignalSpy closed(&w, &RecordingWriter::partClosed);

    // Through VideoRecorder's own steps: nextStep decides, followAircraft applies
    int followed = 0;
    bool wasFollowing = false;
    w.setWanted(true);
    VideoRecorder::followAircraft(&w, VideoRecorder::nextStep(target(1, QStringLiteral("ref-a")), QStringLiteral("ALPHA-1"),
                                                              true, followed, wasFollowing));
    feedPackets(w, 0, 40, 1);
    w.mark(QStringLiteral("arm"), 2, QStringLiteral("ref-b"));     // BRAVO arms: marked, not its part
    const VideoRecorder::FollowStep toBravo = VideoRecorder::nextStep(target(2, QStringLiteral("ref-b")), QStringLiteral("BRAVO-2"),
                                                                      false, followed, wasFollowing);
    QVERIFY(toBravo.cut);
    VideoRecorder::followAircraft(&w, toBravo);
    feedPackets(w, 40, 90, 1);
    w.setWanted(false);

    QCOMPARE(closed.count(), 2);
    const QJsonObject first = closed.at(0).at(0).toJsonObject();
    const QJsonObject second = closed.at(1).at(0).toJsonObject();
    QVERIFY(first.value(QStringLiteral("name")).toString().contains(QStringLiteral("-ALPHA-1-")));
    QCOMPARE(first.value(QStringLiteral("sysid")).toInt(), 1);
    QCOMPARE(first.value(QStringLiteral("flight_ref")).toString(), QStringLiteral("ref-a"));
    QCOMPARE(first.value(QStringLiteral("vehicle_key")).toString(), QStringLiteral("ALPHA-1"));
    QVERIFY(first.value(QStringLiteral("keep_without_ref")).toBool());
    QVERIFY(second.value(QStringLiteral("name")).toString().contains(QStringLiteral("-BRAVO-2-")));
    QCOMPARE(second.value(QStringLiteral("sysid")).toInt(), 2);
    QCOMPARE(second.value(QStringLiteral("flight_ref")).toString(), QStringLiteral("ref-b"));

    // The second part's header agrees with its name, and says only its own refs count
    const QJsonObject header = firstLine(second.value(QStringLiteral("sidecar_path")).toString());
    QCOMPARE(header.value(QStringLiteral("sysid")).toInt(), 2);
    QCOMPARE(header.value(QStringLiteral("flight_ref")).toString(), QStringLiteral("ref-b"));
    QCOMPARE(header.value(QStringLiteral("vehicle")).toString(), QStringLiteral("BRAVO-2"));
    QVERIFY(header.value(QStringLiteral("only_vehicle_refs")).toBool());
#endif
}

// Round 2, item 4, through VideoRecorder's steps: when the main source
// changes, the old stream's packets (keyframes included) after the cut never
// start a part under the new aircraft; the new stream does. Without a source
// change the recording carries on with no gap.
void SwarmVideoTest::_gateDropsOldStreamAfterSwitch()
{
#ifndef QGC_FFMPEG_STREAMING
    QSKIP("Needs GC's own FFmpeg receiver build");
#else
    if (!Fmp4Muxer::available()) {
        QSKIP("this FFmpeg has no MP4 muxer");
    }
    QTemporaryDir dir;
    RecordingWriter w(recordingConfig(dir.path()));
    QSignalSpy opened(&w, &RecordingWriter::partOpened);
    QSignalSpy closed(&w, &RecordingWriter::partClosed);
    int followed = 0;
    bool wasFollowing = false;
    w.setWanted(true);
    VideoRecorder::followAircraft(&w, VideoRecorder::nextStep(target(1, QStringLiteral("ref-a")), QStringLiteral("ALPHA-1"),
                                                              true, followed, wasFollowing));
    feedPackets(w, 0, 40, 1);
    QCOMPARE(opened.count(), 1);

    // BRAVO becomes active and the main source changes: gate on generation 1,
    // the tap generation read when the change was decided (round 3)
    const VideoRecorder::FollowStep step = VideoRecorder::nextStep(target(2, QStringLiteral("ref-b")), QStringLiteral("BRAVO-2"),
                                                                   true, followed, wasFollowing, 1);
    QVERIFY(step.cut && step.gate);
    VideoRecorder::followAircraft(&w, step);
    feedPackets(w, 40, 100, 1);         // still ALPHA's stream (generation 1), keyframes at 60 and 90
    QCOMPARE(opened.count(), 1);        // nothing opened under BRAVO's name
    QCOMPARE(closed.count(), 1);
    feedPackets(w, 0, 40, 2);           // the new stream
    QCOMPARE(opened.count(), 2);
    w.setWanted(false);
    QCOMPARE(closed.count(), 2);
    QCOMPARE(closed.at(1).at(0).toJsonObject().value(QStringLiteral("sysid")).toInt(), 2);

    // No source change: no gate, the next keyframe of the same stream starts the next part
    QTemporaryDir dir2;
    RecordingWriter w2(recordingConfig(dir2.path()));
    QSignalSpy opened2(&w2, &RecordingWriter::partOpened);
    followed = 0;
    wasFollowing = false;
    w2.setWanted(true);
    VideoRecorder::followAircraft(&w2, VideoRecorder::nextStep(target(1, QStringLiteral("ref-a")), QStringLiteral("ALPHA-1"),
                                                               false, followed, wasFollowing));
    feedPackets(w2, 0, 40, 1);
    const VideoRecorder::FollowStep noGate = VideoRecorder::nextStep(target(2, QStringLiteral("ref-b")), QStringLiteral("BRAVO-2"),
                                                                     false, followed, wasFollowing);
    QVERIFY(noGate.cut && !noGate.gate);
    VideoRecorder::followAircraft(&w2, noGate);
    feedPackets(w2, 40, 70, 1);
    QCOMPARE(opened2.count(), 2);
    w2.setWanted(false);
#endif
}

// Round 2, item 3: no active aircraft while following is sysid 0 and no ref;
// a departed aircraft's sysid moves to an armed one, else the active one, else 0.
void SwarmVideoTest::_noActiveAircraftRecordsNoIdentity()
{
    QCOMPARE(VideoRecorder::sysidAfterRemoval(2, 2, { 3 }, 1), 3);
    QCOMPARE(VideoRecorder::sysidAfterRemoval(2, 2, { 2 }, 1), 1);
    QCOMPARE(VideoRecorder::sysidAfterRemoval(2, 2, {}, 0), 0);
    QCOMPARE(VideoRecorder::sysidAfterRemoval(2, 2, {}, 2), 0);
    QCOMPARE(VideoRecorder::sysidAfterRemoval(1, 2, {}, 3), 1);

    // The plan with no active aircraft: override on, no aircraft
    const Plan p = plan({ bindTo(1), bindTo(2) }, { air(1, 1), air(2, 2) }, 4, true);
    QVERIFY(p.mainOverride);
    QCOMPARE(p.activeSysid, 0);
    QVERIFY(p.mainUri.isEmpty());

#ifdef QGC_FFMPEG_STREAMING
    if (!Fmp4Muxer::available()) {
        QSKIP("this FFmpeg has no MP4 muxer");
    }
    QTemporaryDir dir;
    RecordingWriter w(recordingConfig(dir.path()));
    QSignalSpy closed(&w, &RecordingWriter::partClosed);
    int followed = 0;
    bool wasFollowing = false;
    w.setWanted(true);
    VideoRecorder::followAircraft(&w, VideoRecorder::nextStep(target(1, QStringLiteral("ref-a")), QStringLiteral("ALPHA-1"),
                                                              false, followed, wasFollowing));
    feedPackets(w, 0, 40, 1);
    VideoRecorder::Target none;
    none.following = true;              // following, no aircraft active
    const VideoRecorder::FollowStep step = VideoRecorder::nextStep(none, QString(), false, followed, wasFollowing);
    QVERIFY(step.cut);
    VideoRecorder::followAircraft(&w, step);
    feedPackets(w, 40, 70, 1);
    w.setWanted(false);
    QCOMPARE(closed.count(), 2);
    const QJsonObject second = closed.at(1).at(0).toJsonObject();
    QCOMPARE(second.value(QStringLiteral("sysid")).toInt(), 0);
    QVERIFY(second.value(QStringLiteral("flight_ref")).toString().isEmpty());
    const QJsonObject header = firstLine(second.value(QStringLiteral("sidecar_path")).toString());
    QVERIFY(!header.contains(QStringLiteral("sysid")));
    QVERIFY(header.value(QStringLiteral("flight_ref")).toString().isEmpty());
#endif
}

// Round 2, item 2: recovery after a crash counts only the followed
// aircraft's marks when the header says so; without the flag, as before.
void SwarmVideoTest::_recoveryCountsOnlyFollowedRefs()
{
    QTemporaryDir dir;
    auto make = [&dir](const QString &base, bool flag) {
        const QString video = base + QStringLiteral(".mp4");
        QFile v(dir.filePath(video));
        if (!v.open(QIODevice::WriteOnly)) {
            return QString();
        }
        v.write(QByteArray(1000, 'x'));
        v.close();
        QJsonObject header;
        header[QStringLiteral("type")] = QStringLiteral("header");
        header[QStringLiteral("kind")] = QStringLiteral("video-timemap");
        header[QStringLiteral("video")] = video;
        header[QStringLiteral("sysid")] = 1;
        header[QStringLiteral("flight_ref")] = QStringLiteral("ref-a");
        header[QStringLiteral("started_utc_ms")] = qint64(1795000000000LL);
        if (flag) {
            header[QStringLiteral("only_vehicle_refs")] = true;
            header[QStringLiteral("vehicle_key")] = QStringLiteral("ALPHA-1");
            header[QStringLiteral("keep_without_ref")] = true;
        }
        QJsonObject arm;
        arm[QStringLiteral("type")] = QStringLiteral("arm");
        arm[QStringLiteral("sysid")] = 2;
        arm[QStringLiteral("flight_ref")] = QStringLiteral("ref-b");
        const QString side = dir.filePath(base + QStringLiteral(".timemap.jsonl"));
        QFile s(side);
        if (!s.open(QIODevice::WriteOnly)) {
            return QString();
        }
        s.write(QJsonDocument(header).toJson(QJsonDocument::Compact) + '\n');
        s.write(QJsonDocument(arm).toJson(QJsonDocument::Compact) + '\n');      // no end line: a crash
        s.close();
        return side;
    };
    const QString following = make(QStringLiteral("st-main-ALPHA-1-20261203T100000Z-p01"), true);
    const QString plain = make(QStringLiteral("st-main-20261203T100000Z-p01"), false);
    QVERIFY(!following.isEmpty() && !plain.isEmpty());

    const QJsonObject a = RecordingRecovery::recoverPart(following);
    QCOMPARE(a.value(QStringLiteral("flight_ref")).toString(), QStringLiteral("ref-a"));
    QCOMPARE(a.value(QStringLiteral("vehicle_key")).toString(), QStringLiteral("ALPHA-1"));
    QVERIFY(a.value(QStringLiteral("keep_without_ref")).toBool());
    QVERIFY(a.value(QStringLiteral("recovered")).toBool());

    const QJsonObject b = RecordingRecovery::recoverPart(plain);
    QVERIFY(b.value(QStringLiteral("flight_ref")).toString().isEmpty());     // two refs: none, as before
    QVERIFY(!b.value(QStringLiteral("keep_without_ref")).toBool());

    // Round 3, MUST-3: the ref minted after the arm comes as a flight_ref mark
    {
        const QString base = QStringLiteral("st-main-ALPHA-1-20261203T110000Z-p01");
        QFile v(dir.filePath(base + QStringLiteral(".mp4")));
        QVERIFY(v.open(QIODevice::WriteOnly));
        v.write(QByteArray(1000, 'y'));
        v.close();
        QJsonObject header;
        header[QStringLiteral("type")] = QStringLiteral("header");
        header[QStringLiteral("kind")] = QStringLiteral("video-timemap");
        header[QStringLiteral("video")] = base + QStringLiteral(".mp4");
        header[QStringLiteral("sysid")] = 1;
        header[QStringLiteral("flight_ref")] = QString();
        header[QStringLiteral("started_utc_ms")] = qint64(1795000000000LL);
        header[QStringLiteral("only_vehicle_refs")] = true;
        QJsonObject own;
        own[QStringLiteral("type")] = QStringLiteral("flight_ref");
        own[QStringLiteral("sysid")] = 1;
        own[QStringLiteral("flight_ref")] = QStringLiteral("ref-a");
        QJsonObject other;
        other[QStringLiteral("type")] = QStringLiteral("flight_ref");
        other[QStringLiteral("sysid")] = 2;
        other[QStringLiteral("flight_ref")] = QStringLiteral("ref-b");
        const QString side = dir.filePath(base + QStringLiteral(".timemap.jsonl"));
        QFile sf(side);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        sf.write(QJsonDocument(header).toJson(QJsonDocument::Compact) + '\n');
        sf.write(QJsonDocument(own).toJson(QJsonDocument::Compact) + '\n');
        sf.write(QJsonDocument(other).toJson(QJsonDocument::Compact) + '\n');
        sf.close();
        QCOMPARE(RecordingRecovery::recoverPart(side).value(QStringLiteral("flight_ref")).toString(), QStringLiteral("ref-a"));
    }
}

// Round 2, item 1: the active aircraft's thermal stream on a port bound to
// another aircraft is not shown; a binding added on its thermal port clears
// it at the next source check; with the override off it comes back.
void SwarmVideoTest::_thermalOnBoundPortRefused()
{
    if (!VideoManager::videoOutputBackend()) {
        QSKIP("Needs a VideoOutput video backend (GStreamer off, FFmpeg receiver or Qt Multimedia)");
    }
    VideoSettings *const vs = SettingsManager::instance()->videoSettings();
    vs->streamEnabled()->setRawValue(true);
    vs->videoSource()->setRawValue(udp264());

    QQuickWindow window;
    QQuickVideoOutput *const output = new QQuickVideoOutput(window.contentItem());
    output->setObjectName(QStringLiteral("thermalVideo"));
    FakeMainReceiver *const thermal = new FakeMainReceiver(QStringLiteral("thermalVideo"));
    QVERIFY(thermal->isThermal());
    {
        VideoManager vm;
        vm._initVideoReceiver(thermal, &window);
        auto refusal = [](const QList<Binding> &bindings) {
            return VideoManager::StreamRefusal([bindings](const QString &uri) {
                return vehicleStreamRefusal(bindings, 0, QStringLiteral("ALPHA-1"), uri);
            });
        };

        // ALPHA (active, bound 5601) has a thermal camera on 5600, BRAVO's port
        const QList<Binding> withBravo = { bindTo(1, QString(), 5601), bindTo(2, QString(), 5600) };
        vm.setFeedOverride(true, QStringLiteral("udp://0.0.0.0:5601"), QString(), false, refusal(withBravo), QStringLiteral("k1"));
        thermal->setVideoStreamInfo(makeStreamInfo(VIDEO_STREAM_TYPE_RTPUDP, QStringLiteral("5600"), VIDEO_STREAM_ENCODING_H264, &vm));
        QVERIFY(thermal->uri().isEmpty());

        // Its thermal on 5602, nobody's: shown
        const QList<Binding> alphaOnly = { bindTo(1, QString(), 5601) };
        vm.setFeedOverride(true, QStringLiteral("udp://0.0.0.0:5601"), QString(), false, refusal(alphaOnly), QStringLiteral("k2"));
        thermal->setVideoStreamInfo(makeStreamInfo(VIDEO_STREAM_TYPE_RTPUDP, QStringLiteral("5602"), VIDEO_STREAM_ENCODING_H264, &vm));
        QCOMPARE(thermal->uri(), QStringLiteral("udp://0.0.0.0:5602"));

        // BRAVO connects with a binding on 5602: the next source check clears it
        const QList<Binding> bravoOnThermal = { bindTo(1, QString(), 5601), bindTo(2, QString(), 5602) };
        vm.setFeedOverride(true, QStringLiteral("udp://0.0.0.0:5601"), QString(), false, refusal(bravoOnThermal), QStringLiteral("k3"));
        QVERIFY(thermal->uri().isEmpty());

        // Override off: the aircraft's thermal stream is used again
        vm.setFeedOverride(false, QString(), QString(), false);
        thermal->setVideoStreamInfo(makeStreamInfo(VIDEO_STREAM_TYPE_RTPUDP, QStringLiteral("5602"), VIDEO_STREAM_ENCODING_H264, &vm));
        QCOMPARE(thermal->uri(), QStringLiteral("udp://0.0.0.0:5602"));
    }
    delete thermal;
}

// One aircraft left whose own binding cannot be confirmed yet: the
// note says so instead of blaming a departed aircraft.
void SwarmVideoTest::_lonePlanSkipsOwnBindings()
{
    const QString saved = QStringLiteral("udp://0.0.0.0:5600");
    // Bound by hardware ID on 5600, the saved port; the lone aircraft on its system ID has not reported an ID
    const QList<Binding> own = { bindTo(1, QStringLiteral("aa"), 5600) };
    QVERIFY(!plan(own, { air(1, 1, QString(), true) }, 4, true, saved).mainOverride);    // not "departed"

    // A departed BRAVO on the saved port, and the lone aircraft's own hardware ID binding waiting
    const QList<Binding> both = { bindTo(1, QStringLiteral("aa"), 5601), bindTo(2, QString(), 5600) };
    Plan p = plan(both, { air(1, 1, QString(), true) }, 4, true, saved);
    QVERIFY(p.mainOverride);
    QVERIFY(p.mainUri.isEmpty());
    QVERIFY(!p.allowVehicleStream);
    QCOMPARE(p.mainText, waitingText(QStringLiteral("ALPHA-1")));

    // IDs of different kinds: uncertain
    p = plan(both, { air(1, 1, QString(), true, false, QStringLiteral("0102")) }, 4, true, saved);
    QCOMPARE(p.mainText, uncertainText(QStringLiteral("ALPHA-1")));
}

// M5: BRAVO (bound to 5600, also the saved source) leaves; ALPHA alone keeps
// to its own video, never the saved source on BRAVO's port.
void SwarmVideoTest::_departedAircraftSavedPortHeld()
{
    const QString saved = QStringLiteral("udp://0.0.0.0:5600");
    const QList<Binding> both = { bindTo(1, QString(), 5601), bindTo(2, QString(), 5600) };
    Plan p = plan(both, { air(1, 1, QString(), true) }, 4, true, saved);
    QVERIFY(p.mainOverride);
    QCOMPARE(p.mainUri, QStringLiteral("udp://0.0.0.0:5601"));
    QVERIFY(p.tiles.isEmpty());

    // ALPHA has no feed of its own: only its own stream, else nothing, with a note
    const QList<Binding> bravoOnly = { bindTo(2, QString(), 5600) };
    p = plan(bravoOnly, { air(1, 1, QString(), true) }, 4, true, saved);
    QVERIFY(p.mainOverride);
    QVERIFY(p.mainUri.isEmpty());
    QVERIFY(p.allowVehicleStream);
    QCOMPARE(p.mainText, savedSourceHeldText(QStringLiteral("ALPHA-1"), QStringLiteral("ALPHA-2")));
    QVERIFY(recordingTag(p, 1, true).isEmpty());        // one vehicle: names as before

    // Exactly as today: another saved port, the feature off, or no bindings
    QVERIFY(!plan(both, { air(1, 1, QString(), true) }, 4, true, QStringLiteral("udp://0.0.0.0:5700")).mainOverride);
    QVERIFY(!plan(both, { air(1, 1, QString(), true) }, 4, false, saved).mainOverride);
    QVERIFY(!plan({}, { air(1, 1, QString(), true) }, 4, true, saved).mainOverride);

    // With MockLink: two to one
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const active = mvm->activeVehicle();
    SharedLinkInterfacePtr otherLink;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) != active) {
            otherLink = l;
        }
    }
    const int activeSysid = active->id();
    const int otherSysid = _vehicleFor(otherLink)->id();
    Plan lastMain;
    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    sv._mainHook = [&lastMain](const Plan &pl) { lastMain = pl; };
    sv._savedUriHook = [saved]() { return saved; };
    sv._bindings << bindTo(activeSysid, QString(), 5611) << bindTo(otherSysid, QString(), 5600);
    sv.setEnabled(true);
    QCOMPARE(lastMain.mainUri, QStringLiteral("udp://0.0.0.0:5611"));

    _links.removeAll(otherLink);
    otherLink->disconnect();
    otherLink.reset();
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    QVERIFY(lastMain.mainOverride);
    QCOMPARE(lastMain.mainUri, QStringLiteral("udp://0.0.0.0:5611"));
}

// The real path, no start or stop hooks: when a tile's aircraft becomes
// active, its tile receiver has stopped before the main view is given its URI.
void SwarmVideoTest::_tileStopsBeforeMainGetsUri()
{
    if (!VideoManager::videoOutputBackend()) {
        QSKIP("Needs a VideoOutput video backend (GStreamer off, FFmpeg receiver or Qt Multimedia)");
    }
    {
        QQuickVideoOutput probe;
        if (!QGCCorePlugin::instance()->createVideoSink(&probe, nullptr)) {
            QSKIP("No video sink in this build");
        }
    }
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const active = mvm->activeVehicle();
    Vehicle *other = nullptr;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) != active) {
            other = _vehicleFor(l);
        }
    }
    QVERIFY(active && other);
    const QString otherUri = QStringLiteral("udp://0.0.0.0:5631");

    QList<QPointer<CountingReceiver>> made;
    int stopsWhenMainGotIt = -1;
    QQuickWindow window;
    {
        SwarmVideo sv(nullptr, false);
        sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
        sv._vehicleStreamHook = []() { return false; };
        sv._receiverFactory = [&made]() {
            CountingReceiver *r = new CountingReceiver();
            made << QPointer<CountingReceiver>(r);
            return static_cast<VideoReceiver *>(r);
        };
        sv._mainHook = [&made, &stopsWhenMainGotIt, otherUri](const Plan &pl) {
            if (pl.mainUri == otherUri && stopsWhenMainGotIt < 0) {
                stopsWhenMainGotIt = made.isEmpty() || !made.first() ? -2 : made.first()->stops;
            }
        };
        sv._bindings << bindTo(active->id(), QString(), 5630) << bindTo(other->id(), QString(), 5631);
        sv.setEnabled(true);

        const int key = sv._keyFor(other);
        QQuickVideoOutput *const item = new QQuickVideoOutput(window.contentItem());
        sv.attachTileView(key, item);
        QCOMPARE(made.size(), 1);
        QCOMPARE(made.first()->starts, 1);
        QCOMPARE(made.first()->stops, 0);

        QVERIFY(sv.activateTile(key));
        QVERIFY(waitFor([mvm, other] { return mvm->activeVehicle() == other; }, 5000));
        QVERIFY(waitFor([&stopsWhenMainGotIt] { return stopsWhenMainGotIt != -1; }, 5000));
        QCOMPARE(stopsWhenMainGotIt, 1);        // stopped first, then the main view took the port
        delete item;
    }
}

// ---------------------------------------------------------------- review round 3

// MUST-1: when the main video goes on as it was (the bound URI is the saved
// one), the gate is released at once and a part opens again on the same
// stream; only a real restart keeps the old generation out.
void SwarmVideoTest::_gateReleasedWhenMainGoesOn()
{
    // VideoManager reports whether it restarted
    if (VideoManager::videoOutputBackend()) {
        VideoSettings *const vs = SettingsManager::instance()->videoSettings();
        vs->udpUrl()->setRawValue(QStringLiteral("0.0.0.0:5600"));
        vs->streamEnabled()->setRawValue(true);
        vs->videoSource()->setRawValue(udp264());
        QQuickWindow window;
        QQuickVideoOutput *const output = new QQuickVideoOutput(window.contentItem());
        output->setObjectName(QStringLiteral("videoContent"));
        FakeMainReceiver *const receiver = new FakeMainReceiver(QStringLiteral("videoContent"));
        {
            VideoManager vm;
            vm._initVideoReceiver(receiver, &window);
            QVERIFY(!vm.setFeedOverride(true, QStringLiteral("udp://0.0.0.0:5600"), QString(), false));   // same URI
            QVERIFY(!vm.setFeedOverride(false, QString(), QString(), false));                              // off, same
            QVERIFY(vm.setFeedOverride(true, QStringLiteral("udp://0.0.0.0:5601"), QString(), false));     // another
            QVERIFY(vm.setFeedOverride(false, QString(), QString(), false));
        }
        delete receiver;
    }

    // SwarmVideo: 1 to 2 aircraft and back, and the setting turned off, with
    // ALPHA's bound URI the saved one: the gate is asked for and released
    QVERIFY(_startAircraft(1));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    const int alpha = mvm->activeVehicle()->id();
    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    quint64 restarts = 0;
    bool restartOnMain = false;
    sv._mainHook = [&restarts, &restartOnMain](const Plan &) { restarts += restartOnMain ? 1 : 0; };
    sv._restartCountHook = [&restarts]() { return restarts; };
    sv._savedUriHook = []() { return QStringLiteral("udp://0.0.0.0:5600"); };
    int gates = 0;
    (void) connect(&sv, &SwarmVideo::recordingTargetChanged, &sv, [&sv, &gates]() { gates += sv.recordingGate() ? 1 : 0; });
    QSignalSpy decided(&sv, &SwarmVideo::recordingGateDecided);
    auto releases = [&decided]() {
        int n = 0;
        for (const QList<QVariant> &a : std::as_const(decided)) {
            n += a.at(0).toBool() ? 1 : 0;
        }
        return n;
    };
    sv._bindings << bindTo(alpha, QString(), 5600);
    sv.setEnabled(true);
    QVERIFY(!sv.recordingFollow());             // one aircraft: as before

    QVERIFY(_startAircraft(2));
    sv._bindings << bindTo(_vehicleFor(_links.last())->id(), QString(), 5602);
    sv.refresh();
    QVERIFY(sv.recordingFollow());
    QCOMPARE(gates, 1);
    QTRY_COMPARE_WITH_TIMEOUT(releases(), 1, 2000);     // decided after the change: released

    // A real restart keeps the gate
    restartOnMain = true;
    sv.setEnabled(false);
    QCOMPARE(gates, 2);
    QTRY_COMPARE_WITH_TIMEOUT(decided.count(), 2, 2000);
    QCOMPARE(releases(), 1);
    restartOnMain = false;
    sv.setEnabled(true);
    QTRY_COMPARE_WITH_TIMEOUT(releases(), 2, 2000);

    // BRAVO leaves: one aircraft again, released
    SharedLinkInterfacePtr bravo = _links.takeLast();
    bravo->disconnect();
    bravo.reset();
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    QVERIFY(!sv.recordingFollow());
    QTRY_COMPARE_WITH_TIMEOUT(releases(), 3, 2000);

#ifdef QGC_FFMPEG_STREAMING
    // The writer: gated and released, the same stream opens the next part
    if (Fmp4Muxer::available()) {
        QTemporaryDir dir;
        RecordingWriter w(recordingConfig(dir.path()));
        QSignalSpy opened(&w, &RecordingWriter::partOpened);
        int followed = 0;
        bool wasFollowing = false;
        w.setWanted(true);
        VideoRecorder::followAircraft(&w, VideoRecorder::nextStep(target(1, QStringLiteral("ref-a")), QStringLiteral("ALPHA-1"),
                                                                  false, followed, wasFollowing));
        feedPackets(w, 0, 40, 1);
        const VideoRecorder::FollowStep step = VideoRecorder::nextStep(target(2, QStringLiteral("ref-b")), QStringLiteral("BRAVO-2"),
                                                                       true, followed, wasFollowing, 1);
        QVERIFY(step.gate);
        QCOMPARE(step.generation, quint64(1));
        VideoRecorder::followAircraft(&w, step);
        w.releaseGate();
        feedPackets(w, 40, 70, 1);              // keyframe at 60, same generation
        QCOMPARE(opened.count(), 2);

        // The exact generation: a gate on generation 1 never drops generation 2
        VideoRecorder::followAircraft(&w, VideoRecorder::nextStep(target(1, QStringLiteral("ref-a")), QStringLiteral("ALPHA-1"),
                                                                  true, followed, wasFollowing, 1));
        feedPackets(w, 0, 10, 2);
        QCOMPARE(opened.count(), 3);

        // No generation known: no gate at all
        const VideoRecorder::FollowStep none = VideoRecorder::nextStep(target(2, QStringLiteral("ref-b")), QStringLiteral("BRAVO-2"),
                                                                       true, followed, wasFollowing, 0);
        QVERIFY(none.cut && !none.gate);
        w.setWanted(false);
    }
#endif
}

// A part keeps "keep without ref" if it was asked for at any time while open
void SwarmVideoTest::_keepWithoutRefSticky()
{
#ifndef QGC_FFMPEG_STREAMING
    QSKIP("Needs GC's own FFmpeg receiver build");
#else
    if (!Fmp4Muxer::available()) {
        QSKIP("this FFmpeg has no MP4 muxer");
    }
    QTemporaryDir dir;
    RecordingWriter w(recordingConfig(dir.path()));
    QSignalSpy closed(&w, &RecordingWriter::partClosed);
    w.setWanted(true);
    w.setAttach(QStringLiteral("ALPHA-1"), false);
    feedPackets(w, 0, 20, 1);
    w.setAttach(QStringLiteral("ALPHA-1"), true);       // a second aircraft connected
    w.setAttach(QStringLiteral("ALPHA-1"), false);      // and left again
    feedPackets(w, 20, 40, 1);
    w.cutPart();
    feedPackets(w, 40, 70, 1);                          // the next part starts from now
    w.setWanted(false);
    QCOMPARE(closed.count(), 2);
    QVERIFY(closed.at(0).at(0).toJsonObject().value(QStringLiteral("keep_without_ref")).toBool());
    QVERIFY(!closed.at(1).at(0).toJsonObject().value(QStringLiteral("keep_without_ref")).toBool());
#endif
}

// ---------------------------------------------------------------- review round 4

// MUST-A: making BRAVO active with both aircraft on their own camera streams.
// SwarmVideo handles activeVehicleChanged before VideoManager (created with the
// QML engine, before VideoManager::init), and VideoManager restarts in a later
// slot of the same signal. The gate decision waits for that slot: no release.
void SwarmVideoTest::_gateDecidedAfterLaterRestart()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const alpha = mvm->activeVehicle();
    Vehicle *bravo = nullptr;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) != alpha) {
            bravo = _vehicleFor(l);
        }
    }
    QVERIFY(alpha && bravo);

    quint64 restarts = 0;
    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    sv._mainHook = [](const Plan &) {};             // the plan's own pass restarts nothing
    sv._restartCountHook = [&restarts]() { return restarts; };
    sv._bindings << bindTo(250, QString(), 5650);   // a feed for an aircraft not here: both use their own streams
    sv.setEnabled(true);
    QVERIFY(sv.currentPlan().allowVehicleStream);
    QTest::qWait(100);                              // the decision for turning it on is past

    // VideoManager's own handler, connected after SwarmVideo's: it restarts.
    // Disconnected on every way out: it writes to this function's stack.
    QMetaObject::Connection later = connect(mvm, &MultiVehicleManager::activeVehicleChanged, this,
                                            [&restarts](Vehicle *) { ++restarts; });
    auto disconnectLater = qScopeGuard([&later]() { QObject::disconnect(later); });
    int gates = 0;
    (void) connect(&sv, &SwarmVideo::recordingTargetChanged, &sv, [&sv, &gates]() { gates += sv.recordingGate() ? 1 : 0; });
    QSignalSpy decided(&sv, &SwarmVideo::recordingGateDecided);

    QVERIFY(sv.activateTile(sv._keyFor(bravo)));
    QVERIFY(waitFor([mvm, bravo] { return mvm->activeVehicle() == bravo; }, 5000));
    QTRY_VERIFY_WITH_TIMEOUT(decided.count() >= 1, 2000);
    QCOMPARE(gates, 1);
    QCOMPARE(restarts, quint64(1));
    for (const QList<QVariant> &a : std::as_const(decided)) {
        QVERIFY(!a.at(0).toBool());                 // restarted: the old stream stays dropped
    }
    QObject::disconnect(later);

    // Back to ALPHA with no restart anywhere: released
    decided.clear();
    QVERIFY(sv.activateTile(sv._keyFor(alpha)));
    QVERIFY(waitFor([mvm, alpha] { return mvm->activeVehicle() == alpha; }, 5000));
    QTRY_VERIFY_WITH_TIMEOUT(decided.count() >= 1, 2000);
    QVERIFY(decided.last().at(0).toBool());
}

// No release while a gated restart is still pending; the writer drops
// every generation up to the gated one.
void SwarmVideoTest::_pendingGateNotReleased()
{
    quint64 pending = 0;
    QVERIFY(!VideoRecorder::releaseDecision(false, 5, 5, pending));     // restarted on 5
    QCOMPARE(pending, quint64(5));
    QVERIFY(!VideoRecorder::releaseDecision(true, 5, 5, pending));      // the new stream not here yet
    QVERIFY(VideoRecorder::releaseDecision(true, 6, 6, pending));       // generation 6 is through
    QCOMPARE(pending, quint64(0));

#ifdef QGC_FFMPEG_STREAMING
    if (!Fmp4Muxer::available()) {
        QSKIP("this FFmpeg has no MP4 muxer");
    }
    QTemporaryDir dir;
    RecordingWriter w(recordingConfig(dir.path()));
    QSignalSpy opened(&w, &RecordingWriter::partOpened);
    w.setWanted(true);
    w.cutPart(true, 3);
    feedPackets(w, 0, 40, 2);           // older than the gated one: dropped
    feedPackets(w, 0, 40, 3);           // the gated one: dropped
    QCOMPARE(opened.count(), 0);
    feedPackets(w, 0, 10, 4);
    QCOMPARE(opened.count(), 1);
    w.setWanted(false);
#endif
}

// An attach change while a part is open is in its time map, so the
// part read back (as after a crash) keeps the last vehicle and any keep flag.
void SwarmVideoTest::_attachChangesInTimeMap()
{
#ifndef QGC_FFMPEG_STREAMING
    QSKIP("Needs GC's own FFmpeg receiver build");
#else
    if (!Fmp4Muxer::available()) {
        QSKIP("this FFmpeg has no MP4 muxer");
    }
    QTemporaryDir dir;
    RecordingWriter w(recordingConfig(dir.path()));
    QSignalSpy closed(&w, &RecordingWriter::partClosed);
    w.setWanted(true);
    w.setAttach(QStringLiteral("ALPHA-1"), false);
    feedPackets(w, 0, 20, 1);
    w.setAttach(QStringLiteral("ALPHA-1 renamed"), true);
    w.setAttach(QStringLiteral("ALPHA-1 renamed"), false);
    feedPackets(w, 20, 40, 1);
    w.setWanted(false);
    QCOMPARE(closed.count(), 1);
    const QJsonObject back = RecordingRecovery::recoverPart(closed.at(0).at(0).toJsonObject().value(QStringLiteral("sidecar_path")).toString());
    QCOMPARE(back.value(QStringLiteral("vehicle_key")).toString(), QStringLiteral("ALPHA-1 renamed"));
    QVERIFY(back.value(QStringLiteral("keep_without_ref")).toBool());
#endif
}

// ---------------------------------------------------------------- review round 5

// MUST-1: removing the active aircraft. MultiVehicleManager removes it first
// and names the next active vehicle 20 ms later; VideoManager restarts only
// then, in a later slot of activeVehicleChanged. The gate is not decided in
// between: the old stream stays dropped.
void SwarmVideoTest::_gateWaitsForActiveAfterRemoval()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const alpha = mvm->activeVehicle();
    SharedLinkInterfacePtr alphaLink;
    Vehicle *bravo = nullptr;
    for (const SharedLinkInterfacePtr &l : _links) {
        if (_vehicleFor(l) == alpha) {
            alphaLink = l;
        } else {
            bravo = _vehicleFor(l);
        }
    }
    QVERIFY(alpha && bravo && alphaLink);

    quint64 restarts = 0;
    SwarmVideo sv(nullptr, false);
    sv._describeHook = [mvm](Vehicle *v, int key) { return air(key, v->id(), QString(), mvm->activeVehicle() == v); };
    sv._startHook = [](int, const QString &) {};
    sv._stopHook = [](int) {};
    sv._mainHook = [](const Plan &) {};
    sv._restartCountHook = [&restarts]() { return restarts; };
    sv._savedUriHook = []() { return QStringLiteral("udp://0.0.0.0:5700"); };
    sv._bindings << bindTo(alpha->id(), QString(), 5660) << bindTo(bravo->id(), QString(), 5661);
    sv.setEnabled(true);
    QVERIFY(sv.recordingFollow());
    QTest::qWait(100);                              // the decision for turning it on is past

    QMetaObject::Connection later = connect(mvm, &MultiVehicleManager::activeVehicleChanged, this,
                                            [&restarts](Vehicle *) { ++restarts; });
    auto disconnectLater = qScopeGuard([&later]() { QObject::disconnect(later); });
    int gates = 0;
    (void) connect(&sv, &SwarmVideo::recordingTargetChanged, &sv, [&sv, &gates]() { gates += sv.recordingGate() ? 1 : 0; });
    QSignalSpy decided(&sv, &SwarmVideo::recordingGateDecided);

    _links.removeAll(alphaLink);
    alphaLink->disconnect();
    alphaLink.reset();
    QVERIFY(waitFor([mvm, bravo] { return mvm->vehicles()->count() == 1 && mvm->activeVehicle() == bravo; }, 10000));
    QTRY_VERIFY_WITH_TIMEOUT(decided.count() >= 1, 2000);
    QVERIFY(gates >= 1);
    QCOMPARE(restarts, quint64(1));
    for (const QList<QVariant> &a : std::as_const(decided)) {
        QVERIFY(!a.at(0).toBool());                 // decided after the restart: kept
    }
    QVERIFY(!sv.recordingFollow());                 // one aircraft, override off
    mvm->confirmActiveVehicle();
}
