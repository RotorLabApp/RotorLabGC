#include "FenceEditorPictureTest.h"

#include <QtCore/QDir>
#include <QtCore/QSettings>
#include <QtGui/QImage>
#include <QtGui/QMouseEvent>
#include <QtGui/QPointingDevice>
#include <QtPositioning/QGeoCoordinate>
#include <QtQml/QQmlApplicationEngine>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtTest/QTest>

#include "FenceEditorController.h"
#include "QGCCorePlugin.h"
#include "FlightMapSettings.h"
#include "QGCPalette.h"
#include "SettingsManager.h"

namespace {
/// Finds an item by objectName through the VISUAL tree: items made by a Loader or a Repeater are visual children but
/// not always QObject children of the page, so QObject::findChild can miss them.
/// RL_PICTURE_ONLY: comma separated name parts (for example "drawn-desktop-light,focus"); only pictures whose name
/// contains one of them are taken. Empty: all of them.
bool wanted(const QString &name)
{
    const QStringList parts = qEnvironmentVariable("RL_PICTURE_ONLY").split(QLatin1Char(','), Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        return true;
    }
    for (const QString &p : parts) {
        if (name.contains(p.trimmed())) {
            return true;
        }
    }
    return false;
}

QQuickItem *findVisual(QQuickItem *root, const QString &name)
{
    if (root->objectName() == name) {
        return root;
    }
    for (QQuickItem *child : root->childItems()) {
        if (QQuickItem *hit = findVisual(child, name)) {
            return hit;
        }
    }
    return nullptr;
}
} // namespace

