#include "SwarmGroupPullTest.h"

#include "rotorlab/FlightWatcher.h"
#include "rotorlab/RotorLabClient.h"
#include "rotorlab/RotorLabConnector.h"
#include "swarm/SwarmControl.h"
#include "swarm/SwarmGroupPull.h"
#include "swarm/SwarmPlanning.h"

#include "GeoFenceManager.h"
#include "LinkManager.h"
#include "MissionManager.h"
#include "MockConfiguration.h"
#include "MockLink.h"
#include "MultiVehicleManager.h"
#include "QmlObjectListModel.h"
#include "RallyPointManager.h"
#include "Vehicle.h"

#include <cmath>
#include <functional>
#include <memory>

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QTimeZone>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtPositioning/QGeoCoordinate>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

namespace {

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
    static const QRegularExpression banned(
        QStringLiteral("\\b(safe|approved|cleared|compliant|deconflicted|may fly)\\b"),
        QRegularExpression::CaseInsensitiveOption);
    return !text.contains(banned) && !text.contains(QChar(0x2014));
}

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

/// A native PX4 multi-rotor .plan: takeoff, two waypoints `northM` north of
/// `home`, return to launch.
QJsonObject makePlan(const QGeoCoordinate &home, double northM)
{
    const double lat = home.latitude() + northM / kMetersPerDegLat;
    QJsonArray items;
    items << simpleItem(1, MAV_CMD_NAV_TAKEOFF, MAV_FRAME_GLOBAL_RELATIVE_ALT, 0, 0, 30);
    items << simpleItem(2, MAV_CMD_NAV_WAYPOINT, MAV_FRAME_GLOBAL_RELATIVE_ALT, lat, home.longitude() - 0.001, 40);
    items << simpleItem(3, MAV_CMD_NAV_WAYPOINT, MAV_FRAME_GLOBAL_RELATIVE_ALT, lat, home.longitude() + 0.001, 40);
    QJsonObject rtl = simpleItem(4, MAV_CMD_NAV_RETURN_TO_LAUNCH, MAV_FRAME_MISSION, 0, 0, 0);
    rtl.remove(QStringLiteral("AMSLAltAboveTerrain"));
    rtl.remove(QStringLiteral("Altitude"));
    rtl.remove(QStringLiteral("AltitudeMode"));
    items << rtl;

    QJsonObject mission;
    mission[QStringLiteral("version")] = 2;
    mission[QStringLiteral("firmwareType")] = MAV_AUTOPILOT_PX4;
    mission[QStringLiteral("vehicleType")] = MAV_TYPE_QUADROTOR;
    mission[QStringLiteral("cruiseSpeed")] = 15;
    mission[QStringLiteral("hoverSpeed")] = 5;
    mission[QStringLiteral("globalPlanAltitudeMode")] = 1;
    mission[QStringLiteral("items")] = items;
    mission[QStringLiteral("plannedHomePosition")] =
        QJsonArray { home.latitude(), home.longitude(), std::isfinite(home.altitude()) ? home.altitude() : 0.0 };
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

/// The plan route's envelope, as RotorLab 3.32.0 sends it.
QByteArray planEnvelope(int missionId, const QString &name, const QJsonObject &plan)
{
    QJsonObject o;
    o[QStringLiteral("id")] = missionId;
    o[QStringLiteral("name")] = name;
    o[QStringLiteral("owner_id")] = 8;
    o[QStringLiteral("plan")] = plan;
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

const char kNote[] =
    "RotorLab records and shows what your organization entered: each aircraft's mission, its sortie "
    "and its flights, and the aircraft per pilot number recorded on the authorization.";

/// GET /api/v1/missions/groups, as W332 NOTES-swarm.md, with a key this GC
/// does not know.
QByteArray listBody()
{
    return QByteArray(R"({"groups": [{"id": 4, "name": "Solar swarm", "job_id": 12, "authorisation_id": 3,
        "slots": 6, "created": "2026-12-03 10:00:00", "updated": "2026-12-03 10:05:00",
        "colour": "teal"}], "note": ")") + kNote + R"("})";
}

/// GET /api/v1/missions/groups/4, as W332 NOTES-swarm.md: a shared leg with
/// a sortie and a planned aircraft, a shared leg with neither, a not_shared
/// leg, a missing leg, a leg state this GC does not know, and a shared leg
/// whose plan path is not the mission plan route. Slots are sent out of
/// position order once, and every level carries a key this GC does not know.
QByteArray groupBody()
{
    return QByteArray(R"({"group": {
  "id": 4, "name": "Solar swarm", "notes": "North array first", "job_id": 12, "job_title": "Solar farm survey",
  "authorisation_id": 3, "spacing_band": {"low": 40},
  "authorization": {"id": 3, "label": "107W-9: Swarm waiver", "number": "107W-9",
                    "title": "Swarm waiver", "kind": "waiver", "status": "active",
                    "standing": "current", "aircraft_per_pilot": 2, "basis": "recorded",
                    "words": "At most 2 aircraft per pilot at the same time", "region": "east"},
  "created": "2026-12-03 10:00:00", "updated": "2026-12-03 10:05:00",
  "slots": [
    {"id": 10, "position": 2, "label": "ALPHA-2", "mission_id": 22, "leg_state": "shared",
     "mission": {"id": 22, "name": "Leg south", "waypoints": 2, "updated": "2026-12-03 09:00:00",
                 "plan_path": "/api/v1/missions/22/plan"},
     "asset_id": null, "aircraft": null, "sortie_id": null, "sortie": null, "flights": [], "band": 2},
    {"id": 9, "position": 1, "label": "ALPHA-1", "mission_id": 21, "leg_state": "shared",
     "mission": {"id": 21, "name": "Leg north", "waypoints": 2, "updated": "2026-12-03 09:00:00",
                 "plan_path": "/api/v1/missions/21/plan", "altitude_band": [30, 50]},
     "asset_id": 5,
     "aircraft": {"id": 5, "name": "Hawk 1", "registration": "N501RL", "serial": "X"},
     "sortie_id": 77,
     "sortie": {"id": 77, "day": "2026-12-04", "window": "14:00-16:00", "status": "planned",
                "asset_id": 5, "pilot_id": 8, "pilot_name": "Lee Smith",
                "mission_id": 21, "flight_id": null, "launch": "pad 2"},
     "flights": [{"id": 301, "asset_id": 5, "pilot_id": 8, "flown_at": "2026-12-01",
                  "duration_s": 720.0, "authorisation_id": 3}]},
    {"id": 11, "position": 3, "label": "ALPHA-3", "mission_id": 23, "leg_state": "not_shared",
     "mission": null, "asset_id": null, "aircraft": null, "sortie_id": null, "sortie": null, "flights": []},
    {"id": 12, "position": 4, "label": "ALPHA-4", "mission_id": 24, "leg_state": "missing",
     "mission": null, "asset_id": null, "aircraft": null, "sortie_id": null, "sortie": null, "flights": []},
    {"id": 13, "position": 5, "label": "ALPHA-5", "mission_id": 25, "leg_state": "archived",
     "mission": {"id": 25, "name": "Leg old", "waypoints": 2, "plan_path": "/api/v1/missions/25/plan"},
     "asset_id": null, "aircraft": null, "sortie_id": null, "sortie": null, "flights": []},
    {"id": 14, "position": 6, "label": "ALPHA-6", "mission_id": 26, "leg_state": "shared",
     "mission": {"id": 26, "name": "Leg odd", "waypoints": 2,
                 "plan_path": "https://elsewhere.example/api/v1/missions/26/plan"},
     "asset_id": null, "aircraft": null, "sortie_id": null, "sortie": null, "flights": []}],
  "pilots": [{"day": "2026-12-04", "pilot_id": 8, "name": "Lee Smith", "sorties": 3,
              "slots": ["ALPHA-1", "ALPHA-2", "ALPHA-3"], "recorded_per_pilot": 2,
              "above_recorded": true,
              "words": "Lee Smith is the planned pilot on 3 of this group's sorties on 2026-12-04. The authorization this group names records 2 aircraft per pilot at the same time."}],
  "facts": ["Slot \"ALPHA-3\": its mission is no longer shared with the organization, so a ground station cannot pull it.",
            "Slot \"ALPHA-4\": its mission was deleted."],
  "note": ")") + kNote + R"("}, "served_by": "w332"})";
}

