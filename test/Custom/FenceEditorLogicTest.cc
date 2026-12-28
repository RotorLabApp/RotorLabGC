#include "FenceEditorLogicTest.h"

#include <QtTest/QTest>

#include "FenceEditorLogic.h"
#include "FenceEditorController.h"

using namespace RlFence;

namespace {

// 1e-5 degrees of latitude is about 1.11 m. These offsets are in metres about a point near 36 N, 97 W.
QPair<double, double> pt(double northM, double eastM)
{
    return {36.0 + northM / 111320.0, -97.0 + eastM / (111320.0 * 0.809)};
}

EditorInput base()
{
    EditorInput in;
    in.stack = Stack::ArduCopter;
    in.fenceAction = 1;
    in.aircraftSerial = QStringLiteral("KA-0001");
    in.profileId = QStringLiteral("kestrel-x4");
    in.profileVersion = 2;
    in.fenceParams = {{QStringLiteral("FENCE_ALT_MIN"), 0.0}, {QStringLiteral("FENCE_ALT_MAX"), 60.0}};
    in.ekfOriginKnown = true;
    // 300 m by 200 m, six points: the rectangle with a point in the middle of each long edge.
    in.boundaryLatLon = {pt(0, 0), pt(0, 150), pt(0, 300), pt(200, 300), pt(200, 150), pt(200, 0)};
    return in;
}

} // namespace

void FenceEditorLogicTest::_sixPointBoundaryGivesAFence()
{
    const EditorView v = computeEditorView(base());
    QVERIFY2(v.refusals.isEmpty(), qPrintable(v.refusals.join('|')));
    QVERIFY(v.canWrite);
    QVERIFY(v.canSign);
    QCOMPARE(v.countLine, QStringLiteral("6 of 64"));
    QCOMPARE(v.resultLine, QStringLiteral("Fence: 6 points, 32 m inside the boundary."));
    QVERIFY(v.insetText.startsWith(QStringLiteral("32 m inside the boundary, 5 m below the ceiling.")));
    QCOMPARE(v.fenceNed.size(), 6);
    QCOMPARE(v.bundleSha256.size(), 64);
}

void FenceEditorLogicTest::_crossingNamesThePoints()
{
    EditorInput in = base();
    // A bow tie: edges 1-2 and 3-4 cross.
    in.boundaryLatLon = {pt(0, 0), pt(200, 200), pt(0, 200), pt(200, 0)};
    const EditorView v = computeEditorView(in);
    QVERIFY(!v.canWrite);
    QVERIFY(!v.canSign);
    QVERIFY(v.crossingA > 0 && v.crossingB > 0);
    QVERIFY(v.refusals.first().startsWith(QStringLiteral("The boundary crosses itself at points ")));
    QVERIFY(v.fenceNed.isEmpty());
    QVERIFY(v.bundle.isEmpty());
}

void FenceEditorLogicTest::_smallBoundaryLeavesNoArea()
{
    EditorInput in = base();
    in.boundaryLatLon = {pt(0, 0), pt(0, 40), pt(45, 40), pt(45, 0)};   // 40 m by 45 m, inset is 32 m
    const EditorView v = computeEditorView(in);
    QVERIFY(v.refusals.contains(QStringLiteral("The boundary is too small: the fence would leave no area.")));
    QVERIFY(!v.canWrite);
}

void FenceEditorLogicTest::_pointCount()
{
    EditorInput in = base();
    in.boundaryLatLon = {pt(0, 0), pt(0, 100)};
    EditorView v = computeEditorView(in);
    QCOMPARE(v.refusals.first(), QStringLiteral("The boundary needs 3 to 64 points."));
    QCOMPARE(v.countLine, QStringLiteral("2 of 64"));
    in.boundaryLatLon.clear();
    for (int i = 0; i < 65; ++i) in.boundaryLatLon.append(pt(i, i * i % 7));
    v = computeEditorView(in);
    QCOMPARE(v.refusals.first(), QStringLiteral("The boundary needs 3 to 64 points."));
}

void FenceEditorLogicTest::_noInsetNoFence()
{
    EditorInput in = base();
    in.fenceAction = 3;   // ArduCopter has no inset value for 3
    const EditorView v = computeEditorView(in);
    QVERIFY(!v.insetKnown);
    QCOMPARE(v.insetText, QStringLiteral("No inset value"));
    QCOMPARE(v.refusals.first(), QStringLiteral("No inset value for this profile and fence action. The fence was not placed."));
    QVERIFY(v.fenceNed.isEmpty());
    QVERIFY(!v.canWrite);
}

