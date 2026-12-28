#include "SwarmPlanningTest.h"

#include "swarm/SwarmControl.h"
#include "swarm/SwarmPlanPolicy.h"
#include "swarm/SwarmPlanning.h"

#include "AppSettings.h"
#include "Fact.h"
#include "GeoFenceManager.h"
#include "LinkManager.h"
#include "MockLinkMissionItemHandler.h"
#include "PlanMasterController.h"
#include "SettingsManager.h"
#include "MissionManager.h"
#include "MockConfiguration.h"
#include "MockLink.h"
#include "MultiVehicleManager.h"
#include "QGCMAVLink.h"
#include "QmlObjectListModel.h"
#include "RallyPointManager.h"
#include "SysidLinkGuard.h"
#include "Vehicle.h"
#include "VehicleLinkManager.h"

#include <cmath>
#include <functional>

#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonArray>
#include <QtCore/QRegularExpression>
#include <QtCore/QSettings>
#include <QtPositioning/QGeoCoordinate>
#include <QtTest/QTest>

namespace {

constexpr int kPx4 = MAV_AUTOPILOT_PX4;
constexpr int kQuad = MAV_TYPE_QUADROTOR;
constexpr int kPlane = MAV_TYPE_FIXED_WING;
constexpr double kMetersPerDegLat = 111195.0;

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

/// Decision 613 and RotorLab's wording rules: no clearance words, no em dash.
bool plainWording(const QString &text)
{
    static const QRegularExpression banned(QStringLiteral("\\b(safe|approved|cleared|compliant|deconflicted)\\b"),
                                           QRegularExpression::CaseInsensitiveOption);
    return !text.contains(banned) && !text.contains(QChar(0x2014));
}

struct Wp {
    double lat;
    double lon;
    double alt;
};

QJsonObject simpleItem(int jumpId, int command, int frame, double lat, double lon, double alt)
{
    QJsonObject item;
    item[QStringLiteral("type")] = QStringLiteral("SimpleItem");
    item[QStringLiteral("autoContinue")] = true;
    item[QStringLiteral("command")] = command;
    item[QStringLiteral("doJumpId")] = jumpId;
    item[QStringLiteral("frame")] = frame;
    item[QStringLiteral("AMSLAltAboveTerrain")] = QJsonValue::Null;
    item[QStringLiteral("Altitude")] = alt;
    item[QStringLiteral("AltitudeMode")] = 1;
    item[QStringLiteral("params")] = QJsonArray { 0, 0, 0, QJsonValue::Null, lat, lon, alt };
    return item;
}

/// A native .plan: takeoff to 30 m above home, the waypoints above home, return to launch.
QJsonObject makePlan(int firmware, int vehicleType, const QGeoCoordinate &home, const QList<Wp> &wps)
{
    QJsonArray items;
    int id = 1;
    items << simpleItem(id++, MAV_CMD_NAV_TAKEOFF, MAV_FRAME_GLOBAL_RELATIVE_ALT, 0, 0, 30);
    for (const Wp &w : wps) {
        items << simpleItem(id++, MAV_CMD_NAV_WAYPOINT, MAV_FRAME_GLOBAL_RELATIVE_ALT, w.lat, w.lon, w.alt);
    }
    QJsonObject rtl = simpleItem(id++, MAV_CMD_NAV_RETURN_TO_LAUNCH, MAV_FRAME_MISSION, 0, 0, 0);
    rtl.remove(QStringLiteral("AMSLAltAboveTerrain"));
    rtl.remove(QStringLiteral("Altitude"));
    rtl.remove(QStringLiteral("AltitudeMode"));
    items << rtl;

    QJsonObject mission;
    mission[QStringLiteral("version")] = 2;
    mission[QStringLiteral("firmwareType")] = firmware;
    mission[QStringLiteral("vehicleType")] = vehicleType;
    mission[QStringLiteral("cruiseSpeed")] = 15;
    mission[QStringLiteral("hoverSpeed")] = 5;
    mission[QStringLiteral("globalPlanAltitudeMode")] = 1;
    mission[QStringLiteral("items")] = items;
    mission[QStringLiteral("plannedHomePosition")] = QJsonArray { home.latitude(), home.longitude(),
                                                                   std::isfinite(home.altitude()) ? home.altitude() : 0.0 };
    QJsonObject fence;
    fence[QStringLiteral("version")] = 2;
    fence[QStringLiteral("circles")] = QJsonArray();
    fence[QStringLiteral("polygons")] = QJsonArray();
    QJsonObject rally;
    rally[QStringLiteral("version")] = 2;
    rally[QStringLiteral("points")] = QJsonArray();

    QJsonObject plan;
    plan[QStringLiteral("fileType")] = QStringLiteral("Plan");
    plan[QStringLiteral("version")] = 1;
    plan[QStringLiteral("groundStation")] = QStringLiteral("QGroundControl");
    plan[QStringLiteral("mission")] = mission;
    plan[QStringLiteral("geoFence")] = fence;
    plan[QStringLiteral("rallyPoints")] = rally;
    return plan;
}

/// A plan near a vehicle's home, `northM` meters north of it.
QJsonObject planNear(Vehicle *v, double northM, int vehicleType = kQuad)
{
    const QGeoCoordinate home = v->homePosition();
    const double lat = home.latitude() + northM / kMetersPerDegLat;
    return makePlan(kPx4, vehicleType, home, { { lat, home.longitude() - 0.001, 40 },
                                                { lat, home.longitude() + 0.001, 40 } });
}

SwarmPlan::Item item(int seq, int command, int frame, double lat, double lon, double alt)
{
    SwarmPlan::Item i;
    i.seq = seq;
    i.command = command;
    i.frame = frame;
    i.lat = lat;
    i.lon = lon;
    i.alt = alt;
    return i;
}

/// A straight leg west to east at `lat`, global frame, no home.
SwarmPlan::Track eastWest(const QString &name, double lat, double lon0, double alt, int frame = MAV_FRAME_GLOBAL)
{
    SwarmPlan::Track t;
    t.name = name;
    t.items = { item(1, MAV_CMD_NAV_WAYPOINT, frame, lat, lon0 - 0.001, alt),
                item(2, MAV_CMD_NAV_WAYPOINT, frame, lat, lon0 + 0.001, alt) };
    t.homeAltAmsl = std::nan("");
    return t;
}

QList<SwarmPlan::Finding> ofKind(const QList<SwarmPlan::Finding> &all, SwarmPlan::Finding::Kind kind)
{
    QList<SwarmPlan::Finding> out;
    for (const SwarmPlan::Finding &f : all) {
        if (f.kind == kind) {
            out << f;
        }
    }
    return out;
}

QVariantMap rowOf(const SwarmPlanning &sp, int sysid)
{
    for (const QVariant &r : sp.rows()) {
        const QVariantMap m = r.toMap();
        if (m.value(QStringLiteral("sysid")).toInt() == sysid) {
            return m;
        }
    }
    return {};
}

int uploadState(const SwarmPlanning &sp, int sysid)
{
    return rowOf(sp, sysid).value(QStringLiteral("uploadState"), -1).toInt();
}

QVariantList resultRows(const SwarmControl &sc)
{
    return sc.results().value(QStringLiteral("rows")).toList();
}

int startCommands(MockLink *mock)
{
    return mock->receivedMavCommandCount(MAV_CMD_DO_SET_MODE)
           + mock->receivedMavCommandCount(MAV_CMD_MISSION_START)
           + mock->receivedMavCommandCount(MAV_CMD_COMPONENT_ARM_DISARM);
}

constexpr double kLat0 = 47.0;
constexpr double kLon0 = 8.0;

} // namespace

// ---------------------------------------------------------------- set up

void SwarmPlanningTest::_startLagProbe()
{
    if (_lagTimer) {
        return;
    }
    _lagTimer = new QTimer(this);
    _lagTimer->setInterval(50);
    _lagClock.start();
    _lagLast = 0;
    _lagMax = 0;
    _lagAt = 0;
    connect(_lagTimer, &QTimer::timeout, this, [this] {
        const qint64 now = _lagClock.elapsed();
        if (now - _lagLast > _lagMax) {
            _lagMax = now - _lagLast;
            _lagAt = now;
        }
        _lagLast = now;
    });
    _lagTimer->start();
}

QString SwarmPlanningTest::_lagReport() const
{
    return QStringLiteral("longest block of the test thread's event loop since the aircraft started: %1 ms (at %2 ms of %3 ms)")
        .arg(_lagMax).arg(_lagAt).arg(_lagClock.isValid() ? _lagClock.elapsed() : 0);
}

void SwarmPlanningTest::cleanup()
{
    delete _lagTimer;
    _lagTimer = nullptr;
    MultiVehicleManager::instance()->deselectAllVehicles();
    for (const SharedLinkInterfacePtr &link : _links) {
        if (link) {
            link->disconnect();
        }
    }
    _links.clear();
    QVERIFY(waitFor([] { return MultiVehicleManager::instance()->vehicles()->count() == 0; }, 10000));
    QSettings().remove(QStringLiteral("RotorLabSwarmPlanning"));
    UnitTest::cleanup();
}

SharedLinkInterfacePtr SwarmPlanningTest::_startMock(const QString &name, bool increment, MAV_TYPE type,
                                                     MAV_AUTOPILOT firmware)
{
    MockConfiguration *const c = new MockConfiguration(name);
    SharedLinkConfigurationPtr cfg(c);
    c->setDynamic(true);
    c->setFirmwareType(firmware);
    c->setVehicleType(type);
    c->setIncrementVehicleId(increment);
    SharedLinkInterfacePtr link;
    if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
        link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
    }
    return link;
}

MockLink *SwarmPlanningTest::_mock(const SharedLinkInterfacePtr &link) const
{
    return qobject_cast<MockLink *>(link.get());
}

Vehicle *SwarmPlanningTest::_vehicleFor(const SharedLinkInterfacePtr &link) const
{
    MockLink *const mock = _mock(link);
    return mock ? MultiVehicleManager::instance()->getVehicleById(mock->vehicleId()) : nullptr;
}

