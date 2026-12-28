#include "FenceLogicTest.h"

#include <QtTest/QTest>

#include "FenceLogic.h"

using namespace RlFence;

namespace {
QList<Ned> square(double half) { return {{-half, -half}, {-half, half}, {half, half}, {half, -half}}; }   // clockwise on purpose
}

void FenceLogicTest::_insetsPerAction()
{
    Inset i;
    QVERIFY(insetFor(Stack::ArduCopter, 1, &i)); QCOMPARE(i.horizontalM, 32.0); QCOMPARE(i.ceilingM, 5.0);
    QVERIFY(insetFor(Stack::ArduCopter, 4, &i)); QCOMPARE(i.horizontalM, 32.0);
    QVERIFY(insetFor(Stack::Px4, 3, &i));        QCOMPARE(i.horizontalM, 41.0); QCOMPARE(i.ceilingM, 8.0);
    QVERIFY(insetFor(Stack::Px4, 2, &i));        QCOMPARE(i.horizontalM, 43.0);
}

void FenceLogicTest::_noInsetNoFence()
{
    Inset i;
    QVERIFY(!insetFor(Stack::ArduCopter, 3, &i));
    QVERIFY(!insetFor(Stack::Px4, 1, &i));
    QVERIFY(!insetFor(Stack::Px4, 0, &i));
    QVERIFY(!planningValueNote().contains(QStringLiteral("safe")));
}

void FenceLogicTest::_ringRules()
{
    QString why;
    QVERIFY(isSimpleRing(square(100), &why));
    QVERIFY(!isSimpleRing({{0, 0}, {1, 1}}, &why));
    QList<Ned> many; for (int i = 0; i < 65; ++i) many.append({double(i), double(i * i % 7)});
    QVERIFY(!isSimpleRing(many, &why));
    QVERIFY(!isSimpleRing({{0, 0}, {10, 10}, {0, 10}, {10, 0}}, &why));   // bow tie
    QVERIFY(why.contains(QStringLiteral("crosses")));
    QVERIFY(!isSimpleRing({{0, 0}, {10, 0}, {20, 0}}, &why));             // no area
}

void FenceLogicTest::_insetSquare()
{
    QList<Ned> out; QString why;
    QVERIFY(insetRing(square(100), 32, &out, &why));
    QCOMPARE(out.size(), 4);
    for (const Ned &p : out) {
        QVERIFY(qFuzzyCompare(std::fabs(p.north), 68.0) || std::fabs(std::fabs(p.north) - 68.0) < 1e-6);
        QVERIFY(std::fabs(std::fabs(p.east) - 68.0) < 1e-6);
    }
    QVERIFY(std::fabs(std::fabs(signedArea(out)) - 136.0 * 136.0) < 1e-3);
}

void FenceLogicTest::_insetRefusesSmallBoundary()
{
    QList<Ned> out; QString why;
    QVERIFY(!insetRing(square(30), 32, &out, &why));
    QVERIFY(!why.isEmpty());
    QVERIFY(!insetRing(square(32), 32, &out, &why));      // collapses to a point
    QVERIFY(!insetRing({{0, 0}, {0, 200}, {50, 200}, {50, 0}}, 32, &out, &why));   // 50 m wide: too narrow
    QVERIFY(!insetRing(square(100), 0, &out, &why));
}

void FenceLogicTest::_insetConcave()
{
    // An L shape, 200 m arms, 100 m wide: a 32 m inset fits.
    const QList<Ned> ell = {{0, 0}, {0, 200}, {100, 200}, {100, 100}, {200, 100}, {200, 0}};
    QList<Ned> out; QString why;
    QVERIFY2(insetRing(ell, 32, &out, &why), qPrintable(why));
    QCOMPARE(out.size(), 6);
    QVERIFY(std::fabs(signedArea(out)) < std::fabs(signedArea(ell)));
}