void FenceEditorLogicTest::_missingAltMinAndOrigin()
{
    EditorInput in = base();
    in.fenceParams.remove(QStringLiteral("FENCE_ALT_MIN"));
    in.ekfOriginKnown = false;
    const EditorView v = computeEditorView(in);
    QVERIFY(v.refusals.contains(QStringLiteral("Read the aircraft first: its fence settings are missing (FENCE_ALT_MIN).")));
    QVERIFY(v.refusals.contains(QStringLiteral("The aircraft has not reported its EKF origin yet. The boundary cannot be sent.")));
    QVERIFY(!v.canSign);
    // PX4 needs no FENCE_ALT_MIN.
    in = base();
    in.stack = Stack::Px4;
    in.fenceAction = 3;
    in.fenceParams = {{QStringLiteral("GF_ACTION"), 3.0}};
    const EditorView p = computeEditorView(in);
    QVERIFY2(p.refusals.isEmpty(), qPrintable(p.refusals.join('|')));
    QVERIFY(p.insetText.startsWith(QStringLiteral("41 m inside the boundary, 8 m below the ceiling.")));
}

void FenceEditorLogicTest::_signingNeedsTheSerial()
{
    EditorInput in = base();
    in.aircraftSerial.clear();
    const EditorView v = computeEditorView(in);
    QVERIFY(!v.canSign);
    QVERIFY(!v.canWrite);
}

void FenceEditorLogicTest::_ceilingOffPx4WhenMaxVerDistIsZero()
{
    bool known = false;
    QMap<QString, double> p{{QStringLiteral("GF_MAX_VER_DIST"), 0.0}};
    QVERIFY(ceilingIsOff(Stack::Px4, p, &known));
    QVERIFY(known);
    EditorInput in = base();
    in.stack = Stack::Px4;
    in.fenceAction = 3;
    in.fenceParams = p;
    const EditorView v = computeEditorView(in);
    QVERIFY(v.insetKnown);
    QVERIFY2(!v.insetText.contains(QStringLiteral("ceiling")), qPrintable(v.insetText));   // no "below the ceiling" when there is none
    QVERIFY(v.insetText.contains(QStringLiteral("inside the boundary")));
}

void FenceEditorLogicTest::_ceilingOffArduWhenFenceEnableIsZero()
{
    bool known = false;
    QMap<QString, double> p{{QStringLiteral("FENCE_ENABLE"), 0.0}, {QStringLiteral("FENCE_TYPE"), 7.0}, {QStringLiteral("FENCE_ALT_MAX"), 100.0}};
    QVERIFY(ceilingIsOff(Stack::ArduCopter, p, &known));
    QVERIFY(known);
    EditorInput in = base();
    in.fenceParams = p;
    QVERIFY(!computeEditorView(in).insetText.contains(QStringLiteral("ceiling")));
}

void FenceEditorLogicTest::_ceilingOffArduWhenAltitudeBitNotSet()
{
    bool known = false;
    // FENCE_TYPE 6 = circle and polygon, no maximum altitude bit (1)
    QMap<QString, double> p{{QStringLiteral("FENCE_ENABLE"), 1.0}, {QStringLiteral("FENCE_TYPE"), 6.0}, {QStringLiteral("FENCE_ALT_MAX"), 100.0}};
    QVERIFY(ceilingIsOff(Stack::ArduCopter, p, &known));
    QVERIFY(known);
    EditorInput in = base();
    in.fenceParams = p;
    QVERIFY(!computeEditorView(in).insetText.contains(QStringLiteral("ceiling")));
}

void FenceEditorLogicTest::_ceilingOnWhenSetAndUnknownWhenNotRead()
{
    bool known = false;
    QVERIFY(!ceilingIsOff(Stack::Px4, {{QStringLiteral("GF_MAX_VER_DIST"), 120.0}}, &known));
    QVERIFY(known);
    QVERIFY(!ceilingIsOff(Stack::ArduCopter, {{QStringLiteral("FENCE_ENABLE"), 1.0}, {QStringLiteral("FENCE_TYPE"), 7.0}}, &known));
    QVERIFY(known);
    EditorInput in = base();
    in.fenceParams = {{QStringLiteral("FENCE_ENABLE"), 1.0}, {QStringLiteral("FENCE_TYPE"), 7.0}, {QStringLiteral("FENCE_ALT_MAX"), 100.0}};
    QVERIFY(computeEditorView(in).insetText.contains(QStringLiteral("below the ceiling")));
    // parameters not read: not "off" (and the page says so)
    QVERIFY(!ceilingIsOff(Stack::ArduCopter, {}, &known));
    QVERIFY(!known);
    QVERIFY(!ceilingIsOff(Stack::Px4, {}, &known));
    QVERIFY(!known);
}

