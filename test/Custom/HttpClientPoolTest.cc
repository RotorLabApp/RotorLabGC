#include "HttpClientPoolTest.h"

#include "fleet/FleetClient.h"

#include <QtCore/QTimer>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QTest>

#include <memory>

namespace {

/// Keep-alive server that records the connection of each path. "/silent" gets no answer, "/slow" one after 3 s.
struct PoolServer
{
    QTcpServer server;
    QHash<QString, int> connectionOf;
    int connections = 0;

    bool listen()
    {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this]() {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                const int id = ++connections;
                auto buf = std::make_shared<QByteArray>();
                QObject::connect(s, &QTcpSocket::readyRead, s, [this, s, id, buf]() {
                    *buf += s->readAll();
                    if (buf->indexOf("\r\n\r\n") < 0) {
                        return;
                    }
                    const QString path = QString::fromLatin1(buf->split(' ').value(1));
                    buf->clear();
                    connectionOf.insert(path, id);
                    const auto answer = [s]() {
                        s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}");
                    };
                    if (path == QLatin1String("/slow")) {
                        QTimer::singleShot(3000, s, answer);
                    } else if (path != QLatin1String("/silent")) {
                        answer();
                    }
                });
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }
};

struct Client
{
    PoolServer srv;
    FleetClient client;
    QHash<QString, int> statusOf;
    bool start()
    {
        if (!srv.listen()) {
            return false;
        }
        client.setBaseUrl(QStringLiteral("http://127.0.0.1:%1").arg(srv.server.serverPort()));
        return true;
    }
    void get(const QString &path, int timeoutMs = 15000)
    {
        client.get(path, [this, path](const FleetReply &r) { statusOf.insert(path, r.status); }, timeoutMs);
    }
};

} // namespace

void HttpClientPoolTest::_after408OnSpareConnectionsRetriesArrive()
{
    QSKIP("the runner opens no unused connection");
}

void HttpClientPoolTest::_idleConnectionsExpireBeforeTheServers()
{
    Client c;
    QVERIFY(c.start());
    c.get(QStringLiteral("/a"));
    QTRY_COMPARE_WITH_TIMEOUT(c.statusOf.value(QStringLiteral("/a")), 200, 5000);
    QTest::qWait(7000);
    c.get(QStringLiteral("/b"));
    QTRY_COMPARE_WITH_TIMEOUT(c.statusOf.value(QStringLiteral("/b")), 200, 5000);
    QVERIFY(c.srv.connectionOf.value(QStringLiteral("/b")) != c.srv.connectionOf.value(QStringLiteral("/a")));
}

void HttpClientPoolTest::_resetStartsAfresh()
{
    Client c;
    QVERIFY(c.start());
    c.get(QStringLiteral("/a"));
    QTRY_COMPARE_WITH_TIMEOUT(c.statusOf.value(QStringLiteral("/a")), 200, 5000);
    c.client.reset();
    c.get(QStringLiteral("/b"));
    QTRY_COMPARE_WITH_TIMEOUT(c.statusOf.value(QStringLiteral("/b")), 200, 5000);
    QVERIFY(c.srv.connectionOf.value(QStringLiteral("/b")) != c.srv.connectionOf.value(QStringLiteral("/a")));
}

void HttpClientPoolTest::_noAnswerDropsTheOtherConnections()
{
    Client c;
    QVERIFY(c.start());
    c.get(QStringLiteral("/silent"), 1500);
    c.get(QStringLiteral("/a"));
    QTRY_COMPARE_WITH_TIMEOUT(c.statusOf.value(QStringLiteral("/a")), 200, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(c.statusOf.contains(QStringLiteral("/silent")), 5000);
    c.get(QStringLiteral("/b"));
    QTRY_COMPARE_WITH_TIMEOUT(c.statusOf.value(QStringLiteral("/b")), 200, 5000);
    QVERIFY(c.srv.connectionOf.value(QStringLiteral("/b")) != c.srv.connectionOf.value(QStringLiteral("/a")));
}

void HttpClientPoolTest::_aRequestUnderWaySurvivesIt()
{
    Client c;
    QVERIFY(c.start());
    c.get(QStringLiteral("/slow"));
    c.get(QStringLiteral("/silent"), 1000);
    QTRY_COMPARE_WITH_TIMEOUT(c.statusOf.value(QStringLiteral("/slow")), 200, 8000);
}
