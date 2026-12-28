#include "FenceEditorLogic.h"

#include <cmath>

namespace RlFence {

namespace {

double cross(const Ned &o, const Ned &a, const Ned &b)
{
    return (a.north - o.north) * (b.east - o.east) - (a.east - o.east) * (b.north - o.north);
}

bool segmentsCross(const Ned &p1, const Ned &p2, const Ned &p3, const Ned &p4)
{
    const double d1 = cross(p3, p4, p1), d2 = cross(p3, p4, p2), d3 = cross(p1, p2, p3), d4 = cross(p1, p2, p4);
    return ((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0)) && d1 != 0 && d2 != 0 && d3 != 0 && d4 != 0;
}

QString meters(double v)
{
    return QString::number(v, 'f', v == std::floor(v) ? 0 : 1);
}

} // namespace

bool firstCrossing(const QList<Ned> &ring, int *pointA, int *pointB)
{
    const int n = ring.size();
    for (int i = 0; i < n; ++i) {
        for (int j = i + 2; j < n; ++j) {
            if (i == 0 && j == n - 1) {
                continue;   // neighbors through the closing edge
            }
            if (segmentsCross(ring[i], ring[(i + 1) % n], ring[j], ring[(j + 1) % n])) {
                if (pointA) *pointA = i + 1;
                if (pointB) *pointB = j + 1;
                return true;
            }
        }
    }
    return false;
}

namespace {

// What RotorLab accepts (its serial rule, its name rule and the version rule).
QString firstBad(const QString &s, const QString &allowed)
{
    for (const QChar c : s) {
        if (!allowed.contains(c)) {
            return c.isSpace() ? QStringLiteral("a space") : QStringLiteral("\"%1\"").arg(c);
        }
    }
    return {};
}

} // namespace

QStringList typedProblems(const EditorInput &in)
{
    QStringList out;
    static const QString upper = QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-");
    static const QString name = QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-");
    const QString serial = in.aircraftSerial;
    if (serial.isEmpty()) {
        out << QStringLiteral("Type the aircraft's serial. A setup bundle names its aircraft.");
    } else if (const QString bad = firstBad(serial, upper); !bad.isEmpty()) {
        out << QStringLiteral("The serial may hold only capital letters, digits and hyphens. It has %1.%2")
                   .arg(bad, serial != serial.toUpper() ? QStringLiteral(" Use capital letters.") : QString());
    } else if (serial.size() < 4 || serial.size() > 40) {
        out << QStringLiteral("The serial must be 4 to 40 characters. This one has %1.").arg(serial.size());
    }
    if (in.profileId.isEmpty()) {
        out << QStringLiteral("Type the airframe profile id.");
    } else if (const QString bad = firstBad(in.profileId, name); !bad.isEmpty()) {
        out << QStringLiteral("The profile id may hold only letters, digits, dots, underscores and hyphens. It has %1.").arg(bad);
    } else if (in.profileId.size() > 60) {
        out << QStringLiteral("The profile id must be 60 characters or fewer. This one has %1.").arg(in.profileId.size());
    }
    if (in.profileVersion < 1) {
        out << QStringLiteral("The profile version must be a whole number, 1 or more.");
    }
    return out;
}

bool ceilingIsOff(Stack stack, const QMap<QString, double> &params, bool *known)
{
    bool k = false, off = false;
    if (stack == Stack::Px4) {
        if (params.contains(QStringLiteral("GF_MAX_VER_DIST"))) {
            k = true;
            off = params.value(QStringLiteral("GF_MAX_VER_DIST")) <= 0.0;
        }
    } else if (params.contains(QStringLiteral("FENCE_ENABLE")) && params.contains(QStringLiteral("FENCE_TYPE"))) {
        k = true;
        off = params.value(QStringLiteral("FENCE_ENABLE")) < 0.5 || ((static_cast<int>(params.value(QStringLiteral("FENCE_TYPE"))) & 1) == 0);
    }
    if (known) {
        *known = k;
    }
    return k && off;
}

EditorView computeEditorView(const EditorInput &in)
{
    EditorView v;
    const int n = in.boundaryLatLon.size();
    v.countLine = QStringLiteral("%1 of %2").arg(n).arg(kMaxRingPoints);

    v.insetKnown = insetFor(in.stack, in.fenceAction, &v.inset);
    if (v.insetKnown) {
        if (ceilingIsOff(in.stack, in.fenceParams)) {
            v.insetText = QStringLiteral("%1 m inside the boundary. Planning value from simulation, not a limit and not a guarantee.")
                              .arg(meters(v.inset.horizontalM));
        } else {
            v.insetText = QStringLiteral("%1 m inside the boundary, %2 m below the ceiling. Planning value from simulation, "
                                         "not a limit and not a guarantee.")
                              .arg(meters(v.inset.horizontalM), meters(v.inset.ceilingM));
        }
    } else {
        v.insetText = QStringLiteral("No inset value");
        v.refusals << QStringLiteral("No inset value for this profile and fence action. The fence was not placed.");
    }

    // Draw around the boundary's centre so the picture does not depend on where on Earth the points are.
    double cLat = 0, cLon = 0;
    for (const auto &p : in.boundaryLatLon) { cLat += p.first; cLon += p.second; }
    if (n > 0) { cLat /= n; cLon /= n; }
    v.centerLat = cLat;
    v.centerLon = cLon;
    for (const auto &p : in.boundaryLatLon) {
        v.boundaryNed.append(toNed(p.first, p.second, cLat, cLon));
    }

    bool ringOk = false;
    if (n < kMinRingPoints || n > kMaxRingPoints) {
        v.refusals << QStringLiteral("The boundary needs 3 to 64 points.");
    } else if (firstCrossing(v.boundaryNed, &v.crossingA, &v.crossingB)) {
        v.refusals << QStringLiteral("The boundary crosses itself at points %1 and %2.").arg(v.crossingA).arg(v.crossingB);
    } else {
        QString why;
        if (!isSimpleRing(v.boundaryNed, &why)) {
            v.refusals << QStringLiteral("%1.").arg(why);
        } else {
            ringOk = true;
        }
    }

    if (ringOk && v.insetKnown) {
        QString why;
        QList<Ned> fence;
        if (insetRing(v.boundaryNed, v.inset.horizontalM, &fence, &why)) {
            v.fenceNed = fence;
            for (const Ned &p : fence) {
                double lat = 0, lon = 0;
                fromNed(p, cLat, cLon, &lat, &lon);
                v.fencePointsE7.append({qint32(std::llround(lat * 1e7)), qint32(std::llround(lon * 1e7))});
            }
            v.resultLine = QStringLiteral("Fence: %1 points, %2 m inside the boundary.")
                               .arg(fence.size()).arg(meters(v.inset.horizontalM));
        } else {
            v.refusals << QStringLiteral("The boundary is too small: the fence would leave no area.");
        }
    }

    if (in.stack == Stack::ArduCopter && !in.fenceParams.contains(QStringLiteral("FENCE_ALT_MIN"))) {
        v.refusals << QStringLiteral("Read the aircraft first: its fence settings are missing (FENCE_ALT_MIN).");
    }
    if (!in.ekfOriginKnown) {
        v.refusals << QStringLiteral("The aircraft has not reported its EKF origin yet. The boundary cannot be sent.");
    }

    v.refusals << typedProblems(in);

    v.canWrite = v.refusals.isEmpty();
    if (v.canWrite) {
        BundleInput b;
        b.aircraftSerial = in.aircraftSerial;
        b.stack = in.stack;
        b.fenceAction = in.fenceAction;
        b.fencePointsE7 = v.fencePointsE7;
        b.fenceParams = in.fenceParams;
        b.insetHorizontalM = v.inset.horizontalM;
        b.insetCeilingM = v.inset.ceilingM;
        b.profileId = in.profileId;
        b.profileVersion = in.profileVersion;
        QString why;
        if (!bundleBuildable(b, &why)) {
            v.refusals << QStringLiteral("%1.").arg(why);
        } else {
            v.bundle = canonicalBundle(b);
            v.bundleSha256 = bundleSha256Hex(v.bundle);
            v.canSign = !v.bundle.isEmpty();
        }
        v.canWrite = v.refusals.isEmpty();
    }
    return v;
}

QList<QPair<double, double>> fenceLatLon(const EditorView &view)
{
    QList<QPair<double, double>> out;
    for (const Ned &p : view.fenceNed) {
        double lat = 0, lon = 0;
        fromNed(p, view.centerLat, view.centerLon, &lat, &lon);
        out.append({lat, lon});
    }
    return out;
}

bool usablePosition(double lat, double lon)
{
    if (!std::isfinite(lat) || !std::isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
        return false;
    }
    return !(std::abs(lat) < 1e-6 && std::abs(lon) < 1e-6);
}

MapStart mapStart(const QList<QPair<double, double>> &boundary, bool aircraftConnected, int aircraftGpsLock,
                  double aircraftLat, double aircraftLon, double planLat, double planLon)
{
    MapStart m;
    if (!boundary.isEmpty()) {
        double la = 0, lo = 0;
        int n = 0;
        for (const auto &p : boundary) {
            if (usablePosition(p.first, p.second)) { la += p.first; lo += p.second; ++n; }
        }
        if (n > 0) {
            m.valid = true; m.lat = la / n; m.lon = lo / n; m.source = QStringLiteral("boundary");
            return m;
        }
    }
    if (aircraftConnected && aircraftGpsLock >= 3 && usablePosition(aircraftLat, aircraftLon)) {
        m.valid = true; m.lat = aircraftLat; m.lon = aircraftLon; m.source = QStringLiteral("aircraft");
        return m;
    }
    if (usablePosition(planLat, planLon)) {
        m.valid = true; m.lat = planLat; m.lon = planLon; m.source = QStringLiteral("plan");
        return m;
    }
    m.source = QStringLiteral("none");
    return m;
}

AddAtAircraft addAtAircraft(bool aircraftConnected, int aircraftGpsLock, double aircraftLat, double aircraftLon)
{
    AddAtAircraft r;
    if (!aircraftConnected) {
        r.reason = QStringLiteral("No aircraft is connected, so there is no position to add.");
    } else if (aircraftGpsLock < 3) {
        r.reason = QStringLiteral("The aircraft has no 3D GPS fix yet, so its position is not good enough to add.");
    } else if (!usablePosition(aircraftLat, aircraftLon)) {
        r.reason = QStringLiteral("The aircraft has not sent a position yet.");
    } else {
        r.ok = true;
    }
    return r;
}

} // namespace RlFence