bool SwarmPlanningTest::_waitReady(Vehicle *v) const
{
    // The initial plan load (mission, geofence, rally points) must be over:
    // an upload is refused while any of them is in progress.
    return waitFor([v] {
        return v && v->isInitialConnectComplete() && v->homePosition().isValid()
               && v->initialPlanRequestComplete()
               && !v->missionManager()->inProgress() && !v->geoFenceManager()->inProgress()
               && !v->rallyPointManager()->inProgress();
    }, 30000);
}

bool SwarmPlanningTest::_startAircraft(int count)
{
    _startLagProbe();
    while (_links.size() < count) {
        const SharedLinkInterfacePtr link = _startMock(QStringLiteral("G117 mock %1").arg(_links.size() + 1), true);
        if (!link) {
            return false;
        }
        _links << link;
    }
    if (!waitFor([this, count] {
            if (MultiVehicleManager::instance()->vehicles()->count() != count) {
                return false;
            }
            for (const SharedLinkInterfacePtr &l : _links) {
                if (!_vehicleFor(l)) {
                    return false;
                }
            }
            return true;
        }, 20000)) {
        return false;
    }
    for (const SharedLinkInterfacePtr &l : _links) {
        if (!_waitReady(_vehicleFor(l))) {
            return false;
        }
    }
    return true;
}

bool SwarmPlanningTest::_uploadAndRead(SwarmPlanning &sp, const QList<Vehicle *> &vehicles)
{
    double north = 0;
    for (Vehicle *v : vehicles) {
        if (!sp.assignPlan(v->id(), planNear(v, north), QStringLiteral("Leg %1").arg(v->id()), QStringLiteral("file")).isEmpty()) {
            return false;
        }
        north += 60;
    }
    for (Vehicle *v : vehicles) {
        if (!_waitReady(v)) {
            qWarning() << "not ready for upload:" << v->id();
            return false;
        }
        const QString why = sp.upload(v->id());
        if (!why.isEmpty()) {
            qWarning() << "upload refused:" << why << _lagReport()
                       << "communicationLost:" << (v->vehicleLinkManager() && v->vehicleLinkManager()->communicationLost());
            return false;
        }
    }
    if (!waitFor([&sp, vehicles] {
            for (Vehicle *v : vehicles) {
                if (uploadState(sp, v->id()) != int(SwarmPlan::Upload::Uploaded)) {
                    return false;
                }
            }
            return true;
        }, 30000)) {
        return false;
    }
    (void) sp.openSummary();
    return sp.summaryCurrent();
}

// ---------------------------------------------------------------- pure rules

void SwarmPlanningTest::_readPlanAndTypeMatch()
{
    const QGeoCoordinate home(kLat0, kLon0, 400);
    const QJsonObject plan = makePlan(kPx4, kQuad, home, { { kLat0, kLon0, 40 } });
    const SwarmPlan::PlanInfo info = SwarmPlan::readPlan(plan);
    QVERIFY(info.ok);
    QCOMPARE(info.firmware, kPx4);
    QCOMPARE(info.vehicleType, kQuad);

    QJsonObject noType = plan;
    QJsonObject mission = noType.value(QStringLiteral("mission")).toObject();
    mission.remove(QStringLiteral("vehicleType"));
    noType[QStringLiteral("mission")] = mission;
    QVERIFY(!SwarmPlan::readPlan(noType).ok);
    QJsonObject notPlan = plan;
    notPlan[QStringLiteral("fileType")] = QStringLiteral("Mission");
    QVERIFY(!SwarmPlan::readPlan(notPlan).ok);

    const QString name = QStringLiteral("ALPHA-2");
    QCOMPARE(SwarmPlan::typeMismatch(name, kPx4, kQuad, kPx4, MAV_TYPE_HEXAROTOR, false), QString());
    const QString planeOnQuad = SwarmPlan::typeMismatch(name, kPx4, kPlane, kPx4, kQuad, false);
    QVERIFY(planeOnQuad.contains(name));
    QVERIFY(planeOnQuad.contains(QStringLiteral("Not uploaded until the plan is changed")));
    QVERIFY(plainWording(planeOnQuad));
    QVERIFY(!SwarmPlan::typeMismatch(name, MAV_AUTOPILOT_ARDUPILOTMEGA, kQuad, kPx4, kQuad, false).isEmpty());
    const int vtol = QGCMAVLink::VehicleClassVTOL;
    QCOMPARE(SwarmPlan::typeMismatch(name, kPx4, vtol, kPx4, kPlane, true), QString());
    QVERIFY(!SwarmPlan::typeMismatch(name, kPx4, vtol, kPx4, kPlane, false).isEmpty());
}

void SwarmPlanningTest::_summaryGateOrder()
{
    SwarmPlan::SummaryGate gate;
    QVERIFY(!gate.current());           // never read
    gate.changed();
    QVERIFY(!gate.current());
    gate.read();
    QVERIFY(gate.current());
    gate.changed();                     // any change after reading
    QVERIFY(!gate.current());
    gate.read();
    QVERIFY(gate.current());
}

void SwarmPlanningTest::_spacingCrossing()
{
    const SwarmPlan::Limits limits;
    // A flies west to east, B south to north, through the same point at the same altitude.
    SwarmPlan::Track a = eastWest(QStringLiteral("ALPHA-1"), kLat0, kLon0, 150);
    SwarmPlan::Track b;
    b.name = QStringLiteral("ALPHA-2");
    b.items = { item(1, MAV_CMD_NAV_WAYPOINT, MAV_FRAME_GLOBAL, kLat0 - 0.001, kLon0, 150),
                item(2, MAV_CMD_NAV_WAYPOINT, MAV_FRAME_GLOBAL, kLat0 + 0.001, kLon0, 150) };
    b.homeAltAmsl = std::nan("");
    QList<SwarmPlan::Finding> close = ofKind(SwarmPlan::checkSpacing({ a, b }, limits), SwarmPlan::Finding::Kind::Close);
    QCOMPARE(close.size(), 1);
    QVERIFY(close.first().horizontalM < 1.0);
    QVERIFY2(close.first().text.contains(QStringLiteral("ALPHA-1 and ALPHA-2 paths cross horizontally")), qPrintable(close.first().text));
    QVERIFY(close.first().text.contains(QStringLiteral("Check altitude bands or timing.")));
    QVERIFY(plainWording(close.first().text));

    // The same crossing 20 m apart vertically: outside 15 m, no warning.
    for (SwarmPlan::Item &i : b.items) {
        i.alt = 170;
    }
    QVERIFY(ofKind(SwarmPlan::checkSpacing({ a, b }, limits), SwarmPlan::Finding::Kind::Close).isEmpty());
}

void SwarmPlanningTest::_spacingParallel()
{
    const SwarmPlan::Limits limits;
    const SwarmPlan::Track a = eastWest(QStringLiteral("ALPHA-1"), kLat0, kLon0, 150);
    // 20 m north, 10 m higher: inside both distances.
    const SwarmPlan::Track near = eastWest(QStringLiteral("ALPHA-2"), kLat0 + 20.0 / kMetersPerDegLat, kLon0, 160);
    const QList<SwarmPlan::Finding> close = ofKind(SwarmPlan::checkSpacing({ a, near }, limits), SwarmPlan::Finding::Kind::Close);
    QCOMPARE(close.size(), 1);
    QVERIFY2(close.first().text.contains(QStringLiteral("come within 20 m horizontally and 10 m vertically")), qPrintable(close.first().text));
    QVERIFY(close.first().text.contains(QStringLiteral("of ALPHA-1")));
    QVERIFY(plainWording(close.first().text));
    // 50 m north: outside the horizontal distance.
    const SwarmPlan::Track far = eastWest(QStringLiteral("ALPHA-2"), kLat0 + 50.0 / kMetersPerDegLat, kLon0, 150);
    QVERIFY(ofKind(SwarmPlan::checkSpacing({ a, far }, limits), SwarmPlan::Finding::Kind::Close).isEmpty());
    // 20 m north, 25 m higher: outside the vertical distance.
    const SwarmPlan::Track above = eastWest(QStringLiteral("ALPHA-2"), kLat0 + 20.0 / kMetersPerDegLat, kLon0, 175);
    QVERIFY(ofKind(SwarmPlan::checkSpacing({ a, above }, limits), SwarmPlan::Finding::Kind::Close).isEmpty());
    // The distances come from settings: 60 m horizontally finds the 50 m pair.
    SwarmPlan::Limits wide;
    wide.horizontalM = 60;
    QCOMPARE(ofKind(SwarmPlan::checkSpacing({ a, far }, wide), SwarmPlan::Finding::Kind::Close).size(), 1);
}

void SwarmPlanningTest::_spacingMixedFrames()
{
    const SwarmPlan::Limits limits;
    // A: 50 m above a home at 100 m above sea level, so 150 m. B: 150 m above sea level.
    SwarmPlan::Track a = eastWest(QStringLiteral("ALPHA-1"), kLat0, kLon0, 50, MAV_FRAME_GLOBAL_RELATIVE_ALT);
    a.homeValid = true;
    a.homeLat = kLat0;
    a.homeLon = kLon0 - 0.003;
    a.homeAltAmsl = 100;
    SwarmPlan::Track b = eastWest(QStringLiteral("ALPHA-2"), kLat0 + 20.0 / kMetersPerDegLat, kLon0, 150, MAV_FRAME_GLOBAL_INT);
    const QList<SwarmPlan::Finding> all = SwarmPlan::checkSpacing({ a, b }, limits);
    QVERIFY(ofKind(all, SwarmPlan::Finding::Kind::NotChecked).isEmpty());
    const QList<SwarmPlan::Finding> close = ofKind(all, SwarmPlan::Finding::Kind::Close);
    QCOMPARE(close.size(), 1);
    QVERIFY(close.first().verticalM < 1.0);
    // Compared without the home, 50 m against 150 m would pass silently; at 200 m it is truly apart.
    for (SwarmPlan::Item &i : b.items) {
        i.alt = 200;
    }
    QVERIFY(ofKind(SwarmPlan::checkSpacing({ a, b }, limits), SwarmPlan::Finding::Kind::Close).isEmpty());
}