void FenceEditorPictureTest::_pictures()
{
    const QString outDir = qEnvironmentVariable("RL_PICTURE_OUT");
    if (outDir.isEmpty()) {
        QSKIP("RL_PICTURE_OUT not set: this is the picture job, not a regression test");
    }
    if (!qEnvironmentVariable("RL_PICTURE_REALMAP").isEmpty()) {
        QSKIP("RL_PICTURE_REALMAP is set: only the real-map pictures are taken");
    }
    QVERIFY(QDir().mkpath(outDir));

    QQmlApplicationEngine *engine = QGCCorePlugin::instance()->createQmlApplicationEngine(nullptr);
    const QUrl page(QStringLiteral("qrc:/Custom/qml/QGroundControl/AppSettings/FenceEditorSettings.qml"));

    const QStringList states = {QStringLiteral("empty"), QStringLiteral("drawn"), QStringLiteral("crossing"), QStringLiteral("waiting"),
                                QStringLiteral("signed"), QStringLiteral("refused"), QStringLiteral("offline"),
                                QStringLiteral("ceilingoff"), QStringLiteral("ceilingunread"), QStringLiteral("matched"), QStringLiteral("nomap"), QStringLiteral("mapnofix")};
    const struct { const char *name; int w; int h; } sizes[] = {{"desktop", 1100, 800}, {"phone", 390, 844}};
    int saved = 0;
    for (const bool dark : {false, true}) {
        QGCPalette::setGlobalTheme(dark ? QGCPalette::Dark : QGCPalette::Light);
        for (const auto &size : sizes) {
            for (const QString &state : states) {
                if (!wanted(QStringLiteral("%1-%2-%3").arg(state, QLatin1String(size.name), dark ? QStringLiteral("dark") : QStringLiteral("light")))) {
                    continue;
                }
                FenceEditorController::instance()->setUpPicture(state);
                QQuickWindow window;
                window.resize(size.w, size.h);
                window.setColor(dark ? QColor(0x20, 0x20, 0x20) : QColor(0xf0, 0xf0, 0xf0));
                QQmlComponent comp(engine, page);
                QVERIFY2(comp.status() == QQmlComponent::Ready, qPrintable(comp.errorString()));
                QQuickItem *item = qobject_cast<QQuickItem *>(comp.create(engine->rootContext()));
                QVERIFY2(item, qPrintable(comp.errorString()));
                item->setParentItem(window.contentItem());
                item->setWidth(size.w);
                item->setHeight(size.h);
                window.show();
                QTest::qWait(600);
                const QImage img = window.grabWindow();
                QVERIFY(!img.isNull());
                const QString file = QStringLiteral("%1/fence-editor-%2-%3-%4.png").arg(outDir, state, QLatin1String(size.name), dark ? QStringLiteral("dark") : QStringLiteral("light"));
                QVERIFY(img.save(file));
                ++saved;
                // The whole page in one long picture: the window is made as tall as the page, then grabbed again.
                QQuickItem *flick = findVisual(item, QStringLiteral("pageFlick"));
                QVERIFY(flick);
                // Taller window, then measure again until the page's height stops changing: wrapped text takes its final
                // height only after the width and height settle (run 52274663039: the last lines were cut off).
                int fullHeight = size.h;
                for (int pass = 0; pass < 6; ++pass) {
                    const int wanted = qMax(size.h, int(flick->property("contentHeight").toDouble()) + 4);
                    if (pass > 0 && wanted == fullHeight) {
                        break;
                    }
                    fullHeight = wanted;
                    window.resize(size.w, fullHeight);
                    item->setHeight(fullHeight);
                    QTest::qWait(600);
                }
                const QImage full = window.grabWindow();
                QVERIFY(!full.isNull());
                QVERIFY(full.save(file.chopped(4) + QStringLiteral("-full.png")));
                ++saved;
                delete item;
            }
        }
    }
    // Keyboard focus, one picture per control type (a text field, a button, a radio button), drawn state, desktop width.
    const struct { const char *name; const char *object; } focusTargets[] = {{"field", "latField0"}, {"button", "sendButton"}, {"radio", "actionRadio0"}};
    for (const bool dark : {false, true}) {
        QGCPalette::setGlobalTheme(dark ? QGCPalette::Dark : QGCPalette::Light);
        for (const auto &target : focusTargets) {
            if (!wanted(QStringLiteral("focus-%1-desktop-%2").arg(QLatin1String(target.name), dark ? QStringLiteral("dark") : QStringLiteral("light")))) {
                continue;
            }
            FenceEditorController::instance()->setUpPicture(QStringLiteral("drawn"));
            QQuickWindow window;
            window.resize(1100, 800);
            window.setColor(dark ? QColor(0x20, 0x20, 0x20) : QColor(0xf0, 0xf0, 0xf0));
            QQmlComponent comp(engine, page);
            QVERIFY2(comp.status() == QQmlComponent::Ready, qPrintable(comp.errorString()));
            QQuickItem *item = qobject_cast<QQuickItem *>(comp.create(engine->rootContext()));
            QVERIFY2(item, qPrintable(comp.errorString()));
            item->setParentItem(window.contentItem());
            item->setWidth(1100);
            item->setHeight(800);
            window.show();
            QTest::qWait(500);
            QQuickItem *control = findVisual(item, QLatin1String(target.object));
            QVERIFY2(control, target.object);
            control->forceActiveFocus(Qt::TabFocusReason);
            QTest::qWait(300);
            const QImage img = window.grabWindow();
            QVERIFY(!img.isNull());
            QVERIFY(img.save(QStringLiteral("%1/fence-editor-focus-%2-desktop-%3.png").arg(outDir, QLatin1String(target.name), dark ? QStringLiteral("dark") : QStringLiteral("light"))));
            ++saved;
            delete item;
        }
    }
    if (qEnvironmentVariable("RL_PICTURE_ONLY").isEmpty()) {
        QCOMPARE(saved, 102);
    } else {
        QVERIFY(saved > 0);
    }
    // Not deleted: CustomPlugin::cleanup() removes its URL interceptor from this engine at shutdown (G124 pictures run
    // 52274663039 crashed there after the engine was deleted). The test process ends right after.
}