/// The same group with sortie 78 on ALPHA-2.
QByteArray groupBodyWithSortie78()
{
    QByteArray body = groupBody();
    const QByteArray from = R"("asset_id": null, "aircraft": null, "sortie_id": null, "sortie": null, "flights": [], "band": 2})";
    const QByteArray to = R"("asset_id": null, "aircraft": null, "sortie_id": 78,
     "sortie": {"id": 78, "day": "2026-12-04", "window": "16:00-18:00", "status": "planned", "asset_id": null,
                "pilot_id": 8, "pilot_name": "Lee Smith", "mission_id": 22, "flight_id": null},
     "flights": [], "band": 2})";
    Q_ASSERT(body.count(from) == 1);
    body.replace(from, to);
    return body;
}

QByteArray authorizationBody()
{
    return QByteArray(R"({"authorization": {"id": 3, "label": "107W-9: Swarm waiver", "number": "107W-9",
        "title": "Swarm waiver", "kind": "waiver", "status": "active", "standing": "current",
        "aircraft_per_pilot": 2, "basis": "recorded",
        "words": "At most 2 aircraft per pilot at the same time",
        "authority": "FAA", "jurisdiction": "US", "operating_category": "",
        "effective": "2026-01-01", "expires": "2028-01-01",
        "aircraft": [5, 6], "max_ua_per_pilot": 2, "waived_sections": ["107.35"]},
        "note": ")") + kNote + R"("})";
}

QByteArray headerValue(const QByteArray &raw, const QByteArray &name)
{
    const qsizetype end = raw.indexOf("\r\n\r\n");
    const QList<QByteArray> lines = raw.left(end < 0 ? raw.size() : end).split('\n');
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const qsizetype colon = line.indexOf(':');
        if (colon > 0 && line.left(colon).trimmed().compare(name, Qt::CaseInsensitive) == 0) {
            return line.mid(colon + 1).trimmed();
        }
    }
    return {};
}

/// A local plain-http RotorLab stand-in on 127.0.0.1: answers each
/// "METHOD /path" in `routes`, 404 for anything else, and keeps every
/// request line and its Authorization header.
class GroupStub : public QObject
{
public:
    QTcpServer server;
    QHash<QByteArray, QPair<int, QByteArray>> routes;
    QList<QByteArray> lines;
    QList<QByteArray> auths;
    QSet<QByteArray>  silent;       ///< asked, never answered

