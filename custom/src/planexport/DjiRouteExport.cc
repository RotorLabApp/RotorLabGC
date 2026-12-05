/****************************************************************************
 *
 * RotorLab GC, G119: DJI WPML, KML route and Litchi CSV from the Plan view,
 * ported from RotorLab's planner export (RotorLab 3.32.0, decision
 * 855). DjiRouteExport.h says what each format is and what passing the
 * shared test set means. The port keeps the planner export's order of work and
 * its number formatting (JavaScript's String(number), toFixed and
 * Math.round) so every byte written is the same; the words of each refusal's
 * `why`, the errors and the notes are GC's own.
 *
 * Sources the formats follow (as the planner export names them): DJI Cloud API
 * documentation, "DJI WPML" (Template.kml, Waylines.wpml, Common Elements),
 * namespace http://www.dji.com/wpmz/1.0.2; OGC KML 2.2 (OGC 07-147r2); the
 * Litchi Mission Hub CSV layout as recorded in litchi_wp (MIT License; no
 * code copied) and Litchi's help.
 *
 ****************************************************************************/

#include "DjiRouteExport.h"

#include <QtCore/QDateTime>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonValue>
#include <QtCore/QMap>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QTimeZone>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>

namespace DjiRouteExport {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// ---- MAVLink commands the .plan holds (MAVLink common message set) -------
enum Cmd {
    WAYPOINT = 16, LOITER_UNLIM = 17, LOITER_TURNS = 18, LOITER_TIME = 19, RTL = 20, LAND = 21,
    TAKEOFF = 22, LOITER_TO_ALT = 31, SPLINE = 82, VTOL_TAKEOFF = 84, VTOL_LAND = 85, DELAY = 93,
    COND_DELAY = 112, COND_DISTANCE = 113, COND_YAW = 115, JUMP = 177, SPEED = 178,
    LAND_START = 189, ROI_LOCATION = 195, ROI_NONE = 197, ROI = 201, DIGICAM = 203, MOUNT = 205,
    TRIG_DIST = 206, TRIG_INTERVAL = 214, CAMERA_MODE = 530, GIMBAL_PITCHYAW = 1000,
    IMAGE_START = 2000, IMAGE_STOP = 2001, VIDEO_START = 2500, VIDEO_STOP = 2501, VTOL_TRANSITION = 3000,
};

// The `what` of a refusal for each command: these words are compared with
// RotorLab's (the shared set), so they stay exactly as the planner export has them.
const QHash<int, QString>& cmdWords()
{
    static const QHash<int, QString> w = {
        {16, QStringLiteral("Waypoint")}, {17, QStringLiteral("Hold here with no end")},
        {18, QStringLiteral("Circle a point (loiter turns)")}, {19, QStringLiteral("Hold for a time")},
        {20, QStringLiteral("Return to launch")}, {21, QStringLiteral("Land")}, {22, QStringLiteral("Takeoff")},
        {31, QStringLiteral("Climb or descend while circling (loiter to altitude)")},
        {82, QStringLiteral("Spline waypoint")}, {84, QStringLiteral("VTOL takeoff")}, {85, QStringLiteral("VTOL land")},
        {93, QStringLiteral("Delay")}, {112, QStringLiteral("Delay the next action")},
        {113, QStringLiteral("Wait for a distance")}, {115, QStringLiteral("Turn to a heading")},
        {177, QStringLiteral("Jump")}, {178, QStringLiteral("Change speed")}, {181, QStringLiteral("Set relay")},
        {183, QStringLiteral("Set servo")}, {189, QStringLiteral("Landing sequence start")},
        {195, QStringLiteral("Region of interest")}, {197, QStringLiteral("Region of interest off")},
        {201, QStringLiteral("Region of interest")}, {203, QStringLiteral("Camera control")},
        {205, QStringLiteral("Gimbal control")}, {206, QStringLiteral("Camera trigger by distance")},
        {214, QStringLiteral("Camera trigger by time")}, {530, QStringLiteral("Set camera mode")},
        {1000, QStringLiteral("Gimbal pitch and yaw")}, {2000, QStringLiteral("Start image capture")},
        {2001, QStringLiteral("Stop image capture")}, {2500, QStringLiteral("Start video")},
        {2501, QStringLiteral("Stop video")}, {3000, QStringLiteral("VTOL transition")},
    };
    return w;
}

constexpr int FRAME_AMSL = 0, FRAME_REL = 3, FRAME_TERRAIN = 10, FRAME_REL_INT = 6, FRAME_AMSL_INT = 5,
    FRAME_TERRAIN_INT = 11;

// MAV_TYPE values that are multirotors (MAVLink common, MAV_TYPE).
bool isMultirotor(double vt)
{
    return vt == 2 || vt == 3 || vt == 13 || vt == 14 || vt == 15;
}

QString patternWords(const QString& k)
{
    if (k == QLatin1String("survey")) return QStringLiteral("Survey");
    if (k == QLatin1String("CorridorScan")) return QStringLiteral("Corridor scan");
    if (k == QLatin1String("StructureScan")) return QStringLiteral("Structure scan");
    if (k == QLatin1String("fwLandingPattern")) return QStringLiteral("Fixed-wing landing pattern");
    if (k == QLatin1String("vtolLandingPattern")) return QStringLiteral("VTOL landing pattern");
    return QString();
}

// ---- JavaScript values and numbers ----------------------------------------

bool fin(double v) { return std::isfinite(v); }

/// JavaScript Number(v) for a JSON value (the planner export's num(): null,
/// undefined and '' are NaN).
double num(const QJsonValue& v)
{
    switch (v.type()) {
    case QJsonValue::Double:
        return v.toDouble();
    case QJsonValue::Bool:
        return v.toBool() ? 1 : 0;
    case QJsonValue::String: {
        const QString s = v.toString();
        if (s.isEmpty()) return kNaN;
        const QString t = s.trimmed();
        if (t.isEmpty()) return 0;
        bool ok = false;
        const double d = t.toDouble(&ok);
        return ok ? d : kNaN;
    }
    default:
        return kNaN;
    }
}

/// JavaScript truthiness of a JSON value.
bool truthy(const QJsonValue& v)
{
    switch (v.type()) {
    case QJsonValue::Bool:      return v.toBool();
    case QJsonValue::Double:    { const double d = v.toDouble(); return d != 0 && !std::isnan(d); }
    case QJsonValue::String:    return !v.toString().isEmpty();
    case QJsonValue::Array:
    case QJsonValue::Object:    return true;
    default:                    return false;
    }
}

/// JavaScript String(v) of a JSON value (only used in words).
QString jsStr(const QJsonValue& v)
{
    switch (v.type()) {
    case QJsonValue::Double:    return jsNumber(v.toDouble());
    case QJsonValue::String:    return v.toString();
    case QJsonValue::Bool:      return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    case QJsonValue::Null:      return QStringLiteral("null");
    case QJsonValue::Object:    return QStringLiteral("[object Object]");
    case QJsonValue::Array: {
        QStringList parts;
        for (const QJsonValue& e : v.toArray()) {
            parts << ((e.isNull() || e.isUndefined()) ? QString() : jsStr(e));
        }
        return parts.join(QLatin1Char(','));
    }
    default:                    return QStringLiteral("undefined");
    }
}

/// A JSON value as an object, as the planner export reads `it.x` on it.
QJsonObject asObject(const QJsonValue& v)
{
    return v.isObject() ? v.toObject() : QJsonObject();
}

/// A JSON value that is an object in JavaScript's sense (typeof 'object',
/// not null): objects and arrays.
bool isJsObject(const QJsonValue& v)
{
    return v.isObject() || v.isArray();
}

double roundTo(double v, int d)
{
    static const double k[] = {1, 10, 100, 1000, 10000};
    return jsRound(v * k[d]) / k[d];
}

QString fmt(double v, int d) { return jsNumber(roundTo(v, d)); }

double wrap180(double a)
{
    double x = std::fmod(std::fmod(a, 360) + 360, 360);
    if (x > 180) x -= 360;
    return x;
}

double wrap360(double a) { return std::fmod(std::fmod(a, 360) + 360, 360); }

constexpr double kPi = 3.14159265358979323846;

struct LatLon { double lat; double lon; };

double bearing(LatLon a, LatLon b)
{
    const double r = kPi / 180, p1 = a.lat * r, p2 = b.lat * r, dl = (b.lon - a.lon) * r;
    const double y = std::sin(dl) * std::cos(p2);
    const double x = std::cos(p1) * std::sin(p2) - std::sin(p1) * std::cos(p2) * std::cos(dl);
    return wrap360(std::atan2(y, x) / r);
}

double metersApart(LatLon a, LatLon b)
{
    const double r = kPi / 180, R = 6371008.8;
    const double dp = (b.lat - a.lat) * r, dl = (b.lon - a.lon) * r;
    const double h = std::pow(std::sin(dp / 2), 2) + std::cos(a.lat * r) * std::cos(b.lat * r) * std::pow(std::sin(dl / 2), 2);
    return 2 * R * std::asin(std::min(1.0, std::sqrt(h)));
}

// ---- refusals: one line per kind, with where each sits --------------------

class Refusals
{
public:
    void add(const QString& what, const QString& why, const QString& where = QString())
    {
        const QString k = what + QChar(0) + why;
        auto it = _index.constFind(k);
        int i;
        if (it == _index.constEnd()) {
            i = _list.size();
            _list.append(Refusal{what, why, {}});
            _index.insert(k, i);
        } else {
            i = it.value();
        }
        if (!where.isEmpty() && !_list[i].where.contains(where)) {
            _list[i].where.append(where);
        }
    }
    QList<Refusal> list() const { return _list; }

private:
    QList<Refusal>      _list;
    QHash<QString, int> _index;
};

/// A file refused whole: GC's words and what was refused by then.
struct Fail {
    QString         message;
    QList<Refusal>  refused;
};

// ---- the plan model: the .plan read once, in flying order -----------------

struct Action {
    QString kind;               // photo, video_start, video_stop, hover, yaw, gimbal
    double  s = kNaN;           // hover seconds
    double  deg = kNaN;         // yaw heading
    double  dir = 0;            // yaw direction (.plan param 3)
    double  pitch = kNaN;       // gimbal pitch
    std::optional<double> course;
    QString where;
};

struct Poi {
    double  lat = 0;
    double  lon = 0;
    QString ref;
    double  alt = 0;
    QString where;
    bool    zeroSaid = false;
};

struct Point {
    double  lat = 0;
    double  lon = 0;
    QString ref;                // home, amsl, terrain
    double  alt = 0;
    bool    spline = false;
    std::optional<double> speedOut;
    QList<Action> actions;
    std::shared_ptr<Poi> poi;
    QString where;
    bool    holdYaw = false;
    // kmz only
    double  h = 0;
    int     src = 0;
};

struct Interval {
    QString kind;               // dist, time
    double  value = 0;
    int     from = 0;
    int     to = 0;
};

struct Takeoff {
    double  alt = kNaN;         // NaN: not a height above home
    QString where;
};

struct Home {
    double  lat = 0;
    double  lon = 0;
    double  alt = kNaN;         // NaN: none in the plan
};

struct PlanModel {
    QList<Point>            points;
    QList<Interval>         intervals;
    std::optional<Takeoff>  takeoff;
    QString                 finish = QStringLiteral("none");
    std::optional<Home>     home;
    bool                    homeKnown = false;
    std::optional<double>   speed;
    double                  vehicleType = 2;
    bool                    multirotor = true;
    Refusals                refused;
};

int seqSpan(const QJsonValue& v)
{
    if (isJsObject(v)) {
        const QJsonObject it = asObject(v);
        const QJsonValue t = it.value(QStringLiteral("TransectStyleComplexItem"));
        if (truthy(t) && asObject(t).value(QStringLiteral("Items")).isArray()) {
            return asObject(t).value(QStringLiteral("Items")).toArray().size();
        }
    }
    if (!truthy(v) || !isJsObject(v)) return 1;
    const QJsonObject it = asObject(v);
    const QJsonValue type = it.value(QStringLiteral("type"));
    const QString typeStr = truthy(type) ? jsStr(type) : QStringLiteral("SimpleItem");
    if (typeStr == QLatin1String("SimpleItem")) return 1;
    const QJsonValue kv = it.value(QStringLiteral("complexItemType"));
    const QString k = kv.isString() ? kv.toString() : QString();
    if (k == QLatin1String("survey") || k == QLatin1String("CorridorScan")) return 0;
    if (k == QLatin1String("StructureScan")) {
        const int n = it.value(QStringLiteral("polygon")).isArray() ? it.value(QStringLiteral("polygon")).toArray().size() : 0;
        double layers = num(it.value(QStringLiteral("Layers")));
        if (it.value(QStringLiteral("Layers")).isNull()) layers = 0;        // +null is 0
        if (std::isnan(layers) || layers == 0) layers = 1;
        return static_cast<int>((n + 3) * std::max(1.0, layers) + 4);
    }
    if (k == QLatin1String("fwLandingPattern") || k == QLatin1String("vtolLandingPattern")) {
        return 3 + 2 * (truthy(it.value(QStringLiteral("stopTakingPhotos"))) ? 1 : 0)
                 + (truthy(it.value(QStringLiteral("stopVideoPhotos"))) ? 1 : 0);
    }
    return 0;
}

struct Flat {
    QJsonValue  it;
    QString     where;
};

QList<Flat> flatten(const QJsonArray& items, Refusals& refused)
{
    QList<Flat> out;
    const QList<int> nos = itemNumbers(items);
    for (int i = 0; i < items.size(); i++) {
        const QJsonValue v = items.at(i);
        const QString at = QStringLiteral("item %1").arg(nos[i]);
        if (!truthy(v) || !isJsObject(v)) continue;
        const QJsonObject it = asObject(v);
        if (it.value(QStringLiteral("type")) == QJsonValue(QStringLiteral("ComplexItem"))) {
            const QJsonValue ktv = it.value(QStringLiteral("complexItemType"));
            const QString kt = jsStr(ktv);
            QString kind = ktv.isString() ? patternWords(kt) : QString();
            if (kind.isEmpty()) kind = QStringLiteral("Pattern (%1)").arg(kt);
            const QJsonValue t = it.value(QStringLiteral("TransectStyleComplexItem"));
            const QJsonValue steps = asObject(t).value(QStringLiteral("Items"));
            if (truthy(t) && steps.isArray() && !steps.toArray().isEmpty()) {
                const QJsonArray s = steps.toArray();
                for (int k = 0; k < s.size(); k++) {
                    out.append(Flat{s.at(k), QStringLiteral("%1 at %2, step %3").arg(kind, at).arg(k + 1)});
                }
            } else if (ktv.isString() && (kt == QLatin1String("StructureScan") || kt == QLatin1String("survey")
                                          || kt == QLatin1String("CorridorScan"))) {
                refused.add(kind, QStringLiteral("the plan holds this pattern's settings, not the points it flies, and this format "
                    "needs those points. GC saves a survey or corridor scan with its points, but never a structure scan."), at);
            } else if (kt.endsWith(QLatin1String("LandingPattern"))) {
                refused.add(kind, QStringLiteral("this format has no landing approach for a fixed-wing or VTOL aircraft."), at);
            } else {
                refused.add(kind, QStringLiteral("GC does not know this kind of pattern, so it cannot tell which points it flies."), at);
            }
            continue;
        }
        out.append(Flat{v, at});
    }
    return out;
}

/// A command number as an int, or -1 when it is not a whole number in range.
int cmdInt(double c)
{
    return (fin(c) && c == std::floor(c) && c >= 0 && c <= 100000) ? static_cast<int>(c) : -1;
}

bool isNav(double c)
{
    static const QSet<int> nav = {WAYPOINT, SPLINE, LOITER_UNLIM, LOITER_TURNS, LOITER_TIME, RTL,
                                  LAND, TAKEOFF, LOITER_TO_ALT, VTOL_TAKEOFF, VTOL_LAND, DELAY};
    return nav.contains(cmdInt(c));
}

struct Height {
    QString ref;
    double  alt;
};

/// A height in its frame: above home, above sea level, or above the ground.
std::optional<Height> heightOf(double frame, double z)
{
    if (frame == FRAME_REL || frame == FRAME_REL_INT) return Height{QStringLiteral("home"), z};
    if (frame == FRAME_AMSL || frame == FRAME_AMSL_INT) return Height{QStringLiteral("amsl"), z};
    if (frame == FRAME_TERRAIN || frame == FRAME_TERRAIN_INT) return Height{QStringLiteral("terrain"), z};
    return std::nullopt;
}

QString wordsFor(double c, const QJsonValue& rawCommand)
{
    if (cmdWords().contains(cmdInt(c))) {
        return cmdWords().value(cmdInt(c));
    }
    return QStringLiteral("MAVLink command ") + jsStr(rawCommand);
}

QString actionWords(const Action& a)
{
    if (a.kind == QLatin1String("photo")) return QStringLiteral("Photo");
    if (a.kind == QLatin1String("video_start")) return QStringLiteral("Start video");
    if (a.kind == QLatin1String("video_stop")) return QStringLiteral("Stop video");
    if (a.kind == QLatin1String("yaw")) return QStringLiteral("Turn to a heading");
    if (a.kind == QLatin1String("gimbal")) return QStringLiteral("Gimbal pitch");
    if (a.kind == QLatin1String("hover")) return QStringLiteral("Hold");
    return a.kind;
}

PlanModel readPlan(const QJsonObject& plan, const Options& opt)
{
    PlanModel model;
    Refusals& refused = model.refused;
    const QJsonValue mv = plan.value(QStringLiteral("mission"));
    if (!truthy(mv) || !asObject(mv).value(QStringLiteral("items")).isArray()) {
        throw Fail{QStringLiteral("The plan has no mission items to export."), {}};
    }
    const QJsonObject m = asObject(mv);
    const QJsonValue hpv = m.value(QStringLiteral("plannedHomePosition"));
    if (hpv.isArray()) {
        const QJsonArray hp = hpv.toArray();
        const double lat = num(hp.at(0)), lon = num(hp.at(1)), alt = num(hp.at(2));
        if (fin(lat) && fin(lon)) {
            model.home = Home{lat, lon, fin(alt) ? alt : kNaN};
        }
    }
    model.homeKnown = model.home && fin(model.home->alt) && opt.launchKnown;
    const double vtv = num(m.value(QStringLiteral("vehicleType")));
    model.vehicleType = fin(vtv) ? vtv : 2;
    model.multirotor = isMultirotor(model.vehicleType);
    const double hover = num(m.value(QStringLiteral("hoverSpeed"))), cruise = num(m.value(QStringLiteral("cruiseSpeed")));
    if (model.multirotor) {
        if (hover > 0) model.speed = hover;
        else if (cruise > 0) model.speed = cruise;
    } else if (cruise > 0) {
        model.speed = cruise;
    }

    const QList<Flat> flat = flatten(m.value(QStringLiteral("items")).toArray(), refused);
    // The last item that moves the aircraft or ends the mission: an end
    // command there is the route's end; anywhere else it is refused.
    int lastNav = -1;
    for (int i = 0; i < flat.size(); i++) {
        if (truthy(flat[i].it) && isNav(num(asObject(flat[i].it).value(QStringLiteral("command"))))) lastNav = i;
    }

    QList<Point>& points = model.points;
    QList<Interval>& intervals = model.intervals;
    QList<Action> pending;              // actions before the first point: they go to it
    bool pendingYaw = false;            // a turn to a heading among them
    std::optional<double> inForce;      // the speed a DO_CHANGE_SPEED set
    std::shared_ptr<Poi> poi;
    QString ended;
    std::optional<Interval> openRun[2]; // 0 dist, 1 time
    auto here = [&]() { return points.size() - 1; };
    auto act = [&](const Action& a) { if (!points.isEmpty()) points[here()].actions.append(a); else pending.append(a); };
    auto runSlot = [](const QString& kind) { return kind == QLatin1String("dist") ? 0 : 1; };
    auto startInterval = [&](const QString& kind, double value) {
        std::optional<Interval>& o = openRun[runSlot(kind)];
        if (o && o->value == value) return;     // a survey sets the same distance again on each leg
        if (o) { o->to = std::max(o->from, static_cast<int>(here())); intervals.append(*o); }
        o = Interval{kind, value, std::max(0, static_cast<int>(here())), 0};
    };
    auto stopInterval = [&](const QString& kind) {
        std::optional<Interval>& o = openRun[runSlot(kind)];
        if (!o) return;
        o->to = std::max(o->from, static_cast<int>(here()));
        intervals.append(*o);
        o.reset();
    };

    for (int i = 0; i < flat.size(); i++) {
        const Flat& f = flat[i];
        if (!truthy(f.it)) continue;
        const QJsonObject it = asObject(f.it);
        if (it.contains(QStringLiteral("type")) && it.value(QStringLiteral("type")) != QJsonValue(QStringLiteral("SimpleItem"))) continue;
        const QJsonValue rawCommand = it.value(QStringLiteral("command"));
        const double c = num(rawCommand);
        QList<double> p;
        if (it.value(QStringLiteral("params")).isArray()) {
            for (const QJsonValue& x : it.value(QStringLiteral("params")).toArray()) p.append(num(x));
        }
        while (p.size() < 7) p.append(kNaN);
        const QString words = wordsFor(c, rawCommand);
        const double frame = num(it.value(QStringLiteral("frame")));
        const bool hasPos = fin(p[4]) && fin(p[5]) && !(p[4] == 0 && p[5] == 0);
        if (it.value(QStringLiteral("autoContinue")) == QJsonValue(false)) {
            refused.add(QStringLiteral("Wait for the pilot (autoContinue off)"),
                        QStringLiteral("the file goes straight on from this item; it never waits for the pilot."), f.where);
        }
        if (!ended.isEmpty() && isNav(c)) {
            refused.add(words, QStringLiteral("it comes after the route ends at %1; this format flies one route to one end.").arg(ended), f.where);
            continue;
        }
        auto addPoint = [&]() -> bool {
            const std::optional<Height> h = heightOf(frame, p[6]);
            if (!h || !fin(h->alt)) {
                const QString w = cmdWords().value(cmdInt(c), QStringLiteral("Waypoint"));
                refused.add(w, QStringLiteral("its height is in a frame this export does not read (MAVLink frame %1).")
                                   .arg(jsStr(it.value(QStringLiteral("frame")))), f.where);
                return false;
            }
            if (!points.isEmpty()) points[here()].speedOut = inForce;
            Point pt;
            pt.lat = p[4]; pt.lon = p[5]; pt.ref = h->ref; pt.alt = h->alt; pt.spline = false;
            pt.speedOut = inForce; pt.actions = pending; pt.poi = poi; pt.where = f.where; pt.holdYaw = pendingYaw;
            points.append(pt);
            pending.clear();
            pendingYaw = false;
            return true;
        };

        const int ci = cmdInt(c);
        switch (ci) {
        case TAKEOFF: {
            if (model.takeoff || !points.isEmpty()) {
                refused.add(QStringLiteral("Takeoff"), QStringLiteral("this format has room for one takeoff, not a second one in the route."), f.where);
            } else {
                const std::optional<Height> h = heightOf(frame, p[6]);
                model.takeoff = Takeoff{(h && h->ref == QLatin1String("home")) ? h->alt : kNaN, f.where};
                if (hasPos && model.home && metersApart({model.home->lat, model.home->lon}, {p[4], p[5]}) > 1) {
                    refused.add(QStringLiteral("Takeoff position"),
                                QStringLiteral("the file has no place for a takeoff point: the aircraft takes off where it stands, "
                                               "not at the plan's point %1 m from home.")
                                    .arg(fmt(metersApart({model.home->lat, model.home->lon}, {p[4], p[5]}), 0)), f.where);
                }
                if (!h || h->ref != QLatin1String("home")) {
                    refused.add(QStringLiteral("Takeoff height"), QStringLiteral("only a takeoff height above home is read."), f.where);
                }
            }
            continue;
        }
        case WAYPOINT:
        case SPLINE:
            if (!hasPos) { refused.add(words, QStringLiteral("it has no position."), f.where); continue; }
            if (!addPoint()) continue;
            points[here()].spline = ci == SPLINE;
            if (ci == WAYPOINT && fin(p[3])) {
                refused.add(QStringLiteral("Heading at the waypoint (parameter 4)"),
                            QStringLiteral("the yaw of %1 degrees set on the waypoint itself is left out; a separate turn to a heading is written.")
                                .arg(fmt(p[3], 1)), f.where);
            }
            if (ci == WAYPOINT && p[1] > 0) {
                refused.add(QStringLiteral("Acceptance radius"),
                            QStringLiteral("how close the aircraft must come to count a waypoint reached is left out (%1 m in the plan).")
                                .arg(fmt(p[1], 1)), f.where);
            }
            if (ci == WAYPOINT && fin(p[2]) && p[2] != 0) {
                refused.add(QStringLiteral("Pass radius"),
                            QStringLiteral("passing %1 m from the waypoint is left out; the file flies to the point itself.")
                                .arg(fmt(p[2], 1)), f.where);
            }
            if (p[0] > 0) {
                Action a; a.kind = QStringLiteral("hover"); a.s = p[0]; a.where = f.where;
                points[here()].actions.prepend(a);
            }
            continue;
        case LOITER_TIME:
            if (hasPos) { if (!addPoint()) continue; }
            if (points.isEmpty()) { refused.add(words, QStringLiteral("it comes before any waypoint."), f.where); continue; }
            if (p[0] > 0) { Action a; a.kind = QStringLiteral("hover"); a.s = p[0]; points[here()].actions.append(a); }
            continue;
        case DELAY:
            if (p[0] > 0 && !points.isEmpty()) {
                Action a; a.kind = QStringLiteral("hover"); a.s = p[0]; points[here()].actions.append(a);
                continue;
            }
            refused.add(words, QStringLiteral("only a delay of some seconds after a waypoint is read, not a time of day."), f.where);
            continue;
        case LOITER_UNLIM:
            if (i != lastNav) {
                refused.add(words, QStringLiteral("this format has nothing like a hold with no end partway through the route."), f.where);
                ended = f.where;
                continue;
            }
            if (hasPos && !addPoint()) continue;
            model.finish = QStringLiteral("hold");
            continue;
        case RTL:
            if (i != lastNav) {
                refused.add(words, QStringLiteral("this format has nothing like a return partway through the route."), f.where);
                ended = f.where;
                continue;
            }
            model.finish = QStringLiteral("rtl");
            continue;
        case LAND: {
            if (i != lastNav) {
                refused.add(words, QStringLiteral("this format has nothing like a landing partway through the route."), f.where);
                ended = f.where;
                continue;
            }
            if (hasPos && !points.isEmpty()) {
                const Point last = points[here()];
                if (metersApart({last.lat, last.lon}, {p[4], p[5]}) > 1) {
                    // ArduPilot flies to the landing point at the height it
                    // holds, then descends: a point there at the last height.
                    Point pt;
                    pt.lat = p[4]; pt.lon = p[5]; pt.ref = last.ref; pt.alt = last.alt; pt.spline = false;
                    pt.speedOut = inForce; pt.poi = poi; pt.where = f.where;
                    points.append(pt);
                }
            }
            model.finish = QStringLiteral("land");
            continue;
        }
        case SPEED:
            // param1: 0 airspeed, 1 ground speed, 2 climb, 3 descent; param2
            // the speed, -1 no change, -2 back to the default (MAVLink common).
            if (p[0] == 2 || p[0] == 3) {
                refused.add(p[0] == 2 ? QStringLiteral("Climb speed") : QStringLiteral("Descent speed"),
                            QStringLiteral("%1 m/s: the file keeps one speed per leg, with no separate speed for climbing or descending.")
                                .arg(fmt(p[1], 1)), f.where);
                continue;
            }
            if (p[1] > 0) inForce = p[1];
            else if (p[1] == -2) inForce.reset();
            continue;
        case COND_YAW: {
            if (p[3] != 0 && !std::isnan(p[3])) {
                refused.add(QStringLiteral("Turn by an angle"),
                            QStringLiteral("a turn to a heading from north is read, but not a turn of %1 degrees from the current heading.")
                                .arg(fmt(p[0], 1)), f.where);
                continue;
            }
            if (!fin(p[0])) { refused.add(words, QStringLiteral("it has no heading."), f.where); continue; }
            Action a; a.kind = QStringLiteral("yaw"); a.deg = wrap360(p[0]);
            a.dir = (p[2] != 0 && !std::isnan(p[2])) ? p[2] : 0; a.where = f.where;
            act(a);
            if (!points.isEmpty()) points[here()].holdYaw = true;
            else pendingYaw = true;
            continue;
        }
        case MOUNT:
        case GIMBAL_PITCHYAW: {
            // MAV_MOUNT_MODE in param7: 2 is MAVLink targeting, an angle.
            if (ci == MOUNT && fin(p[6]) && p[6] != 2) {
                static const char* modes[] = {"retract", "neutral", "MAVLink targeting", "RC targeting", "aim at a place"};
                const bool named = p[6] == std::floor(p[6]) && p[6] >= 0 && p[6] <= 4;
                refused.add(words, QStringLiteral("only aiming the gimbal at an angle (mount mode 2) is read, not mount mode %1 (%2).")
                                       .arg(fmt(p[6], 0), named ? QString::fromLatin1(modes[static_cast<int>(p[6])]) : QStringLiteral("another mode")),
                            f.where);
                continue;
            }
            const double pitch = p[0], yaw = ci == MOUNT ? p[2] : p[1], roll = ci == MOUNT ? p[1] : 0;
            if (fin(pitch)) { Action a; a.kind = QStringLiteral("gimbal"); a.pitch = pitch; a.where = f.where; act(a); }
            else refused.add(words, QStringLiteral("it has no gimbal pitch."), f.where);
            if (fin(yaw) && yaw != 0) {
                refused.add(QStringLiteral("Gimbal yaw"),
                            QStringLiteral("turning the gimbal %1 degrees from the aircraft's nose is left out; turn the aircraft instead.")
                                .arg(fmt(yaw, 1)), f.where);
            }
            if (fin(roll) && roll != 0) refused.add(QStringLiteral("Gimbal roll"), QStringLiteral("gimbal roll is left out."), f.where);
            continue;
        }
        case DIGICAM:
            if (p[4] == 1) { Action a; a.kind = QStringLiteral("photo"); a.where = f.where; act(a); }
            else refused.add(words, QStringLiteral("of camera control, only \"take one photo\" is read."), f.where);
            continue;
        case IMAGE_START:
            if (p[2] == 1) { Action a; a.kind = QStringLiteral("photo"); a.where = f.where; act(a); }
            else if (p[2] == 0 && p[1] > 0) startInterval(QStringLiteral("time"), p[1]);
            else refused.add(words, QStringLiteral("only one photo, or a photo every so many seconds until stopped, is read."), f.where);
            continue;
        case IMAGE_STOP:
            stopInterval(QStringLiteral("time"));
            continue;
        case TRIG_DIST:
            if (p[0] > 0) startInterval(QStringLiteral("dist"), p[0]); else stopInterval(QStringLiteral("dist"));
            continue;
        case TRIG_INTERVAL:
            if (p[0] > 0) startInterval(QStringLiteral("time"), p[0] / 1000); else stopInterval(QStringLiteral("time"));
            continue;
        case VIDEO_START: { Action a; a.kind = QStringLiteral("video_start"); a.where = f.where; act(a); continue; }
        case VIDEO_STOP: { Action a; a.kind = QStringLiteral("video_stop"); a.where = f.where; act(a); continue; }
        case ROI_LOCATION:
        case ROI: {
            if (ci == ROI && p[0] != 3 && p[0] != 0) {
                refused.add(words, QStringLiteral("only a region of interest at a place is read."), f.where);
                continue;
            }
            const std::optional<Height> h = heightOf(frame, p[6]);
            if (ci == ROI && fin(p[4]) && fin(p[5]) && p[4] == 0 && p[5] == 0) {
                poi.reset();
            } else if (!hasPos || !h) {
                refused.add(words, QStringLiteral("it has no place, or no height this export reads."), f.where);
                continue;
            } else {
                poi = std::make_shared<Poi>();
                poi->lat = p[4]; poi->lon = p[5]; poi->ref = h->ref; poi->alt = fin(h->alt) ? h->alt : 0; poi->where = f.where;
            }
            if (!points.isEmpty()) points[here()].poi = poi;
            continue;
        }
        case ROI_NONE:
            poi.reset();
            if (!points.isEmpty()) points[here()].poi.reset();
            continue;
        case JUMP:
            refused.add(QStringLiteral("Jump"),
                        QStringLiteral("this format has nothing like a jump back to item %1 repeated %2 times; the route is written once.")
                            .arg(fmt(p[0], 0), fmt(p[1], 0)), f.where);
            continue;
        case CAMERA_MODE:
            refused.add(words, QStringLiteral("the pilot's app sets the camera mode for each action itself."), f.where);
            continue;
        case LAND_START:
            refused.add(words, QStringLiteral("this format has nothing like a landing sequence marker."), f.where);
            continue;
        default:
            refused.add(words, QStringLiteral("this format has nothing like it."), f.where);
            continue;
        }
    }
    if (!pending.isEmpty() && !points.isEmpty()) {
        points[0].actions = pending + points[0].actions;
    } else {
        for (const Action& a : pending) {
            refused.add(actionWords(a), QStringLiteral("there is no waypoint to do it at."), a.where);
        }
    }
    if (openRun[0]) stopInterval(QStringLiteral("dist"));
    if (openRun[1]) stopInterval(QStringLiteral("time"));

    const QJsonObject gf = asObject(plan.value(QStringLiteral("geoFence")));
    const int nPoly = gf.value(QStringLiteral("polygons")).isArray() ? gf.value(QStringLiteral("polygons")).toArray().size() : 0;
    const int nCirc = gf.value(QStringLiteral("circles")).isArray() ? gf.value(QStringLiteral("circles")).toArray().size() : 0;
    if (nPoly || nCirc) {
        QString what;
        if (nPoly) what += QStringLiteral("%1 polygon%2").arg(nPoly).arg(nPoly == 1 ? QString() : QStringLiteral("s"));
        if (nPoly && nCirc) what += QStringLiteral(" and ");
        if (nCirc) what += QStringLiteral("%1 circle%2").arg(nCirc).arg(nCirc == 1 ? QString() : QStringLiteral("s"));
        refused.add(QStringLiteral("Geofence"),
                    QStringLiteral("the plan has %1, and this format has no fence. Set the aircraft's own limits in the pilot's app.").arg(what));
    }
    const QJsonObject rpo = asObject(plan.value(QStringLiteral("rallyPoints")));
    const int rp = rpo.value(QStringLiteral("points")).isArray() ? rpo.value(QStringLiteral("points")).toArray().size() : 0;
    if (rp) {
        refused.add(QStringLiteral("Rally points"),
                    QStringLiteral("the plan has %1 rally point%2, and this format has none.").arg(rp).arg(rp == 1 ? QString() : QStringLiteral("s")));
    }
    return model;
}

// ---- heights above the launch point ---------------------------------------

/// The launch point's ground height turns a height above sea level into
/// one above takeoff, or back: the format is refused when it is unknown.
void needLaunch(const PlanModel& model, const QString& why)
{
    if (model.homeKnown) return;
    throw Fail{QStringLiteral("GC does not know the ground height at the launch point yet, and %1 "
                              "GC gets it from the terrain service (an internet connection) or from a connected aircraft's home "
                              "position; once it has one, export again. A height typed for the planned home is not used.").arg(why),
               model.refused.list()};
}

struct Above {
    std::optional<double> v;
    QString why;
};

Above aboveHome(const Point& pt, const PlanModel& model)
{
    if (pt.ref == QLatin1String("home")) return {pt.alt, {}};
    if (pt.ref == QLatin1String("amsl")) return {pt.alt - model.home->alt, {}};
    return {std::nullopt, QStringLiteral("its height follows the terrain (%1 m above the ground), and this file only holds heights "
                                         "above takeoff. Give it a height above takeoff, or use the Litchi waypoint CSV, which keeps "
                                         "heights above the ground.").arg(fmt(pt.alt, 1))};
}

void launchNote(const PlanModel& model, QStringList& notes, const QString& what)
{
    notes << QStringLiteral("%1 using the launch point's ground height of %2 m above sea level. If the aircraft takes off "
                            "somewhere higher or lower, every one of those heights is off by the difference.")
                 .arg(what, fmt(model.home->alt, 1));
}

/// A point a format cannot carry, between two it can: leaving it out would
/// join its neighbors with a leg the plan never had, so the format is
/// refused, naming the item. A first or last point is only listed.
void noMidDrop(const QString& label, const PlanModel& model, const QList<int>& keptIdx, const QMap<int, QString>& why)
{
    const QSet<int> kept(keptIdx.cbegin(), keptIdx.cend());
    const int first = *std::min_element(keptIdx.cbegin(), keptIdx.cend());
    const int last = *std::max_element(keptIdx.cbegin(), keptIdx.cend());
    QList<int> mid;
    for (int i = 0; i < model.points.size(); i++) {
        if (!kept.contains(i) && i > first && i < last) mid.append(i);
    }
    if (mid.isEmpty()) return;
    const int i = mid[0];
    int a = i - 1, b = i + 1;
    while (a > first && !kept.contains(a)) a--;
    while (b < last && !kept.contains(b)) b++;
    const QString more = mid.size() > 1 ? QStringLiteral(" and %1 more").arg(mid.size() - 1) : QString();
    throw Fail{QStringLiteral("%1 cannot hold %2%3 in the middle of the route: %4 Leaving it out would change the route "
                              "(a straight leg from %5 to %6), so no file was written.")
                   .arg(label, model.points[i].where, more,
                        why.value(i, QStringLiteral("this format cannot hold it.")),
                        model.points[a].where, model.points[b].where),
               model.refused.list()};
}

void vehicleRefusal(PlanModel& model)
{
    if (!model.multirotor) {
        model.refused.add(QStringLiteral("Vehicle type"),
                          QStringLiteral("the plan is for a fixed wing or VTOL (MAV_TYPE %1), and this format is for multirotors. "
                                         "Check the route suits the aircraft that flies it.").arg(jsNumber(model.vehicleType)));
    }
}

Fail tooFew(const QString& what, int n, const Refusals& refused)
{
    QStringList why;
    for (const Refusal& r : refused.list()) why << refusalText(r);
    return Fail{QStringLiteral("%1 needs two or more waypoints this format can hold; this plan has %2.%3")
                    .arg(what).arg(n).arg(why.isEmpty() ? QString() : QStringLiteral(" ") + why.join(QLatin1Char(' '))),
                refused.list()};
}

// ---- the XML writer --------------------------------------------------------

QString xesc(const QString& s)
{
    QString o = s;
    o.replace(QLatin1Char('&'), QLatin1String("&amp;"));
    o.replace(QLatin1Char('<'), QLatin1String("&lt;"));
    o.replace(QLatin1Char('>'), QLatin1String("&gt;"));
    o.replace(QLatin1Char('"'), QLatin1String("&quot;"));
    o.replace(QLatin1Char('\''), QLatin1String("&apos;"));
    return o;
}

QString el(const QString& name, const QString& v, const QString& ind)
{
    return ind + QLatin1Char('<') + name + QLatin1Char('>') + xesc(v) + QLatin1String("</") + name + QLatin1String(">\n");
}

QString el(const QString& name, qint64 v, const QString& ind)
{
    return el(name, QString::number(v), ind);
}

QString el(const QString& name, int v, const QString& ind)
{
    return el(name, QString::number(v), ind);
}

// ---- DJI WPML ---------------------------------------------------------------

const QString kWpmlNs = QStringLiteral("http://www.dji.com/wpmz/1.0.2");
const QString kKmlNs = QStringLiteral("http://www.opengis.net/kml/2.2");
/// Waylines.wpml, wpml:globalTransitionalSpeed: [0, 15] m/s. WPML publishes
/// no other top speed; route and leg speeds are held to the same 15 m/s.
constexpr double WPML_SPEED_MAX = 15;
/// Template.kml, wpml:takeOffSecurityHeight: [1.2, 1500] m with a remote
/// controller, [8, 1500] m from a dock (the Matrice 3D and 3TD).
constexpr double WPML_TAKEOFF_MIN = 1.2, WPML_TAKEOFF_DOCK_MIN = 8, WPML_TAKEOFF_MAX = 1500;

/// wpml:useStraightLine is published for the M30, M3E and M3D series only.
bool straightLineOk(const DjiModel& d) { return d.drone == 67 || d.drone == 77 || d.drone == 91; }

struct WpmlOpts {
    QString     finish;
    double      takeoff = 0;
    double      transition = 0;
    DjiModel    drone;
    double      rth = 0;
};

QString wpmlMissionConfig(const WpmlOpts& o, const QString& ind, bool waylines)
{
    const QString i2 = ind + QStringLiteral("  "), i3 = i2 + QStringLiteral("  ");
    // Template.kml and Waylines.wpml, wpml:missionConfig, in the samples'
    // order. wpml:globalRTHHeight is in the Waylines.wpml table only.
    QString s = ind + QStringLiteral("<wpml:missionConfig>\n")
        + el(QStringLiteral("wpml:flyToWaylineMode"), QStringLiteral("safely"), i2)
        + el(QStringLiteral("wpml:finishAction"), o.finish, i2)
        + el(QStringLiteral("wpml:exitOnRCLost"), QStringLiteral("executeLostAction"), i2)
        + el(QStringLiteral("wpml:executeRCLostAction"), QStringLiteral("goBack"), i2)
        + el(QStringLiteral("wpml:takeOffSecurityHeight"), fmt(o.takeoff, 2), i2)
        + el(QStringLiteral("wpml:globalTransitionalSpeed"), fmt(o.transition, 2), i2)
        + (waylines ? el(QStringLiteral("wpml:globalRTHHeight"), fmt(o.rth, 2), i2) : QString())
        + i2 + QStringLiteral("<wpml:droneInfo>\n") + el(QStringLiteral("wpml:droneEnumValue"), o.drone.drone, i3)
        + (o.drone.sub >= 0 ? el(QStringLiteral("wpml:droneSubEnumValue"), o.drone.sub, i3) : QString())
        + i2 + QStringLiteral("</wpml:droneInfo>\n")
        + i2 + QStringLiteral("<wpml:payloadInfo>\n") + el(QStringLiteral("wpml:payloadEnumValue"), o.drone.payload, i3)
        + el(QStringLiteral("wpml:payloadPositionIndex"), 0, i3) + i2 + QStringLiteral("</wpml:payloadInfo>\n");
    return s + ind + QStringLiteral("</wpml:missionConfig>\n");
}

/// One action (Common Elements, wpml:action and wpml:actionActuatorFuncParam).
/// A photo or a video names its lenses with the aircraft's camera list; DJI's
/// photo lens table spells the visible camera "visable", and its video lens
/// table has no visible camera.
QString wpmlAction(const Action& a, int id, int idx, const WpmlOpts& o, const QString& ind)
{
    const QString i2 = ind + QStringLiteral("  "), i3 = i2 + QStringLiteral("  ");
    const QStringList list = o.drone.image.split(QLatin1Char(','));
    QStringList photo, video;
    for (const QString& x : list) {
        photo << (x == QLatin1String("visible") ? QStringLiteral("visable") : x);
        if (x != QLatin1String("visible")) video << x;
    }
    const QString photoLens = photo.join(QLatin1Char(',')), videoLens = video.join(QLatin1Char(','));
    const QString videoXml = !videoLens.isEmpty()
        ? el(QStringLiteral("wpml:payloadLensIndex"), videoLens, i3) + el(QStringLiteral("wpml:useGlobalPayloadLensIndex"), 0, i3)
        : el(QStringLiteral("wpml:useGlobalPayloadLensIndex"), 1, i3);
    const QString suffix = QStringLiteral("wp%1").arg(idx + 1);
    QString func, params;
    if (a.kind == QLatin1String("photo")) {
        func = QStringLiteral("takePhoto");
        params = el(QStringLiteral("wpml:payloadPositionIndex"), 0, i3) + el(QStringLiteral("wpml:fileSuffix"), suffix, i3)
            + el(QStringLiteral("wpml:payloadLensIndex"), photoLens, i3) + el(QStringLiteral("wpml:useGlobalPayloadLensIndex"), 0, i3);
    } else if (a.kind == QLatin1String("video_start")) {
        func = QStringLiteral("startRecord");
        params = el(QStringLiteral("wpml:payloadPositionIndex"), 0, i3) + el(QStringLiteral("wpml:fileSuffix"), suffix, i3) + videoXml;
    } else if (a.kind == QLatin1String("video_stop")) {
        func = QStringLiteral("stopRecord");
        params = el(QStringLiteral("wpml:payloadPositionIndex"), 0, i3)
            + (!videoLens.isEmpty() ? el(QStringLiteral("wpml:payloadLensIndex"), videoLens, i3) : QString());
    } else if (a.kind == QLatin1String("hover")) {
        func = QStringLiteral("hover");
        params = el(QStringLiteral("wpml:hoverTime"), fmt(a.s, 2), i3);
    } else if (a.kind == QLatin1String("yaw")) {
        func = QStringLiteral("rotateYaw");
        params = el(QStringLiteral("wpml:aircraftHeading"), fmt(wrap180(a.deg), 2), i3);
        // wpml:aircraftPathMode is the M300 and M350's: the .plan's direction
        // when it names one, else the shorter way from the course flown in.
        if (o.drone.drone == 60 || o.drone.drone == 89) {
            const bool cw = a.dir > 0 ? true : a.dir < 0 ? false : wrap180(a.deg - a.course.value_or(0)) >= 0;
            params += el(QStringLiteral("wpml:aircraftPathMode"), cw ? QStringLiteral("clockwise") : QStringLiteral("counterClockwise"), i3);
        }
    } else if (a.kind == QLatin1String("gimbal")) {
        func = QStringLiteral("gimbalRotate");
        params = el(QStringLiteral("wpml:payloadPositionIndex"), 0, i3) + el(QStringLiteral("wpml:gimbalHeadingYawBase"), QStringLiteral("north"), i3)
            + el(QStringLiteral("wpml:gimbalRotateMode"), QStringLiteral("absoluteAngle"), i3)
            + el(QStringLiteral("wpml:gimbalPitchRotateEnable"), 1, i3) + el(QStringLiteral("wpml:gimbalPitchRotateAngle"), fmt(a.pitch, 2), i3)
            + el(QStringLiteral("wpml:gimbalRollRotateEnable"), 0, i3) + el(QStringLiteral("wpml:gimbalRollRotateAngle"), 0, i3)
            + el(QStringLiteral("wpml:gimbalYawRotateEnable"), 0, i3) + el(QStringLiteral("wpml:gimbalYawRotateAngle"), 0, i3)
            + el(QStringLiteral("wpml:gimbalRotateTimeEnable"), 0, i3) + el(QStringLiteral("wpml:gimbalRotateTime"), 0, i3);
    } else {
        return QString();
    }
    return ind + QStringLiteral("<wpml:action>\n") + el(QStringLiteral("wpml:actionId"), id, i2)
        + el(QStringLiteral("wpml:actionActuatorFunc"), func, i2)
        + i2 + QStringLiteral("<wpml:actionActuatorFuncParam>\n") + params + i2 + QStringLiteral("</wpml:actionActuatorFuncParam>\n")
        + ind + QStringLiteral("</wpml:action>\n");
}

/// The action groups at one placemark (Common Elements, wpml:actionGroup):
/// what happens on arrival, then each run of photos by distance or time that
/// starts here, until the placemark it stops at.
QString wpmlGroups(int k, const Point& pt, const QList<Interval>& runs, const WpmlOpts& o, const QString& ind, int& ids)
{
    const QString i2 = ind + QStringLiteral("  "), i3 = i2 + QStringLiteral("  ");
    QString s;
    if (!pt.actions.isEmpty()) {
        s += ind + QStringLiteral("<wpml:actionGroup>\n") + el(QStringLiteral("wpml:actionGroupId"), ids++, i2)
            + el(QStringLiteral("wpml:actionGroupStartIndex"), k, i2) + el(QStringLiteral("wpml:actionGroupEndIndex"), k, i2)
            + el(QStringLiteral("wpml:actionGroupMode"), QStringLiteral("sequence"), i2)
            + i2 + QStringLiteral("<wpml:actionTrigger>\n") + el(QStringLiteral("wpml:actionTriggerType"), QStringLiteral("reachPoint"), i3)
            + i2 + QStringLiteral("</wpml:actionTrigger>\n");
        for (int n = 0; n < pt.actions.size(); n++) s += wpmlAction(pt.actions[n], n, k, o, i2);
        s += ind + QStringLiteral("</wpml:actionGroup>\n");
    }
    for (const Interval& r : runs) {
        if (r.from != k) continue;
        Action photo; photo.kind = QStringLiteral("photo");
        s += ind + QStringLiteral("<wpml:actionGroup>\n") + el(QStringLiteral("wpml:actionGroupId"), ids++, i2)
            + el(QStringLiteral("wpml:actionGroupStartIndex"), r.from, i2) + el(QStringLiteral("wpml:actionGroupEndIndex"), r.to, i2)
            + el(QStringLiteral("wpml:actionGroupMode"), QStringLiteral("sequence"), i2)
            + i2 + QStringLiteral("<wpml:actionTrigger>\n")
            + el(QStringLiteral("wpml:actionTriggerType"), r.kind == QLatin1String("dist") ? QStringLiteral("multipleDistance") : QStringLiteral("multipleTiming"), i3)
            + el(QStringLiteral("wpml:actionTriggerParam"), fmt(r.value, 3), i3) + i2 + QStringLiteral("</wpml:actionTrigger>\n")
            + wpmlAction(photo, 0, r.from, o, i2) + ind + QStringLiteral("</wpml:actionGroup>\n");
    }
    return s;
}

/// The heading on the leg out of a placemark (wpml:waypointHeadingParam):
/// toward the region of interest while one is set; held where a turn to a
/// heading was made there (ArduCopter keeps that yaw to the next waypoint;
/// DJI's `fixed`); else along the route.
QString headingMode(const Point& pt)
{
    return pt.poi ? QStringLiteral("towardPOI") : pt.holdYaw ? QStringLiteral("fixed") : QStringLiteral("followWayline");
}

QString headingXml(const Point& pt, const QString& ind)
{
    const QString i2 = ind + QStringLiteral("  ");
    return ind + QStringLiteral("<wpml:waypointHeadingParam>\n") + el(QStringLiteral("wpml:waypointHeadingMode"), headingMode(pt), i2)
        // wpml:waypointPoiPoint "latitude,longitude,altitude"; DJI does not
        // use the height, which may be 0.
        + (pt.poi ? el(QStringLiteral("wpml:waypointPoiPoint"), jsFixed(pt.poi->lat, 7) + QLatin1Char(',') + jsFixed(pt.poi->lon, 7) + QStringLiteral(",0"), i2) : QString())
        + el(QStringLiteral("wpml:waypointHeadingPathMode"), QStringLiteral("followBadArc"), i2) + ind + QStringLiteral("</wpml:waypointHeadingParam>\n");
}

/// The turn at a placemark (wpml:waypointTurnParam): a straight item stops
/// at its point; a spline passes through on a curve, or curves to a stop at
/// the point when it holds or acts there.
QString turnMode(const Point& pt)
{
    if (!pt.spline) return QStringLiteral("toPointAndStopWithDiscontinuityCurvature");
    return !pt.actions.isEmpty() ? QStringLiteral("toPointAndStopWithContinuityCurvature") : QStringLiteral("toPointAndPassWithContinuityCurvature");
}

QString turnXml(const Point& pt, const QString& ind)
{
    return ind + QStringLiteral("<wpml:waypointTurnParam>\n") + el(QStringLiteral("wpml:waypointTurnMode"), turnMode(pt), ind + QStringLiteral("  "))
        + ind + QStringLiteral("</wpml:waypointTurnParam>\n");
}

// ---- DJI's area route (mapping2d) for a plan that is one survey ----------

struct Fit {
    bool            ok = false;
    QString         why;
    QList<LatLon>   polygon;
    double          angle = 0;
    double          front = 0;
    double          side = 0;
    double          shoot = 0;
    double          height = 0;
};

/// A plan fits DJI's area route when it is a multirotor's optional takeoff,
/// ONE survey whose flight path is in the file, at one height above home,
/// not flown twice crossed and not following the terrain, and an optional
/// return or landing at the end.
Fit mappingFit(const QJsonObject& plan)
{
    auto no = [](const QString& why) { Fit f; f.why = why; return f; };
    const QJsonValue mv = plan.value(QStringLiteral("mission"));
    if (!truthy(mv) || !asObject(mv).value(QStringLiteral("items")).isArray()) return no(QStringLiteral("the plan has no mission."));
    const QJsonObject m = asObject(mv);
    const double vtv = num(m.value(QStringLiteral("vehicleType")));
    if (!isMultirotor(fin(vtv) ? vtv : 2)) return no(QStringLiteral("the plan is not for a multirotor."));
    QList<QJsonValue> items;
    for (const QJsonValue& v : m.value(QStringLiteral("items")).toArray()) {
        if (truthy(v) && isJsObject(v)) items.append(v);
    }
    const auto typeIsComplex = [](const QJsonValue& v) {
        return asObject(v).value(QStringLiteral("type")) == QJsonValue(QStringLiteral("ComplexItem"));
    };
    int k = 0;
    if (k < items.size() && !typeIsComplex(items[k]) && num(asObject(items[k]).value(QStringLiteral("command"))) == TAKEOFF) k++;
    if (k >= items.size() || !typeIsComplex(items[k])
        || asObject(items[k]).value(QStringLiteral("complexItemType")) != QJsonValue(QStringLiteral("survey"))) {
        return no(QStringLiteral("an area route is one survey, and this plan does not start with a survey."));
    }
    const QJsonObject sv = asObject(items[k]);
    k++;
    if (k < items.size() && !typeIsComplex(items[k])) {
        const double c = num(asObject(items[k]).value(QStringLiteral("command")));
        if (c == RTL || c == LAND) k++;
    }
    if (k != items.size()) return no(QStringLiteral("an area route is one survey, and this plan has other items beside it."));
    const QJsonObject t = asObject(sv.value(QStringLiteral("TransectStyleComplexItem")));
    const QJsonValue steps = t.value(QStringLiteral("Items"));
    if (!steps.isArray() || steps.toArray().isEmpty()) return no(QStringLiteral("the survey's flight path is not in the plan."));
    if (truthy(t.value(QStringLiteral("FollowTerrain")))) {
        return no(QStringLiteral("the survey follows the terrain, and the area route here is written at one height above takeoff."));
    }
    if (truthy(t.value(QStringLiteral("Refly90Degrees")))) {
        return no(QStringLiteral("the survey is flown twice, the second time crossed, and an area route flies one direction."));
    }
    const QJsonArray poly = sv.value(QStringLiteral("polygon")).isArray() ? sv.value(QStringLiteral("polygon")).toArray() : QJsonArray();
    bool polyOk = poly.size() >= 3;
    for (const QJsonValue& pv : poly) {
        if (!pv.isArray() || !fin(num(pv.toArray().at(0))) || !fin(num(pv.toArray().at(1)))) polyOk = false;
    }
    if (!polyOk) return no(QStringLiteral("the survey has no outline of three corners or more."));
    const QJsonObject cc = asObject(t.value(QStringLiteral("CameraCalc")));
    const double front = num(cc.value(QStringLiteral("FrontalOverlap"))), side = num(cc.value(QStringLiteral("SideOverlap")));
    const double shoot = num(cc.value(QStringLiteral("DistanceToSurface")));
    if (!(front >= 0 && front <= 100) || !(side >= 0 && side <= 100)) return no(QStringLiteral("the survey gives no overlap."));
    if (!(shoot > 0)) return no(QStringLiteral("the survey gives no height above the ground."));
    QList<QJsonObject> navs;
    for (const QJsonValue& s : steps.toArray()) {
        if (truthy(s) && isNav(num(asObject(s).value(QStringLiteral("command")))) && asObject(s).value(QStringLiteral("params")).isArray()) {
            navs.append(asObject(s));
        }
    }
    if (navs.isEmpty()) return no(QStringLiteral("the survey's flight path has no waypoints."));
    const double h = num(navs[0].value(QStringLiteral("params")).toArray().at(6));
    for (const QJsonObject& s : navs) {
        const double fr = num(s.value(QStringLiteral("frame")));
        if (!((fr == FRAME_REL || fr == FRAME_REL_INT) && std::fabs(num(s.value(QStringLiteral("params")).toArray().at(6)) - h) < 0.01)) {
            return no(QStringLiteral("the survey is not at one height above takeoff."));
        }
    }
    Fit f;
    f.ok = true;
    for (const QJsonValue& pv : poly) f.polygon.append(LatLon{num(pv.toArray().at(0)), num(pv.toArray().at(1))});
    double angle = num(sv.value(QStringLiteral("angle")));
    if (std::isnan(angle)) angle = 0;
    f.angle = wrap360(angle);
    f.front = front; f.side = side; f.shoot = shoot; f.height = h;
    return f;
}

/// The area route's Folder (Template.kml, Mapping Aerial Template Element),
/// in place of the waypoint one.
QString mappingFolder(const Fit& fit, const WpmlOpts& o, double autoSpeed, const QString& I)
{
    const QString I2 = I + QStringLiteral("  "), I3 = I2 + QStringLiteral("  "), I4 = I3 + QStringLiteral("  "), I5 = I4 + QStringLiteral("  ");
    const int d = o.drone.drone;
    QStringList ring;
    QList<LatLon> closed = fit.polygon;
    closed.append(fit.polygon[0]);
    for (const LatLon& p : closed) ring << jsFixed(p.lon, 8) + QLatin1Char(',') + jsFixed(p.lat, 8) + QLatin1Char(',') + fmt(fit.height, 2);
    const int direction = static_cast<int>(jsRound(fit.angle)) % 360;
    return QStringLiteral("  <Folder>\n") + el(QStringLiteral("wpml:templateType"), QStringLiteral("mapping2d"), I) + el(QStringLiteral("wpml:templateId"), 0, I)
        + I + QStringLiteral("<wpml:waylineCoordinateSysParam>\n") + el(QStringLiteral("wpml:coordinateMode"), QStringLiteral("WGS84"), I2)
        + el(QStringLiteral("wpml:heightMode"), QStringLiteral("relativeToStartPoint"), I2) + el(QStringLiteral("wpml:positioningType"), QStringLiteral("GPS"), I2)
        // The camera's height above the ground, which DJI spaces photos from.
        + el(QStringLiteral("wpml:globalShootHeight"), fmt(fit.shoot, 2), I2) + el(QStringLiteral("wpml:surfaceFollowModeEnable"), 0, I2)
        + I + QStringLiteral("</wpml:waylineCoordinateSysParam>\n")
        + el(QStringLiteral("wpml:autoFlightSpeed"), fmt(autoSpeed, 2), I)
        + I + QStringLiteral("<wpml:payloadParam>\n") + el(QStringLiteral("wpml:payloadPositionIndex"), 0, I2)
        + el(QStringLiteral("wpml:imageFormat"), o.drone.image, I2)
        + I + QStringLiteral("</wpml:payloadParam>\n")
        + I + QStringLiteral("<Placemark>\n")
        // wpml:caliFlightEnable is the M300 and M350's.
        + ((d == 60 || d == 89) ? el(QStringLiteral("wpml:caliFlightEnable"), 0, I2) : QString())
        + el(QStringLiteral("wpml:elevationOptimizeEnable"), 0, I2) + el(QStringLiteral("wpml:smartObliqueEnable"), 0, I2)
        + el(QStringLiteral("wpml:shootType"), QStringLiteral("distance"), I2)
        + el(QStringLiteral("wpml:direction"), direction, I2) + el(QStringLiteral("wpml:margin"), 0, I2)
        + I2 + QStringLiteral("<wpml:overlap>\n") + el(QStringLiteral("wpml:orthoCameraOverlapH"), static_cast<int>(jsRound(fit.front)), I3)
        + el(QStringLiteral("wpml:orthoCameraOverlapW"), static_cast<int>(jsRound(fit.side)), I3) + I2 + QStringLiteral("</wpml:overlap>\n")
        + el(QStringLiteral("wpml:ellipsoidHeight"), fmt(fit.height, 2), I2) + el(QStringLiteral("wpml:height"), fmt(fit.height, 2), I2)
        + I2 + QStringLiteral("<Polygon>\n") + I3 + QStringLiteral("<outerBoundaryIs>\n") + I4 + QStringLiteral("<LinearRing>\n")
        + el(QStringLiteral("coordinates"), ring.join(QLatin1Char(' ')), I5) + I4 + QStringLiteral("</LinearRing>\n")
        + I3 + QStringLiteral("</outerBoundaryIs>\n") + I2 + QStringLiteral("</Polygon>\n")
        // The heading (M3E, M3T, M3M, M3D, M3TD) and gimbal pitch mode (M3E,
        // M3T, M3M) rows name those aircraft only.
        + ((d == 77 || d == 91) ? I2 + QStringLiteral("<wpml:mappingHeadingParam>\n") + el(QStringLiteral("wpml:mappingHeadingMode"), QStringLiteral("followWayline"), I3)
                                      + I2 + QStringLiteral("</wpml:mappingHeadingParam>\n") : QString())
        + (d == 77 ? el(QStringLiteral("wpml:gimbalPitchMode"), QStringLiteral("manual"), I2) : QString())
        + I + QStringLiteral("</Placemark>\n  </Folder>\n");
}

Result wpmlKmz(const QJsonObject& plan, const Options& opt)
{
    std::optional<Fit> fit;
    if (opt.mapping) {
        Fit f = mappingFit(plan);
        if (!f.ok) {
            throw Fail{QStringLiteral("GC cannot write a DJI area route for this plan: %1 Export it as waypoints instead.").arg(f.why), {}};
        }
        fit = f;
    }
    PlanModel model = readPlan(plan, opt);
    Refusals& refused = model.refused;
    vehicleRefusal(model);
    DjiModel drone = djiModels().first();
    for (const DjiModel& d : djiModels()) {
        if (d.key == opt.model) { drone = d; break; }
    }
    QStringList notes;
    bool anyAmsl = false;
    for (const Point& p : model.points) anyAmsl = anyAmsl || p.ref == QLatin1String("amsl");
    if (anyAmsl) needLaunch(model, QStringLiteral("the plan gives heights above sea level, which this file writes above takeoff."));
    // Heights above takeoff (wpml:heightMode relativeToStartPoint).
    QList<int> keep;
    QMap<int, QString> why;
    for (int i = 0; i < model.points.size(); i++) {
        const Above h = aboveHome(model.points[i], model);
        if (!h.v) { why.insert(i, h.why); continue; }
        keep.append(i);
    }
    if (keep.size() < 2) {
        for (auto it = why.cbegin(); it != why.cend(); ++it) refused.add(QStringLiteral("Waypoint"), it.value(), model.points[it.key()].where);
        throw tooFew(QStringLiteral("A DJI route"), keep.size(), refused);
    }
    noMidDrop(QStringLiteral("A DJI route"), model, keep, why);
    for (auto it = why.cbegin(); it != why.cend(); ++it) {
        const Point& pt = model.points[it.key()];
        refused.add(QStringLiteral("Waypoint") + (!pt.actions.isEmpty() ? QStringLiteral(" and what it does there") : QString()), it.value(), pt.where);
    }
    bool keptAmsl = false;
    for (int i : keep) keptAmsl = keptAmsl || model.points[i].ref == QLatin1String("amsl");
    if (keptAmsl) launchNote(model, notes, QStringLiteral("Heights the plan gives above sea level are written above takeoff"));
    QList<Point> pts;
    for (int i : keep) {
        Point p = model.points[i];
        p.h = *aboveHome(model.points[i], model).v;
        p.src = i;
        pts.append(p);
    }
    // Each run of photos put on the placemarks kept.
    auto at = [&](int src) { int k = 0; for (int j = 0; j < pts.size(); j++) { if (pts[j].src <= src) k = j; } return k; };
    QList<Interval> runs;
    for (const Interval& r : model.intervals) runs.append(Interval{r.kind, r.value, at(r.from), std::max(at(r.from), at(r.to))});

    // The aircraft's limits, each refused in words.
    for (int j = 0; j < pts.size(); j++) {
        Point& p = pts[j];
        QList<Action> kept;
        for (Action a : p.actions) {
            if (a.kind == QLatin1String("yaw")) {
                if (j) a.course = bearing({pts[j - 1].lat, pts[j - 1].lon}, {p.lat, p.lon});
                else a.course.reset();
            }
            if (a.kind == QLatin1String("gimbal") && drone.hasPitch && (a.pitch < drone.pitchMin || a.pitch > drone.pitchMax)) {
                refused.add(QStringLiteral("Gimbal pitch"),
                            QStringLiteral("%1 degrees is outside the %2 to %3 degrees DJI publishes for the %4, so the tilt is left out.")
                                .arg(fmt(a.pitch, 1), jsNumber(drone.pitchMin), jsNumber(drone.pitchMax), drone.label),
                            !a.where.isEmpty() ? a.where : p.where);
                continue;
            }
            kept.append(a);
        }
        p.actions = kept;
        if (p.speedOut && *p.speedOut > WPML_SPEED_MAX) {
            refused.add(QStringLiteral("Waypoint speed"),
                        QStringLiteral("%1 m/s is over 15 m/s. DJI's published WPML gives 0 to 15 m/s for the flight to the route and, "
                                       "for a leg, only the aircraft's own top speed, so GC holds legs to the same 15 m/s. "
                                       "This leg flies at the route's speed.").arg(fmt(*p.speedOut, 1)), p.where);
            p.speedOut.reset();
        }
        if (p.spline && !p.actions.isEmpty()) {
            notes << QStringLiteral("A spline waypoint with a hold or an action (%1) is written as a curve that stops at the point, "
                                    "so the hold and actions happen there.").arg(p.where);
        }
        if (p.poi) {
            refused.add(QStringLiteral("Camera tilt toward the region of interest"),
                        QStringLiteral("DJI turns the aircraft toward the point but does not tilt the camera at it; set the gimbal pitch in the pilot's app."),
                        p.poi->where);
        }
    }

    double autoSpeed = model.speed.value_or(0);
    if (!(autoSpeed != 0) || std::isnan(autoSpeed)) {
        autoSpeed = 5;
        notes << QStringLiteral("The plan gives no flying speed, so the route's speed is written as 5 m/s.");
    }
    if (autoSpeed > WPML_SPEED_MAX) {
        refused.add(QStringLiteral("Route speed"),
                    QStringLiteral("%1 m/s is over 15 m/s. DJI's published WPML gives 0 to 15 m/s for the flight to the route and, "
                                   "for the route, only the aircraft's own top speed, so GC holds it to the same 15 m/s. "
                                   "15 m/s is written.").arg(fmt(autoSpeed, 1)));
        autoSpeed = WPML_SPEED_MAX;
    }
    const double transition = autoSpeed;
    const double tmin = drone.dock ? WPML_TAKEOFF_DOCK_MIN : WPML_TAKEOFF_MIN;
    double takeoff = (model.takeoff && fin(model.takeoff->alt)) ? model.takeoff->alt : pts[0].h;
    if (!(takeoff >= tmin && takeoff <= WPML_TAKEOFF_MAX)) {
        const double to = takeoff < tmin ? tmin : WPML_TAKEOFF_MAX;
        refused.add(QStringLiteral("Takeoff height"),
                    QStringLiteral("%1 m is outside DJI's takeoff height range of %2 to 1500 m%3, so %4 m is written.")
                        .arg(fmt(takeoff, 1), jsNumber(tmin), drone.dock ? QStringLiteral(" from a dock") : QString(), fmt(to, 1)),
                    model.takeoff ? model.takeoff->where : QString());
        takeoff = to;
    }
    // The height the aircraft climbs to before it returns home is the
    // autopilot's own setting, not in a .plan: the route's highest point
    // above takeoff, or the takeoff height if higher, said in a note.
    double rth = takeoff;
    for (const Point& p : pts) rth = std::max(rth, p.h);
    notes << QStringLiteral("The return-home height is written as %1 m, the route's highest point above takeoff. "
                            "Set the aircraft's own return-home height in the pilot's app.").arg(fmt(rth, 1));
    notes << QStringLiteral("The file tells the aircraft to leave the route and return home if the signal is lost. "
                            "Check the lost-signal action in the pilot's app.");
    bool anyStraight = false;
    for (const Point& p : pts) anyStraight = anyStraight || !p.spline;
    if (anyStraight) {
        notes << QStringLiteral("DJI flies each straight waypoint to a stop, where the plan's autopilot flies through it, "
                                "so the flight takes longer and photos by distance may bunch up at the stops.");
    }
    WpmlOpts o;
    o.finish = model.finish == QLatin1String("rtl") ? QStringLiteral("goHome")
             : model.finish == QLatin1String("land") ? QStringLiteral("autoLand") : QStringLiteral("noAction");
    o.takeoff = takeoff; o.transition = transition; o.drone = drone; o.rth = rth;
    const qint64 now = opt.nowMs >= 0 ? opt.nowMs : QDateTime::currentMSecsSinceEpoch();
    int ids = 0;
    const bool sl = straightLineOk(drone);

    const QString I = QStringLiteral("    "), I2 = I + QStringLiteral("  "), I3 = I2 + QStringLiteral("  ");
    const QString head = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<kml xmlns=\"") + kKmlNs
        + QStringLiteral("\" xmlns:wpml=\"") + kWpmlNs + QStringLiteral("\">\n<Document>\n");
    // template.kml (Template.kml: File Sample and Element Description).
    QString t = head + el(QStringLiteral("wpml:author"), QStringLiteral("RotorLab"), QStringLiteral("  "))
        + el(QStringLiteral("wpml:createTime"), now, QStringLiteral("  ")) + el(QStringLiteral("wpml:updateTime"), now, QStringLiteral("  "))
        + wpmlMissionConfig(o, QStringLiteral("  "), false);
    if (fit) {
        t += mappingFolder(*fit, o, autoSpeed, I) + QStringLiteral("</Document>\n</kml>\n");
        notes << QStringLiteral("The survey is written as DJI's area route (mapping2d) with its outline, %1% forward and %2% side "
                                "overlap and lines at %3 degrees, beside the flight path GC worked out. If DJI Pilot 2 draws the "
                                "lines again from the outline, it uses its own spacing and direction: check them against the plan.")
                     .arg(fmt(fit->front, 0), fmt(fit->side, 0), fmt(static_cast<int>(jsRound(fit->angle)) % 360, 0));
        notes << QStringLiteral("DJI publishes the area route's elements in a table with no sample file. This file follows that "
                                "table and has not been opened in DJI Pilot 2 yet.");
    } else {
        t += QStringLiteral("  <Folder>\n") + el(QStringLiteral("wpml:templateType"), QStringLiteral("waypoint"), I) + el(QStringLiteral("wpml:templateId"), 0, I)
            + I + QStringLiteral("<wpml:waylineCoordinateSysParam>\n") + el(QStringLiteral("wpml:coordinateMode"), QStringLiteral("WGS84"), I2)
            + el(QStringLiteral("wpml:heightMode"), QStringLiteral("relativeToStartPoint"), I2) + el(QStringLiteral("wpml:positioningType"), QStringLiteral("GPS"), I2)
            + I + QStringLiteral("</wpml:waylineCoordinateSysParam>\n")
            + el(QStringLiteral("wpml:autoFlightSpeed"), fmt(autoSpeed, 2), I)
            + el(QStringLiteral("wpml:globalHeight"), fmt(pts[0].h, 2), I)
            + el(QStringLiteral("wpml:gimbalPitchMode"), QStringLiteral("manual"), I)
            + I + QStringLiteral("<wpml:globalWaypointHeadingParam>\n") + el(QStringLiteral("wpml:waypointHeadingMode"), QStringLiteral("followWayline"), I2)
            + el(QStringLiteral("wpml:waypointHeadingPathMode"), QStringLiteral("followBadArc"), I2) + I + QStringLiteral("</wpml:globalWaypointHeadingParam>\n")
            + el(QStringLiteral("wpml:globalWaypointTurnMode"), QStringLiteral("toPointAndStopWithDiscontinuityCurvature"), I)
            + I + QStringLiteral("<wpml:payloadParam>\n") + el(QStringLiteral("wpml:payloadPositionIndex"), 0, I2)
            + el(QStringLiteral("wpml:imageFormat"), drone.image, I2)
            + I + QStringLiteral("</wpml:payloadParam>\n");
        for (int k = 0; k < pts.size(); k++) {
            const Point& p = pts[k];
            const bool own = p.speedOut.has_value(), ownHead = headingMode(p) != QLatin1String("followWayline"), ownTurn = p.spline;
            t += I + QStringLiteral("<Placemark>\n") + I2 + QStringLiteral("<Point>\n")
                + el(QStringLiteral("coordinates"), jsFixed(p.lon, 8) + QLatin1Char(',') + jsFixed(p.lat, 8), I3)
                + I2 + QStringLiteral("</Point>\n") + el(QStringLiteral("wpml:index"), k, I2)
                // In relativeToStartPoint the height is above the takeoff
                // point. The file has no ellipsoid height for it, so the same
                // value goes in wpml:ellipsoidHeight, as DJI's Mobile SDK
                // sample waypointsample.kmz writes it.
                + el(QStringLiteral("wpml:ellipsoidHeight"), fmt(p.h, 2), I2) + el(QStringLiteral("wpml:height"), fmt(p.h, 2), I2)
                + el(QStringLiteral("wpml:useGlobalHeight"), 0, I2)
                + el(QStringLiteral("wpml:useGlobalSpeed"), own ? 0 : 1, I2)
                + (own ? el(QStringLiteral("wpml:waypointSpeed"), fmt(*p.speedOut, 2), I2) : QString())
                + el(QStringLiteral("wpml:useGlobalHeadingParam"), ownHead ? 0 : 1, I2) + (ownHead ? headingXml(p, I2) : QString())
                + el(QStringLiteral("wpml:useGlobalTurnParam"), ownTurn ? 0 : 1, I2)
                + (ownTurn ? turnXml(p, I2) + (sl ? el(QStringLiteral("wpml:useStraightLine"), 0, I2) : QString()) : QString())
                + wpmlGroups(k, p, runs, o, I2, ids)
                + I + QStringLiteral("</Placemark>\n");
        }
        t += QStringLiteral("  </Folder>\n</Document>\n</kml>\n");
    }