void FenceEditorPictureTest::_lastLineCanBeScrolledIntoView()
{
    QQmlApplicationEngine *engine = QGCCorePlugin::instance()->createQmlApplicationEngine(nullptr);
    const QUrl page(QStringLiteral("qrc:/Custom/qml/QGroundControl/AppSettings/FenceEditorSettings.qml"));
    for (const QString &state : {QStringLiteral("empty"), QStringLiteral("drawn"), QStringLiteral("crossing"), QStringLiteral("waiting"),
                                 QStringLiteral("signed"), QStringLiteral("refused"), QStringLiteral("offline")}) {
        FenceEditorController::instance()->setUpPicture(state);
        QQuickWindow window;
        window.resize(390, 844);
        QQmlComponent comp(engine, page);
        QVERIFY2(comp.status() == QQmlComponent::Ready, qPrintable(comp.errorString()));
        QQuickItem *item = qobject_cast<QQuickItem *>(comp.create(engine->rootContext()));
        QVERIFY2(item, qPrintable(comp.errorString()));
        item->setParentItem(window.contentItem());
        item->setWidth(390);
        item->setHeight(844);
        window.show();
        QTest::qWait(600);
        QQuickItem *flick = findVisual(item, QStringLiteral("pageFlick"));
        QQuickItem *end = findVisual(item, QStringLiteral("pageEnd"));
        QVERIFY2(flick && end, qPrintable(state));
        const qreal contentHeight = flick->property("contentHeight").toDouble();
        // the content is at least as tall as the end marker's bottom edge
        const QPointF endInContent = end->mapToItem(flick->property("contentItem").value<QQuickItem *>(), QPointF(0, end->height()));
        QVERIFY2(contentHeight >= endInContent.y(), qPrintable(QStringLiteral("%1: contentHeight %2 < end %3").arg(state).arg(contentHeight).arg(endInContent.y())));
        // scrolled to the bottom, the end marker is inside the window
        flick->setProperty("contentY", qMax(0.0, contentHeight - flick->height()));
        QTest::qWait(200);
        const QPointF endInWindow = end->mapToItem(window.contentItem(), QPointF(0, end->height()));
        QVERIFY2(endInWindow.y() <= window.height() && endInWindow.y() > 0,
                 qPrintable(QStringLiteral("%1: the end of the page is at y=%2 in an 844 px window").arg(state).arg(endInWindow.y())));
        delete item;
    }
    // Not deleted: CustomPlugin::cleanup() removes its URL interceptor from this engine at shutdown (G124 pictures run
    // 52274663039 crashed there after the engine was deleted). The test process ends right after.
}