    bool listen()
    {
        QObject::connect(&server, &QTcpServer::pendingConnectionAvailable, this, [this]() {
            while (server.hasPendingConnections()) {
                _watch(server.nextPendingConnection());
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }

    QString url() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }

    int count(const QByteArray &line) const
    {
        int n = 0;
        for (const QByteArray &l : lines) {
            n += (l == line) ? 1 : 0;
        }
        return n;
    }

private:
    void _watch(QTcpSocket *s)
    {
        auto buf = std::make_shared<QByteArray>();
        QObject::connect(s, &QTcpSocket::readyRead, this, [this, s, buf]() {
            *buf += s->readAll();
            const qsizetype he = buf->indexOf("\r\n\r\n");
            if (he < 0) {
                return;
            }
            const qsizetype need = he + 4 + headerValue(*buf, "content-length").toLongLong();
            if (buf->size() < need) {
                return;
            }
            const QByteArray req = buf->left(need);
            buf->clear();
            const QByteArray first = req.left(req.indexOf("\r\n"));
            const QList<QByteArray> parts = first.split(' ');
            const QByteArray line = parts.size() >= 2 ? parts.at(0) + ' ' + parts.at(1) : first;
            lines << line;
            auths << headerValue(req, "authorization");
            if (silent.contains(line)) {
                return;
            }
            const auto route = routes.constFind(line);
            const int status = route == routes.constEnd() ? 404 : route->first;
            const QByteArray body = route == routes.constEnd()
                ? QByteArray(R"({"error": "Unknown endpoint"})") : route->second;
            s->write("HTTP/1.1 " + QByteArray::number(status) + (status == 200 ? " OK" : " Error")
                     + "\r\nContent-Type: application/json\r\nContent-Length: "
                     + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
            s->flush();
            s->disconnectFromHost();
        });
    }
};

void serveGroup(GroupStub &stub, const QJsonObject &plan21, const QJsonObject &plan22, bool sortie78 = false)
{
    stub.routes.insert("GET /api/v1/missions/groups", { 200, listBody() });
    stub.routes.insert("GET /api/v1/missions/groups/4", { 200, sortie78 ? groupBodyWithSortie78() : groupBody() });
    stub.routes.insert("GET /api/v1/authorizations/3", { 200, authorizationBody() });
    stub.routes.insert("GET /api/v1/missions/21/plan", { 200, planEnvelope(21, QStringLiteral("Leg north"), plan21) });
    stub.routes.insert("GET /api/v1/missions/22/plan", { 200, planEnvelope(22, QStringLiteral("Leg south"), plan22) });
}

QVariantMap legOf(const SwarmGroupPull &pull, const QString &label)
{
    for (const QVariant &v : pull.group().value(QStringLiteral("legs")).toList()) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("label")).toString() == label) {
            return m;
        }
    }
    return {};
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

/// Every string GC itself shows for the pulled group (not the server's own
/// note, facts or words, which GC shows as sent).
QStringList ownTexts(const SwarmGroupPull &pull)
{
    QStringList out { pull.status() };
    const QVariantMap g = pull.group();
    out << g.value(QStringLiteral("info")).toString() << g.value(QStringLiteral("authorizationNote")).toString();
    out << g.value(QStringLiteral("authorization")).toStringList();
    for (const QVariant &v : g.value(QStringLiteral("legs")).toList()) {
        const QVariantMap m = v.toMap();
        for (const char *k : { "stateText", "aircraftText", "sortieText", "planStatus", "assignedTo" }) {
            out << m.value(QLatin1String(k)).toString();
        }
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------- set up

void SwarmGroupPullTest::init()
{
    UnitTest::init();
    QStandardPaths::setTestModeEnabled(true);
    QFile::remove(FlightWatcher::pendingPath());
    _savedSortieSource = FlightWatcher::currentSortieSource();
}

void SwarmGroupPullTest::cleanup()
{
    FlightWatcher::setSortieSource(_savedSortieSource);
    MultiVehicleManager::instance()->deselectAllVehicles();
    for (const SharedLinkInterfacePtr &link : _links) {
        if (link) {
            link->disconnect();
        }
    }
    _links.clear();
    QVERIFY(waitFor([] { return MultiVehicleManager::instance()->vehicles()->count() == 0; }, 10000));
    QSettings().remove(QStringLiteral("RotorLabSwarmPlanning"));
    QFile::remove(FlightWatcher::pendingPath());
    QStandardPaths::setTestModeEnabled(false);
    UnitTest::cleanup();
}

Vehicle *SwarmGroupPullTest::_vehicleFor(const SharedLinkInterfacePtr &link) const
{
    MockLink *const mock = qobject_cast<MockLink *>(link.get());
    return mock ? MultiVehicleManager::instance()->getVehicleById(mock->vehicleId()) : nullptr;
}

bool SwarmGroupPullTest::_startAircraft(int count)
{
    while (_links.size() < count) {
        MockConfiguration *const c = new MockConfiguration(QStringLiteral("G117 pull mock %1").arg(_links.size() + 1));
        SharedLinkConfigurationPtr cfg(c);
        c->setDynamic(true);
        c->setFirmwareType(MAV_AUTOPILOT_PX4);
        c->setVehicleType(MAV_TYPE_QUADROTOR);
        c->setIncrementVehicleId(true);
        if (!LinkManager::instance()->createConnectedLink(cfg) || !cfg->link()) {
            return false;
        }
        _links << LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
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
        Vehicle *const v = _vehicleFor(l);
        if (!waitFor([v] {
                return v && v->isInitialConnectComplete() && v->homePosition().isValid()
                       && v->initialPlanRequestComplete() && !v->missionManager()->inProgress()
                       && !v->geoFenceManager()->inProgress() && !v->rallyPointManager()->inProgress();
            }, 30000)) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------- pure

void SwarmGroupPullTest::_parseShapesIgnoresUnknownKeys()
{
    const QList<SwarmGroup::ListEntry> list =
        SwarmGroup::parseList(QJsonDocument::fromJson(listBody()).object());
    QCOMPARE(list.size(), 1);
    QCOMPARE(list.first().id, 4);
    QCOMPARE(list.first().name, QStringLiteral("Solar swarm"));
    QCOMPARE(list.first().slotCount, 6);

    const SwarmGroup::Group g = SwarmGroup::parseGroup(QJsonDocument::fromJson(groupBody()).object());
    QVERIFY(g.ok);
    QCOMPARE(g.id, 4);
    QCOMPARE(g.jobTitle, QStringLiteral("Solar farm survey"));
    QCOMPARE(g.authorisationId, 3);
    QVERIFY(g.authorization.present);
    QCOMPARE(g.authorization.aircraftPerPilot, 2);
    QCOMPARE(g.authorization.basis, QStringLiteral("recorded"));
    QCOMPARE(g.slotList.size(), 6);
    // Position order, though ALPHA-2 was sent first.
    QCOMPARE(g.slotList.at(0).label, QStringLiteral("ALPHA-1"));
    QCOMPARE(g.slotList.at(1).label, QStringLiteral("ALPHA-2"));
    const SwarmGroup::Slot &a1 = g.slotList.at(0);
    QCOMPARE(a1.id, 9);
    QCOMPARE(a1.legState, QStringLiteral("shared"));
    QCOMPARE(a1.missionId, 21);
    QCOMPARE(a1.planPath, QStringLiteral("/api/v1/missions/21/plan"));
    QCOMPARE(a1.assetId, 5);
    QCOMPARE(a1.aircraftName, QStringLiteral("Hawk 1"));
    QCOMPARE(a1.sortieId, 77);
    QCOMPARE(a1.sortiePilot, QStringLiteral("Lee Smith"));
    QCOMPARE(a1.flights, 1);
    const SwarmGroup::Slot &a2 = g.slotList.at(1);
    QCOMPARE(a2.sortieId, -1);          // null
    QCOMPARE(a2.assetId, -1);
    QVERIFY(a2.aircraftName.isEmpty());
    QCOMPARE(g.slotList.at(2).legState, QStringLiteral("not_shared"));
    QVERIFY(g.slotList.at(2).missionName.isEmpty());
    QCOMPARE(g.slotList.at(3).legState, QStringLiteral("missing"));
    QCOMPARE(g.pilots.size(), 1);
    QCOMPARE(g.facts.size(), 2);
    QVERIFY(g.note.startsWith(QStringLiteral("RotorLab records")));

    // No aircraft per pilot number: null reads as none, and says so.
    QJsonObject auth = QJsonDocument::fromJson(authorizationBody()).object()
                           .value(QStringLiteral("authorization")).toObject();
    auth[QStringLiteral("aircraft_per_pilot")] = QJsonValue::Null;
    const SwarmGroup::Authorization none = SwarmGroup::parseAuthorization(auth);
    QCOMPARE(none.aircraftPerPilot, -1);
    QVERIFY(SwarmGroup::authorizationLines(none).join(QLatin1Char(' ')).contains(QStringLiteral("No aircraft per pilot number")));

    // Not a group.
    QVERIFY(!SwarmGroup::parseGroup(QJsonObject()).ok);
    QVERIFY(!SwarmGroup::parseGroup(QJsonDocument::fromJson(R"({"group": {"id": "four"}})").object()).ok);
}

void SwarmGroupPullTest::_onlyTheMissionPlanRoute()
{
    QCOMPARE(SwarmGroup::planPathMissionId(QStringLiteral("/api/v1/missions/21/plan")), 21);
    QCOMPARE(SwarmGroup::planPathMissionId(QStringLiteral("https://elsewhere.example/api/v1/missions/21/plan")), 0);
    QCOMPARE(SwarmGroup::planPathMissionId(QStringLiteral("//elsewhere.example/api/v1/missions/21/plan")), 0);
    QCOMPARE(SwarmGroup::planPathMissionId(QStringLiteral("/api/v1/missions/21/../../flights")), 0);
    QCOMPARE(SwarmGroup::planPathMissionId(QStringLiteral("/api/v1/missions/21/plan?x=1")), 0);
    QCOMPARE(SwarmGroup::planPathMissionId(QStringLiteral("/api/v1/missions/0/plan")), 0);
    QCOMPARE(SwarmGroup::planPathMissionId(QStringLiteral("/api/v1/missions/99999999999/plan")), 0);
    QCOMPARE(SwarmGroup::planPathMissionId(QString()), 0);
}

void SwarmGroupPullTest::_plainWords()
{
    using SwarmGroup::Read;
    QStringList texts;
    for (Read r : { Read::List, Read::Group, Read::Authorization, Read::Plan }) {
        for (int status : { 0, 400, 401, 402, 403, 404, 500 }) {
            texts << SwarmGroup::refusalText(r, status != 0, status, QStringLiteral("server words"));
            texts << SwarmGroup::refusalText(r, status != 0, status, QString());
        }
    }
    QVERIFY(SwarmGroup::refusalText(Read::List, true, 404, QString()).contains(QStringLiteral("does not serve mission groups")));
    QVERIFY(SwarmGroup::refusalText(Read::List, true, 402, QString()).contains(QStringLiteral("Mission Planning add-on")));
    QVERIFY(SwarmGroup::refusalText(Read::Authorization, true, 402, QString()).contains(QStringLiteral("Authorizations add-on")));
    const SwarmGroup::Group g = SwarmGroup::parseGroup(QJsonDocument::fromJson(groupBody()).object());
    for (const SwarmGroup::Slot &s : g.slotList) {
        texts << SwarmGroup::legStateText(s) << SwarmGroup::plannedAircraftText(s) << SwarmGroup::sortieText(s);
    }
    texts << SwarmGroup::authorizationLines(g.authorization);
    QVERIFY(SwarmGroup::plannedAircraftText(g.slotList.at(0)).contains(QStringLiteral("Information only")));
    QCOMPARE(SwarmGroup::sortieText(g.slotList.at(0)),
             QStringLiteral("Sortie 77: 2026-12-04, 14:00-16:00, planned, pilot Lee Smith"));
    for (const QString &t : texts) {
        QVERIFY2(plainWording(t), qPrintable(t));
    }
}

void SwarmGroupPullTest::_pendingKeepsSortie()
{
    const QString path = QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                             .filePath(QStringLiteral("g117-pending-test.json"));
    FlightWatcher::Flight f;
    f.sysid = 2;
    f.takeoffAt = QDateTime(QDate(2026, 12, 4), QTime(14, 0, 0), QTimeZone::UTC);
    f.landingAt = QDateTime(QDate(2026, 12, 4), QTime(14, 12, 0), QTimeZone::UTC);
    f.sortieId = QStringLiteral("77");
    FlightWatcher::Flight plain = f;
    plain.sysid = 3;
    plain.sortieId.clear();
    QVERIFY(FlightWatcher::savePending(path, { f, plain }));
    const QList<FlightWatcher::Flight> back = FlightWatcher::loadPending(path);
    QCOMPARE(back.size(), 2);
    QCOMPARE(back.at(0).sortieId, QStringLiteral("77"));
    QVERIFY(back.at(1).sortieId.isEmpty());
    QVERIFY(FlightWatcher::savePending(path, {}));
}

// ---------------------------------------------------------------- local stub

void SwarmGroupPullTest::_pullFromStub()
{
    GroupStub stub;
    QVERIFY(stub.listen());
    const QGeoCoordinate home(47.0, 8.0, 400);
    serveGroup(stub, makePlan(home, 0), makePlan(home, 80));
    RotorLabClient client;
    client.setBaseUrl(stub.url());
    client.setToken(QStringLiteral("test-key"));

    SwarmControl sc;
    SwarmPlanning sp(&sc);
    SwarmGroupPull pull(&sp);
    pull.setClient(&client, [] { return true; });

    pull.refreshGroups();
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 10000));
    QCOMPARE(pull.groups().size(), 1);
    QCOMPARE(pull.groups().first().toMap().value(QStringLiteral("id")).toInt(), 4);

    pull.pullGroup(4);
    QVERIFY(pull.busy());
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 15000));
    QVERIFY2(pull.hasGroup(), qPrintable(pull.status()));
    const QVariantMap g = pull.group();
    QCOMPARE(g.value(QStringLiteral("name")).toString(), QStringLiteral("Solar swarm"));
    // The authorization read was used (its expiry is not in the group's own reading).
    QVERIFY(g.value(QStringLiteral("authorization")).toStringList().join(QLatin1Char(' ')).contains(QStringLiteral("expires 2028-01-01")));
    QVERIFY(g.value(QStringLiteral("authorization")).toStringList().contains(QStringLiteral("Recorded aircraft per pilot: 2")));
    QCOMPARE(g.value(QStringLiteral("pilots")).toStringList().size(), 1);
    QCOMPARE(g.value(QStringLiteral("facts")).toStringList().size(), 2);

    QVERIFY(legOf(pull, QStringLiteral("ALPHA-1")).value(QStringLiteral("ready")).toBool());
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-2")).value(QStringLiteral("ready")).toBool());
    const QVariantMap a3 = legOf(pull, QStringLiteral("ALPHA-3"));
    QVERIFY(!a3.value(QStringLiteral("ready")).toBool());
    QVERIFY(a3.value(QStringLiteral("planStatus")).toString().contains(QStringLiteral("Not shared")));
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-4")).value(QStringLiteral("planStatus")).toString().contains(QStringLiteral("deleted")));
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-5")).value(QStringLiteral("planStatus")).toString().contains(QStringLiteral("not known")));
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-6")).value(QStringLiteral("planStatus")).toString().contains(QStringLiteral("no plan route")));
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-1")).value(QStringLiteral("aircraftText")).toString().contains(QStringLiteral("Hawk 1 (N501RL)")));

    // The leg seam: ready legs only, in position order, with label and sortie.
    const QList<SwarmPlan::Leg> legs = pull.legs();
    QCOMPARE(legs.size(), 2);
    QCOMPARE(legs.at(0).slotLabel, QStringLiteral("ALPHA-1"));
    QCOMPARE(legs.at(0).sortieId, QStringLiteral("77"));
    QCOMPARE(legs.at(0).planName, QStringLiteral("ALPHA-1: Leg north"));
    QVERIFY(SwarmPlan::readPlan(legs.at(0).plan).ok);
    QCOMPARE(legs.at(0).plan.value(QStringLiteral("mission")).toObject().value(QStringLiteral("items")).toArray().size(), 4);
    QCOMPARE(legs.at(1).slotLabel, QStringLiteral("ALPHA-2"));
    QVERIFY(legs.at(1).sortieId.isEmpty());

    // Reads only, with the key, and only the routes agreed: never the
    // not_shared, missing, unknown-state or odd-path legs.
    for (const QByteArray &line : stub.lines) {
        QVERIFY2(line.startsWith("GET "), line.constData());
    }
    for (const QByteArray &a : stub.auths) {
        QCOMPARE(a, QByteArray("Bearer test-key"));
    }
    QCOMPARE(stub.count("GET /api/v1/missions/groups/4"), 1);
    QCOMPARE(stub.count("GET /api/v1/authorizations/3"), 1);
    QCOMPARE(stub.count("GET /api/v1/missions/21/plan"), 1);
    QCOMPARE(stub.count("GET /api/v1/missions/22/plan"), 1);
    QCOMPARE(stub.lines.size(), 5);

    for (const QString &t : ownTexts(pull)) {
        QVERIFY2(plainWording(t), qPrintable(t));
    }

    pull.clearGroup();
    QVERIFY(!pull.hasGroup());
    QVERIFY(pull.legs().isEmpty());
}

void SwarmGroupPullTest::_missingRouteOrAddon()
{
    GroupStub stub;
    QVERIFY(stub.listen());
    RotorLabClient client;
    client.setBaseUrl(stub.url());
    client.setToken(QStringLiteral("test-key"));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    SwarmGroupPull pull(&sp);
    pull.setClient(&client);

    // A RotorLab without the route.
    pull.refreshGroups();
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 10000));
    QVERIFY(pull.groups().isEmpty());
    QVERIFY2(pull.status().contains(QStringLiteral("does not serve mission groups")), qPrintable(pull.status()));

    // Without the Mission Planning add-on.
    stub.routes.insert("GET /api/v1/missions/groups",
                       { 402, R"({"error": "Mission Planning is an add-on.", "addon": "missions"})" });
    pull.refreshGroups();
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 10000));
    QVERIFY2(pull.status().contains(QStringLiteral("Mission Planning add-on")), qPrintable(pull.status()));

    // A group whose authorization cannot be read (no Authorizations add-on):
    // the group's own reading stays and the reason is said.
    const QGeoCoordinate home(47.0, 8.0, 400);
    serveGroup(stub, makePlan(home, 0), makePlan(home, 80));
    stub.routes.insert("GET /api/v1/authorizations/3", { 402, R"({"error": "Authorizations is an add-on."})" });
    pull.pullGroup(4);
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 15000));
    QVERIFY(pull.hasGroup());
    const QVariantMap g = pull.group();
    QVERIFY(g.value(QStringLiteral("authorizationNote")).toString().contains(QStringLiteral("Authorizations add-on")));
    QVERIFY(g.value(QStringLiteral("authorization")).toStringList().contains(QStringLiteral("Recorded aircraft per pilot: 2")));
    QCOMPARE(pull.legs().size(), 2);

    // A group gone since the list.
    stub.routes.remove("GET /api/v1/missions/groups/4");
    pull.pullGroup(4);
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 10000));
    QVERIFY(!pull.hasGroup());
    QVERIFY(pull.legs().isEmpty());
    QVERIFY2(pull.status().contains(QStringLiteral("not on RotorLab any more")), qPrintable(pull.status()));

    // A leg whose plan does not come.
    serveGroup(stub, makePlan(home, 0), makePlan(home, 80));
    stub.routes.insert("GET /api/v1/missions/22/plan", { 404, R"({"error": "Mission not found"})" });
    pull.pullGroup(4);
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 15000));
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-2")).value(QStringLiteral("planStatus")).toString().startsWith(QStringLiteral("Plan not pulled")));
    QCOMPARE(pull.legs().size(), 1);
    for (const QString &t : ownTexts(pull)) {
        QVERIFY2(plainWording(t), qPrintable(t));
    }
    for (const QByteArray &line : stub.lines) {
        QVERIFY2(line.startsWith("GET "), line.constData());
    }
}

