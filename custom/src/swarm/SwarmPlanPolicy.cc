/****************************************************************************
 *
 * RotorLab GC (G117): swarm planning, the rules and the words.
 *
 ****************************************************************************/

#include "SwarmPlanPolicy.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonValue>

#include "MAVLinkLib.h"
#include "QGCMAVLink.h"

namespace SwarmPlan {

namespace {

QString tr(const char *text)
{
    return QCoreApplication::translate("SwarmPlan", text);
}

constexpr double kEarthRadiusM = 6371000.0;
constexpr double kPi = 3.14159265358979323846;

QString firmwareWords(int autopilot)
{
    switch (QGCMAVLink::firmwareClass(static_cast<MAV_AUTOPILOT>(autopilot))) {
    case QGCMAVLink::FirmwareClassPX4:
        return QStringLiteral("PX4");
    case QGCMAVLink::FirmwareClassArduPilot:
        return QStringLiteral("ArduPilot");
    default:
        return tr("generic");
    }
}

QString vehicleWords(int mavType)
{
    return QGCMAVLink::vehicleClassToUserVisibleString(QGCMAVLink::vehicleClass(static_cast<MAV_TYPE>(mavType))).toLower();
}

bool isGlobalFrame(int frame)
{
    return frame == MAV_FRAME_GLOBAL || frame == MAV_FRAME_GLOBAL_INT;
}

bool isRelativeFrame(int frame)
{
    return frame == MAV_FRAME_GLOBAL_RELATIVE_ALT || frame == MAV_FRAME_GLOBAL_RELATIVE_ALT_INT;
}

bool isTerrainFrame(int frame)
{
    return frame == MAV_FRAME_GLOBAL_TERRAIN_ALT || frame == MAV_FRAME_GLOBAL_TERRAIN_ALT_INT;
}

bool hasLatLon(const Item &item)
{
    return std::isfinite(item.lat) && std::isfinite(item.lon) && !(item.lat == 0.0 && item.lon == 0.0);
}

bool isTakeoff(int command)
{
    return command == MAV_CMD_NAV_TAKEOFF || command == MAV_CMD_NAV_VTOL_TAKEOFF;
}

/// A point on a path in one frame: meters east and north of a reference, and
/// altitude above mean sea level.
struct Point {
    double x = 0;
    double y = 0;
    double z = 0;
    int    seq = 0;
};

struct Path {
    bool         checked = true;
    QString      why;               ///< why not, when !checked
    QList<Point> points;            ///< in latitude/longitude until projected
    QList<double> lats;
    QList<double> lons;
    bool         takeoffKnown = false;
    double       takeoffLat = 0;
    double       takeoffLon = 0;
    bool         allRelative = false;   ///< every path item is relative to home
};

Path buildPath(const Track &t)
{
    Path p;
    p.why = frameProblem(t);
    p.checked = p.why.isEmpty();
    int pathItems = 0;
    int relativeItems = 0;
    for (const Item &item : t.items) {
        if (isPathCommand(item.command)) {
            ++pathItems;
            relativeItems += isRelativeFrame(item.frame) ? 1 : 0;
        }
    }
    p.allRelative = pathItems > 0 && relativeItems == pathItems;

    double lastLat = std::nan("");
    double lastLon = std::nan("");
    if (t.homeValid) {
        lastLat = t.homeLat;
        lastLon = t.homeLon;
        p.takeoffKnown = true;
        p.takeoffLat = t.homeLat;
        p.takeoffLon = t.homeLon;
        if (std::isfinite(t.homeAltAmsl)) {
            Point h;
            h.z = t.homeAltAmsl;
            h.seq = 0;
            p.points << h;
            p.lats << t.homeLat;
            p.lons << t.homeLon;
        }
    }
    for (const Item &item : t.items) {
        if (!isPathCommand(item.command)) {
            continue;
        }
        double lat = item.lat;
        double lon = item.lon;
        if (!hasLatLon(item)) {
            // A takeoff or land with no position climbs or descends where the
            // aircraft is.
            if (!std::isfinite(lastLat)) {
                continue;
            }
            lat = lastLat;
            lon = lastLon;
        }
        if (!p.takeoffKnown && isTakeoff(item.command)) {
            p.takeoffKnown = true;
            p.takeoffLat = lat;
            p.takeoffLon = lon;
        }
        lastLat = lat;
        lastLon = lon;
        if (!p.checked) {
            continue;
        }
        Point pt;
        pt.z = isRelativeFrame(item.frame) ? t.homeAltAmsl + item.alt : item.alt;
        pt.seq = item.seq;
        p.points << pt;
        p.lats << lat;
        p.lons << lon;
    }
    if (!p.takeoffKnown && !p.lats.isEmpty()) {
        p.takeoffKnown = true;
        p.takeoffLat = p.lats.first();
        p.takeoffLon = p.lons.first();
    }
    return p;
}

void project(double lat, double lon, double lat0, double lon0, double &x, double &y)
{
    const double rad = kPi / 180.0;
    x = (lon - lon0) * rad * kEarthRadiusM * std::cos(lat0 * rad);
    y = (lat - lat0) * rad * kEarthRadiusM;
}

double horizontalDistance(double latA, double lonA, double latB, double lonB)
{
    double x = 0;
    double y = 0;
    project(latB, lonB, latA, lonA, x, y);
    return std::hypot(x, y);
}

/// Closest horizontal distance between two segments in the plane.
double pointSegment(double px, double py, double ax, double ay, double bx, double by)
{
    const double dx = bx - ax;
    const double dy = by - ay;
    const double len2 = dx * dx + dy * dy;
    double t = 0;
    if (len2 > 0) {
        t = qBound(0.0, ((px - ax) * dx + (py - ay) * dy) / len2, 1.0);
    }
    return std::hypot(px - (ax + t * dx), py - (ay + t * dy));
}

double cross(double ax, double ay, double bx, double by)
{
    return ax * by - ay * bx;
}

double segmentSegment2d(const Point &a0, const Point &a1, const Point &b0, const Point &b1)
{
    const double rx = a1.x - a0.x;
    const double ry = a1.y - a0.y;
    const double sx = b1.x - b0.x;
    const double sy = b1.y - b0.y;
    const double denom = cross(rx, ry, sx, sy);
    if (denom != 0) {
        const double t = cross(b0.x - a0.x, b0.y - a0.y, sx, sy) / denom;
        const double u = cross(b0.x - a0.x, b0.y - a0.y, rx, ry) / denom;
        if (t >= 0 && t <= 1 && u >= 0 && u <= 1) {
            return 0;
        }
    }
    return std::min({ pointSegment(a0.x, a0.y, b0.x, b0.y, b1.x, b1.y),
                      pointSegment(a1.x, a1.y, b0.x, b0.y, b1.x, b1.y),
                      pointSegment(b0.x, b0.y, a0.x, a0.y, a1.x, a1.y),
                      pointSegment(b1.x, b1.y, a0.x, a0.y, a1.x, a1.y) });
}

struct Closest {
    double score = std::numeric_limits<double>::infinity();     ///< max(h / H, v / V)
    double h = 0;
    double v = 0;
    double s = 0;       ///< where on segment a, 0..1
};

/// The place on two segments where max(horizontal / H, vertical / V) is
/// smallest. That function is convex over the unit square (a norm of an
/// affine map, and the absolute value of an affine map), so a nested
/// ternary search finds its minimum.
Closest closestOnSegments(const Point &a0, const Point &a1, const Point &b0, const Point &b1, const Limits &limits)
{
    const auto eval = [&](double s, double t, double &h, double &v) {
        const double ax = a0.x + s * (a1.x - a0.x);
        const double ay = a0.y + s * (a1.y - a0.y);
        const double az = a0.z + s * (a1.z - a0.z);
        const double bx = b0.x + t * (b1.x - b0.x);
        const double by = b0.y + t * (b1.y - b0.y);
        const double bz = b0.z + t * (b1.z - b0.z);
        h = std::hypot(ax - bx, ay - by);
        v = std::fabs(az - bz);
        return std::max(h / limits.horizontalM, v / limits.verticalM);
    };
    constexpr int kIterations = 48;
    const auto inner = [&](double t, double &bestS) {
        double lo = 0;
        double hi = 1;
        double h = 0;
        double v = 0;
        for (int i = 0; i < kIterations; ++i) {
            const double m1 = lo + (hi - lo) / 3;
            const double m2 = hi - (hi - lo) / 3;
            if (eval(m1, t, h, v) <= eval(m2, t, h, v)) {
                hi = m2;
            } else {
                lo = m1;
            }
        }
        bestS = (lo + hi) / 2;
        return eval(bestS, t, h, v);
    };
    double lo = 0;
    double hi = 1;
    double s = 0;
    for (int i = 0; i < kIterations; ++i) {
        const double m1 = lo + (hi - lo) / 3;
        const double m2 = hi - (hi - lo) / 3;
        if (inner(m1, s) <= inner(m2, s)) {
            hi = m2;
        } else {
            lo = m1;
        }
    }
    const double t = (lo + hi) / 2;
    Closest c;
    (void) inner(t, c.s);
    c.score = eval(c.s, t, c.h, c.v);
    return c;
}

QString meters(double m)
{
    return QString::number(qRound(m));
}

} // namespace

// ---------------------------------------------------------------- assignment

PlanInfo readPlan(const QJsonObject &plan)
{
    PlanInfo info;
    if (plan.value(QStringLiteral("fileType")).toString() != QStringLiteral("Plan")) {
        info.error = tr("This is not a QGC plan file.");
        return info;
    }
    const QJsonObject mission = plan.value(QStringLiteral("mission")).toObject();
    if (mission.isEmpty() || !mission.contains(QStringLiteral("firmwareType"))) {
        info.error = tr("The plan has no mission in it.");
        return info;
    }
    if (!mission.contains(QStringLiteral("vehicleType"))) {
        info.error = tr("The plan does not say which vehicle type it is for.");
        return info;
    }
    info.firmware = mission.value(QStringLiteral("firmwareType")).toInt();
    info.vehicleType = mission.value(QStringLiteral("vehicleType")).toInt();
    info.ok = true;
    return info;
}

QString typeMismatch(const QString &aircraftName, int planFirmware, int planVehicleType,
                     int vehicleFirmware, int vehicleType, bool vehicleVtolCapable)
{
    const bool firmwareMatches = QGCMAVLink::firmwareClass(static_cast<MAV_AUTOPILOT>(planFirmware))
                                 == QGCMAVLink::firmwareClass(static_cast<MAV_AUTOPILOT>(vehicleFirmware));
    const QGCMAVLink::VehicleClass_t planClass = QGCMAVLink::vehicleClass(static_cast<MAV_TYPE>(planVehicleType));
    const QGCMAVLink::VehicleClass_t vehicleClass = QGCMAVLink::vehicleClass(static_cast<MAV_TYPE>(vehicleType));
    // As MissionController::planVehicleClassMatches: a VTOL plan on a plane
    // that is VTOL capable (ArduPlane QuadPlane) matches.
    const bool classMatches = planClass == vehicleClass
                              || (planClass == QGCMAVLink::VehicleClassVTOL
                                  && vehicleClass == QGCMAVLink::VehicleClassFixedWing && vehicleVtolCapable);
    if (firmwareMatches && classMatches) {
        return QString();
    }
    return tr("Plan is for a %1 %2; %3 is a %4 %5. Not uploaded until the plan is changed.")
        .arg(firmwareWords(planFirmware), vehicleWords(planVehicleType), aircraftName,
             firmwareWords(vehicleFirmware), vehicleWords(vehicleType));
}

// ---------------------------------------------------------------- upload

QString uploadWord(Upload upload)
{
    switch (upload) {
    case Upload::None:      return tr("not uploaded");
    case Upload::Uploading: return tr("uploading");
    case Upload::Uploaded:  return tr("uploaded");
    case Upload::Refused:   return tr("refused");
    case Upload::NoAnswer:  return tr("no answer");
    case Upload::Failed:    return tr("failed");
    case Upload::NotSent:   return tr("not sent");
    }
    return QString();
}

QString uploadingText(const QString &aircraftName)
{
    return tr("Uploading to %1").arg(aircraftName);
}

// ---------------------------------------------------------------- spacing

bool isPathCommand(int command)
{
    switch (command) {
    case MAV_CMD_NAV_WAYPOINT:
    case MAV_CMD_NAV_LOITER_UNLIM:
    case MAV_CMD_NAV_LOITER_TURNS:
    case MAV_CMD_NAV_LOITER_TIME:
    case MAV_CMD_NAV_LAND:
    case MAV_CMD_NAV_TAKEOFF:
    case MAV_CMD_NAV_LOITER_TO_ALT:
    case MAV_CMD_NAV_SPLINE_WAYPOINT:
    case MAV_CMD_NAV_VTOL_TAKEOFF:
    case MAV_CMD_NAV_VTOL_LAND:
    case MAV_CMD_NAV_PAYLOAD_PLACE:
        return true;
    default:
        return false;
    }
}

QString frameProblem(const Track &track)
{
    for (const Item &item : track.items) {
        if (!isPathCommand(item.command)) {
            continue;
        }
        if (isGlobalFrame(item.frame)) {
            continue;
        }
        if (isRelativeFrame(item.frame)) {
            if (!std::isfinite(track.homeAltAmsl)) {
                return tr("%1 uses altitude above home and its home altitude is not known").arg(track.name);
            }
            continue;
        }
        if (isTerrainFrame(item.frame)) {
            return tr("%1 uses altitude above terrain, and GC has no terrain data for this check").arg(track.name);
        }
        return tr("%1 item %2 uses altitude frame %3").arg(track.name).arg(item.seq).arg(item.frame);
    }
    return QString();
}

QString closeText(const QString &a, const QString &b, double horizontalM, double verticalM, int nearSeq)
{
    const QString where = nearSeq <= 0
        ? tr("near the launch point of %1").arg(a)
        : tr("near waypoint %1 of %2").arg(nearSeq).arg(a);
    if (horizontalM < 0.5) {
        return tr("%1 and %2 paths cross horizontally and come within %3 m vertically %4. Check altitude bands or timing.")
            .arg(a, b, meters(verticalM), where);
    }
    return tr("%1 and %2 paths come within %3 m horizontally and %4 m vertically %5. Check altitude bands or timing.")
        .arg(a, b, meters(horizontalM), meters(verticalM), where);
}

QString takeoffText(const QString &a, const QString &b, double horizontalM)
{
    return tr("%1 and %2 take off within %3 m of each other. Check takeoff order and spacing.")
        .arg(a, b, meters(horizontalM));
}

QString notCheckedText(const QString &a, const QString &b, const QString &why)
{
    return tr("%1 and %2 paths not checked: altitude frame. %3.").arg(a, b, why);
}

QString returnNotCheckedText(const QString &a, const QString &b, const QStringList &returning)
{
    return tr("%1 and %2 return paths not checked: %3 %4 with return to launch, and the return altitude is not in the plan.")
        .arg(a, b, returning.join(tr(" and ")), returning.size() > 1 ? tr("end") : tr("ends"));
}

bool endsWithReturn(const QList<Item> &items)
{
    for (int i = items.size() - 1; i >= 0; --i) {
        const int cmd = items.at(i).command;
        if (cmd == MAV_CMD_NAV_RETURN_TO_LAUNCH) {
            return true;
        }
        if (isPathCommand(cmd)) {
            return false;
        }
    }
    return false;
}

QList<Finding> checkSpacing(const QList<Track> &tracks, const Limits &limits)
{
    QList<Finding> out;
    QList<Path> paths;
    for (const Track &t : tracks) {
        paths << buildPath(t);
    }
    for (int i = 0; i < tracks.size(); ++i) {
        for (int j = i + 1; j < tracks.size(); ++j) {
            const Path &pa = paths.at(i);
            const Path &pb = paths.at(j);

            // Takeoff points: horizontal only, so checked whatever the frames.
            if (pa.takeoffKnown && pb.takeoffKnown) {
                const double d = horizontalDistance(pa.takeoffLat, pa.takeoffLon, pb.takeoffLat, pb.takeoffLon);
                if (d <= limits.horizontalM) {
                    Finding f;
                    f.kind = Finding::Kind::SharedTakeoff;
                    f.a = i;
                    f.b = j;
                    f.horizontalM = d;
                    f.text = takeoffText(tracks.at(i).name, tracks.at(j).name, d);
                    out << f;
                }
            }

            QStringList returning;
            if (endsWithReturn(tracks.at(i).items)) {
                returning << tracks.at(i).name;
            }
            if (endsWithReturn(tracks.at(j).items)) {
                returning << tracks.at(j).name;
            }
            if (!returning.isEmpty()) {
                Finding f;
                f.kind = Finding::Kind::ReturnNotChecked;
                f.a = i;
                f.b = j;
                f.text = returnNotCheckedText(tracks.at(i).name, tracks.at(j).name, returning);
                out << f;
            }

            if (!pa.checked || !pb.checked) {
                Finding f;
                f.kind = Finding::Kind::NotChecked;
                f.a = i;
                f.b = j;
                f.text = notCheckedText(tracks.at(i).name, tracks.at(j).name, !pa.checked ? pa.why : pb.why);
                out << f;
                continue;
            }
            if (pa.points.isEmpty() || pb.points.isEmpty()) {
                continue;
            }

            // One plane for both paths, centered on the first point of a.
            const double lat0 = pa.lats.first();
            const double lon0 = pa.lons.first();
            QList<Point> a = pa.points;
            QList<Point> b = pb.points;
            for (int k = 0; k < a.size(); ++k) {
                project(pa.lats.at(k), pa.lons.at(k), lat0, lon0, a[k].x, a[k].y);
            }
            for (int k = 0; k < b.size(); ++k) {
                project(pb.lats.at(k), pb.lons.at(k), lat0, lon0, b[k].x, b[k].y);
            }
            // A path of one point is a segment of no length.
            if (a.size() == 1) {
                a << a.first();
            }
            if (b.size() == 1) {
                b << b.first();
            }

            // Both relative to their own homes: the home altitudes come from
            // GPS, so their difference widens the vertical test.
            Limits pairLimits = limits;
            if (pa.allRelative && pb.allRelative && std::isfinite(tracks.at(i).homeAltAmsl)
                && std::isfinite(tracks.at(j).homeAltAmsl)) {
                pairLimits.verticalM += std::fabs(tracks.at(i).homeAltAmsl - tracks.at(j).homeAltAmsl);
            }
            Closest best;
            int bestSeq = 0;
            for (int ka = 0; ka + 1 < a.size(); ++ka) {
                for (int kb = 0; kb + 1 < b.size(); ++kb) {
                    // Cheap horizontal test first; most pairs end here.
                    if (segmentSegment2d(a[ka], a[ka + 1], b[kb], b[kb + 1]) > pairLimits.horizontalM) {
                        continue;
                    }
                    const Closest c = closestOnSegments(a[ka], a[ka + 1], b[kb], b[kb + 1], pairLimits);
                    if (c.score < best.score) {
                        best = c;
                        bestSeq = c.s < 0.5 ? a[ka].seq : a[ka + 1].seq;
                    }
                }
            }
            // A small tolerance for the search, so a pair right on a limit is reported.
            if (best.score <= 1.0 + 1e-6) {
                Finding f;
                f.kind = Finding::Kind::Close;
                f.a = i;
                f.b = j;
                f.horizontalM = best.h;
                f.verticalM = best.v;
                f.nearSeq = bestSeq;
                f.text = closeText(tracks.at(i).name, tracks.at(j).name, best.h, best.v, bestSeq);
                out << f;
            }
        }
    }
    return out;
}

// ---------------------------------------------------------------- summary words

int waypointCount(const QList<Item> &items)
{
    int n = 0;
    for (const Item &item : items) {
        if (isPathCommand(item.command)) {
            ++n;
        }
    }
    return n;
}

QString takeoffWords(const QList<Item> &items)
{
    for (const Item &item : items) {
        if (isTakeoff(item.command)) {
            if (isRelativeFrame(item.frame)) {
                return tr("Takeoff to %1 m above home").arg(meters(item.alt));
            }
            if (isTerrainFrame(item.frame)) {
                return tr("Takeoff to %1 m above terrain").arg(meters(item.alt));
            }
            return tr("Takeoff to %1 m above mean sea level").arg(meters(item.alt));
        }
    }
    return tr("No takeoff item");
}

QString endWords(const QList<Item> &items)
{
    for (int i = items.size() - 1; i >= 0; --i) {
        const Item &item = items.at(i);
        if (item.command == MAV_CMD_NAV_RETURN_TO_LAUNCH) {
            return tr("Return to launch");
        }
        if (item.command == MAV_CMD_NAV_LAND || item.command == MAV_CMD_NAV_VTOL_LAND) {
            return tr("Land");
        }
        if (isPathCommand(item.command)) {
            return tr("Ends at item %1 (no land or return item)").arg(item.seq);
        }
    }
    return tr("No end action in the plan");
}

} // namespace SwarmPlan