/// The real map, not the stand-in: GC's own FlightMap with the stock Esri provider (no key), in the picture job's scratch profile.
/// RL_PICTURE_REALMAP=online: network on; street and satellite tiles at desktop and phone width, a click, a drag, a zoom, the Plan
/// view panel, the page opened from a plan polygon. =offline: the same scratch profile started with a dead proxy: saved tiles plus the
/// grid behind, then a view over tiles that were never saved. The boundary is drawn around a real field (the Polo Field in Golden
/// Gate Park, San Francisco) so a person can see whether the lines sit where they should.
void FenceEditorPictureTest::_realMap()
{
    const QString mode = qEnvironmentVariable("RL_PICTURE_REALMAP");
    const QString outDir = qEnvironmentVariable("RL_PICTURE_OUT");
    if (mode.isEmpty() || outDir.isEmpty()) {
        QSKIP("RL_PICTURE_REALMAP / RL_PICTURE_OUT not set: this is the picture job, not a regression test");
    }
    QVERIFY(QDir().mkpath(outDir));
    const bool offline = mode == QLatin1String("offline");
    QSettings().setValue(QStringLiteral("RotorLab/aiStrip"), true);       // the scratch profile of the job, never a customer's

    QQmlApplicationEngine *engine = QGCCorePlugin::instance()->createQmlApplicationEngine(nullptr);
    const QUrl page(QStringLiteral("qrc:/Custom/qml/QGroundControl/AppSettings/FenceEditorSettings.qml"));
    FenceEditorController *c = FenceEditorController::instance();
    FlightMapSettings *fms = SettingsManager::instance()->flightMapSettings();
    fms->mapProvider()->setRawValue(QStringLiteral("Esri"));

    const auto field = []() {
        const double lat = 37.76825, lon = -122.49275, dLat = 0.00145, dLon = 0.00325;   // just outside the Polo Field track, read off the first real-map picture
        return QVariantList{QVariantMap{{QStringLiteral("lat"), lat + dLat}, {QStringLiteral("lon"), lon - dLon}},
                            QVariantMap{{QStringLiteral("lat"), lat + dLat}, {QStringLiteral("lon"), lon + dLon}},
                            QVariantMap{{QStringLiteral("lat"), lat - dLat}, {QStringLiteral("lon"), lon + dLon}},
                            QVariantMap{{QStringLiteral("lat"), lat - dLat}, {QStringLiteral("lon"), lon - dLon}}};
    };
    int saved = 0;
    const auto scenePoint = [](QQuickItem *it, qreal fx, qreal fy) { return it->mapToScene(QPointF(it->width() * fx, it->height() * fy)).toPoint(); };

    struct Variant { const char *name; const char *type; int w; int h; bool dark; bool interact; bool touch; };
    const QList<Variant> variants = offline
        ? QList<Variant>{{"street-desktop", "World Street", 1100, 800, false, false, false}}
        : QList<Variant>{{"street-desktop", "World Street", 1100, 800, false, true, false},
                         {"satellite-desktop", "World Satellite", 1100, 800, false, false, false},
                         {"satellite-desktop-dark", "World Satellite", 1100, 800, true, false, false},
                         {"street-phone", "World Street", 390, 844, false, false, true},
                         {"satellite-phone", "World Satellite", 390, 844, false, false, false}};
    for (const Variant &v : variants) {
        QGCPalette::setGlobalTheme(v.dark ? QGCPalette::Dark : QGCPalette::Light);
        fms->mapType()->setRawValue(QString::fromLatin1(v.type));
        c->setUpPicture(QStringLiteral("drawn"));
        c->setPictureMapMode(offline ? 3 : 0);
        c->setBoundaryFromPlan(field());
        QQuickWindow window;
        window.resize(v.w, v.h);
        window.setColor(v.dark ? QColor(0x20, 0x20, 0x20) : QColor(0xf0, 0xf0, 0xf0));
        QQmlComponent comp(engine, page);
        QVERIFY2(comp.status() == QQmlComponent::Ready, qPrintable(comp.errorString()));
        QQuickItem *item = qobject_cast<QQuickItem *>(comp.create(engine->rootContext()));
        QVERIFY2(item, qPrintable(comp.errorString()));
        item->setParentItem(window.contentItem());
        item->setWidth(v.w);
        item->setHeight(v.h);
        window.show();
        const auto shot = [&](const QString &name) {
            const QImage img = window.grabWindow();
            QVERIFY(!img.isNull());
            QVERIFY(img.save(QStringLiteral("%1/fence-map-%2-%3-%4.png").arg(outDir, mode, QLatin1String(v.name), name)));
            ++saved;
        };
        QTest::qWait(700);
        shot(QStringLiteral("1-first-paint"));
        QTest::qWait(offline ? 8000 : 15000);
        shot(QStringLiteral("2-tiles"));

        QQuickItem *mapBox = findVisual(item, QStringLiteral("mapBox"));
        QQuickItem *fenceMap = findVisual(item, QStringLiteral("fenceMap"));
        QVERIFY(mapBox);
        QVERIFY2(fenceMap, "the FlightMap was not created");

        if (offline) {
            // A view over tiles that were never saved: the grid behind the map shows through.
            const QGeoCoordinate center = fenceMap->property("center").value<QGeoCoordinate>();
            fenceMap->setProperty("center", QVariant::fromValue(QGeoCoordinate(center.latitude(), center.longitude() + 0.02)));
            QTest::qWait(8000);
            shot(QStringLiteral("3-over-tiles-never-saved"));
        } else if (v.interact) {
            const int before = c->points().size();
            QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier, scenePoint(mapBox, 0.08, 0.50));
            QTest::qWait(1500);
            QVERIFY2(c->points().size() == before + 1, qPrintable(QStringLiteral("points before %1, after %2").arg(before).arg(c->points().size())));
            shot(QStringLiteral("3-point-added-by-click"));
            QQuickItem *h0 = findVisual(item, QStringLiteral("boundaryHandle0"));
            QVERIFY(h0);
            const QVariantMap p0 = c->points().at(0).toMap();
            const QPoint from = scenePoint(h0, 0.5, 0.5);
            QTest::mousePress(&window, Qt::LeftButton, Qt::NoModifier, from);
            QTest::qWait(100);
            for (int i = 1; i <= 8; ++i) {
                // Moves with the left button held, as a finger or a mouse would send them.
                const QPointF pos = QPointF(from + QPoint(i * 9, i * 6));
                QMouseEvent move(QEvent::MouseMove, pos, window.mapToGlobal(pos), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
                QCoreApplication::sendEvent(&window, &move);
                QTest::qWait(60);
            }
            QTest::mouseRelease(&window, Qt::LeftButton, Qt::NoModifier, from + QPoint(72, 48));
            QTest::qWait(1500);
            const QVariantMap p0After = c->points().at(0).toMap();
            QVERIFY2(p0After.value(QStringLiteral("lat")) != p0.value(QStringLiteral("lat")) || p0After.value(QStringLiteral("lon")) != p0.value(QStringLiteral("lon")), "the drag did not move the point");
            shot(QStringLiteral("4-point-dragged"));
            fenceMap->setProperty("zoomLevel", fenceMap->property("zoomLevel").toDouble() + 2.0);
            QTest::qWait(10000);
            shot(QStringLiteral("5-zoomed-in"));
        }
        else if (v.touch) {
            // A finger on the first handle: the point moves, the map does not pan under it.
            QQuickItem *h0 = findVisual(item, QStringLiteral("boundaryHandle0"));
            QVERIFY(h0);
            const QVariantMap p0 = c->points().at(0).toMap();
            const QGeoCoordinate centerBefore = fenceMap->property("center").value<QGeoCoordinate>();
            QPointingDevice *touchDevice = QTest::createTouchDevice();
            const QPoint from = scenePoint(h0, 0.5, 0.5);
            QTest::QTouchEventSequence finger = QTest::touchEvent(&window, touchDevice);
            finger.press(0, from, &window).commit();
            QTest::qWait(100);
            for (int i = 1; i <= 8; ++i) {
                finger.move(0, from + QPoint(i * 6, i * 5), &window).commit();
                QTest::qWait(60);
            }
            finger.release(0, from + QPoint(48, 40), &window).commit();
            QTest::qWait(1500);
            const QVariantMap p0After = c->points().at(0).toMap();
            QVERIFY2(p0After.value(QStringLiteral("lat")) != p0.value(QStringLiteral("lat")) || p0After.value(QStringLiteral("lon")) != p0.value(QStringLiteral("lon")), "the touch drag did not move the point");
            const QGeoCoordinate centerAfter = fenceMap->property("center").value<QGeoCoordinate>();
            QVERIFY2(qAbs(centerAfter.latitude() - centerBefore.latitude()) < 1e-6 && qAbs(centerAfter.longitude() - centerBefore.longitude()) < 1e-6, "the map panned under the finger");
            shot(QStringLiteral("3-point-dragged-by-touch"));
        }
        delete item;
    }

    if (!offline) {
        // The Plan view's panel with its "Fence and boundary" button (stock GeoFenceEditor on a stand-in controller).
        QGCPalette::setGlobalTheme(QGCPalette::Light);
        QQmlComponent panel(engine);
        panel.setData(QByteArrayLiteral(
            "import QtQuick\nimport QGroundControl.Controls\n"
            "Item { width: 380; height: 560\n"
            "  GeoFenceEditor { anchors.fill: parent; flightMap: null\n"
            "    myGeoFenceController: QtObject { property bool supported: true; property var params: []; property var paramLabels: []\n"
            "      property var polygons: ({ count: 1, get: function(i) { return { inclusion: true, path: [] } } }) } } }\n"), QUrl());
        QQuickItem *panelItem = panel.status() == QQmlComponent::Ready ? qobject_cast<QQuickItem *>(panel.create(engine->rootContext())) : nullptr;
        if (panelItem) {
            QQuickWindow w2;
            w2.resize(380, 560);
            panelItem->setParentItem(w2.contentItem());
            w2.show();
            QTest::qWait(800);
            const QImage img = w2.grabWindow();
            if (!img.isNull() && img.save(QStringLiteral("%1/fence-map-%2-6-plan-panel.png").arg(outDir, mode))) {
                ++saved;
            }
            delete panelItem;
        } else {
            qWarning() << "plan panel stand-in not created:" << panel.errorString();
        }
        // The page opened from a plan polygon, as the button does.
        fms->mapType()->setRawValue(QStringLiteral("World Satellite"));
        c->setUpPicture(QStringLiteral("empty"));
        c->setPictureMapMode(0);
        c->setBoundaryFromPlan(field());
        QQuickWindow w3;
        w3.resize(1100, 800);
        QQmlComponent comp3(engine, page);
        QQuickItem *item3 = qobject_cast<QQuickItem *>(comp3.create(engine->rootContext()));
        QVERIFY(item3);
        item3->setParentItem(w3.contentItem());
        item3->setWidth(1100);
        item3->setHeight(800);
        w3.show();
        QTest::qWait(12000);
        const QImage img3 = w3.grabWindow();
        if (!img3.isNull() && img3.save(QStringLiteral("%1/fence-map-%2-7-opened-from-a-plan-polygon.png").arg(outDir, mode))) {
            ++saved;
        }
        delete item3;
    }
    QVERIFY(saved >= 3);
}
