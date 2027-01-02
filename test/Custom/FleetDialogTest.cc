#include "FleetDialogTest.h"

#include "fleet/FleetConnector.h"
#include "fleet/FleetStore.h"
#include "QGCCorePlugin.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtQml/QQmlApplicationEngine>
#include <QtQml/QQmlComponent>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtTest/QTest>

#include <memory>

namespace {

const QString kCode = QStringLiteral("Zx3-k_9QpL-mW_7a");

/// Answers enroll and GET; other requests get no answer.
class HoldingServer : public QObject
{
public:
    QTcpServer server;
    bool relinked = false;
    int station = 7;
    int others = 0;

    bool listen()
    {
        connect(&server, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                connect(s, &QTcpSocket::readyRead, this, [this, s, buf]() {
                    *buf += s->readAll();
                    if (buf->indexOf("\r\n\r\n") < 0) {
                        return;
                    }
                    const bool enroll = buf->startsWith("POST /api/gc/v1/enroll ");
                    if (!enroll && !buf->startsWith("GET ")) {
                        ++others;
                        return;
                    }
                    QByteArray body = R"({"pilots":[],"aircraft":[]})";
                    if (enroll) {
                        body = QJsonDocument(QJsonObject{
                                   {QStringLiteral("station_id"), station},
                                   {QStringLiteral("relinked"), relinked},
                                   {QStringLiteral("token"), QStringLiteral("rlgs_0123456789abcdefghijABCDEFGHIJ-_0123456789")}})
                                   .toJson(QJsonDocument::Compact);
                    }
                    buf->clear();
                    s->write("HTTP/1.1 200 X\r\nContent-Type: application/json\r\nContent-Length: "
                             + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                    s->disconnectFromHost();
                });
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }

    QString url() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
};

/// Stand-in for the main window.
const char *const kHarness = R"QML(
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QGroundControl
import QGroundControl.Controls

ApplicationWindow {
    id: mainWindow
    width: 1100
    height: 800
    visible: true
    color: QGroundControl.globalPalette.window
    function allowViewSwitch(previousValidationErrorCount) { return true }
    function showMessageDialog(dialogTitle, dialogText, buttons = Dialog.Ok, acceptFunction = null, closeFunction = null) {
        messageDialog.createObject(mainWindow, { title: dialogTitle, text: dialogText, buttons: buttons,
                                   acceptFunction: acceptFunction, closeFunction: closeFunction }).open()
    }
    QtObject { id: globals; objectName: "globals"; property int validationErrorCount: 0; property var activeVehicle: null }
    Component { id: messageDialog; QGCSimpleMessageDialog { } }
    Loader { objectName: "pageLoader"; anchors.fill: parent; source: "qrc:/Custom/qml/QGroundControl/AppSettings/FleetConnectorSettings.qml" }
}
)QML";

void walk(QQuickItem *item, QList<QQuickItem *> &out)
{
    if (!item || !item->isVisible()) {
        return;
    }
    out << item;
    for (QQuickItem *child : item->childItems()) {
        walk(child, out);
    }
}

QList<QQuickItem *> visibleItems(QQuickWindow *window)
{
    QList<QQuickItem *> out;
    walk(window->contentItem(), out);
    return out;
}

QList<QQuickItem *> ofType(QQuickWindow *window, const char *type)
{
    QList<QQuickItem *> out;
    for (QQuickItem *item : visibleItems(window)) {
        if (QByteArray(item->metaObject()->className()).contains(type)) {
            out << item;
        }
    }
    return out;
}

QObject *openDialog(QQuickWindow *window)
{
    for (QObject *o : window->findChildren<QObject *>()) {
        if (o->property("preventClose").isValid() && o->property("opened").toBool()) {
            return o;
        }
    }
    return nullptr;
}

QString focusName(QQuickWindow *window)
{
    QQuickItem *f = window->activeFocusItem();
    if (!f) {
        return QStringLiteral("none");
    }
    const QString text = f->property("text").toString();
    return QString::fromLatin1(f->metaObject()->className()).section(QLatin1Char('_'), 0, 0)
           + (text.isEmpty() ? QString() : QStringLiteral(" '%1'").arg(text));
}

/// Held items as one line.
QString kept()
{
    FleetConnector *const c = FleetConnector::instance();
    return QStringLiteral("enrolled=%1 checklists=%2 liveReports=%3 heldReports=%4 waitingLogs=%5 heldLogs=%6")
        .arg(c->enrolled()).arg(c->outboxCount()).arg(c->unsentFlightReports()).arg(c->heldFlightReports())
        .arg(c->flightLogsWaiting()).arg(c->heldFlightLogs());
}

QByteArray checklists(const QString &url, int station)
{
    QJsonArray a;
    for (const char *ref : {"pictures-pre", "pictures-post"}) {
        a.append(QJsonObject{{QStringLiteral("external_ref"), QLatin1String(ref)}, {QStringLiteral("flight_ref"), QStringLiteral("f1")},
                             {QStringLiteral("_for_url"), url}, {QStringLiteral("_for_pin"), QString()},
                             {QStringLiteral("_for_station_id"), station}});
    }
    return QJsonDocument(a).toJson(QJsonDocument::Compact);
}

bool enrollTo(HoldingServer &srv)
{
    FleetConnector *const c = FleetConnector::instance();
    c->enroll(srv.url(), kCode, QStringLiteral("Truck 4 tablet"));
    return QTest::qWaitFor([c]() { return c->state() == FleetConnector::Connected; }, 15000);
}

/// Station 9 with two checklists, one flight report and one flight log unsent.
bool connectedWithUnsent(HoldingServer &srv)
{
    FleetConnector *const c = FleetConnector::instance();
    c->disconnectFromServer(true);
    FleetStore::setBaseUrl(srv.url());
    FleetStore::setToken(QStringLiteral("earlier-token"));
    FleetStore::setStationId(7);
    FleetStore::enqueueReportSamples(QJsonDocument::fromJson(
        R"([{"flight_ref":"f1","armed":true},{"flight_ref":"f1","armed":false}])").array());
    FleetStore::enqueueFlightDetails(QJsonDocument::fromJson(R"({"flight_ref":"f1","details":{}})").object());
    FleetStore::setLogQueueJson(R"([{"ref":"f1","callsign":"Demo 1","name":"a.ulg"}])");
    c->disconnectFromServer();
    srv.station = 9;
    srv.relinked = true;
    if (!enrollTo(srv)) {
        return false;
    }
    FleetStore::setOutboxJson(checklists(srv.url(), 9));
    return true;
}


/// The settings page in a window of the given size.
struct Page
{
    std::unique_ptr<QObject> made;
    QQuickWindow *window = nullptr;
    QObject *page = nullptr;
    Page(int w, int h)
    {
        static QQmlApplicationEngine *engine = QGCCorePlugin::instance()->createQmlApplicationEngine(nullptr);
        QQmlComponent comp(engine);
        comp.setData(kHarness, QUrl(QStringLiteral("qrc:/Custom/qml/QGroundControl/AppSettings/DialogHarness.qml")));
        made.reset(comp.create(engine->rootContext()));
        window = qobject_cast<QQuickWindow *>(made.get());
        if (!window) {
            qWarning() << comp.errorString();
            return;
        }
        window->resize(w, h);
        window->show();
        window->requestActivate();
        QTest::qWait(500);
        QObject *loader = window->findChild<QObject *>(QStringLiteral("pageLoader"));
        page = loader ? loader->property("item").value<QObject *>() : nullptr;
    }
    void call(const char *fn)
    {
        QMetaObject::invokeMethod(page, fn);
        QTest::qWait(500);
    }
    void press(Qt::Key key)
    {
        QTest::keyClick(window, key);
        QTest::qWait(300);
    }
    QString focus() const { return focusName(window); }
    bool open() const { return openDialog(window); }
    /// Tab until `name` is in the focused item's name.
    bool tabTo(const QString &name)
    {
        for (int i = 0; i < 12 && !focus().contains(name); ++i) {
            press(Qt::Key_Tab);
        }
        return focus().contains(name);
    }
    QString label(const QString &start) const
    {
        for (QQuickItem *l : ofType(window, "Label")) {
            if (l->property("text").toString().startsWith(start)) {
                return l->property("text").toString();
            }
        }
        return {};
    }
    /// Dialog items outside the window.
    QString outside() const
    {
        QStringList out;
        for (const char *type : {"QGCButton", "Choice", "Label"}) {
            for (QQuickItem *item : ofType(window, type)) {
                bool inDialog = false;
                for (QQuickItem *p = item; p; p = p->parentItem()) {
                    inDialog = inDialog || QByteArray(p->metaObject()->className()).contains("PopupItem");
                }
                if (!inDialog) {
                    continue;
                }
                const QRectF r = item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
                if (r.left() < 0 || r.right() > window->width() || r.top() < 0 || r.bottom() > window->height()) {
                    out << QStringLiteral("%1 '%2' x=%3..%4 y=%5..%6").arg(QLatin1String(type), item->property("text").toString().left(30))
                               .arg(r.left()).arg(r.right()).arg(r.top()).arg(r.bottom());
                }
            }
        }
        return out.join(QStringLiteral("; "));
    }
};

/// Items held from the first sign-in, enrolled with the second server.
bool heldElsewhere(HoldingServer &first, HoldingServer &second)
{
    if (!connectedWithUnsent(first)) {
        return false;
    }
    FleetConnector::instance()->disconnectFromServer();
    second.station = 12;
    return enrollTo(second);
}

} // namespace

void FleetDialogTest::init()
{
    UnitTest::init();
    FleetConnector::instance()->disconnectFromServer(true);
}

void FleetDialogTest::cleanup()
{
    FleetConnector::instance()->disconnectFromServer(true);
    UnitTest::cleanup();
}

void FleetDialogTest::_keptLinesShowWithoutTemplates()
{
    HoldingServer first;
    HoldingServer second;
    QVERIFY(first.listen() && second.listen());
    QVERIFY(connectedWithUnsent(first));
    FleetConnector::instance()->disconnectFromServer();
    FleetStore::setOutboxJson({});          // No checklist.
    second.station = 12;
    QVERIFY(enrollTo(second));
    Page p(1100, 800);
    QVERIFY(p.page);
    QVERIFY(!p.label(QStringLiteral("Kept on this computer")).isEmpty());
}

void FleetDialogTest::_disconnectCountsIncludeWhatIsHeld()
{
    HoldingServer first;
    HoldingServer second;
    QVERIFY(first.listen() && second.listen());
    QVERIFY(heldElsewhere(first, second));
    FleetStore::enqueueFlightDetails(QJsonDocument::fromJson(R"({"flight_ref":"f2","details":{}})").object());
    Page p(1100, 800);
    QVERIFY(p.page);
    p.call("confirmDisconnect");
    QCOMPARE(p.label(QStringLiteral("Not sent yet")),
             QStringLiteral("Not sent yet: 2 checklist(s), 2 flight report(s), 1 flight log(s)."));
}

void FleetDialogTest::_dialogsFitAPhone()
{
    HoldingServer srv;
    QVERIFY(srv.listen());
    QVERIFY(connectedWithUnsent(srv));
    Page p(390, 844);
    QVERIFY(p.page);
    p.call("confirmDisconnect");
    QVERIFY(p.open());
    QVERIFY2(p.outside().isEmpty(), qPrintable(p.outside()));
    p.press(Qt::Key_Escape);
    p.call("confirmRemoveChecklists");
    QVERIFY(p.open());
    QVERIFY2(p.outside().isEmpty(), qPrintable(p.outside()));
    p.press(Qt::Key_Escape);
    p.page->setProperty("_address", srv.url());
    p.page->setProperty("_code", kCode);
    p.call("confirmEnroll");
    QVERIFY(p.open());
    QVERIFY2(p.outside().isEmpty(), qPrintable(p.outside()));
}

void FleetDialogTest::_keyboard()
{
    HoldingServer srv;
    QVERIFY(srv.listen());
    QVERIFY(connectedWithUnsent(srv));
    Page p(1100, 800);
    QVERIFY(p.page);
    FleetConnector *const c = FleetConnector::instance();
    const QString before = kept();

    p.call("confirmDisconnect");
    QVERIFY2(p.focus().contains(QStringLiteral("Send them first")), qPrintable(p.focus()));
    QVERIFY(p.tabTo(QStringLiteral("'Cancel'")));
    QVERIFY(p.tabTo(QStringLiteral("'Ok'")));
    p.press(Qt::Key_Escape);
    QVERIFY(!p.open());
    QCOMPARE(kept(), before);

    p.call("confirmDisconnect");
    p.press(Qt::Key_Return);
    QVERIFY(!p.open());
    QVERIFY(c->enrolled());
    QCOMPARE(kept(), before);

    p.call("confirmRemoveChecklists");
    QVERIFY2(p.focus().contains(QStringLiteral("'Cancel'")), qPrintable(p.focus()));
    p.press(Qt::Key_Enter);
    QVERIFY(!p.open());
    QCOMPARE(kept(), before);

    p.call("confirmDisconnect");
    QVERIFY(p.tabTo(QStringLiteral("remove them")));
    p.press(Qt::Key_Return);
    QVERIFY(p.open());
    QVERIFY2(p.focus().contains(QStringLiteral("'Ok'")), qPrintable(p.focus()));
    QCOMPARE(kept(), before);
    p.press(Qt::Key_Return);
    QVERIFY(!p.open());
    QVERIFY(!c->enrolled());
    QCOMPARE(c->outboxCount(), 0);
}

void FleetDialogTest::_phoneByKeyboardAlone()
{
    HoldingServer srv;
    QVERIFY(srv.listen());
    QVERIFY(connectedWithUnsent(srv));
    Page p(390, 844);
    QVERIFY(p.page);
    FleetConnector *const c = FleetConnector::instance();
    const QString before = kept();

    p.call("confirmDisconnect");
    for (const char *name : {"Send them first", "keep them", "remove them", "'Cancel'", "'Ok'"}) {
        QVERIFY2(p.tabTo(QLatin1String(name)), name);
        QVERIFY2(p.outside().isEmpty(), qPrintable(p.outside()));
    }
    p.press(Qt::Key_Return);
    QVERIFY(!p.open());
    QVERIFY(c->enrolled());
    QCOMPARE(kept(), before);

    p.call("confirmDisconnect");
    QVERIFY(p.tabTo(QStringLiteral("keep them")));
    p.press(Qt::Key_Return);
    QVERIFY(!p.open());
    QVERIFY(!c->enrolled());
    QCOMPARE(c->outboxCount(), 2);
    QCOMPARE(c->heldFlightReports(), 1);
    QCOMPARE(c->heldFlightLogs(), 1);
}

void FleetDialogTest::_removeDeletesWhatTheDialogNamed()
{
    HoldingServer first;
    HoldingServer second;
    QVERIFY(first.listen() && second.listen());
    QVERIFY(heldElsewhere(first, second));
    FleetStore::enqueueFlightDetails(QJsonDocument::fromJson(R"({"flight_ref":"f2","details":{}})").object());
    FleetStore::setLogQueueJson(R"([{"ref":"f2","callsign":"Demo 2","name":"b.ulg"}])");
    FleetConnector *const c = FleetConnector::instance();
    Page p(390, 844);
    QVERIFY(p.page);
    QVERIFY(c->preflightTemplates().isEmpty());
    const int checklists = c->outboxCount();
    const int reports = c->unsentFlightReports() + c->heldFlightReports();
    const int logs = c->flightLogsWaiting() + c->heldFlightLogs();
    p.call("confirmDisconnect");
    QCOMPARE(p.label(QStringLiteral("Not sent yet")),
             QStringLiteral("Not sent yet: %1 checklist(s), %2 flight report(s), %3 flight log(s).")
                 .arg(checklists).arg(reports).arg(logs));
    QCOMPARE(reports, 2);
    QVERIFY(checklists > 0 && logs > 0);
    QVERIFY(p.tabTo(QStringLiteral("remove them")));
    p.press(Qt::Key_Return);
    p.press(Qt::Key_Return);
    QVERIFY(!c->enrolled());
    QCOMPARE(c->outboxCount(), 0);
    QCOMPARE(c->unsentFlightReports() + c->heldFlightReports(), 0);
    QCOMPARE(c->flightLogsWaiting() + c->heldFlightLogs(), 0);
}