void SwarmPlanningTest::_spacingFrameNotChecked()
{
    const SwarmPlan::Limits limits;
    const SwarmPlan::Track a = eastWest(QStringLiteral("ALPHA-1"), kLat0, kLon0, 150);
    // Terrain frame, no terrain data: never passed silently.
    const SwarmPlan::Track terrain = eastWest(QStringLiteral("ALPHA-2"), kLat0, kLon0, 150, MAV_FRAME_GLOBAL_TERRAIN_ALT);
    QList<SwarmPlan::Finding> notChecked = ofKind(SwarmPlan::checkSpacing({ a, terrain }, limits), SwarmPlan::Finding::Kind::NotChecked);
    QCOMPARE(notChecked.size(), 1);
    QVERIFY2(notChecked.first().text.contains(QStringLiteral("not checked: altitude frame")), qPrintable(notChecked.first().text));
    QVERIFY(notChecked.first().text.contains(QStringLiteral("ALPHA-2")));
    QVERIFY(plainWording(notChecked.first().text));
    QVERIFY(ofKind(SwarmPlan::checkSpacing({ a, terrain }, limits), SwarmPlan::Finding::Kind::Close).isEmpty());
    // Relative to a home whose altitude is not known: not checked either.
    SwarmPlan::Track relative = eastWest(QStringLiteral("ALPHA-3"), kLat0, kLon0, 50, MAV_FRAME_GLOBAL_RELATIVE_ALT);
    relative.homeValid = true;
    relative.homeLat = kLat0;
    relative.homeLon = kLon0;
    relative.homeAltAmsl = std::nan("");
    notChecked = ofKind(SwarmPlan::checkSpacing({ a, relative }, limits), SwarmPlan::Finding::Kind::NotChecked);
    QCOMPARE(notChecked.size(), 1);
    QVERIFY(notChecked.first().text.contains(QStringLiteral("not checked: altitude frame")));
}

void SwarmPlanningTest::_spacingSharedTakeoff()
{
    const SwarmPlan::Limits limits;
    SwarmPlan::Track a = eastWest(QStringLiteral("ALPHA-1"), kLat0 + 0.01, kLon0, 150);
    a.homeValid = true;
    a.homeLat = kLat0;
    a.homeLon = kLon0;
    a.homeAltAmsl = 100;
    SwarmPlan::Track b = eastWest(QStringLiteral("ALPHA-2"), kLat0 - 0.01, kLon0, 150);
    b.homeValid = true;
    b.homeLat = kLat0 + 10.0 / kMetersPerDegLat;
    b.homeLon = kLon0;
    b.homeAltAmsl = 100;
    QList<SwarmPlan::Finding> takeoff = ofKind(SwarmPlan::checkSpacing({ a, b }, limits), SwarmPlan::Finding::Kind::SharedTakeoff);
    QCOMPARE(takeoff.size(), 1);
    QVERIFY2(takeoff.first().text.contains(QStringLiteral("ALPHA-1 and ALPHA-2 take off within 10 m")), qPrintable(takeoff.first().text));
    QVERIFY(plainWording(takeoff.first().text));
    b.homeLat = kLat0 + 100.0 / kMetersPerDegLat;
    QVERIFY(ofKind(SwarmPlan::checkSpacing({ a, b }, limits), SwarmPlan::Finding::Kind::SharedTakeoff).isEmpty());
}

void SwarmPlanningTest::_summaryWords()
{
    const QList<SwarmPlan::Item> items = {
        item(1, MAV_CMD_NAV_TAKEOFF, MAV_FRAME_GLOBAL_RELATIVE_ALT, 0, 0, 30),
        item(2, MAV_CMD_NAV_WAYPOINT, MAV_FRAME_GLOBAL_RELATIVE_ALT, kLat0, kLon0, 40),
        item(3, MAV_CMD_DO_CHANGE_SPEED, MAV_FRAME_MISSION, 0, 0, 0),
        item(4, MAV_CMD_NAV_WAYPOINT, MAV_FRAME_GLOBAL_RELATIVE_ALT, kLat0, kLon0 + 0.001, 40),
        item(5, MAV_CMD_NAV_RETURN_TO_LAUNCH, MAV_FRAME_MISSION, 0, 0, 0),
    };
    QCOMPARE(SwarmPlan::waypointCount(items), 3);
    QCOMPARE(SwarmPlan::takeoffWords(items), QStringLiteral("Takeoff to 30 m above home"));
    QCOMPARE(SwarmPlan::endWords(items), QStringLiteral("Return to launch"));
    QCOMPARE(SwarmPlan::endWords(items.mid(0, 4)), QStringLiteral("Ends at item 4 (no land or return item)"));
    QCOMPARE(SwarmPlan::uploadingText(QStringLiteral("ALPHA-2")), QStringLiteral("Uploading to ALPHA-2"));
    for (SwarmPlan::Upload u : { SwarmPlan::Upload::None, SwarmPlan::Upload::Uploading, SwarmPlan::Upload::Uploaded,
                                 SwarmPlan::Upload::Refused, SwarmPlan::Upload::NoAnswer, SwarmPlan::Upload::Failed,
                                 SwarmPlan::Upload::NotSent }) {
        QVERIFY(!SwarmPlan::uploadWord(u).isEmpty());
        QVERIFY(plainWording(SwarmPlan::uploadWord(u)));
    }
}

void SwarmPlanningTest::_spacingReturnAndRelativeHomes()
{
    const SwarmPlan::Limits limits;
    // A plan that ends in return to launch: its return path is named as not checked.
    SwarmPlan::Track a = eastWest(QStringLiteral("ALPHA-1"), kLat0, kLon0, 150);
    a.items << item(3, MAV_CMD_NAV_RETURN_TO_LAUNCH, MAV_FRAME_MISSION, 0, 0, 0);
    const SwarmPlan::Track b = eastWest(QStringLiteral("ALPHA-2"), kLat0 + 0.01, kLon0, 150);
    const QList<SwarmPlan::Finding> ret = ofKind(SwarmPlan::checkSpacing({ a, b }, limits), SwarmPlan::Finding::Kind::ReturnNotChecked);
    QCOMPARE(ret.size(), 1);
    QVERIFY2(ret.first().text.contains(QStringLiteral("ALPHA-1 and ALPHA-2 return paths not checked: ALPHA-1 ends with return to launch")),
             qPrintable(ret.first().text));
    QVERIFY(plainWording(ret.first().text));
    QVERIFY(SwarmPlan::endsWithReturn(a.items));
    QVERIFY(!SwarmPlan::endsWithReturn(b.items));

    // Two plans relative to homes 20 m apart in GPS altitude, 50 m above each:
    // 20 m apart above sea level, inside 15 m once widened by the home difference.
    SwarmPlan::Track r1 = eastWest(QStringLiteral("ALPHA-1"), kLat0, kLon0, 50, MAV_FRAME_GLOBAL_RELATIVE_ALT);
    r1.homeValid = true;
    r1.homeLat = kLat0;
    r1.homeLon = kLon0 - 0.004;
    r1.homeAltAmsl = 100;
    SwarmPlan::Track r2 = eastWest(QStringLiteral("ALPHA-2"), kLat0 + 20.0 / kMetersPerDegLat, kLon0, 50, MAV_FRAME_GLOBAL_RELATIVE_ALT);
    r2.homeValid = true;
    r2.homeLat = kLat0 + 0.001;
    r2.homeLon = kLon0 - 0.004;
    r2.homeAltAmsl = 120;
    QCOMPARE(ofKind(SwarmPlan::checkSpacing({ r1, r2 }, limits), SwarmPlan::Finding::Kind::Close).size(), 1);
    // The same 170 m as a fixed altitude above sea level is not widened.
    SwarmPlan::Track fixed = eastWest(QStringLiteral("ALPHA-2"), kLat0 + 20.0 / kMetersPerDegLat, kLon0, 170, MAV_FRAME_GLOBAL);
    QVERIFY(ofKind(SwarmPlan::checkSpacing({ r1, fixed }, limits), SwarmPlan::Finding::Kind::Close).isEmpty());
}

// ---------------------------------------------------------------- MockLink

void SwarmPlanningTest::_noAutoAssignOnePlanPerAircraft()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));

    // Two aircraft and nothing assigned: no row gets a plan by itself.
    QCOMPARE(sp.rows().size(), 2);
    QVERIFY(!rowOf(sp, a->id()).value(QStringLiteral("hasPlan")).toBool());
    QVERIFY(!rowOf(sp, b->id()).value(QStringLiteral("hasPlan")).toBool());
    QVERIFY(sp.legs().isEmpty());

    QCOMPARE(sp.assignPlan(a->id(), planNear(a, 0), QStringLiteral("One"), QStringLiteral("file")), QString());
    QVERIFY(rowOf(sp, a->id()).value(QStringLiteral("hasPlan")).toBool());
    QVERIFY(!rowOf(sp, b->id()).value(QStringLiteral("hasPlan")).toBool());     // still nothing for B

    // One plan per aircraft: a second assignment replaces the first.
    QCOMPARE(sp.assignPlan(a->id(), planNear(a, 40), QStringLiteral("Two"), QStringLiteral("file")), QString());
    const QList<SwarmPlan::Leg> legs = sp.legs();
    QCOMPARE(legs.size(), 1);
    QCOMPARE(legs.first().planName, QStringLiteral("Two"));
    QCOMPARE(legs.first().slotLabel, sc.vehicleName(a->id()));
    QVERIFY(legs.first().sortieId.isEmpty());

    // Nothing selected: nothing to start.
    QVERIFY(!sp.prepareStartSelected().value(QStringLiteral("ok")).toBool());
    // No aircraft on a system ID: not assigned.
    QVERIFY(!sp.assignPlan(250, planNear(a, 0), QStringLiteral("X"), QStringLiteral("file")).isEmpty());
}