void SwarmGroupPullTest::_notConnectedAsksNothing()
{
    GroupStub stub;
    QVERIFY(stub.listen());
    RotorLabClient client;
    client.setBaseUrl(stub.url());
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    SwarmGroupPull pull(&sp);

    pull.refreshGroups();                               // no client
    QVERIFY(pull.status().contains(QStringLiteral("Connect this station to RotorLab")));
    pull.setClient(&client, [] { return false; });     // not keyed
    pull.refreshGroups();
    pull.pullGroup(4);
    QVERIFY(!pull.busy());
    QVERIFY(pull.status().contains(QStringLiteral("Connect this station to RotorLab")));
    QTest::qWait(300);
    QVERIFY(stub.lines.isEmpty());
    QVERIFY(!pull.assignLeg(1, 9).isEmpty());
}

// ---------------------------------------------------------------- stub and MockLink

void SwarmGroupPullTest::_legAssignedByHandAndFlown()
{
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    QVERIFY(a && b && a != b);

    GroupStub stub;
    QVERIFY(stub.listen());
    serveGroup(stub, makePlan(a->homePosition(), 0), makePlan(b->homePosition(), 80));
    RotorLabClient client;
    client.setBaseUrl(stub.url());
    client.setToken(QStringLiteral("test-key"));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    SwarmGroupPull pull(&sp);
    pull.setClient(&client);
    pull.pullGroup(4);
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 15000));
    QCOMPARE(pull.legs().size(), 2);

    // No auto-assign: pulling gives no aircraft a plan, whatever was planned.
    QVERIFY(!rowOf(sp, a->id()).value(QStringLiteral("hasPlan")).toBool());
    QVERIFY(!rowOf(sp, b->id()).value(QStringLiteral("hasPlan")).toBool());
    QVERIFY(sp.legs().isEmpty());

    // By hand. A leg without a pulled plan is not assigned.
    QVERIFY(!pull.assignLeg(b->id(), 11).isEmpty());                   // ALPHA-3, not shared
    QCOMPARE(pull.assignLeg(a->id(), 9), QString());                    // ALPHA-1
    // One leg, and so one sortie, to one aircraft.
    const QString twice = pull.assignLeg(b->id(), 9);
    QVERIFY2(twice.contains(QStringLiteral("already assigned")), qPrintable(twice));
    QVERIFY(!rowOf(sp, b->id()).value(QStringLiteral("hasPlan")).toBool());
    QCOMPARE(pull.assignLeg(b->id(), 10), QString());                   // ALPHA-2

    const QVariantMap rowA = rowOf(sp, a->id());
    QCOMPARE(rowA.value(QStringLiteral("slotLabel")).toString(), QStringLiteral("ALPHA-1"));
    QCOMPARE(rowA.value(QStringLiteral("sortieId")).toString(), QStringLiteral("77"));
    QCOMPARE(rowA.value(QStringLiteral("planName")).toString(), QStringLiteral("ALPHA-1: Leg north"));
    QCOMPARE(rowA.value(QStringLiteral("source")).toString(), QStringLiteral("group"));
    QCOMPARE(legOf(pull, QStringLiteral("ALPHA-1")).value(QStringLiteral("assignedTo")).toString(), sc.vehicleName(a->id()));
    QCOMPARE(legOf(pull, QStringLiteral("ALPHA-2")).value(QStringLiteral("assignedTo")).toString(), sc.vehicleName(b->id()));
    const QList<SwarmPlan::Leg> rowLegs = sp.legs();
    QCOMPARE(rowLegs.size(), 2);
    QStringList labels { rowLegs.at(0).slotLabel, rowLegs.at(1).slotLabel };
    labels.sort();
    QCOMPARE(labels, (QStringList { QStringLiteral("ALPHA-1"), QStringLiteral("ALPHA-2") }));

    // Not uploaded yet: no sortie on board.
    QVERIFY(sp.sortieOnAircraft(a->id()).isEmpty());

    QCOMPARE(sp.upload(a->id()), QString());
    QCOMPARE(sp.upload(b->id()), QString());
    QVERIFY(waitFor([&sp, a, b] {
        return rowOf(sp, a->id()).value(QStringLiteral("uploadState")).toInt() == int(SwarmPlan::Upload::Uploaded)
               && rowOf(sp, b->id()).value(QStringLiteral("uploadState")).toInt() == int(SwarmPlan::Upload::Uploaded);
    }, 30000));
    QCOMPARE(sp.sortieOnAircraft(a->id()), QStringLiteral("77"));
    QVERIFY(sp.sortieOnAircraft(b->id()).isEmpty());                   // ALPHA-2 has no sortie

    // A new assignment that is not the leg leaves the leg on board until a
    // new upload replaces it.
    QCOMPARE(sp.assignPlan(a->id(), makePlan(a->homePosition(), 40), QStringLiteral("Own plan"), QStringLiteral("file")), QString());
    QCOMPARE(sp.sortieOnAircraft(a->id()), QStringLiteral("77"));
    QVERIFY(rowOf(sp, a->id()).value(QStringLiteral("slotLabel")).toString().isEmpty());
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-1")).value(QStringLiteral("assignedTo")).toString().isEmpty());
    // Aircraft A still carries ALPHA-1 and its sortie, so no other row takes it.
    const QString carried = pull.assignLeg(b->id(), 9);
    QVERIFY2(carried.contains(QStringLiteral("still holds the upload")), qPrintable(carried));
    QCOMPARE(rowOf(sp, b->id()).value(QStringLiteral("slotLabel")).toString(), QStringLiteral("ALPHA-2"));
    // The row holds a leg only with the same sortie.
    QVERIFY(sp.rowHoldsPlan(b->id(), sp._assignments.value(b->id()).plan, QString()));
    QVERIFY(!sp.rowHoldsPlan(b->id(), sp._assignments.value(b->id()).plan, QStringLiteral("78")));

    // The flight: the sortie is read on the arming edge and filed.
    FlightWatcher::setSortieSource([&sp](int sysid) { return sp.sortieOnAircraft(sysid); });
    FlightWatcher w;
    QList<FlightWatcher::Flight> complete;
    connect(&w, &FlightWatcher::flightComplete, this, [&complete](const FlightWatcher::Flight &f) { complete << f; });
    w._setArmed(a->id(), true, QGeoCoordinate());
    w._setArmed(b->id(), true, QGeoCoordinate());
    QCOMPARE(w._live.value(a->id()).sortieId, QStringLiteral("77"));
    QVERIFY(w._live.value(b->id()).sortieId.isEmpty());
    w._live[a->id()].takeoffAt = QDateTime::currentDateTimeUtc().addSecs(-600);
    w._live[b->id()].takeoffAt = QDateTime::currentDateTimeUtc().addSecs(-600);
    w._setArmed(a->id(), false, QGeoCoordinate(47.0, 8.0));
    w._setArmed(b->id(), false, QGeoCoordinate(47.0, 8.0));
    // Saved at disarm with its sortie, in case GC closes in the window.
    bool pendingHasSortie = false;
    for (const FlightWatcher::Flight &f : FlightWatcher::loadPending(FlightWatcher::pendingPath())) {
        pendingHasSortie = pendingHasSortie || (f.sysid == a->id() && f.sortieId == QStringLiteral("77"));
    }
    QVERIFY(pendingHasSortie);
    w._settle();
    QCOMPARE(complete.size(), 2);
    const FlightWatcher::Flight flownA = complete.at(0).sysid == a->id() ? complete.at(0) : complete.at(1);
    const FlightWatcher::Flight flownB = complete.at(0).sysid == a->id() ? complete.at(1) : complete.at(0);
    QCOMPARE(flownA.sortieId, QStringLiteral("77"));
    QVERIFY(flownB.sortieId.isEmpty());

    // The flight body carries it as a number; a flight without one carries none.
    RotorLabConnector *const connector = RotorLabConnector::instance();
    const QJsonObject bodyA = connector->_flightBody(flownA, QStringLiteral("test-ref-a"));
    QCOMPARE(bodyA.value(QStringLiteral("sortie_id")).toInt(), 77);
    QVERIFY(bodyA.value(QStringLiteral("sortie_id")).isDouble());
    const QJsonObject bodyB = connector->_flightBody(flownB, QStringLiteral("test-ref-b"));
    QVERIFY(!bodyB.contains(QStringLiteral("sortie_id")));
    // A retry keeps the sortie it was filed with.
    QCOMPARE(connector->_retryFlightBody(bodyA, a->id()).value(QStringLiteral("sortie_id")).toInt(), 77);

    // A held aircraft no longer reports the sortie.
    sp._assignments[a->id()].mark = QStringLiteral("test hold");
    QVERIFY(sp.sortieOnAircraft(a->id()).isEmpty());
    QFile::remove(FlightWatcher::pendingPath());
}