void FenceLogicTest::_nedRoundTrip()
{
    const double lat0 = 47.3977, lon0 = 8.5456;
    const Ned n = toNed(lat0 + 0.001, lon0 + 0.002, lat0, lon0);
    QVERIFY(std::fabs(n.north - 111.2) < 1.0);
    QVERIFY(std::fabs(n.east - 150.5) < 1.5);
    double lat, lon;
    fromNed(n, lat0, lon0, &lat, &lon);
    QVERIFY(std::fabs(lat - (lat0 + 0.001)) < 1e-9);
    QVERIFY(std::fabs(lon - (lon0 + 0.002)) < 1e-9);
}

void FenceLogicTest::_bundleIsStable()
{
    BundleInput in;
    in.aircraftSerial = QStringLiteral("SN-1");
    in.stack = Stack::Px4;
    in.fenceAction = 3;
    in.fencePointsE7 = {{473977000, 85456000}, {473987000, 85456000}, {473987000, 85476000}};
    in.fenceParams.insert(QStringLiteral("GF_SOURCE"), 1);
    in.fenceParams.insert(QStringLiteral("GF_ACTION"), 3);
    in.insetHorizontalM = 41;
    in.insetCeilingM = 8;
    in.profileId = QStringLiteral("EXAMPLE-QUAD");
    in.profileVersion = 1;
    const QByteArray a = canonicalBundle(in);
    QCOMPARE(canonicalBundle(in), a);
    QVERIFY(a.contains("\"GF_ACTION\":\"3.000000\""));
    QCOMPARE(bundleSha256Hex(a).size(), 64);
    in.fenceParams[QStringLiteral("GF_ACTION")] = 2;      // any parameter change changes the hash
    QVERIFY(bundleSha256Hex(canonicalBundle(in)) != bundleSha256Hex(a));
    in.fenceParams[QStringLiteral("GF_ACTION")] = 3;
    in.fencePointsE7[1].first += 1;                      // so does a moved point
    QVERIFY(bundleSha256Hex(canonicalBundle(in)) != bundleSha256Hex(a));
}

void FenceLogicTest::_documentedExample()
{
    // The agreed example: exactly these bytes and this hash.
    BundleInput in;
    in.aircraftSerial = QStringLiteral("SN-EXAMPLE-0001");
    in.stack = Stack::Px4;
    in.fenceAction = 3;
    in.fencePointsE7 = {{473977000, 85456000}, {473987000, 85456000}, {473987000, 85476000}};
    in.fenceParams = {{QStringLiteral("GF_ACTION"), 3}, {QStringLiteral("GF_MAX_HOR_DIST"), 150},
                      {QStringLiteral("GF_MAX_VER_DIST"), 50}, {QStringLiteral("GF_PREDICT"), 0},
                      {QStringLiteral("GF_SOURCE"), 1}};
    in.insetHorizontalM = 41;
    in.insetCeilingM = 8;
    in.profileId = QStringLiteral("EXAMPLE-QUAD");
    in.profileVersion = 1;
    const QByteArray b = canonicalBundle(in);
    QCOMPARE(b, QByteArray("{\"aircraft_serial\":\"SN-EXAMPLE-0001\",\"fence_action\":3,\"fence_params\":{\"GF_ACTION\":\"3.000000\","
                           "\"GF_MAX_HOR_DIST\":\"150.000000\",\"GF_MAX_VER_DIST\":\"50.000000\",\"GF_PREDICT\":\"0.000000\","
                           "\"GF_SOURCE\":\"1.000000\"},\"fence_points_e7\":[[473977000,85456000],[473987000,85456000],"
                           "[473987000,85476000]],\"inset_ceiling_m\":\"8.000\",\"inset_horizontal_m\":\"41.000\","
                           "\"profile_id\":\"EXAMPLE-QUAD\",\"profile_version\":1,\"schema\":\"rotorlab-gc-fence-bundle-v1\",\"stack\":\"px4\"}"));
    QCOMPARE(bundleSha256Hex(b), QStringLiteral("c577f5142ea76c7d813644f755fc535b953a9bbe95c3d9835805f0f553aea1b5"));
}