    // waylines.wpml (Waylines.wpml: File Sample and Element Introduction).
    ids = 0;
    QString w = head + wpmlMissionConfig(o, QStringLiteral("  "), true)
        + QStringLiteral("  <Folder>\n") + el(QStringLiteral("wpml:templateId"), 0, I)
        + el(QStringLiteral("wpml:executeHeightMode"), QStringLiteral("relativeToStartPoint"), I)
        + el(QStringLiteral("wpml:waylineId"), 0, I) + el(QStringLiteral("wpml:autoFlightSpeed"), fmt(autoSpeed, 2), I);
    for (int k = 0; k < pts.size(); k++) {
        const Point& p = pts[k];
        w += I + QStringLiteral("<Placemark>\n") + I2 + QStringLiteral("<Point>\n")
            + el(QStringLiteral("coordinates"), jsFixed(p.lon, 8) + QLatin1Char(',') + jsFixed(p.lat, 8), I3)
            + I2 + QStringLiteral("</Point>\n") + el(QStringLiteral("wpml:index"), k, I2)
            + el(QStringLiteral("wpml:executeHeight"), fmt(p.h, 2), I2)
            + el(QStringLiteral("wpml:waypointSpeed"), fmt(p.speedOut ? *p.speedOut : autoSpeed, 2), I2)
            + headingXml(p, I2) + turnXml(p, I2)
            + (sl ? el(QStringLiteral("wpml:useStraightLine"), p.spline ? 0 : 1, I2) : QString())
            + wpmlGroups(k, p, runs, o, I2, ids)
            + I + QStringLiteral("</Placemark>\n");
    }
    w += QStringLiteral("  </Folder>\n</Document>\n</kml>\n");