// ---------------------------------------------------------------- review round 1

void SwarmGroupPullTest::_malformedGroupRefused()
{
    const QJsonObject good = QJsonDocument::fromJson(groupBody()).object();
    const auto withSlots = [&good](const QJsonArray &slotArray) {
        QJsonObject body = good;
        QJsonObject g = body.value(QStringLiteral("group")).toObject();
        g[QStringLiteral("slots")] = slotArray;
        body[QStringLiteral("group")] = g;
        return body;
    };
    const QJsonArray sent = good.value(QStringLiteral("group")).toObject().value(QStringLiteral("slots")).toArray();
    const auto slotAt = [&sent](int i) { return sent.at(i).toObject(); };

    // More than 16 legs: refused whole, never cut.
    QJsonArray many;
    for (int i = 1; i <= 17; ++i) {
        QJsonObject s = slotAt(3);
        s[QStringLiteral("id")] = 100 + i;
        s[QStringLiteral("label")] = QStringLiteral("L-%1").arg(i);
        many << s;
    }
    SwarmGroup::Group g = SwarmGroup::parseGroup(withSlots(many));
    QVERIFY(!g.ok);
    QVERIFY(g.slotList.isEmpty());
    QVERIFY2(g.error.contains(QStringLiteral("more than 16 legs")), qPrintable(g.error));
    many.removeLast();
    QVERIFY(SwarmGroup::parseGroup(withSlots(many)).ok);                 // 16 is read

    // The same label twice (any case), the same id twice, one sortie on two legs.
    QJsonObject dupLabel = slotAt(2);
    dupLabel[QStringLiteral("id")] = 50;
    dupLabel[QStringLiteral("label")] = QStringLiteral("alpha-1");
    QVERIFY(!SwarmGroup::parseGroup(withSlots({ slotAt(1), dupLabel })).ok);
    QJsonObject dupId = slotAt(2);
    dupId[QStringLiteral("id")] = 9;
    QVERIFY(!SwarmGroup::parseGroup(withSlots({ slotAt(1), dupId })).ok);
    QJsonObject dupSortie = slotAt(0);
    dupSortie[QStringLiteral("sortie_id")] = 77;
    QVERIFY(!SwarmGroup::parseGroup(withSlots({ slotAt(1), dupSortie })).ok);
    QJsonObject noLabel = slotAt(2);
    noLabel.remove(QStringLiteral("label"));
    QVERIFY(!SwarmGroup::parseGroup(withSlots({ slotAt(1), noLabel })).ok);

    // Long text is cut, not trusted.
    QJsonObject body = good;
    QJsonObject gg = body.value(QStringLiteral("group")).toObject();
    gg[QStringLiteral("name")] = QString(5000, QLatin1Char('n'));
    gg[QStringLiteral("facts")] = QJsonArray { QString(5000, QLatin1Char('f')) };
    QJsonArray longLabel { slotAt(1) };
    QJsonObject l = longLabel.at(0).toObject();
    l[QStringLiteral("label")] = QString(500, QLatin1Char('x'));
    longLabel[0] = l;
    gg[QStringLiteral("slots")] = longLabel;
    body[QStringLiteral("group")] = gg;
    g = SwarmGroup::parseGroup(body);
    QVERIFY(g.ok);
    QCOMPARE(int(g.name.size()), 120);
    QCOMPARE(int(g.facts.first().size()), 1000);
    QCOMPARE(int(g.slotList.first().label.size()), 40);
}

