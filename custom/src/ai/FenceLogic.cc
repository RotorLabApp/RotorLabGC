#include "FenceLogic.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>

#include <algorithm>
#include <cmath>

namespace RlFence {

namespace {

constexpr double kEps = 1e-9;
constexpr double kDistSlackM = 0.05;

double cross(const Ned &o, const Ned &a, const Ned &b)
{
    return (a.north - o.north) * (b.east - o.east) - (a.east - o.east) * (b.north - o.north);
}

bool segmentsCross(const Ned &p1, const Ned &p2, const Ned &p3, const Ned &p4)
{
    const double d1 = cross(p3, p4, p1);
    const double d2 = cross(p3, p4, p2);
    const double d3 = cross(p1, p2, p3);
    const double d4 = cross(p1, p2, p4);
    if (((d1 > kEps && d2 < -kEps) || (d1 < -kEps && d2 > kEps)) &&
        ((d3 > kEps && d4 < -kEps) || (d3 < -kEps && d4 > kEps))) {
        return true;
    }
    auto onSeg = [](const Ned &a, const Ned &b, const Ned &p) {
        return std::min(a.north, b.north) - kEps <= p.north && p.north <= std::max(a.north, b.north) + kEps &&
               std::min(a.east, b.east) - kEps <= p.east && p.east <= std::max(a.east, b.east) + kEps;
    };
    if (std::fabs(d1) <= kEps && onSeg(p3, p4, p1)) return true;
    if (std::fabs(d2) <= kEps && onSeg(p3, p4, p2)) return true;
    if (std::fabs(d3) <= kEps && onSeg(p1, p2, p3)) return true;
    if (std::fabs(d4) <= kEps && onSeg(p1, p2, p4)) return true;
    return false;
}

double distPointSegment(const Ned &p, const Ned &a, const Ned &b)
{
    const double dn = b.north - a.north, de = b.east - a.east;
    const double len2 = dn * dn + de * de;
    double t = len2 > 0 ? ((p.north - a.north) * dn + (p.east - a.east) * de) / len2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    const double qn = a.north + t * dn, qe = a.east + t * de;
    return std::hypot(p.north - qn, p.east - qe);
}

double distPointRing(const Ned &p, const QList<Ned> &r)
{
    double best = 1e300;
    for (int i = 0; i < r.size(); ++i) {
        best = std::min(best, distPointSegment(p, r[i], r[(i + 1) % r.size()]));
    }
    return best;
}

bool pointInRing(const Ned &p, const QList<Ned> &r)
{
    bool in = false;
    for (int i = 0, j = r.size() - 1; i < r.size(); j = i++) {
        if (((r[i].east > p.east) != (r[j].east > p.east)) &&
            (p.north < (r[j].north - r[i].north) * (p.east - r[i].east) / (r[j].east - r[i].east) + r[i].north)) {
            in = !in;
        }
    }
    return in;
}

bool fail(QString *why, const QString &text)
{
    if (why) *why = text;
    return false;
}

} // namespace

bool insetFor(Stack stack, int fenceAction, Inset *out)
{
    Inset v;
    if (stack == Stack::ArduCopter && (fenceAction == 1 || fenceAction == 4)) {
        v = {32.0, 5.0};
    } else if (stack == Stack::Px4 && fenceAction == 3) {
        v = {41.0, 8.0};
    } else if (stack == Stack::Px4 && fenceAction == 2) {
        v = {43.0, 8.0};
    } else {
        return false;
    }
    if (out) *out = v;
    return true;
}

QString planningValueNote()
{
    return QStringLiteral("These insets are planning values from simulator runs. They are not a limit and not a "
                          "guarantee: the aircraft can pass the fence before it stops. Draw the boundary you must "
                          "not cross; the aircraft's fence is set inside it.");
}

double signedArea(const QList<Ned> &r)
{
    double a = 0;
    for (int i = 0; i < r.size(); ++i) {
        const Ned &p = r[i];
        const Ned &q = r[(i + 1) % r.size()];
        a += p.east * q.north - q.east * p.north;
    }
    return a / 2.0;
}

bool isSimpleRing(const QList<Ned> &r, QString *why)
{
    const int n = r.size();
    if (n < kMinRingPoints || n > kMaxRingPoints) {
        return fail(why, QStringLiteral("A boundary needs 3 to 64 points"));
    }
    for (int i = 0; i < n; ++i) {
        const Ned &a = r[i], &b = r[(i + 1) % n];
        if (!std::isfinite(a.north) || !std::isfinite(a.east)) return fail(why, QStringLiteral("A point is not a number"));
        if (std::hypot(a.north - b.north, a.east - b.east) < 1e-6) return fail(why, QStringLiteral("Two neighboring points are the same"));
    }
    for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            if (j == i + 1 || (i == 0 && j == n - 1)) continue;
            if (segmentsCross(r[i], r[(i + 1) % n], r[j], r[(j + 1) % n])) {
                return fail(why, QStringLiteral("The boundary crosses itself"));
            }
        }
    }
    if (std::fabs(signedArea(r)) < 1.0) return fail(why, QStringLiteral("The boundary has no area"));
    return true;
}