    Result r;
    r.ok = true;
    r.filename = fileStem(opt.name) + QStringLiteral(".kmz");
    r.templateKml = t.toUtf8();
    r.waylinesWpml = w.toUtf8();
    r.bytes = zipStore({{QStringLiteral("wpmz/template.kml"), r.templateKml}, {QStringLiteral("wpmz/waylines.wpml"), r.waylinesWpml}}, now);
    r.refused = refused.list();
    r.notes = notes;
    r.mapping = fit.has_value();
    return r;
}

// ---- KML route: a plain route of the plan's points (OGC KML 2.2) --------

QString finishWhat(const QString& finish)
{
    if (finish == QLatin1String("rtl")) return QStringLiteral("Return to launch at the end");
    if (finish == QLatin1String("land")) return QStringLiteral("Land at the end");
    return QStringLiteral("Hold at the end");
}

Result kmlRoute(const QJsonObject& plan, const Options& opt)
{
    PlanModel model = readPlan(plan, opt);
    Refusals& refused = model.refused;
    vehicleRefusal(model);
    QStringList notes;
    bool allTerrain = !model.points.isEmpty();
    bool anyHome = false;
    for (const Point& p : model.points) {
        allTerrain = allTerrain && p.ref == QLatin1String("terrain");
        anyHome = anyHome || p.ref == QLatin1String("home");
    }
    const QString mode = allTerrain ? QStringLiteral("relativeToGround") : QStringLiteral("absolute");
    if (!allTerrain && anyHome) needLaunch(model, QStringLiteral("a KML route writes heights above sea level from it."));
    QList<int> keep;
    QMap<int, QString> why;
    for (int i = 0; i < model.points.size(); i++) {
        if (allTerrain || model.points[i].ref != QLatin1String("terrain")) keep.append(i);
        else why.insert(i, QStringLiteral("its height follows the terrain and the other waypoints' heights do not; one route has one kind of height."));
    }
    if (keep.size() < 2) throw tooFew(QStringLiteral("A route"), keep.size(), refused);
    noMidDrop(QStringLiteral("A KML route"), model, keep, why);
    for (auto it = why.cbegin(); it != why.cend(); ++it) refused.add(QStringLiteral("Waypoint"), it.value(), model.points[it.key()].where);
    struct Z { double lat; double lon; double z; };
    QList<Z> pts;
    const QString pathOnly = QStringLiteral("a KML route holds the path and heights only.");
    for (int i : keep) {
        const Point& pt = model.points[i];
        const double z = (allTerrain || pt.ref == QLatin1String("amsl")) ? pt.alt : model.home->alt + pt.alt;
        for (const Action& a : pt.actions) refused.add(actionWords(a), pathOnly, !a.where.isEmpty() ? a.where : pt.where);
        if (pt.poi) refused.add(QStringLiteral("Region of interest"), pathOnly, pt.poi->where);
        if (pt.spline) refused.add(QStringLiteral("Curved path (spline)"), QStringLiteral("a KML route is straight lines between its points."), pt.where);
        if (pt.speedOut) refused.add(QStringLiteral("Waypoint speed"), QStringLiteral("a KML route has no speeds."), pt.where);
        pts.append(Z{pt.lat, pt.lon, z});
    }
    for (const Interval& r : model.intervals) {
        refused.add(r.kind == QLatin1String("dist") ? QStringLiteral("Photos by distance") : QStringLiteral("Photos by time"), pathOnly,
                    r.from < model.points.size() ? model.points[r.from].where : QString());
    }
    if (model.takeoff) {
        refused.add(QStringLiteral("Takeoff"), QStringLiteral("a KML route has no takeoff; set the takeoff height in the pilot's app."), model.takeoff->where);
    }
    if (model.finish != QLatin1String("none")) {
        refused.add(finishWhat(model.finish), QStringLiteral("a KML route has no end action; set it in the pilot's app."));
    }
    if (mode == QLatin1String("absolute") && anyHome) {
        launchNote(model, notes, QStringLiteral("Heights are written above sea level"));
    } else {
        notes << (mode == QLatin1String("absolute") ? QStringLiteral("Heights are above sea level, as the plan gives them.")
                                                    : QStringLiteral("Heights are above the ground, as the plan gives them."));
    }
    notes << QStringLiteral("An app that opens a KML route may ignore its heights or read them its own way; set the heights in the pilot's app.");
    const QString stem = fileStem(opt.name);
    auto c = [](const Z& p) { return jsFixed(p.lon, 8) + QLatin1Char(',') + jsFixed(p.lat, 8) + QLatin1Char(',') + fmt(p.z, 2); };
    QStringList line;
    for (const Z& p : pts) line << c(p);
    QString s = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<kml xmlns=\"") + kKmlNs + QStringLiteral("\">\n<Document>\n")
        + QStringLiteral("  <name>") + xesc(!opt.name.isEmpty() ? opt.name : stem) + QStringLiteral("</name>\n")
        + QStringLiteral("  <Placemark>\n    <name>Route</name>\n    <LineString>\n      <altitudeMode>") + mode + QStringLiteral("</altitudeMode>\n")
        + QStringLiteral("      <coordinates>") + line.join(QLatin1Char(' ')) + QStringLiteral("</coordinates>\n    </LineString>\n  </Placemark>\n");
    for (int k = 0; k < pts.size(); k++) {
        s += QStringLiteral("  <Placemark>\n    <name>%1</name>\n    <Point>\n      <altitudeMode>").arg(k + 1) + mode + QStringLiteral("</altitudeMode>\n")
            + QStringLiteral("      <coordinates>") + c(pts[k]) + QStringLiteral("</coordinates>\n    </Point>\n  </Placemark>\n");
    }
    s += QStringLiteral("</Document>\n</kml>\n");
    Result r;
    r.ok = true;
    r.filename = stem + QStringLiteral(".kml");
    r.bytes = s.toUtf8();
    r.refused = refused.list();
    r.notes = notes;
    return r;
}