void SwarmGroupPullTest::_rearmWithAnotherSortieIsANewFlight()
{
    QHash<int, QString> onBoard;
    FlightWatcher::setSortieSource([&onBoard](int sysid) { return onBoard.value(sysid); });
    FlightWatcher w;
    QList<FlightWatcher::Flight> complete;
    connect(&w, &FlightWatcher::flightComplete, this, [&complete](const FlightWatcher::Flight &f) { complete << f; });
    const auto backdate = [&w](int sysid) {
        w._live[sysid].takeoffAt = QDateTime::currentDateTimeUtc().addSecs(-600);
    };

    // A (201) flies sortie 77 while B (202) flies with none.
    onBoard.insert(201, QStringLiteral("77"));
    w._setArmed(201, true, QGeoCoordinate());
    w._setArmed(202, true, QGeoCoordinate());
    backdate(201);
    backdate(202);
    w._setArmed(201, false, QGeoCoordinate(47.0, 8.0));
    QVERIFY(complete.isEmpty());                    // B holds the window open
    // A gets the next leg (sortie 78) and arms again while B is still armed.
    onBoard.insert(201, QStringLiteral("78"));
    w._setArmed(201, true, QGeoCoordinate());
    QCOMPARE(complete.size(), 1);                   // the sortie 77 flight ended at its landing
    QCOMPARE(complete.at(0).sysid, 201);
    QCOMPARE(complete.at(0).sortieId, QStringLiteral("77"));
    QVERIFY(complete.at(0).landingAt.isValid());
    QCOMPARE(w._live.value(201).sortieId, QStringLiteral("78"));
    for (const FlightWatcher::Flight &f : FlightWatcher::loadPending(FlightWatcher::pendingPath())) {
        QVERIFY(f.sortieId != QStringLiteral("77"));    // not filed again after a restart
    }
    backdate(201);
    w._setArmed(201, false, QGeoCoordinate(47.0, 8.0));
    w._setArmed(202, false, QGeoCoordinate(47.0, 8.0));
    w._settle();
    QCOMPARE(complete.size(), 3);
    QStringList sorties;
    for (const FlightWatcher::Flight &f : complete) {
        sorties << QStringLiteral("%1:%2").arg(f.sysid).arg(f.sortieId);
    }
    sorties.sort();
    QCOMPARE(sorties, (QStringList { QStringLiteral("201:77"), QStringLiteral("201:78"), QStringLiteral("202:") }));

    // The same sortie, or none, re-armed inside the window: one flight, as before.
    complete.clear();
    onBoard.insert(203, QStringLiteral("90"));
    w._setArmed(203, true, QGeoCoordinate());
    backdate(203);
    w._setArmed(203, false, QGeoCoordinate(47.0, 8.0));
    w._setArmed(203, true, QGeoCoordinate());
    w._setArmed(204, true, QGeoCoordinate());
    backdate(204);
    w._setArmed(204, false, QGeoCoordinate(47.0, 8.0));
    w._setArmed(204, true, QGeoCoordinate());
    QVERIFY(complete.isEmpty());
    w._setArmed(203, false, QGeoCoordinate(47.0, 8.0));
    w._setArmed(204, false, QGeoCoordinate(47.0, 8.0));
    w._settle();
    QCOMPARE(complete.size(), 2);
    QFile::remove(FlightWatcher::pendingPath());
}