bool insetRing(const QList<Ned> &ringIn, double d, QList<Ned> *out, QString *why)
{
    if (!(d > 0) || !std::isfinite(d)) return fail(why, QStringLiteral("The inset must be a positive distance"));
    if (!isSimpleRing(ringIn, why)) return false;
    QList<Ned> r = ringIn;
    if (signedArea(r) < 0) std::reverse(r.begin(), r.end());   // counterclockwise (north up, east right)
    const int n = r.size();

    // Each edge's inward normal is to its left for a counterclockwise ring. Offset every edge by d and
    // meet neighbors at the mitre point.
    struct Line { Ned p; double dn, de; };
    QList<Line> lines;
    for (int i = 0; i < n; ++i) {
        const Ned &a = r[i], &b = r[(i + 1) % n];
        double dn = b.north - a.north, de = b.east - a.east;
        const double len = std::hypot(dn, de);
        dn /= len; de /= len;
        const double nn = de, ne = -dn;                    // left of travel with north up and east right: inward for a counterclockwise ring
        lines.append({{a.north + nn * d, a.east + ne * d}, dn, de});
    }
    QList<Ned> res;
    for (int i = 0; i < n; ++i) {
        const Line &l1 = lines[(i + n - 1) % n], &l2 = lines[i];
        const double det = l1.dn * l2.de - l1.de * l2.dn;
        if (std::fabs(det) < 1e-9) {
            // Parallel neighbors: keep the offset start of the next edge.
            res.append(l2.p);
            continue;
        }
        const double t = ((l2.p.north - l1.p.north) * l2.de - (l2.p.east - l1.p.east) * l2.dn) / det;
        res.append({l1.p.north + t * l1.dn, l1.p.east + t * l1.de});
    }

    QString inner;
    if (!isSimpleRing(res, &inner)) return fail(why, QStringLiteral("The boundary is too small or too narrow for this inset"));
    if (signedArea(res) <= 0 || std::fabs(signedArea(res)) >= std::fabs(signedArea(r))) {
        return fail(why, QStringLiteral("The boundary is too small or too narrow for this inset"));
    }
    for (const Ned &p : res) {
        if (!pointInRing(p, r) || distPointRing(p, r) < d - kDistSlackM) {
            return fail(why, QStringLiteral("The boundary is too small or too narrow for this inset"));
        }
    }
    for (const Ned &p : r) {
        if (pointInRing(p, res) || distPointRing(p, res) < d - kDistSlackM) {
            return fail(why, QStringLiteral("The boundary is too small or too narrow for this inset"));
        }
    }
    if (out) *out = res;
    return true;
}

Ned toNed(double lat, double lon, double homeLat, double homeLon)
{
    constexpr double a = 6378137.0, e2 = 0.00669437999014;
    constexpr double deg = 3.14159265358979323846 / 180.0;
    const double s = std::sin(homeLat * deg);
    const double w = std::sqrt(1.0 - e2 * s * s);
    const double mPerDegLat = deg * a * (1.0 - e2) / (w * w * w);
    const double mPerDegLon = deg * a * std::cos(homeLat * deg) / w;
    return {(lat - homeLat) * mPerDegLat, (lon - homeLon) * mPerDegLon};
}