// ---- Litchi waypoint CSV --------------------------------------------------

/// Action codes (litchi_wp enums.ActionType): -1 none, 0 stay for (ms),
/// 1 take photo, 2 start recording, 3 stop recording, 4 rotate aircraft
/// (degrees), 5 tilt camera (degrees). Altitude mode 0 is above the takeoff
/// point and 1 above the ground. Gimbal mode 0 off, 1 focus the point of
/// interest. Limits: a stay at most 32000 ms, a rotation 0 to 359, a photo
/// interval 0 to 100 s or m, a gimbal tilt -90 to 30.
constexpr int LITCHI_MAX_ACTIONS = 15;
constexpr double LITCHI_MAX_SPEED = 15;
constexpr double LITCHI_TILT_MIN = -90, LITCHI_TILT_MAX = 30;
constexpr qint64 LITCHI_STAY_MS = 32000;
constexpr double LITCHI_INTERVAL_MAX = 100;
constexpr int LITCHI_WAYPOINTS = 99;

QString litchiHeader()
{
    QStringList h = {QStringLiteral("latitude"), QStringLiteral("longitude"), QStringLiteral("altitude(m)"), QStringLiteral("heading(deg)"),
                     QStringLiteral("curvesize(m)"), QStringLiteral("rotationdir"), QStringLiteral("gimbalmode"), QStringLiteral("gimbalpitchangle")};
    for (int i = 1; i <= 15; i++) h << QStringLiteral("actiontype%1").arg(i) << QStringLiteral("actionparam%1").arg(i);
    h << QStringLiteral("altitudemode") << QStringLiteral("speed(m/s)") << QStringLiteral("poi_latitude") << QStringLiteral("poi_longitude")
      << QStringLiteral("poi_altitude(m)") << QStringLiteral("poi_altitudemode") << QStringLiteral("photo_timeinterval") << QStringLiteral("photo_distinterval");
    return h.join(QLatin1Char(','));
}