void SwarmPlanningTest::_typeMismatchHeld()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockB = _mock(_links.at(1));
    const int before = mockB->missionCountCount();

    QCOMPARE(sp.assignPlan(b->id(), planNear(b, 0, kPlane), QStringLiteral("Plane plan"), QStringLiteral("file")), QString());
    const QVariantMap row = rowOf(sp, b->id());
    QVERIFY(row.value(QStringLiteral("mismatch")).toString().contains(QStringLiteral("Not uploaded until the plan is changed")));
    QVERIFY(!row.value(QStringLiteral("canUpload")).toBool());
    QVERIFY(!sp.upload(b->id()).isEmpty());
    QTest::qWait(500);
    QCOMPARE(mockB->missionCountCount(), before);

    // Changing the plan clears it.
    QCOMPARE(sp.assignPlan(b->id(), planNear(b, 0), QStringLiteral("Quad plan"), QStringLiteral("file")), QString());
    QCOMPARE(rowOf(sp, b->id()).value(QStringLiteral("mismatch")).toString(), QString());
    QVERIFY(rowOf(sp, b->id()).value(QStringLiteral("canUpload")).toBool());
}

void SwarmPlanningTest::_uploadOnlyToAssignedVehicle()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockA = _mock(_links.at(0));
    MockLink *const mockB = _mock(_links.at(1));
    const QString nameA = sc.vehicleName(a->id());

    QCOMPARE(sp.assignPlan(a->id(), planNear(a, 0), QStringLiteral("Leg A"), QStringLiteral("file")), QString());
    const int beforeA = mockA->missionCountCount();
    const int beforeB = mockB->missionCountCount();

    QCOMPARE(sp.upload(a->id()), QString());
    const QString status = rowOf(sp, a->id()).value(QStringLiteral("status")).toString();
    QVERIFY(status == QStringLiteral("Uploading to %1").arg(nameA)
            || uploadState(sp, a->id()) == int(SwarmPlan::Upload::Uploaded));
    QVERIFY(waitFor([&sp, a] { return uploadState(sp, a->id()) == int(SwarmPlan::Upload::Uploaded); }, 30000));
    QVERIFY(rowOf(sp, a->id()).value(QStringLiteral("status")).toString().contains(QStringLiteral("uploaded")));
    QVERIFY(mockA->missionCountCount() > beforeA);
    QCOMPARE(mockB->missionCountCount(), beforeB);          // B got nothing
    // What A holds is the plan: takeoff, two waypoints, return.
    QCOMPARE(a->missionManager()->missionItems().size(), 4);

    // B has no plan: nothing to upload.
    QVERIFY(!sp.upload(b->id()).isEmpty());
    QTest::qWait(300);
    QCOMPARE(mockB->missionCountCount(), beforeB);
}

void SwarmPlanningTest::_replacedVehicleGetsNothing()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    SwarmPlanning sp(&sc);

    _links << _startMock(QStringLiteral("G117 first"), false);
    QVERIFY(_links.last());
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    Vehicle *const first = qobject_cast<Vehicle *>(mvm->vehicles()->get(0));
    QVERIFY(_waitReady(first));
    const int sysid = first->id();
    QCOMPARE(sp.assignPlan(sysid, planNear(first, 0), QStringLiteral("Leg"), QStringLiteral("file")), QString());

    // The aircraft goes away; another comes in on the same system ID.
    _links.takeLast()->disconnect();
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 0; }, 10000));
    QVERIFY(!rowOf(sp, sysid).value(QStringLiteral("mark")).toString().isEmpty());
    _links << _startMock(QStringLiteral("G117 second"), false);
    QVERIFY(_links.last());
    MockLink *const mockSecond = _mock(_links.last());
    QCOMPARE(mockSecond->vehicleId(), sysid);
    QVERIFY(waitFor([mvm, sysid] { return mvm->getVehicleById(sysid) != nullptr; }, 10000));
    Vehicle *const second = mvm->getVehicleById(sysid);
    QVERIFY(_waitReady(second));
    const int before = mockSecond->missionCountCount();

    // Held: nothing uploaded or started for the row until it is assigned again.
    QVERIFY(!rowOf(sp, sysid).value(QStringLiteral("mark")).toString().isEmpty());
    const QString refusal = sp.upload(sysid);
    QVERIFY2(refusal.contains(QStringLiteral("Assign the plan again")), qPrintable(refusal));
    QVERIFY(!sp.prepareStart(sysid).value(QStringLiteral("ok")).toBool());
    QTest::qWait(500);
    QCOMPARE(mockSecond->missionCountCount(), before);

    // The crew assigns again: now it goes to the aircraft connected now.
    QCOMPARE(sp.reassign(sysid), QString());
    QCOMPARE(rowOf(sp, sysid).value(QStringLiteral("mark")).toString(), QString());
    QCOMPARE(sp.upload(sysid), QString());
    QVERIFY(waitFor([&sp, sysid] { return uploadState(sp, sysid) == int(SwarmPlan::Upload::Uploaded); }, 30000));
    QVERIFY(mockSecond->missionCountCount() > before);
}

void SwarmPlanningTest::_staleAircraftHeldUntilReassigned()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockB = _mock(_links.at(1));
    const int bId = b->id();
    QCOMPARE(sp.assignPlan(bId, planNear(b, 0), QStringLiteral("Leg B"), QStringLiteral("file")), QString());

    mockB->setCommLost(true);
    QVERIFY(waitFor([&sp, bId] { return !rowOf(sp, bId).value(QStringLiteral("mark")).toString().isEmpty(); },
                    int(Swarm::kStaleLinkMs) * 3));
    const int before = mockB->missionCountCount();
    QVERIFY(!sp.upload(bId).isEmpty());

    // The link comes back: the row stays held until the crew assigns again.
    mockB->setCommLost(false);
    QVERIFY(waitFor([&sc, bId] { return !sc.linkStale(bId); }, 10000));
    QTest::qWait(1500);
    QVERIFY(!rowOf(sp, bId).value(QStringLiteral("mark")).toString().isEmpty());
    QVERIFY(!sp.upload(bId).isEmpty());
    QCOMPARE(mockB->missionCountCount(), before);
    QCOMPARE(sp.reassign(bId), QString());
    QCOMPARE(rowOf(sp, bId).value(QStringLiteral("mark")).toString(), QString());
}

void SwarmPlanningTest::_duplicateIdentityHeld()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    _links << _startMock(QStringLiteral("G117 quad"), false, MAV_TYPE_QUADROTOR);
    QVERIFY(_links.last());
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    Vehicle *const v = qobject_cast<Vehicle *>(mvm->vehicles()->get(0));
    QVERIFY(_waitReady(v));
    const int sysid = v->id();
    QCOMPARE(sp.assignPlan(sysid, planNear(v, 0), QStringLiteral("Leg"), QStringLiteral("file")), QString());

    // A second aircraft on the same system ID.
    _links << _startMock(QStringLiteral("G117 plane"), false, MAV_TYPE_FIXED_WING);
    QVERIFY(_links.last());
    MockLink *const quad = _mock(_links.at(0));
    MockLink *const plane = _mock(_links.at(1));
    QVERIFY(waitFor([mvm, sysid] { return mvm->sysidDuplicate(sysid); }, 10000));
    QVERIFY(waitFor([&sp, sysid] {
        return rowOf(sp, sysid).value(QStringLiteral("mark")).toString().contains(QStringLiteral("system ID %1").arg(sysid));
    }, 5000));
    const int quadBefore = quad->missionCountCount();
    const int planeBefore = plane->missionCountCount();
    QVERIFY(!sp.upload(sysid).isEmpty());
    QVERIFY(!sp.prepareStart(sysid).value(QStringLiteral("ok")).toBool());
    QVERIFY(sp.assignPlan(sysid, planNear(v, 0), QStringLiteral("Again"), QStringLiteral("file")).contains(QStringLiteral("Not assigned")));
    QTest::qWait(500);
    QCOMPARE(quad->missionCountCount(), quadBefore);
    QCOMPARE(plane->missionCountCount(), planeBefore);
}

void SwarmPlanningTest::_summaryGateOnStart()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    QCOMPARE(sp.assignPlan(a->id(), planNear(a, 0), QStringLiteral("Leg A"), QStringLiteral("file")), QString());
    QCOMPARE(sp.assignPlan(b->id(), planNear(b, 60), QStringLiteral("Leg B"), QStringLiteral("file")), QString());
    sp.uploadAll();
    QVERIFY(waitFor([&sp, a, b] {
        return uploadState(sp, a->id()) == int(SwarmPlan::Upload::Uploaded)
               && uploadState(sp, b->id()) == int(SwarmPlan::Upload::Uploaded);
    }, 30000));

    // Uploaded, but the summary was not read since: no start.
    QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(!start.value(QStringLiteral("ok")).toBool());
    QVERIFY2(start.value(QStringLiteral("reason")).toString().contains(QStringLiteral("upload summary not read")),
             qPrintable(start.value(QStringLiteral("reason")).toString()));

    const QVariantMap summary = sp.openSummary();
    QVERIFY(sp.summaryCurrent());
    const QVariantList rows = summary.value(QStringLiteral("rows")).toList();
    QCOMPARE(rows.size(), 2);
    for (const QVariant &r : rows) {
        const QVariantMap m = r.toMap();
        QCOMPARE(m.value(QStringLiteral("waypoints")).toString(), QStringLiteral("3"));
        QCOMPARE(m.value(QStringLiteral("takeoff")).toString(), QStringLiteral("Takeoff to 30 m above home"));
        QCOMPARE(m.value(QStringLiteral("end")).toString(), QStringLiteral("Return to launch"));
        QCOMPARE(m.value(QStringLiteral("result")).toString(), QStringLiteral("uploaded"));
    }
    // The MockLink homes are a few meters apart: the shared takeoff warning touches both rows.
    const QStringList warnings = summary.value(QStringLiteral("warnings")).toStringList();
    bool takeoff = false;
    for (const QString &w : warnings) {
        QVERIFY(plainWording(w));
        takeoff = takeoff || w.contains(QStringLiteral("take off within"));
    }
    QVERIFY2(takeoff, qPrintable(warnings.join(QStringLiteral(" | "))));
    QVERIFY(plainWording(summary.value(QStringLiteral("note")).toString()));

    start = sp.prepareStart(a->id());
    QVERIFY(start.value(QStringLiteral("ok")).toBool());
    QCOMPARE(start.value(QStringLiteral("count")).toInt(), 1);
    QVERIFY(!start.value(QStringLiteral("needsSecond")).toBool());
    QVERIFY(start.value(QStringLiteral("message")).toString().contains(sc.vehicleName(a->id())));
    sc.cancel(start.value(QStringLiteral("token")).toInt());

    // Any change after reading: no start until it is read again.
    sp.setSpacingHorizontalM(40);
    QVERIFY(!sp.summaryCurrent());
    QVERIFY(!sp.prepareStart(a->id()).value(QStringLiteral("ok")).toBool());
    (void) sp.openSummary();
    start = sp.prepareStart(a->id());
    QVERIFY(start.value(QStringLiteral("ok")).toBool());

    // A change between the confirmation and the send: checked again, not sent.
    MockLink *const mockA = _mock(_links.at(0));
    mockA->clearReceivedMavCommandCounts();
    sp.setSpacingHorizontalM(45);
    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    const QVariantList results = resultRows(sc);
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.first().toMap().value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QVERIFY(results.first().toMap().value(QStringLiteral("detail")).toString().contains(QStringLiteral("changed since")));
    QTest::qWait(300);
    QCOMPARE(startCommands(mockA), 0);
    QVERIFY(!a->armed());
}

