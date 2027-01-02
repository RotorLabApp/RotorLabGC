#include "FleetChecklistsTest.h"

#include "fleet/FleetChecklists.h"
#include "fleet/FleetClient.h"
#include "fleet/FleetStore.h"

#include <QtTest/QTest>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

namespace {

/// A station server that takes the request and answers only when told to.
struct HoldingServer
{
    QTcpServer server;
    QList<QTcpSocket *> held;
    bool listening = false;
    HoldingServer()
    {
        listening = server.listen(QHostAddress::LocalHost, 0);
        QObject::connect(&server, &QTcpServer::pendingConnectionAvailable, &server, [this]() {
            while (server.hasPendingConnections()) {
                held << server.nextPendingConnection();
            }
        });
    }
    QString url() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    void answer(int status, const QByteArray &body = "{}")
    {
        for (QTcpSocket *s : held) {
            s->readAll();
            s->write("HTTP/1.1 " + QByteArray::number(status) + " X\r\nContent-Type: application/json\r\nContent-Length: "
                     + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
            s->flush();
            s->disconnectFromHost();
        }
        held.clear();
    }
};

QJsonObject checklistRun(const QString &ref)
{
    QJsonObject r;
    r.insert(QStringLiteral("external_ref"), ref);
    r.insert(QStringLiteral("flight_ref"), QStringLiteral("flight-1"));
    r.insert(QStringLiteral("template_id"), 1);
    r.insert(QStringLiteral("kind"), QStringLiteral("preflight"));
    r.insert(QStringLiteral("name"), QStringLiteral("Preflight"));
    r.insert(QStringLiteral("completed_at"), QStringLiteral("2026-12-28T12:00:00Z"));
    r.insert(QStringLiteral("results"), QJsonArray{QJsonObject{{QStringLiteral("item"), QStringLiteral("Props")}, {QStringLiteral("ok"), true}}});
    return r;
}

struct Station
{
    HoldingServer srv;
    FleetClient client;
    FleetChecklists lists{&client};
    Station()
    {
        FleetStore::setOutboxJson({});
        FleetStore::setBaseUrl(srv.url());                 // the station's own settings: enrolled() reads the token
        FleetStore::setToken(QStringLiteral("test-token"));
        FleetStore::setServerPin(QString());
        client.setBaseUrl(srv.url());
        client.setToken(QStringLiteral("test-token"));
    }
    ~Station()
    {
        FleetStore::setToken(QString());
        FleetStore::setOutboxJson({});
    }
};

} // namespace

void FleetChecklistsTest::_keptBeforeTheServerAnswers()
{
    Station st;
    QVERIFY(st.srv.listening);
    st.lists.file(checklistRun(QStringLiteral("ref-1")));
    // The server has not answered. If GC were closed now, the checklist must already be on disk.
    QCOMPARE(st.lists.outboxCount(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);     // and it really was being sent
    QCOMPARE(st.lists.outboxCount(), 1);
}

void FleetChecklistsTest::_sentTwiceStaysOneRecord()
{
    Station st;
    st.lists.file(checklistRun(QStringLiteral("ref-2")));
    st.lists.file(checklistRun(QStringLiteral("ref-2")));
    QCOMPARE(st.lists.outboxCount(), 1);
    st.lists.file(checklistRun(QStringLiteral("ref-3")));
    QCOMPARE(st.lists.outboxCount(), 2);
}

void FleetChecklistsTest::_goneWhenTheServerAnswers()
{
    Station st;
    st.lists.file(checklistRun(QStringLiteral("ref-4")));
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
    QTest::qWait(100);
    st.srv.answer(200);
    QTRY_COMPARE_WITH_TIMEOUT(st.lists.outboxCount(), 0, 5000);
}

void FleetChecklistsTest::_stillKeptWhenTheServerFails()
{
    Station st;
    st.lists.file(checklistRun(QStringLiteral("ref-5")));
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
    QTest::qWait(100);
    st.srv.answer(503);
    QTest::qWait(500);
    QCOMPARE(st.lists.outboxCount(), 1);            // kept for the next try
}

void FleetChecklistsTest::_refusedForBadRequestIsKeptAndNotResent()
{
    Station st;
    st.lists.file(checklistRun(QStringLiteral("ref-6")));
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
    QTest::qWait(100);
    st.srv.answer(400, R"({"error":"bad"})");
    QTRY_COMPARE_WITH_TIMEOUT(st.lists.refusedCount(), 1, 5000);
    QCOMPARE(st.lists.outboxCount(), 1);            // kept for the pilot, not lost
    // and never sent again: no new connection when the retry would run
    QMetaObject::invokeMethod(&st.lists, "_retryOutbox");
    QTest::qWait(500);
    QVERIFY(st.srv.held.isEmpty());
}

namespace {
/// Enroll the station with `url` and point the client there.
void enrollWith(Station &st, const QString &url)
{
    FleetStore::setBaseUrl(url);
    FleetStore::setToken(QStringLiteral("test-token"));
    st.client.setBaseUrl(url);
    st.client.setToken(QStringLiteral("test-token"));
}

/// File a run and answer 503, so it stays held.
void holdOne(Station &st, const QString &ref)
{
    st.lists.file(checklistRun(ref));
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
    QTest::qWait(100);
    st.srv.answer(503);
    QTest::qWait(300);
}
}

void FleetChecklistsTest::_keptThroughDisconnectAndSentToTheSameServer()
{
    Station st;
    holdOne(st, QStringLiteral("ref-7"));
    st.client.reset();
    st.lists.reset();
    FleetStore::clearForDisconnect();
    QVERIFY(!FleetStore::enrolled());
    QCOMPARE(st.lists.outboxCount(), 1);

    enrollWith(st, st.srv.url());
    QCOMPARE(st.lists.waitingCount(), 1);
    QMetaObject::invokeMethod(&st.lists, "_retryOutbox");
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
    QTest::qWait(100);
    st.srv.answer(200);
    QTRY_COMPARE_WITH_TIMEOUT(st.lists.outboxCount(), 0, 5000);
}

void FleetChecklistsTest::_neverSentToAnotherServer()
{
    Station st;
    holdOne(st, QStringLiteral("ref-8"));
    HoldingServer other;
    FleetStore::clearForDisconnect();
    enrollWith(st, other.url());
    QCOMPARE(st.lists.waitingCount(), 0);
    QCOMPARE(st.lists.elsewhereCount(), 1);
    QMetaObject::invokeMethod(&st.lists, "_retryOutbox");
    QTest::qWait(700);
    QVERIFY(other.held.isEmpty());
    QCOMPARE(st.lists.outboxCount(), 1);
}

void FleetChecklistsTest::_notSentWhileTheClientPointsElsewhere()
{
    Station st;
    holdOne(st, QStringLiteral("ref-9"));
    HoldingServer other;
    st.client.setBaseUrl(other.url());          // Client and stored server differ.
    QMetaObject::invokeMethod(&st.lists, "_retryOutbox");
    QTest::qWait(700);
    QVERIFY(other.held.isEmpty());
    QCOMPARE(st.lists.outboxCount(), 1);
}

void FleetChecklistsTest::_heldBy590BelongsToThisEnrollment()
{
    Station st;
    FleetStore::setOutboxJson(QJsonDocument(QJsonArray{checklistRun(QStringLiteral("ref-10"))}).toJson());
    FleetChecklists upgraded(&st.client);
    QCOMPARE(upgraded.waitingCount(), 1);
    HoldingServer other;
    enrollWith(st, other.url());
    QCOMPARE(upgraded.waitingCount(), 0);
    QCOMPARE(upgraded.elsewhereCount(), 1);
}

void FleetChecklistsTest::_droppingOverTheLimitIsCounted()
{
    Station st;
    FleetStore::setToken(QString());
    for (int i = 0; i < 201; ++i) {
        st.lists.file(checklistRun(QStringLiteral("many-%1").arg(i)));
    }
    QCOMPARE(st.lists.outboxCount(), 200);
    QCOMPARE(st.lists.droppedCount(), 1);
}

void FleetChecklistsTest::_anotherStationNameIsNotSentAndCanBeRemoved()
{
    Station st;
    FleetStore::setStationId(4);
    holdOne(st, QStringLiteral("ref-11"));
    FleetStore::clearForDisconnect();
    enrollWith(st, st.srv.url());
    FleetStore::setStationId(9);                // New station number.
    QCOMPARE(st.lists.elsewhereCount(), 1);
    QMetaObject::invokeMethod(&st.lists, "_retryOutbox");
    QTest::qWait(700);
    QVERIFY(st.srv.held.isEmpty());
    QCOMPARE(st.lists.elsewhereRuns().size(), 1);
    QVERIFY(!st.lists.elsewhereRuns().at(0).toObject().contains(QStringLiteral("_for_url")));
    st.lists.removeElsewhere();
    QCOMPARE(st.lists.outboxCount(), 0);
    FleetStore::setStationId(0);
}

void FleetChecklistsTest::_heldUntilItsFlightIsReported()
{
    Station st;
    const QString flight = QStringLiteral("flight-held");
    QVERIFY(FleetStore::enqueueReportSamples(QJsonArray{QJsonObject{{QStringLiteral("flight_ref"), flight},
                                                                     {QStringLiteral("armed"), true}}}));
    QJsonObject run = checklistRun(QStringLiteral("ref-12"));
    run.insert(QStringLiteral("flight_ref"), flight);
    st.lists.file(run);
    QMetaObject::invokeMethod(&st.lists, "_retryOutbox");
    QTest::qWait(700);
    QVERIFY(st.srv.held.isEmpty());
    QCOMPARE(st.lists.waitingCount(), 1);

    FleetStore::acknowledgeReportSamples(1);
    FleetStore::markFlightRefsReported({flight});
    st.lists.sendReleased();
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
    QTest::qWait(100);
    st.srv.answer(200);
    QTRY_COMPARE_WITH_TIMEOUT(st.lists.outboxCount(), 0, 5000);
}

void FleetChecklistsTest::_unknownFlightStaysQueued()
{
    Station st;
    st.lists.file(checklistRun(QStringLiteral("ref-13")));
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
    QTest::qWait(100);
    st.srv.answer(404, R"({"error":"No report has named that flight yet."})");
    QTest::qWait(500);
    QCOMPARE(st.lists.waitingCount(), 1);
    QCOMPARE(st.lists.refusedCount(), 0);
    QMetaObject::invokeMethod(&st.lists, "_retryOutbox");
    QTRY_VERIFY_WITH_TIMEOUT(!st.srv.held.isEmpty(), 5000);
}