void FenceEditorLogicTest::_typedValuesInWords()
{
    EditorInput in = base();
    in.aircraftSerial = QStringLiteral("ka-0001");
    EditorView v = computeEditorView(in);
    QVERIFY(v.refusals.join('|').contains(QStringLiteral("The serial may hold only capital letters, digits and hyphens. It has \"k\". Use capital letters.")));
    QVERIFY(!v.canSign && !v.canWrite);
    in.aircraftSerial = QStringLiteral("KA 0001");
    QVERIFY(computeEditorView(in).refusals.join('|').contains(QStringLiteral("It has a space.")));
    in.aircraftSerial = QStringLiteral("KA1");
    QVERIFY(computeEditorView(in).refusals.join('|').contains(QStringLiteral("must be 4 to 40 characters. This one has 3.")));
    in = base();
    in.profileId = QStringLiteral("kestrel x4");
    QVERIFY(computeEditorView(in).refusals.join('|').contains(QStringLiteral("The profile id may hold only letters, digits, dots, underscores and hyphens. It has a space.")));
    in = base();
    in.profileId.clear();
    QVERIFY(computeEditorView(in).refusals.contains(QStringLiteral("Type the airframe profile id.")));
    in = base();
    in.profileVersion = 0;
    QVERIFY(computeEditorView(in).refusals.contains(QStringLiteral("The profile version must be a whole number, 1 or more.")));
    QVERIFY(typedProblems(base()).isEmpty());
}

void FenceEditorLogicTest::_wordsAvoidApprovalTalk()
{
    const QStringList banned = {QStringLiteral("approved"), QStringLiteral("authorized"), QStringLiteral("certified"),
                                QStringLiteral("cleared"), QStringLiteral("ready to fly"), QStringLiteral(" safe"),
                                QStringLiteral("compliant"), QString(QChar(0x2014))};
    QStringList all;
    EditorInput in = base();
    all << computeEditorView(in).insetText << computeEditorView(in).resultLine;
    in.fenceAction = 3; in.ekfOriginKnown = false; in.fenceParams.clear(); in.boundaryLatLon = {pt(0, 0), pt(0, 10)};
    all << computeEditorView(in).refusals;
    for (const QString &s : all) {
        for (const QString &b : banned) {
            QVERIFY2(!s.contains(b, Qt::CaseInsensitive), qPrintable(s));
        }
    }
}

void FenceEditorLogicTest::_mapOpensOnBoundaryFirst()
{
    const EditorInput in = base();
    // An aircraft with a fix and a plan position exist too: the boundary still wins.
    const MapStart m = mapStart(in.boundaryLatLon, true, 3, 10.0, 20.0, 30.0, 40.0);
    QVERIFY(m.valid);
    QCOMPARE(m.source, QStringLiteral("boundary"));
    QVERIFY(std::abs(m.lat - 36.0009) < 0.0010);
    QVERIFY(std::abs(m.lon - (-97.0 + 150.0 / (111320.0 * 0.809))) < 0.0010);
}

void FenceEditorLogicTest::_mapOpensOnAircraftOnlyWithA3dFix()
{
    const MapStart withFix = mapStart({}, true, 3, 36.5, -97.5, 30.0, 40.0);
    QCOMPARE(withFix.source, QStringLiteral("aircraft"));
    QCOMPARE(withFix.lat, 36.5);
    QCOMPARE(withFix.lon, -97.5);
    // A 2D fix, or no aircraft, does not count: the Plan map's last position is used.
    QCOMPARE(mapStart({}, true, 2, 36.5, -97.5, 30.0, 40.0).source, QStringLiteral("plan"));
    QCOMPARE(mapStart({}, false, 3, 36.5, -97.5, 30.0, 40.0).source, QStringLiteral("plan"));
}

void FenceEditorLogicTest::_mapOpensWherePlanMapWasAndNeverAtZeroZero()
{
    const MapStart plan = mapStart({}, false, 0, 0, 0, 33.0, -112.0);
    QCOMPARE(plan.source, QStringLiteral("plan"));
    QCOMPARE(plan.lat, 33.0);
    // Nothing usable: not valid, so the caller never centers on 0,0.
    const MapStart none = mapStart({}, true, 3, 0.0, 0.0, 0.0, 0.0);
    QVERIFY(!none.valid);
    QCOMPARE(none.source, QStringLiteral("none"));
    QVERIFY(!usablePosition(0.0, 0.0));
    QVERIFY(!usablePosition(91.0, 10.0));
    QVERIFY(usablePosition(36.0, -97.0));
}