void SwarmPlanningTest::_groupStartSecondConfirmation()
{
    QVERIFY(_startAircraft(3));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    Vehicle *const c = _vehicleFor(_links.at(2));
    MockLink *const mockC = _mock(_links.at(2));
    QCOMPARE(sp.assignPlan(a->id(), planNear(a, 0), QStringLiteral("Leg A"), QStringLiteral("file")), QString());
    QCOMPARE(sp.assignPlan(b->id(), planNear(b, 60), QStringLiteral("Leg B"), QStringLiteral("file")), QString());
    QCOMPARE(sp.assignPlan(c->id(), planNear(c, 120), QStringLiteral("Leg C"), QStringLiteral("file")), QString());
    QCOMPARE(sp.upload(a->id()), QString());
    QCOMPARE(sp.upload(b->id()), QString());        // C is never uploaded
    QVERIFY(waitFor([&sp, a, b] {
        return uploadState(sp, a->id()) == int(SwarmPlan::Upload::Uploaded)
               && uploadState(sp, b->id()) == int(SwarmPlan::Upload::Uploaded);
    }, 30000));
    (void) sp.openSummary();
    sp.setSelected(a->id(), true);
    sp.setSelected(b->id(), true);
    sp.setSelected(c->id(), true);
    for (const SharedLinkInterfacePtr &l : _links) {
        _mock(l)->clearReceivedMavCommandCounts();
    }

    const QVariantMap start = sp.prepareStartSelected();
    QVERIFY(start.value(QStringLiteral("ok")).toBool());
    QCOMPARE(start.value(QStringLiteral("count")).toInt(), 2);
    QVERIFY(start.value(QStringLiteral("needsSecond")).toBool());
    const QString message = start.value(QStringLiteral("message")).toString();
    QVERIFY2(message.contains(QStringLiteral("Not included: ")), qPrintable(message));
    QVERIFY2(message.contains(QStringLiteral("%1 (not uploaded)").arg(sc.vehicleName(c->id()))), qPrintable(message));
    QVERIFY(message.contains(QStringLiteral("A second confirmation follows.")));
    QVERIFY(message.contains(QStringLiteral("changes no failsafe")));
    QVERIFY2(message.contains(QStringLiteral("%1 flies \"Leg A\".").arg(sc.vehicleName(a->id()))), qPrintable(message));
    QVERIFY(message.contains(QStringLiteral("Arms %1 if it is on the ground.").arg(sc.vehicleName(a->id()))));
    QVERIFY(plainWording(message));
    const int token = start.value(QStringLiteral("token")).toInt();

    // The second confirmation never stands in for the first.
    QVERIFY(!sc.confirmSecond(token).value(QStringLiteral("ok")).toBool());
    const QVariantMap first = sc.confirm(token);
    QVERIFY(first.value(QStringLiteral("ok")).toBool());
    QVERIFY(first.value(QStringLiteral("needsSecond")).toBool());
    QVERIFY(first.value(QStringLiteral("message")).toString().contains(QStringLiteral("Second confirmation.")));
    QTest::qWait(300);
    for (const SharedLinkInterfacePtr &l : _links) {
        QCOMPARE(startCommands(_mock(l)), 0);       // nothing yet
    }

    QVERIFY(sc.confirmSecond(token).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&sc] {
        const QVariantList rows = resultRows(sc);
        if (rows.size() != 2) {
            return false;
        }
        for (const QVariant &r : rows) {
            if (!r.toMap().value(QStringLiteral("final")).toBool()) {
                return false;
            }
        }
        return true;
    }, SwarmControl::kResultTimeoutMs + 10000));
    QList<int> ids;
    for (const QVariant &r : resultRows(sc)) {
        const QVariantMap m = r.toMap();
        ids << m.value(QStringLiteral("sysid")).toInt();
        QVERIFY2(m.value(QStringLiteral("outcome")).toInt() != int(Swarm::Outcome::NotSent), qPrintable(m.value(QStringLiteral("text")).toString()));
        QVERIFY(plainWording(m.value(QStringLiteral("text")).toString()));
    }
    QVERIFY(ids.contains(a->id()));
    QVERIFY(ids.contains(b->id()));
    QVERIFY(!ids.contains(c->id()));
    // Each target got its own start (mode, arm or mission start); C was named
    // as not included and got nothing.
    QVERIFY(startCommands(_mock(_links.at(0))) > 0);
    QVERIFY(startCommands(_mock(_links.at(1))) > 0);
    QCOMPARE(startCommands(mockC), 0);
    QVERIFY(!c->armed());
    // Each target was set to the first item of its plan before its start;
    // C was not. PX4 numbers the first item 0.
    for (int k = 0; k < 2; ++k) {
        MockLink *const m = _mock(_links.at(k));
        QVERIFY(m->receivedMavCommandCount(MAV_CMD_DO_SET_MISSION_CURRENT) > 0);
        QCOMPARE(m->lastSetMissionCurrentCommandSeq(), 0);
        QCOMPARE(m->missionSetCurrentCount(), 0);       // the command was accepted: no fallback
    }
    QCOMPARE(mockC->missionSetCurrentCount(), 0);
    QCOMPARE(mockC->receivedMavCommandCount(MAV_CMD_DO_SET_MISSION_CURRENT), 0);
}

void SwarmPlanningTest::_foreignUploadHoldsStart()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a, b }));
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(start.value(QStringLiteral("ok")).toBool());

    // Another controller (the regular Plan view upload) writes a different mission to A.
    PlanMasterController *const other = new PlanMasterController();
    other->startStaticActiveVehicle(a, true);
    QString error;
    QVERIFY2(other->loadFromJson(planNear(a, 300), error), qPrintable(error));
    other->sendToVehicle();
    QVERIFY(waitFor([&sp, a] { return uploadState(sp, a->id()) != int(SwarmPlan::Upload::Uploaded); }, 30000));
    // The transfer starting is seen first (M2-2), the write completing after it.
    QVERIFY2(rowOf(sp, a->id()).value(QStringLiteral("status")).toString().contains(QStringLiteral("since upload")),
             qPrintable(rowOf(sp, a->id()).value(QStringLiteral("status")).toString()));
    QVERIFY(waitFor([a] { return !a->missionManager()->inProgress() && !a->geoFenceManager()->inProgress()
                                 && !a->rallyPointManager()->inProgress(); }, 20000));
    // B is untouched.
    QCOMPARE(uploadState(sp, b->id()), int(SwarmPlan::Upload::Uploaded));

    // The open confirmation: A is not started.
    mockA->clearReceivedMavCommandCounts();
    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    const QVariantList results = resultRows(sc);
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.first().toMap().value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QTest::qWait(300);
    QCOMPARE(startCommands(mockA), 0);
    QVERIFY(!a->armed());
    // A new confirmation leaves A out until it is uploaded again.
    (void) sp.openSummary();
    const QVariantMap again = sp.prepareStart(a->id());
    QVERIFY(!again.value(QStringLiteral("ok")).toBool());
    QVERIFY2(again.value(QStringLiteral("reason")).toString().contains(QStringLiteral("since upload")),
             qPrintable(again.value(QStringLiteral("reason")).toString()));
    // Its spacing check no longer counts A's old plan.
    const QVariantMap summary = sp.openSummary();
    for (const QVariant &r : summary.value(QStringLiteral("rows")).toList()) {
        const QVariantMap m = r.toMap();
        if (m.value(QStringLiteral("sysid")).toInt() == a->id()) {
            QCOMPARE(m.value(QStringLiteral("spacing")).toString(), QStringLiteral("not checked: not uploaded"));
        }
    }
}