void SwarmGroupPullTest::_readsGivenUpAndClearedOnConnectionChange()
{
    GroupStub stub;
    QVERIFY(stub.listen());
    const QGeoCoordinate home(47.0, 8.0, 400);
    serveGroup(stub, makePlan(home, 0), makePlan(home, 80));
    RotorLabClient client;
    client.setBaseUrl(stub.url());
    client.setToken(QStringLiteral("test-key"));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    SwarmGroupPull pull(&sp);
    bool ready = true;
    QString identity = QStringLiteral("stub|1");
    pull.setClient(&client, [&ready] { return ready; }, [&identity] { return identity; });

    // A leg plan that never answers: the pull is given up, not busy for ever.
    stub.silent.insert("GET /api/v1/missions/22/plan");
    pull.pullGroup(4);
    QVERIFY(waitFor([&pull] {
        return pull.hasGroup() && legOf(pull, QStringLiteral("ALPHA-1")).value(QStringLiteral("ready")).toBool();
    }, 15000));
    QVERIFY(pull.busy());
    QVERIFY(pull._watchdog.isActive());
    pull._giveUp();                                  // as the 45 s watchdog does
    QVERIFY(!pull.busy());
    QVERIFY(pull.status().contains(QStringLiteral("did not answer")));
    QVERIFY(legOf(pull, QStringLiteral("ALPHA-2")).value(QStringLiteral("planStatus")).toString().contains(QStringLiteral("did not answer")));
    QCOMPARE(pull.legs().size(), 1);                 // what came stays

    // The same server and key: nothing changes.
    pull.stationChanged();
    QVERIFY(pull.hasGroup());

    // Another key: cleared, and later answers are dropped.
    identity = QStringLiteral("stub|2");
    pull.stationChanged();
    QVERIFY(!pull.hasGroup());
    QVERIFY(pull.legs().isEmpty());
    QVERIFY(!pull.busy());
    QVERIFY(pull.status().contains(QStringLiteral("connection changed")));

    // Disconnected while a read is on its way: cleared and not busy.
    stub.silent.clear();
    stub.silent.insert("GET /api/v1/missions/groups");
    pull.refreshGroups();
    QVERIFY(pull.busy());
    ready = false;
    pull.stationChanged();
    QVERIFY(!pull.busy());
    QVERIFY(pull.groups().isEmpty());
    for (const QString &t : ownTexts(pull)) {
        QVERIFY2(plainWording(t), qPrintable(t));
    }
}