void fromNed(const Ned &p, double homeLat, double homeLon, double *lat, double *lon)
{
    constexpr double a = 6378137.0, e2 = 0.00669437999014;
    constexpr double deg = 3.14159265358979323846 / 180.0;
    const double s = std::sin(homeLat * deg);
    const double w = std::sqrt(1.0 - e2 * s * s);
    const double mPerDegLat = deg * a * (1.0 - e2) / (w * w * w);
    const double mPerDegLon = deg * a * std::cos(homeLat * deg) / w;
    if (lat) *lat = homeLat + p.north / mPerDegLat;
    if (lon) *lon = homeLon + p.east / mPerDegLon;
}

bool bundleBuildable(const BundleInput &in, QString *why)
{
    if (in.profileId.isEmpty()) return fail(why, QStringLiteral("The bundle needs the airframe profile id"));
    for (const QChar ch : in.profileId) {
        const ushort u = ch.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.' || u == '_' || u == '-';
        if (!ok) return fail(why, QStringLiteral("The profile id may hold only ASCII letters, digits, and . _ -"));
    }
    if (in.profileVersion < 1) return fail(why, QStringLiteral("The profile version must be 1 or more"));
    if (in.fencePointsE7.size() < kMinRingPoints) return fail(why, QStringLiteral("A fence needs at least 3 points"));
    if (in.stack == Stack::ArduCopter && !in.fenceParams.contains(QStringLiteral("FENCE_ALT_MIN"))) {
        return fail(why, QStringLiteral("FENCE_ALT_MIN is missing: the aircraft's locked set needs it, so no bundle is built"));
    }
    return true;
}

QByteArray canonicalBundle(const BundleInput &in)
{
    if (!bundleBuildable(in)) return {};
    QJsonArray pts;
    for (const auto &p : in.fencePointsE7) {
        pts.append(QJsonArray{static_cast<qint64>(p.first), static_cast<qint64>(p.second)});
    }
    QJsonObject params;
    for (auto it = in.fenceParams.cbegin(); it != in.fenceParams.cend(); ++it) {
        params.insert(it.key(), QString::number(it.value(), 'f', 6));
    }
    QJsonObject o;
    o.insert(QStringLiteral("schema"), QStringLiteral("rotorlab-gc-fence-bundle-v1"));
    o.insert(QStringLiteral("aircraft_serial"), in.aircraftSerial);
    o.insert(QStringLiteral("stack"), in.stack == Stack::Px4 ? QStringLiteral("px4") : QStringLiteral("ardupilot"));
    o.insert(QStringLiteral("fence_action"), in.fenceAction);
    o.insert(QStringLiteral("fence_points_e7"), pts);
    o.insert(QStringLiteral("fence_params"), params);
    o.insert(QStringLiteral("inset_horizontal_m"), QString::number(in.insetHorizontalM, 'f', 3));
    o.insert(QStringLiteral("inset_ceiling_m"), QString::number(in.insetCeilingM, 'f', 3));
    o.insert(QStringLiteral("profile_id"), in.profileId);
    o.insert(QStringLiteral("profile_version"), in.profileVersion);
    return QJsonDocument(o).toJson(QJsonDocument::Compact);   // QJsonObject keeps keys sorted
}

QString bundleSha256Hex(const QByteArray &bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

bool boundaryFromLatLon(const QList<QPair<double, double>> &latLon, const EkfOrigin &origin, QByteArray *out, QString *why)
{
    if (!origin.known || !std::isfinite(origin.lat) || !std::isfinite(origin.lon)) {
        return fail(why, QStringLiteral("The aircraft has not reported its EKF origin (GPS_GLOBAL_ORIGIN): no boundary is sent"));
    }
    QList<Ned> ring;
    for (const auto &p : latLon) {
        ring.append(toNed(p.first, p.second, origin.lat, origin.lon));
    }
    if (!isSimpleRing(ring, why)) return false;
    if (out) *out = boundaryJson(ring);
    return true;
}

QByteArray boundaryJson(const QList<Ned> &ring)
{
    if (!isSimpleRing(ring)) return {};
    QJsonArray a;
    for (const Ned &p : ring) {
        QJsonObject o;
        o.insert(QStringLiteral("north_m"), std::round(p.north * 100.0) / 100.0);
        o.insert(QStringLiteral("east_m"), std::round(p.east * 100.0) / 100.0);
        a.append(o);
    }
    return QJsonDocument(a).toJson(QJsonDocument::Compact);
}

} // namespace RlFence