void SwarmPlanningTest::_refusedReuploadKeepsUploaded()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));

    // Upload each: a row already holding its plan, unchanged, is not sent again.
    const int count = mockA->missionCountCount();
    sp.uploadAll();
    QTest::qWait(500);
    QCOMPARE(mockA->missionCountCount(), count);

    // A new assignment, refused for its vehicle type: the upload on the aircraft stays.
    QCOMPARE(sp.assignPlan(a->id(), planNear(a, 100, kPlane), QStringLiteral("Plane plan"), QStringLiteral("file")), QString());
    QVERIFY(!sp.upload(a->id()).isEmpty());
    QCOMPARE(uploadState(sp, a->id()), int(SwarmPlan::Upload::Uploaded));
    QCOMPARE(rowOf(sp, a->id()).value(QStringLiteral("attemptState")).toInt(), int(SwarmPlan::Upload::NotSent));
    const QVariantMap summary = sp.openSummary();
    const QVariantMap row = summary.value(QStringLiteral("rows")).toList().first().toMap();
    QVERIFY2(row.value(QStringLiteral("result")).toString().startsWith(QStringLiteral("uploaded; last upload not sent")),
             qPrintable(row.value(QStringLiteral("result")).toString()));
    QVERIFY(row.value(QStringLiteral("planName")).toString().contains(QStringLiteral("assigned: Plane plan, not uploaded")));
    QCOMPARE(row.value(QStringLiteral("waypoints")).toString(), QStringLiteral("3"));
    QCOMPARE(mockA->missionCountCount(), count);
    // Its uploaded plan stays in the spacing check...
    QCOMPARE(row.value(QStringLiteral("spacing")).toString(), QStringLiteral("None"));
    QVERIFY(rowOf(sp, a->id()).value(QStringLiteral("headline")).toString().contains(QStringLiteral("Assigned: Plane plan, not uploaded")));
    // ...but it is not started: the plan assigned is not the plan on the aircraft (M2-3).
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(!start.value(QStringLiteral("ok")).toBool());
    QVERIFY2(start.value(QStringLiteral("reason")).toString().contains(QStringLiteral("\"Plane plan\" is assigned and not uploaded")),
             qPrintable(start.value(QStringLiteral("reason")).toString()));
}

void SwarmPlanningTest::_staleBetweenConfirmationAndSend()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockA = _mock(_links.at(0));
    MockLink *const mockB = _mock(_links.at(1));
    QVERIFY(_uploadAndRead(sp, { a, b }));
    sp.setSelected(a->id(), true);
    sp.setSelected(b->id(), true);
    const QVariantMap start = sp.prepareStartSelected();
    QCOMPARE(start.value(QStringLiteral("count")).toInt(), 2);
    const int token = start.value(QStringLiteral("token")).toInt();
    QVERIFY(sc.confirm(token).value(QStringLiteral("needsSecond")).toBool());

    // B goes quiet between the confirmations.
    mockB->setCommLost(true);
    QVERIFY(waitFor([&sc, b] { return sc.linkStale(b->id()); }, int(Swarm::kStaleLinkMs) * 3));
    mockA->clearReceivedMavCommandCounts();
    mockB->clearReceivedMavCommandCounts();
    QVERIFY(sc.confirmSecond(token).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&sc] {
        const QVariantList rows = resultRows(sc);
        if (rows.size() != 2) {
            return false;
        }
        for (const QVariant &r : rows) {
            if (!r.toMap().value(QStringLiteral("final")).toBool()) {
                return false;
            }
        }
        return true;
    }, SwarmControl::kResultTimeoutMs + 10000));
    for (const QVariant &r : resultRows(sc)) {
        const QVariantMap m = r.toMap();
        if (m.value(QStringLiteral("sysid")).toInt() == b->id()) {
            QCOMPARE(m.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
        } else {
            // A's start is not cancelled by B's blip.
            QVERIFY2(m.value(QStringLiteral("outcome")).toInt() != int(Swarm::Outcome::NotSent), qPrintable(m.value(QStringLiteral("text")).toString()));
        }
    }
    QVERIFY(startCommands(mockA) > 0);
    QCOMPARE(startCommands(mockB), 0);
    mockB->setCommLost(false);
}

void SwarmPlanningTest::_replacedBetweenConfirmationAndSend()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    _links << _startMock(QStringLiteral("G117 first"), false);
    QVERIFY(_links.last());
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    Vehicle *const first = qobject_cast<Vehicle *>(mvm->vehicles()->get(0));
    QVERIFY(_waitReady(first));
    const int sysid = first->id();
    QVERIFY(_uploadAndRead(sp, { first }));
    const QVariantMap start = sp.prepareStart(sysid);
    QVERIFY(start.value(QStringLiteral("ok")).toBool());

    // Replaced under the same system ID before the confirmation is used.
    _links.takeLast()->disconnect();
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 0; }, 10000));
    _links << _startMock(QStringLiteral("G117 second"), false);
    QVERIFY(_links.last());
    MockLink *const mockSecond = _mock(_links.last());
    QVERIFY(waitFor([mvm, sysid] { return mvm->getVehicleById(sysid) != nullptr; }, 10000));
    QVERIFY(_waitReady(mvm->getVehicleById(sysid)));
    mockSecond->clearReceivedMavCommandCounts();

    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    const QVariantList results = resultRows(sc);
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.first().toMap().value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QTest::qWait(300);
    QCOMPARE(startCommands(mockSecond), 0);
    QVERIFY(!mvm->getVehicleById(sysid)->armed());
}

void SwarmPlanningTest::_removalDuringUpload()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    const int aId = a->id();
    MockLink *const mockA = _mock(_links.at(0));
    // A never answers the upload.
    mockA->setMissionItemFailureMode(MockLinkMissionItemHandler::FailWriteMissionCountNoResponse, MAV_MISSION_ACCEPTED);
    QCOMPARE(sp.assignPlan(aId, planNear(a, 0), QStringLiteral("Leg A"), QStringLiteral("file")), QString());
    QCOMPARE(sp.upload(aId), QString());
    QCOMPARE(uploadState(sp, aId), int(SwarmPlan::Upload::Uploading));

    _links.at(0)->disconnect();
    QVERIFY(waitFor([mvm, aId] { return mvm->getVehicleById(aId) == nullptr; }, 10000));
    const QVariantMap row = rowOf(sp, aId);
    QCOMPARE(row.value(QStringLiteral("attemptState")).toInt(), int(SwarmPlan::Upload::NoAnswer));
    QVERIFY(!row.value(QStringLiteral("mark")).toString().isEmpty());
    QVERIFY(!row.value(QStringLiteral("connected")).toBool());
    QVERIFY(!sp.prepareStart(aId).value(QStringLiteral("ok")).toBool());
    QTest::qWait(1000);       // nothing left running on the removed vehicle
    QVERIFY(!rowOf(sp, aId).value(QStringLiteral("canUpload")).toBool());
}

void SwarmPlanningTest::_arduPilotNumberingAndSettings()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    _links << _startMock(QStringLiteral("G117 ArduCopter"), true, MAV_TYPE_QUADROTOR, MAV_AUTOPILOT_ARDUPILOTMEGA);
    QVERIFY(_links.last());
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    Vehicle *const v = qobject_cast<Vehicle *>(mvm->vehicles()->get(0));
    QVERIFY(_waitReady(v));
    QVERIFY(v->apmFirmware());
    const int sysid = v->id();

    // The Plan view's offline classes, set to something else than this aircraft.
    AppSettings *const app = SettingsManager::instance()->appSettings();
    const QVariant oldFirmware = app->offlineEditingFirmwareClass()->rawValue();
    const QVariant oldVehicle = app->offlineEditingVehicleClass()->rawValue();
    app->offlineEditingFirmwareClass()->setRawValue(int(QGCMAVLink::FirmwareClassPX4));
    app->offlineEditingVehicleClass()->setRawValue(int(QGCMAVLink::VehicleClassFixedWing));

    const QGeoCoordinate home = v->homePosition();
    const QJsonObject plan = makePlan(MAV_AUTOPILOT_ARDUPILOTMEGA, kQuad, home,
                                      { { home.latitude(), home.longitude() - 0.001, 40 },
                                        { home.latitude(), home.longitude() + 0.001, 40 } });
    QCOMPARE(sp.assignPlan(sysid, plan, QStringLiteral("AP leg"), QStringLiteral("file")), QString());
    QCOMPARE(sp.upload(sysid), QString());
    QVERIFY(waitFor([&sp, sysid] { return uploadState(sp, sysid) == int(SwarmPlan::Upload::Uploaded); }, 40000));

    // The upload put the Plan view's offline classes back.
    QCOMPARE(app->offlineEditingFirmwareClass()->rawValue().toInt(), int(QGCMAVLink::FirmwareClassPX4));
    QCOMPARE(app->offlineEditingVehicleClass()->rawValue().toInt(), int(QGCMAVLink::VehicleClassFixedWing));
    app->offlineEditingFirmwareClass()->setRawValue(oldFirmware);
    app->offlineEditingVehicleClass()->setRawValue(oldVehicle);

    // ArduPilot keeps home as item 0 on the vehicle; the items sent skip it and
    // keep the Plan view numbers (takeoff is 1).
    const QList<SwarmPlan::Item> items = sp._assignments.value(sysid).onAircraft.items;
    QCOMPARE(items.size(), v->missionManager()->missionItems().size() - 1);
    QVERIFY(!items.isEmpty());
    QCOMPARE(items.first().seq, 1);
    QCOMPARE(items.first().command, int(MAV_CMD_NAV_TAKEOFF));
    const QVariantMap summary = sp.openSummary();
    QCOMPARE(summary.value(QStringLiteral("rows")).toList().first().toMap().value(QStringLiteral("waypoints")).toString(),
             QStringLiteral("3"));
    // The start sets the first item explicitly on ArduPilot too.
    MockLink *const mock = _mock(_links.last());
    const QVariantMap start = sp.prepareStart(sysid);
    QVERIFY(start.value(QStringLiteral("ok")).toBool());
    mock->clearReceivedMavCommandCounts();
    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([mock] { return mock->receivedMavCommandCount(MAV_CMD_DO_SET_MISSION_CURRENT) > 0; }, 10000));
    // ArduPilot keeps home as item 0: the first item is 1.
    QCOMPARE(mock->lastSetMissionCurrentCommandSeq(), 1);
    QCOMPARE(mock->missionSetCurrentCount(), 0);
}