void FenceEditorLogicTest::_addAtAircraftNeedsAConnectedAircraftAnd3dFix()
{
    QVERIFY(addAtAircraft(true, 3, 36.0, -97.0).ok);
    QVERIFY(addAtAircraft(true, 6, 36.0, -97.0).ok);
    const AddAtAircraft none = addAtAircraft(false, 3, 36.0, -97.0);
    QVERIFY(!none.ok);
    QVERIFY(!none.reason.isEmpty());
    const AddAtAircraft twoD = addAtAircraft(true, 2, 36.0, -97.0);
    QVERIFY(!twoD.ok);
    QVERIFY2(twoD.reason.contains(QStringLiteral("3D")), qPrintable(twoD.reason));
    QVERIFY(!addAtAircraft(true, 3, 0.0, 0.0).ok);
}

void FenceEditorLogicTest::_fenceLatLonMatchesBoundaryScale()
{
    const EditorView v = computeEditorView(base());
    const auto ring = fenceLatLon(v);
    QCOMPARE(ring.size(), v.fenceNed.size());
    QVERIFY(ring.size() >= 3);
    // Every fence point lies inside the boundary's bounding box, which is the inset made visible on the map.
    double minLat = 90, maxLat = -90, minLon = 180, maxLon = -180;
    for (const auto &p : base().boundaryLatLon) {
        minLat = qMin(minLat, p.first); maxLat = qMax(maxLat, p.first);
        minLon = qMin(minLon, p.second); maxLon = qMax(maxLon, p.second);
    }
    for (const auto &p : ring) {
        QVERIFY(p.first > minLat && p.first < maxLat);
        QVERIFY(p.second > minLon && p.second < maxLon);
    }
}

void FenceEditorLogicTest::_clickAddsAtTheClickedCoordinateAndDragMovesOnlyThatPoint()
{
    FenceEditorController *c = FenceEditorController::instance();
    c->clearPoints();
    c->addPoint(36.1, -97.1);
    c->addPoint(36.1, -97.2);
    c->addPoint(36.2, -97.2);
    QCOMPARE(c->points().size(), 3);
    QCOMPARE(c->points().at(2).toMap().value(QStringLiteral("lat")).toDouble(), 36.2);
    QCOMPARE(c->points().at(2).toMap().value(QStringLiteral("lon")).toDouble(), -97.2);
    c->setPoint(1, 36.15, -97.25);                 // a drag of handle 2 ends here
    QCOMPARE(c->points().at(1).toMap().value(QStringLiteral("lat")).toDouble(), 36.15);
    QCOMPARE(c->points().at(1).toMap().value(QStringLiteral("lon")).toDouble(), -97.25);
    QCOMPARE(c->points().at(0).toMap().value(QStringLiteral("lat")).toDouble(), 36.1);   // the others did not move
    QCOMPARE(c->points().at(2).toMap().value(QStringLiteral("lon")).toDouble(), -97.2);
    c->clearPoints();
}

void FenceEditorLogicTest::_planPolygonIsOfferedAsStartingBoundary()
{
    FenceEditorController *c = FenceEditorController::instance();
    c->clearPoints();
    auto coord = [](double lat, double lon) { return QVariant(QVariantMap{{QStringLiteral("lat"), lat}, {QStringLiteral("lon"), lon}}); };
    QVERIFY(!c->setBoundaryFromPlan({coord(36.0, -97.0), coord(36.0, -97.1)}));       // two points are not a boundary
    QCOMPARE(c->points().size(), 0);
    QVERIFY(!c->setBoundaryFromPlan({coord(0.0, 0.0), coord(0.0, 0.0), coord(0.0, 0.0)}));   // unusable positions
    QVERIFY(c->setBoundaryFromPlan({coord(36.0, -97.0), coord(36.0, -97.1), coord(36.1, -97.1), coord(36.1, -97.0)}));
    QCOMPARE(c->points().size(), 4);
    c->clearPoints();
}

void FenceEditorLogicTest::_pointAtAircraftIsAddedOnlyWithAFix()
{
    FenceEditorController *c = FenceEditorController::instance();
    c->clearPoints();
    QVERIFY(!c->addPointAtAircraft(true, 2, 36.0, -97.0));
    QCOMPARE(c->points().size(), 0);
    QVERIFY(!c->addPointAtAircraft(false, 3, 36.0, -97.0));
    QVERIFY(c->addPointAtAircraft(true, 3, 36.0, -97.0));
    QCOMPARE(c->points().size(), 1);
    QCOMPARE(c->points().at(0).toMap().value(QStringLiteral("lat")).toDouble(), 36.0);
    QVERIFY(c->addAtAircraftState(true, 3, 36.0, -97.0).value(QStringLiteral("ok")).toBool());
    QVERIFY(!c->addAtAircraftState(true, 1, 36.0, -97.0).value(QStringLiteral("reason")).toString().isEmpty());
    c->clearPoints();
}