void SwarmGroupPullTest::_rearmAfterNewLegWhileOtherArmed()
{
    QVERIFY(_startAircraft(2));
    Vehicle *const a = _vehicleFor(_links.at(0));
    Vehicle *const b = _vehicleFor(_links.at(1));
    QVERIFY(a && b && a != b);

    GroupStub stub;
    QVERIFY(stub.listen());
    serveGroup(stub, makePlan(a->homePosition(), 0), makePlan(a->homePosition(), 80), /*sortie78*/ true);
    RotorLabClient client;
    client.setBaseUrl(stub.url());
    client.setToken(QStringLiteral("test-key"));
    SwarmControl sc;
    SwarmPlanning sp(&sc);
    SwarmGroupPull pull(&sp);
    pull.setClient(&client);
    pull.pullGroup(4);
    QVERIFY(waitFor([&pull] { return !pull.busy(); }, 15000));
    QCOMPARE(pull.legs().size(), 2);

    const auto uploaded = [&sp](Vehicle *v) {
        return waitFor([&sp, v] {
            return rowOf(sp, v->id()).value(QStringLiteral("uploadState")).toInt() == int(SwarmPlan::Upload::Uploaded)
                   && rowOf(sp, v->id()).value(QStringLiteral("attemptState")).toInt() == int(SwarmPlan::Upload::Uploaded);
        }, 30000);
    };

    // A flies ALPHA-1 (sortie 77); B flies a plan of its own.
    QCOMPARE(pull.assignLeg(a->id(), 9), QString());
    QCOMPARE(sp.assignPlan(b->id(), makePlan(b->homePosition(), 160), QStringLiteral("B own"), QStringLiteral("file")), QString());
    QCOMPARE(sp.upload(a->id()), QString());
    QCOMPARE(sp.upload(b->id()), QString());
    QVERIFY(uploaded(a));
    QVERIFY(uploaded(b));
    QCOMPARE(sp.sortieOnAircraft(a->id()), QStringLiteral("77"));

    FlightWatcher::setSortieSource([&sp](int sysid) { return sp.sortieOnAircraft(sysid); });
    FlightWatcher w;
    QList<FlightWatcher::Flight> complete;
    connect(&w, &FlightWatcher::flightComplete, this, [&complete](const FlightWatcher::Flight &f) { complete << f; });
    w._setArmed(a->id(), true, QGeoCoordinate());
    w._setArmed(b->id(), true, QGeoCoordinate());
    w._live[a->id()].takeoffAt = QDateTime::currentDateTimeUtc().addSecs(-600);
    w._setArmed(a->id(), false, QGeoCoordinate(47.0, 8.0));

    // A lands; the crew uploads ALPHA-2 (sortie 78) to it while B is still armed.
    QCOMPARE(pull.assignLeg(a->id(), 10), QString());
    QCOMPARE(sp.upload(a->id()), QString());
    QVERIFY(waitFor([&sp, a] { return sp.sortieOnAircraft(a->id()) == QStringLiteral("78"); }, 30000));
    QVERIFY(uploaded(a));
    w._setArmed(a->id(), true, QGeoCoordinate());
    QCOMPARE(complete.size(), 1);
    QCOMPARE(complete.at(0).sysid, a->id());
    QCOMPARE(complete.at(0).sortieId, QStringLiteral("77"));
    QCOMPARE(w._live.value(a->id()).sortieId, QStringLiteral("78"));

    w._live[a->id()].takeoffAt = QDateTime::currentDateTimeUtc().addSecs(-300);
    w._live[b->id()].takeoffAt = QDateTime::currentDateTimeUtc().addSecs(-900);
    w._setArmed(a->id(), false, QGeoCoordinate(47.0, 8.0));
    w._setArmed(b->id(), false, QGeoCoordinate(47.0, 8.0));
    w._settle();
    QCOMPARE(complete.size(), 3);
    int seventyEight = 0;
    int seventySeven = 0;
    for (const FlightWatcher::Flight &f : complete) {
        if (f.sysid == a->id()) {
            seventySeven += f.sortieId == QStringLiteral("77") ? 1 : 0;
            seventyEight += f.sortieId == QStringLiteral("78") ? 1 : 0;
        } else {
            QVERIFY(f.sortieId.isEmpty());
        }
    }
    QCOMPARE(seventySeven, 1);
    QCOMPARE(seventyEight, 1);
    QFile::remove(FlightWatcher::pendingPath());
}