void SwarmPlanningTest::_partialUploadHoldsStart()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));
    QVERIFY(sp.prepareStart(a->id()).value(QStringLiteral("ok")).toBool());

    // The same plan again; the aircraft refuses the write part way (after item 0).
    // GC still holds the old items, but the aircraft may not (M2-1).
    mockA->setMissionItemFailureMode(MockLinkMissionItemHandler::FailWriteRequest1ErrorAck, MAV_MISSION_ERROR);
    QCOMPARE(sp.upload(a->id()), QString());
    QVERIFY(waitFor([&sp, a] {
        return rowOf(sp, a->id()).value(QStringLiteral("attemptState")).toInt() != int(SwarmPlan::Upload::Uploading);
    }, 30000));
    mockA->setMissionItemFailureMode(MockLinkMissionItemHandler::FailNone, MAV_MISSION_ACCEPTED);
    QVERIFY(uploadState(sp, a->id()) != int(SwarmPlan::Upload::Uploaded));
    QVERIFY2(rowOf(sp, a->id()).value(QStringLiteral("status")).toString().contains(QStringLiteral("part way")),
             qPrintable(rowOf(sp, a->id()).value(QStringLiteral("status")).toString()));
    QVERIFY(waitFor([a] { return !a->missionManager()->inProgress() && !a->geoFenceManager()->inProgress()
                                 && !a->rallyPointManager()->inProgress(); }, 20000));
    (void) sp.openSummary();
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(!start.value(QStringLiteral("ok")).toBool());
    QVERIFY2(start.value(QStringLiteral("reason")).toString().contains(QStringLiteral("part way")),
             qPrintable(start.value(QStringLiteral("reason")).toString()));
}

void SwarmPlanningTest::_transferInProgressHoldsStart()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));
    const QVariantMap open = sp.prepareStart(a->id());
    QVERIFY(open.value(QStringLiteral("ok")).toBool());

    // Another controller starts a write the aircraft does not answer yet.
    mockA->setMissionItemFailureMode(MockLinkMissionItemHandler::FailWriteMissionCountNoResponse, MAV_MISSION_ACCEPTED);
    PlanMasterController *const other = new PlanMasterController();
    other->startStaticActiveVehicle(a, true);
    QString error;
    QVERIFY2(other->loadFromJson(planNear(a, 300), error), qPrintable(error));
    other->sendToVehicle();
    QVERIFY(a->missionManager()->inProgress());

    // While it runs: no new start, and the open confirmation sends nothing (M2-2).
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(!start.value(QStringLiteral("ok")).toBool());
    QVERIFY2(start.value(QStringLiteral("reason")).toString().contains(QStringLiteral("plan transfer with %1 is in progress").arg(sc.vehicleName(a->id()))),
             qPrintable(start.value(QStringLiteral("reason")).toString()));
    mockA->clearReceivedMavCommandCounts();
    QVERIFY(sc.confirm(open.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QCOMPARE(resultRows(sc).first().toMap().value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QCOMPARE(startCommands(mockA), 0);
    // The row no longer counts its upload, even after the transfer ends.
    QVERIFY(uploadState(sp, a->id()) != int(SwarmPlan::Upload::Uploaded));
    mockA->setMissionItemFailureMode(MockLinkMissionItemHandler::FailNone, MAV_MISSION_ACCEPTED);
    QVERIFY(waitFor([a] { return !a->missionManager()->inProgress() && !a->geoFenceManager()->inProgress()
                                 && !a->rallyPointManager()->inProgress(); }, 30000));
    QVERIFY(uploadState(sp, a->id()) != int(SwarmPlan::Upload::Uploaded));
}

void SwarmPlanningTest::_newWarningHoldsStart()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(start.value(QStringLiteral("ok")).toBool());

    // B is uploaded after the confirmation: A now has warnings (shared takeoff,
    // return path) the confirmation did not show (M2-4).
    QCOMPARE(sp.assignPlan(b->id(), planNear(b, 60), QStringLiteral("Leg B"), QStringLiteral("file")), QString());
    QCOMPARE(sp.upload(b->id()), QString());
    QVERIFY(waitFor([&sp, b] { return uploadState(sp, b->id()) == int(SwarmPlan::Upload::Uploaded); }, 30000));
    QVERIFY(!rowOf(sp, a->id()).value(QStringLiteral("warnings")).toStringList().isEmpty());

    mockA->clearReceivedMavCommandCounts();
    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    const QVariantMap row = resultRows(sc).first().toMap();
    QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QVERIFY2(row.value(QStringLiteral("detail")).toString().contains(QStringLiteral("spacing warnings for")),
             qPrintable(row.value(QStringLiteral("detail")).toString()));
    QTest::qWait(300);
    QCOMPARE(startCommands(mockA), 0);
}

namespace {

bool resultsFinal(const SwarmControl &sc, int expected)
{
    const QVariantList rows = resultRows(sc);
    if (rows.size() != expected) {
        return false;
    }
    for (const QVariant &r : rows) {
        if (!r.toMap().value(QStringLiteral("final")).toBool()) {
            return false;
        }
    }
    return true;
}

} // namespace

void SwarmPlanningTest::_inAirRefused()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));
    const QVariantMap open = sp.prepareStart(a->id());
    QVERIFY(open.value(QStringLiteral("ok")).toBool());

    // A is armed in its mission mode: it would be sent back to item 1.
    a->setArmed(true, false);
    QVERIFY(waitFor([a] { return a->armed(); }, 10000));
    a->setFlightMode(a->missionFlightMode());
    QVERIFY(waitFor([a] { return a->flightMode() == a->missionFlightMode(); }, 10000));
    mockA->clearReceivedMavCommandCounts();

    // The open confirmation: not sent, and no first item set.
    QVERIFY(sc.confirm(open.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    const QVariantMap row = resultRows(sc).first().toMap();
    QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QVERIFY2(row.value(QStringLiteral("detail")).toString().contains(QStringLiteral("in the air; resume it from the Fly view")),
             qPrintable(row.value(QStringLiteral("detail")).toString()));
    QTest::qWait(500);
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MISSION_CURRENT), 0);
    QCOMPARE(mockA->missionSetCurrentCount(), 0);
    // A new start says why.
    (void) sp.openSummary();
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(!start.value(QStringLiteral("ok")).toBool());
    QVERIFY2(start.value(QStringLiteral("reason")).toString().contains(QStringLiteral("%1 is in the air; resume it from the Fly view").arg(sc.vehicleName(a->id()))),
             qPrintable(start.value(QStringLiteral("reason")).toString()));
}

void SwarmPlanningTest::_px4FallbackSetsFirstItem()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));
    // PX4 before 1.14: no DO_SET_MISSION_CURRENT. The MISSION_SET_CURRENT message follows.
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentUnsupported);
    mockA->clearReceivedMavCommandCounts();
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(start.value(QStringLiteral("ok")).toBool());
    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&sc] { return resultsFinal(sc, 1); }, SwarmControl::kResultTimeoutMs + 10000));
    QVERIFY(mockA->receivedMavCommandCount(MAV_CMD_DO_SET_MISSION_CURRENT) > 0);
    QVERIFY(mockA->missionSetCurrentCount() > 0);
    QCOMPARE(mockA->lastMissionSetCurrentSeq(), 0);
    const QVariantMap row = resultRows(sc).first().toMap();
    QVERIFY2(row.value(QStringLiteral("outcome")).toInt() != int(Swarm::Outcome::NotSent), qPrintable(row.value(QStringLiteral("text")).toString()));
    QVERIFY(startCommands(mockA) > 0);
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentAccept);
}

void SwarmPlanningTest::_firstItemDeniedOrUnanswered()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));

    for (MockLink::SetMissionCurrentMode_t mode : { MockLink::SetMissionCurrentDeny, MockLink::SetMissionCurrentDrop }) {
        mockA->setSetMissionCurrentMode(mode);
        mockA->clearReceivedMavCommandCounts();
        (void) sp.openSummary();
        const QVariantMap start = sp.prepareStart(a->id());
        QVERIFY(start.value(QStringLiteral("ok")).toBool());
        QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
        QVERIFY(waitFor([&sc] { return resultsFinal(sc, 1); }, 40000));
        const QVariantMap row = resultRows(sc).first().toMap();
        QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
        QVERIFY2(row.value(QStringLiteral("detail")).toString().contains(QStringLiteral("could not set the first item")),
                 qPrintable(row.value(QStringLiteral("detail")).toString()));
        QVERIFY(plainWording(row.value(QStringLiteral("text")).toString()));
        QTest::qWait(500);
        QCOMPARE(startCommands(mockA), 0);
        QVERIFY(!a->armed());
    }
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentAccept);
}

int SwarmPlanningTest::_injectWaitingStart(SwarmControl &sc, Vehicle *v)
{
    SwarmControl::Plan plan;
    plan.token = sc._nextToken++;
    plan.verb = Swarm::Verb::StartMission;
    plan.scope = Swarm::Scope::Selected;
    plan.createdMs = QDateTime::currentMSecsSinceEpoch();
    plan.plannedStart = true;
    SwarmControl::Target t;
    t.sysid = v->id();
    t.name = sc.vehicleName(v->id());
    t.vehicle = v;
    plan.targets << t;
    sc._startPlans.insert(plan.token, plan);

    SwarmControl::Pending p;
    p.token = plan.token;
    p.sysid = v->id();
    p.verb = Swarm::Verb::StartMission;
    p.vehicle = v;
    p.sentMs = plan.createdMs;
    p.outcome = Swarm::Outcome::Waiting;
    p.settingItem = true;
    p.firstSeq = 0;                     // PX4: the first item is 0
    p.confirmMs = plan.createdMs;
    p.armedAtConfirm = v->armed();      // as at a confirmation made now
    p.modeAtConfirm = v->flightMode();
    sc._pending << p;
    sc._resultsToken = plan.token;
    return plan.token;
}

namespace {

QVariantMap rowForSysid(const SwarmControl &sc, int sysid)
{
    for (const QVariant &r : resultRows(sc)) {
        const QVariantMap m = r.toMap();
        if (m.value(QStringLiteral("sysid")).toInt() == sysid) {
            return m;
        }
    }
    return {};
}

} // namespace