int deg359(double a)
{
    const double v = jsRound(wrap360(a));
    return v >= 360 ? 0 : static_cast<int>(v);
}

Result litchiCsv(const QJsonObject& plan, const Options& opt)
{
    PlanModel model = readPlan(plan, opt);
    Refusals& refused = model.refused;
    vehicleRefusal(model);
    QStringList notes;
    bool anyAmsl = false;
    for (const Point& p : model.points) {
        anyAmsl = anyAmsl || p.ref == QLatin1String("amsl") || (p.poi && p.poi->ref == QLatin1String("amsl"));
    }
    if (anyAmsl) needLaunch(model, QStringLiteral("the plan gives heights above sea level, which this file writes above takeoff."));
    QList<int> keep;
    QMap<int, QString> why;
    QHash<int, QPair<double, int>> alts;
    for (int i = 0; i < model.points.size(); i++) {
        const Point& pt = model.points[i];
        double alt;
        int am;
        if (pt.ref == QLatin1String("terrain")) { alt = pt.alt; am = 1; }
        else { alt = *aboveHome(pt, model).v; am = 0; }
        if (alt < 0) {
            why.insert(i, QStringLiteral("it is %1 m below the %2, and a Litchi height is never below it.")
                              .arg(fmt(-alt, 1), am ? QStringLiteral("ground") : QStringLiteral("takeoff point")));
            continue;
        }
        alts.insert(i, qMakePair(alt, am));
        keep.append(i);
    }
    if (keep.size() < 2) {
        for (auto it = why.cbegin(); it != why.cend(); ++it) refused.add(QStringLiteral("Waypoint"), it.value(), model.points[it.key()].where);
        throw tooFew(QStringLiteral("A Litchi mission"), keep.size(), refused);
    }
    noMidDrop(QStringLiteral("A Litchi mission"), model, keep, why);
    for (auto it = why.cbegin(); it != why.cend(); ++it) refused.add(QStringLiteral("Waypoint"), it.value(), model.points[it.key()].where);
    bool keptAmsl = false;
    for (int i : keep) keptAmsl = keptAmsl || model.points[i].ref == QLatin1String("amsl");
    if (keptAmsl) launchNote(model, notes, QStringLiteral("Heights the plan gives above sea level are written above takeoff"));
    if (keep.size() > LITCHI_WAYPOINTS) {
        notes << QStringLiteral("The mission has %1 waypoints. DJI's SDK missions hold 99, and the Litchi Mission Hub may refuse "
                                "a longer one; its current limit is not known.").arg(keep.size());
    }
    QHash<int, double> timeAt, distAt;
    for (const Interval& r : model.intervals) {
        if (r.value > LITCHI_INTERVAL_MAX) {
            refused.add(r.kind == QLatin1String("time") ? QStringLiteral("Photos by time") : QStringLiteral("Photos by distance"),
                        QStringLiteral("every %1%2 is over Litchi's 100, so no photos are written for that run.")
                            .arg(fmt(r.value, 1), r.kind == QLatin1String("time") ? QStringLiteral(" s") : QStringLiteral(" m")),
                        r.from < model.points.size() ? model.points[r.from].where : QString());
            continue;
        }
        for (int k = r.from; k < std::max(r.to, r.from + 1); k++) {
            (r.kind == QLatin1String("time") ? timeAt : distAt).insert(k, r.value);
        }
    }
    QStringList rows;
    for (int j = 0; j < keep.size(); j++) {
        const int i = keep[j];
        Point& pt = model.points[i];
        const Point* next = j + 1 < keep.size() ? &model.points[keep[j + 1]] : nullptr;
        const Point* prev = j ? &model.points[keep[j - 1]] : nullptr;
        const double heading = next ? bearing({pt.lat, pt.lon}, {next->lat, next->lon})
                             : prev ? bearing({prev->lat, prev->lon}, {pt.lat, pt.lon}) : 0;
        QList<QPair<int, QString>> acts;
        for (const Action& a : pt.actions) {
            if (a.kind == QLatin1String("hover")) {
                // A hold longer than one stay goes as several, each at most 32 s.
                // Past sixteen actions they are cut to fifteen below anyway,
                // so a very long hold stops there (any hold length ends).
                double ms = jsRound(a.s * 1000);
                if (ms > LITCHI_STAY_MS) {
                    notes << QStringLiteral("A hold of %1 s (%2) is written as %3 stays of at most 32 s, the longest Litchi has.")
                                 .arg(fmt(a.s, 1), !a.where.isEmpty() ? a.where : pt.where,
                                      jsNumber(std::ceil(ms / LITCHI_STAY_MS)));
                }
                while (ms > 0 && acts.size() <= LITCHI_MAX_ACTIONS) {
                    acts.append(qMakePair(0, QString::number(static_cast<qint64>(std::min(ms, static_cast<double>(LITCHI_STAY_MS))))));
                    ms -= LITCHI_STAY_MS;
                }
            } else if (a.kind == QLatin1String("photo")) {
                acts.append(qMakePair(1, QStringLiteral("0")));
            } else if (a.kind == QLatin1String("video_start")) {
                acts.append(qMakePair(2, QStringLiteral("0")));
            } else if (a.kind == QLatin1String("video_stop")) {
                acts.append(qMakePair(3, QStringLiteral("0")));
            } else if (a.kind == QLatin1String("yaw")) {
                acts.append(qMakePair(4, QString::number(deg359(a.deg))));
            } else if (a.kind == QLatin1String("gimbal")) {
                if (a.pitch < LITCHI_TILT_MIN || a.pitch > LITCHI_TILT_MAX) {
                    refused.add(QStringLiteral("Gimbal pitch"), QStringLiteral("%1 degrees is outside Litchi's -90 to 30.").arg(fmt(a.pitch, 1)),
                                !a.where.isEmpty() ? a.where : pt.where);
                    continue;
                }
                acts.append(qMakePair(5, jsNumber(roundTo(a.pitch, 1))));
            }
        }
        if (acts.size() > LITCHI_MAX_ACTIONS) {
            refused.add(QStringLiteral("Actions past the fifteenth at one waypoint"), QStringLiteral("a Litchi waypoint holds fifteen actions."), pt.where);
            acts = acts.mid(0, LITCHI_MAX_ACTIONS);
        }
        while (acts.size() < LITCHI_MAX_ACTIONS) acts.append(qMakePair(-1, QStringLiteral("0")));
        double speed = 0;
        if (pt.speedOut) {
            if (*pt.speedOut > LITCHI_MAX_SPEED) {
                refused.add(QStringLiteral("Waypoint speed"),
                            QStringLiteral("%1 m/s is over Litchi's 15 m/s, so the mission's cruising speed is used.").arg(fmt(*pt.speedOut, 1)), pt.where);
            } else {
                speed = *pt.speedOut;
            }
        }
        if (pt.spline) {
            refused.add(QStringLiteral("Curved path (spline)"),
                        QStringLiteral("Litchi's curved turns are its path mode, set for the whole mission; this file writes a curve size of 0 at each waypoint."),
                        pt.where);
        }
        QStringList poiCols = {QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0")};
        int gm = 0;
        if (pt.poi) {
            const double pa = pt.poi->ref == QLatin1String("amsl") ? pt.poi->alt - model.home->alt : pt.poi->alt;
            const int pm = pt.poi->ref == QLatin1String("terrain") ? 1 : 0;
            if (pa < 0) {
                refused.add(QStringLiteral("Region of interest"),
                            QStringLiteral("it is %1 m below the takeoff point, and a Litchi point of interest is never below it.").arg(fmt(-pa, 1)),
                            pt.poi->where);
            } else {
                if (pa == 0 && !pt.poi->zeroSaid) {
                    pt.poi->zeroSaid = true;
                    notes << QStringLiteral("The point of interest (%1) is written at 0 m, %2, as the plan gives it.")
                                 .arg(pt.poi->where, pm ? QStringLiteral("on the ground") : QStringLiteral("the height of the takeoff point"));
                }
                poiCols = {jsFixed(pt.poi->lat, 8), jsFixed(pt.poi->lon, 8), fmt(pa, 2), QString::number(pm)};
                gm = 1;
            }
        }
        const QString ti = timeAt.contains(i) ? fmt(timeAt.value(i), 2) : QStringLiteral("-1");
        const QString di = distAt.contains(i) ? fmt(distAt.value(i), 2) : QStringLiteral("-1");
        QStringList row = {jsFixed(pt.lat, 8), jsFixed(pt.lon, 8), fmt(alts.value(i).first, 2), QString::number(deg359(heading)),
                           QStringLiteral("0"), QStringLiteral("0"), QString::number(gm), QStringLiteral("0")};
        for (const auto& a : acts) row << QString::number(a.first) << a.second;
        row << QString::number(alts.value(i).second) << fmt(speed, 2);
        row << poiCols;
        row << ti << di;
        rows << row.join(QLatin1Char(','));
    }
    bool anyPoi = false;
    for (const Point& p : model.points) anyPoi = anyPoi || p.poi;
    if (anyPoi) {
        refused.add(QStringLiteral("Aircraft facing the region of interest"),
                    QStringLiteral("Litchi sets the heading mode for the whole mission in its own settings; the file has the point and aims the gimbal at it."));
    }
    if (model.takeoff) {
        refused.add(QStringLiteral("Takeoff"), QStringLiteral("a Litchi mission file has no takeoff; the pilot takes off before starting it."), model.takeoff->where);
    }
    if (model.finish != QLatin1String("none")) {
        refused.add(finishWhat(model.finish), QStringLiteral("Litchi sets the finish action in the mission's settings, not in the file."));
    }
    if (model.speed && *model.speed != 0) {
        notes << QStringLiteral("The plan's flying speed is %1 m/s; set the cruising speed in Litchi.").arg(fmt(*model.speed, 1));
    }
    Result r;
    r.ok = true;
    r.filename = fileStem(opt.name) + QStringLiteral(".csv");
    r.bytes = (litchiHeader() + QLatin1Char('\n') + rows.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    r.refused = refused.list();
    r.notes = notes;
    return r;
}

void putU16(QByteArray& b, int at, quint32 v) { b[at] = char(v & 0xFF); b[at + 1] = char((v >> 8) & 0xFF); }
void putU32(QByteArray& b, int at, quint32 v) { putU16(b, at, v & 0xFFFF); putU16(b, at + 2, (v >> 16) & 0xFFFF); }

} // namespace

// ---- public ---------------------------------------------------------------

const QList<DjiModel>& djiModels()
{
    // The aircraft and camera the file names (Common Elements, wpml:droneInfo
    // and wpml:payloadInfo); `pitch` is the gimbal's published pitch range
    // (orientedShoot for the M30, M3E, M3T, M3D and M3TD; accurateShoot for
    // the M300 and M350); none is published for the M3M.
    static const QList<DjiModel> m = {
        {QStringLiteral("m30"), QStringLiteral("Matrice 30"), 67, 0, 52, QStringLiteral("wide,zoom"), true, -120, 45, false},
        {QStringLiteral("m30t"), QStringLiteral("Matrice 30T"), 67, 1, 53, QStringLiteral("wide,zoom,ir"), true, -120, 45, false},
        {QStringLiteral("m3e"), QStringLiteral("Mavic 3 Enterprise (3E)"), 77, 0, 66, QStringLiteral("visible"), true, -90, 35, false},
        {QStringLiteral("m3t"), QStringLiteral("Mavic 3 Thermal (3T)"), 77, 1, 67, QStringLiteral("visible,ir"), true, -90, 35, false},
        {QStringLiteral("m3m"), QStringLiteral("Mavic 3 Multispectral (3M)"), 77, 2, 68, QStringLiteral("visible,narrow_band"), false, 0, 0, false},
        {QStringLiteral("m3d"), QStringLiteral("Matrice 3D"), 91, 0, 80, QStringLiteral("visible"), true, -90, 30, true},
        {QStringLiteral("m3td"), QStringLiteral("Matrice 3TD"), 91, 1, 81, QStringLiteral("visible,ir"), true, -90, 30, true},
        {QStringLiteral("m350-h20"), QStringLiteral("Matrice 350 RTK with Zenmuse H20"), 89, -1, 42, QStringLiteral("wide,zoom"), true, -120, 45, false},
        {QStringLiteral("m350-h20t"), QStringLiteral("Matrice 350 RTK with Zenmuse H20T"), 89, -1, 43, QStringLiteral("wide,zoom,ir"), true, -120, 45, false},
        {QStringLiteral("m350-h20n"), QStringLiteral("Matrice 350 RTK with Zenmuse H20N"), 89, -1, 61, QStringLiteral("wide,zoom,ir"), true, -120, 45, false},
        {QStringLiteral("m350-h30"), QStringLiteral("Matrice 350 RTK with Zenmuse H30"), 89, -1, 82, QStringLiteral("wide,zoom"), true, -120, 45, false},
        {QStringLiteral("m350-h30t"), QStringLiteral("Matrice 350 RTK with Zenmuse H30T"), 89, -1, 83, QStringLiteral("wide,zoom,ir"), true, -120, 45, false},
        {QStringLiteral("m300-h20"), QStringLiteral("Matrice 300 RTK with Zenmuse H20"), 60, -1, 42, QStringLiteral("wide,zoom"), true, -120, 45, false},
        {QStringLiteral("m300-h20t"), QStringLiteral("Matrice 300 RTK with Zenmuse H20T"), 60, -1, 43, QStringLiteral("wide,zoom,ir"), true, -120, 45, false},
        {QStringLiteral("m300-h20n"), QStringLiteral("Matrice 300 RTK with Zenmuse H20N"), 60, -1, 61, QStringLiteral("wide,zoom,ir"), true, -120, 45, false},
        {QStringLiteral("m300-h30"), QStringLiteral("Matrice 300 RTK with Zenmuse H30"), 60, -1, 82, QStringLiteral("wide,zoom"), true, -120, 45, false},
        {QStringLiteral("m300-h30t"), QStringLiteral("Matrice 300 RTK with Zenmuse H30T"), 60, -1, 83, QStringLiteral("wide,zoom,ir"), true, -120, 45, false},
    };
    return m;
}

QStringList formatKeys()
{
    return {QStringLiteral("kmz"), QStringLiteral("kml"), QStringLiteral("csv")};
}

QString refusalText(const Refusal& r)
{
    QString at;
    if (!r.where.isEmpty()) {
        at = QStringLiteral(" (") + r.where.mid(0, 12).join(QStringLiteral("; "))
            + (r.where.size() > 12 ? QStringLiteral("; and %1 more").arg(r.where.size() - 12) : QString()) + QLatin1Char(')');
    }
    return r.what + at + QStringLiteral(": ") + r.why;
}

QList<int> itemNumbers(const QJsonArray& items)
{
    QList<int> out;
    int seq = 1;
    for (const QJsonValue& it : items) {
        out.append(seq);
        seq += seqSpan(it);
    }
    return out;
}

Result exportAs(const QString& format, const QJsonObject& plan, const Options& opt)
{
    try {
        if (format == QLatin1String("kmz")) return wpmlKmz(plan, opt);
        if (format == QLatin1String("kml")) return kmlRoute(plan, opt);
        if (format == QLatin1String("csv")) return litchiCsv(plan, opt);
        Result r;
        r.error = QStringLiteral("GC has no export called %1.").arg(format);
        return r;
    } catch (const Fail& f) {
        Result r;
        r.error = f.message;
        r.refused = f.refused;
        return r;
    }
}

quint32 crc32(const QByteArray& data)
{
    static quint32 table[256];
    static bool built = false;
    if (!built) {
        for (quint32 n = 0; n < 256; n++) {
            quint32 c = n;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[n] = c;
        }
        built = true;
    }
    quint32 c = 0xFFFFFFFFu;
    for (const char ch : data) c = table[(c ^ static_cast<quint8>(ch)) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/// A store-only ZIP (PKWARE APPNOTE.TXT 6.3.x, sections 4.3 and 4.4): every
/// entry stored (method 0), no data descriptors, names in UTF-8 (flag bit 11).
QByteArray zipStore(const QList<QPair<QString, QByteArray>>& files, qint64 whenMs)
{
    const QDateTime d = QDateTime::fromMSecsSinceEpoch(whenMs >= 0 ? whenMs : QDateTime::currentMSecsSinceEpoch(), QTimeZone::UTC);
    const quint32 dosTime = (static_cast<quint32>(d.time().hour()) << 11) | (static_cast<quint32>(d.time().minute()) << 5)
                          | (static_cast<quint32>(d.time().second()) >> 1);
    const quint32 dosDate = (static_cast<quint32>(std::max(0, d.date().year() - 1980)) << 9)
                          | (static_cast<quint32>(d.date().month()) << 5) | static_cast<quint32>(d.date().day());
    QByteArray parts, central;
    quint32 off = 0;
    for (const auto& f : files) {
        const QByteArray name = f.first.toUtf8();
        const QByteArray& data = f.second;
        const quint32 crc = crc32(data);
        QByteArray h(30, '\0');
        putU32(h, 0, 0x04034b50); putU16(h, 4, 20); putU16(h, 6, 0x0800);
        putU16(h, 8, 0); putU16(h, 10, dosTime); putU16(h, 12, dosDate);
        putU32(h, 14, crc); putU32(h, 18, data.size()); putU32(h, 22, data.size());
        putU16(h, 26, name.size()); putU16(h, 28, 0);
        QByteArray c(46, '\0');
        putU32(c, 0, 0x02014b50); putU16(c, 4, 20); putU16(c, 6, 20);
        putU16(c, 8, 0x0800); putU16(c, 10, 0); putU16(c, 12, dosTime);
        putU16(c, 14, dosDate); putU32(c, 16, crc); putU32(c, 20, data.size());
        putU32(c, 24, data.size()); putU16(c, 28, name.size()); putU16(c, 30, 0);
        putU16(c, 32, 0); putU16(c, 34, 0); putU16(c, 36, 0);
        putU32(c, 38, 0); putU32(c, 42, off);
        parts += h + name + data;
        central += c + name;
        off += 30 + name.size() + data.size();
    }
    QByteArray e(22, '\0');
    putU32(e, 0, 0x06054b50); putU16(e, 4, 0); putU16(e, 6, 0);
    putU16(e, 8, files.size()); putU16(e, 10, files.size());
    putU32(e, 12, central.size()); putU32(e, 16, off); putU16(e, 20, 0);
    return parts + central + e;
}

double jsRound(double v)
{
    if (!std::isfinite(v)) return v;
    double r = std::floor(v);
    if (v - r >= 0.5) r += 1;
    return r;
}

QString jsNumber(double v)
{
    if (std::isnan(v)) return QStringLiteral("NaN");
    if (std::isinf(v)) return v > 0 ? QStringLiteral("Infinity") : QStringLiteral("-Infinity");
    if (v == 0) return QStringLiteral("0");
    char buf[512];
    const double a = std::fabs(v);
    if (a >= 1e21 || a < 1e-6) {
        // JavaScript writes these with an exponent: 1e+21, 1.5e-7.
        const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::scientific);
        QString s = QString::fromLatin1(buf, static_cast<int>(res.ptr - buf));
        const int e = s.indexOf(QLatin1Char('e'));
        QString mant = s.left(e), exp = s.mid(e + 1);
        const QChar sign = exp.at(0);
        exp = exp.mid(1);
        while (exp.size() > 1 && exp.startsWith(QLatin1Char('0'))) exp.remove(0, 1);
        return mant + QLatin1Char('e') + sign + exp;
    }
    const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed);
    return QString::fromLatin1(buf, static_cast<int>(res.ptr - buf));
}

QString jsFixed(double v, int digits)
{
    if (std::isnan(v)) return QStringLiteral("NaN");
    if (v == 0) v = 0;     // -0 is written 0
    char buf[512];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, digits);
    return QString::fromLatin1(buf, static_cast<int>(res.ptr - buf));
}

QString fileStem(const QString& name)
{
    static const QRegularExpression bad(QStringLiteral("[^A-Za-z0-9 _.-]+"));
    static const QRegularExpression lead(QStringLiteral("^[.\\s]+"));
    QString s = name.trimmed();
    s.replace(bad, QStringLiteral("_"));
    s.replace(lead, QString());
    s = s.left(80);
    return s.isEmpty() ? QStringLiteral("mission") : s;
}

} // namespace DjiRouteExport