void FenceLogicTest::_boundaryJson()
{
    QCOMPARE(boundaryJson({{0, 0}, {1, 1}}), QByteArray());
    const QByteArray j = boundaryJson(square(50));
    QVERIFY(j.startsWith("[{\"east_m\":"));
    QVERIFY(j.contains("north_m"));
}

void FenceLogicTest::_profileKeysAreRequired()
{
    BundleInput in;
    in.aircraftSerial = QStringLiteral("SN-1");
    in.stack = Stack::Px4;
    in.fenceAction = 3;
    in.fencePointsE7 = {{473977000, 85456000}, {473987000, 85456000}, {473987000, 85476000}};
    in.fenceParams.insert(QStringLiteral("GF_ACTION"), 3);
    QString why;
    QVERIFY(!bundleBuildable(in, &why));                 // no profile id yet
    QVERIFY(canonicalBundle(in).isEmpty());
    in.profileId = QStringLiteral("EXAMPLE-QUAD");
    QVERIFY(!bundleBuildable(in, &why));                 // version 0
    in.profileVersion = 1;
    QVERIFY(bundleBuildable(in, &why));
    for (const QString &bad : {QStringLiteral("quad one"), QStringLiteral("quad/1"), QStringLiteral("caf\u00e9"), QString()}) {
        in.profileId = bad;
        QVERIFY2(!bundleBuildable(in, &why), qPrintable(bad));
        QVERIFY(canonicalBundle(in).isEmpty());
    }
    in.profileId = QStringLiteral("A.b_c-9");
    QVERIFY(bundleBuildable(in, &why));
    QVERIFY(canonicalBundle(in).contains("\"profile_id\":\"A.b_c-9\",\"profile_version\":1"));
}

void FenceLogicTest::_arduPilotNeedsFenceAltMin()
{
    BundleInput in;
    in.aircraftSerial = QStringLiteral("SN-1");
    in.stack = Stack::ArduCopter;
    in.fenceAction = 1;
    in.fencePointsE7 = {{473977000, 85456000}, {473987000, 85456000}, {473987000, 85476000}};
    in.fenceParams.insert(QStringLiteral("FENCE_ALT_MAX"), 50);
    in.profileId = QStringLiteral("EXAMPLE-COPTER");
    in.profileVersion = 1;
    QString why;
    QVERIFY(!bundleBuildable(in, &why));
    QVERIFY(why.contains(QStringLiteral("FENCE_ALT_MIN")));
    QVERIFY(canonicalBundle(in).isEmpty());              // never a bundle with the key left out
    in.fenceParams.insert(QStringLiteral("FENCE_ALT_MIN"), 0);
    QVERIFY(bundleBuildable(in, &why));
    QVERIFY(!canonicalBundle(in).isEmpty());
}

void FenceLogicTest::_boundaryNeedsEkfOrigin()
{
    const QList<QPair<double, double>> ring = {{47.3977, 8.5456}, {47.3987, 8.5456}, {47.3987, 8.5476}};
    QByteArray out;
    QString why;
    EkfOrigin none;                                      // home is not an origin: unknown means refuse
    QVERIFY(!boundaryFromLatLon(ring, none, &out, &why));
    QVERIFY(out.isEmpty());
    QVERIFY(why.contains(QStringLiteral("EKF origin")));
    EkfOrigin origin;
    origin.known = true;
    origin.lat = 47.3977;
    origin.lon = 8.5456;
    QVERIFY(boundaryFromLatLon(ring, origin, &out, &why));
    QVERIFY(out.contains("north_m"));
    // The first point is the origin itself: 0 m north, 0 m east.
    QVERIFY(out.contains("\"east_m\":0"));
    QByteArray bad;
    QVERIFY(!boundaryFromLatLon({{47.0, 8.0}, {47.0, 8.0}}, origin, &bad, &why));
    QVERIFY(bad.isEmpty());
}