// MUST-A, deterministic: the aircraft is already in the state, the waiting
// start is as _execute leaves it, and the UNSUPPORTED answer is given at once
// through the entry point the command handler calls, well inside QGC's 3 s
// answer window. Without the checks before the fallback, firstItemAnswered
// would pack and send MISSION_SET_CURRENT here (the control on B shows it
// does when the checks pass): missionSetCurrentCount() would be 1, and the
// row would wait for the first item instead of naming the refusal.
void SwarmPlanningTest::_fallbackChecksInAir()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockA = _mock(_links.at(0));
    MockLink *const mockB = _mock(_links.at(1));

    // Control: on B, on the ground, the same answer sends the fallback message.
    const int tokenB = _injectWaitingStart(sc, b);
    sc.firstItemAnswered(tokenB, b->id(), MAV_RESULT_UNSUPPORTED, Vehicle::MavCmdResultCommandResultOnly);
    QVERIFY(waitFor([mockB] { return mockB->missionSetCurrentCount() > 0; }, 3000));
    QCOMPARE(mockB->lastMissionSetCurrentSeq(), 0);
    sc.dismissResults();

    // A holds an uploaded mission and is armed in its mission mode (as in
    // _inAirRefused), then its waiting start gets UNSUPPORTED.
    SwarmPlanning sp(&sc);
    QVERIFY(_uploadAndRead(sp, { a }));
    a->setArmed(true, false);
    QVERIFY(waitFor([a] { return a->armed(); }, 10000));
    a->setFlightMode(a->missionFlightMode());
    QVERIFY(waitFor([a] { return a->flightMode() == a->missionFlightMode(); }, 10000));
    mockA->clearReceivedMavCommandCounts();
    const int countBefore = mockA->missionSetCurrentCount();
    const int tokenA = _injectWaitingStart(sc, a);
    sc.firstItemAnswered(tokenA, a->id(), MAV_RESULT_UNSUPPORTED, Vehicle::MavCmdResultCommandResultOnly);

    const QVariantMap row = rowForSysid(sc, a->id());
    QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QCOMPARE(row.value(QStringLiteral("detail")).toString(),
             QStringLiteral("%1 is in the air; resume it from the Fly view").arg(sc.vehicleName(a->id())));
    QTest::qWait(1000);
    QCOMPARE(mockA->missionSetCurrentCount(), countBefore);
    QCOMPARE(mockA->missionSetCurrentCount(), 0);
    QCOMPARE(mockA->receivedMavCommandCount(MAV_CMD_MISSION_START), 0);
}

void SwarmPlanningTest::_fallbackChecksDuplicate()
{
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    _links << _startMock(QStringLiteral("G117 quad"), false, MAV_TYPE_QUADROTOR);
    QVERIFY(_links.last());
    QVERIFY(waitFor([mvm] { return mvm->vehicles()->count() == 1; }, 10000));
    Vehicle *const v = qobject_cast<Vehicle *>(mvm->vehicles()->get(0));
    QVERIFY(_waitReady(v));
    const int sysid = v->id();
    MockLink *const quad = _mock(_links.at(0));

    // A second aircraft on the same system ID; then the waiting start gets UNSUPPORTED.
    _links << _startMock(QStringLiteral("G117 plane"), false, MAV_TYPE_FIXED_WING);
    QVERIFY(_links.last());
    MockLink *const plane = _mock(_links.at(1));
    QVERIFY(waitFor([mvm, sysid] { return mvm->sysidDuplicate(sysid); }, 10000));
    const int token = _injectWaitingStart(sc, v);
    sc.firstItemAnswered(token, sysid, MAV_RESULT_UNSUPPORTED, Vehicle::MavCmdResultCommandResultOnly);

    const QVariantMap row = rowForSysid(sc, sysid);
    QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QCOMPARE(row.value(QStringLiteral("detail")).toString(), SysidLinkGuard::holdReason(sysid));
    QTest::qWait(1000);
    // Neither aircraft got the fallback message or a start.
    QCOMPARE(quad->missionSetCurrentCount(), 0);
    QCOMPARE(plane->missionSetCurrentCount(), 0);
    QCOMPARE(quad->receivedMavCommandCount(MAV_CMD_MISSION_START), 0);
    QCOMPARE(plane->receivedMavCommandCount(MAV_CMD_MISSION_START), 0);
}

void SwarmPlanningTest::_newCommandCancelsWaitingStart()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a, b }));
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentDrop);
    const QVariantMap startA = sp.prepareStart(a->id());
    QVERIFY(startA.value(QStringLiteral("message")).toString().contains(QStringLiteral("cancels starts still waiting")));
    QVERIFY(sc.confirm(startA.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    mockA->clearReceivedMavCommandCounts();

    // Another command while A waits for its first item: A's start ends, and says so.
    const QVariantMap startB = sp.prepareStart(b->id());
    QVERIFY(startB.value(QStringLiteral("ok")).toBool());
    QVERIFY(sc.confirm(startB.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    bool cancelled = false;
    for (const QVariant &r : resultRows(sc)) {
        const QVariantMap m = r.toMap();
        if (m.value(QStringLiteral("sysid")).toInt() == a->id()) {
            cancelled = m.value(QStringLiteral("outcome")).toInt() == int(Swarm::Outcome::NotSent)
                        && m.value(QStringLiteral("detail")).toString().contains(QStringLiteral("start cancelled by Start mission"));
        }
    }
    QVERIFY(cancelled);
    // A late answer for A starts nothing.
    mockA->sendUnexpectedCommandAck(MAV_CMD_DO_SET_MISSION_CURRENT, MAV_RESULT_ACCEPTED);
    QTest::qWait(1500);
    QCOMPARE(startCommands(mockA), 0);
    QVERIFY(!a->armed());
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentAccept);
}

void SwarmPlanningTest::_removalBeforeStartSent()
{
    QVERIFY(_startAircraft(2));
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    const int aId = a->id();
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentDrop);
    const QVariantMap start = sp.prepareStart(aId);
    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    _links.at(0)->disconnect();
    QVERIFY(waitFor([mvm, aId] { return mvm->getVehicleById(aId) == nullptr; }, 10000));
    const QVariantMap row = resultRows(sc).first().toMap();
    QCOMPARE(row.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
    QCOMPARE(row.value(QStringLiteral("detail")).toString(), QStringLiteral("disconnected before the start was sent"));
}

void SwarmPlanningTest::_startTwiceSameAircraft()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    Vehicle *const a = _vehicleFor(_links.at(0));
    MockLink *const mockA = _mock(_links.at(0));
    QVERIFY(_uploadAndRead(sp, { a }));
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentDrop);
    mockA->clearReceivedMavCommandCounts();

    const QVariantMap first = sp.prepareStart(a->id());
    QVERIFY(sc.confirm(first.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    // The same aircraft again while the first waits for its first item:
    // the first is cancelled, and the second ends on its own, never attached
    // to the cancelled entry.
    const QVariantMap second = sp.prepareStart(a->id());
    QVERIFY(second.value(QStringLiteral("ok")).toBool());
    QVERIFY(sc.confirm(second.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&sc] { return resultsFinal(sc, 2); }, int(SwarmControl::kStartTotalCapMs) + 5000));
    int cancelled = 0;
    for (const QVariant &r : resultRows(sc)) {
        const QVariantMap m = r.toMap();
        QCOMPARE(m.value(QStringLiteral("outcome")).toInt(), int(Swarm::Outcome::NotSent));
        if (m.value(QStringLiteral("detail")).toString().contains(QStringLiteral("start cancelled by Start mission"))) {
            ++cancelled;
        }
    }
    QCOMPARE(cancelled, 1);
    QTest::qWait(500);
    QCOMPARE(startCommands(mockA), 0);
    QCOMPARE(mockA->missionSetCurrentCount(), 0);
    mockA->setSetMissionCurrentMode(MockLink::SetMissionCurrentAccept);
}

void SwarmPlanningTest::_confirmDuringStartRefused()
{
    QVERIFY(_startAircraft(2));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    MockLink *const mockB = _mock(_links.at(1));
    QVERIFY(_uploadAndRead(sp, { a }));

    // A Hold for B, confirmed while A's start is inside QGC's startMission().
    b->setArmed(true, false);
    QVERIFY(waitFor([b] { return b->armed(); }, 10000));
    mvm->deselectAllVehicles();
    mvm->selectVehicle(b->id());
    const QVariantMap hold = sc.prepare(QStringLiteral("hold"), QStringLiteral("selected"));
    QVERIFY(hold.value(QStringLiteral("ok")).toBool());
    const int holdToken = hold.value(QStringLiteral("token")).toInt();
    mockB->clearReceivedMavCommandCounts();

    // PX4's start waits in a nested loop until A reports its mission mode; the
    // mode change arrives inside it. That is where the Hold is confirmed.
    QVariantMap during;
    bool tried = false;
    QMetaObject::Connection c = connect(a, &Vehicle::flightModeChanged, this, [&](const QString &mode) {
        if (!tried && mode == a->missionFlightMode()) {
            tried = true;
            during = sc.confirm(holdToken);
        }
    });
    const QVariantMap start = sp.prepareStart(a->id());
    QVERIFY(start.value(QStringLiteral("ok")).toBool());
    QVERIFY(sc.confirm(start.value(QStringLiteral("token")).toInt()).value(QStringLiteral("ok")).toBool());
    QVERIFY(waitFor([&tried] { return tried; }, 15000));
    disconnect(c);

    QVERIFY(!during.value(QStringLiteral("ok")).toBool());
    QVERIFY2(during.value(QStringLiteral("reason")).toString().contains(QStringLiteral("A start is still running; confirm again")),
             qPrintable(during.value(QStringLiteral("reason")).toString()));
    QTest::qWait(500);
    QCOMPARE(mockB->receivedMavCommandCount(MAV_CMD_DO_REPOSITION)
             + mockB->receivedMavCommandCount(MAV_CMD_DO_SET_MODE)
             + mockB->receivedMavCommandCount(MAV_CMD_DO_PAUSE_CONTINUE), 0);
    // The Hold confirmation is still open and can be confirmed again.
    QVERIFY(waitFor([&sc] { return sc._startRunning == 0; }, 15000));
    QVERIFY(sc.confirm(holdToken).value(QStringLiteral("ok")).toBool());
}
