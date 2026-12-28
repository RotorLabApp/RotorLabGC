#include "ProvisionSignLogicTest.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QJsonDocument>
#include <QtTest/QTest>

#include "ProvisionSignLogic.h"

using namespace RlProvision;

namespace {

const QByteArray kBundle = QByteArrayLiteral("{\"aircraft_serial\":\"KA-0001\",\"schema\":\"rotorlab-gc-fence-bundle-v1\"}");

QString shaOf(const QByteArray &b)
{
    return QString::fromLatin1(QCryptographicHash::hash(b, QCryptographicHash::Sha256).toHex());
}

HttpReply reply(int status, const QJsonObject &body)
{
    HttpReply r;
    r.netOk = true;
    r.status = status;
    r.body = body;
    return r;
}

QJsonObject startOk(const QByteArray &bundle = kBundle)
{
    return {{"request_id", "abcdefghijklmnopqrstuvwxyz012345"},
            {"submit_url", "https://rotorlab.example/submit-bundle?r=abcdefghijklmnopqrstuvwxyz012345"},
            {"code", "KBMD-RTWX"}, {"expires_in", 600}, {"interval", 3}, {"bundle_sha256", shaOf(bundle)}};
}

Status waiting() { return onStartReply(reply(202, startOk()), kBundle); }

QJsonObject signedBody(const QByteArray &bundle = kBundle, const QString &serial = QStringLiteral("KA-0001"))
{
    const QJsonObject statement{{"bundle_sha256", shaOf(bundle)}, {"serial", serial}, {"seq", 1767000000000.0},
                                {"submitted_by", "Erin Editor"}};
    return {{"statement", QString::fromUtf8(QJsonDocument(statement).toJson(QJsonDocument::Compact))},
            {"signature", "c2lnbmF0dXJl"}, {"kid", "provision-v1"}};
}

} // namespace

void ProvisionSignLogicTest::_startBodyCarriesTheExactBytes()
{
    const QJsonObject b = startBody(QStringLiteral("KA-0001"), kBundle);
    QCOMPARE(b.value("serial").toString(), QStringLiteral("KA-0001"));
    QCOMPARE(QByteArray::fromBase64(b.value("bundle").toString().toLatin1()), kBundle);
}

void ProvisionSignLogicTest::_startAnswerWaits()
{
    const Status s = waiting();
    QCOMPARE(s.phase, Phase::Waiting);
    QVERIFY(s.keepPolling());
    QCOMPARE(s.code, QStringLiteral("KBMD-RTWX"));
    QVERIFY(s.submitUrl.contains(QStringLiteral("/submit-bundle?r=")));
    QCOMPARE(s.secondsLeft, 600);
    QCOMPARE(s.intervalS, 3);
}

void ProvisionSignLogicTest::_startAnswerForAnotherBundleIsNotWaitedFor()
{
    const Status s = onStartReply(reply(202, startOk(QByteArrayLiteral("{}"))), kBundle);
    QCOMPARE(s.phase, Phase::Refused);
    QVERIFY(!s.keepPolling());
    QVERIFY(onStartReply(reply(202, QJsonObject{{"request_id", "x"}}), kBundle).phase == Phase::Refused);
}

void ProvisionSignLogicTest::_startRefusalsShowRotorLabsWords()
{
    const struct { int status; const char *text; } cases[] = {
        {400, "bundle does not name its aircraft. Put the aircraft's serial in aircraft_serial and start again. Nothing was started."},
        {402, "Fleet Manager is not enabled on this account."},
        {409, "The aircraft's onboard module is recorded as revoked"},
        {429, "Too many requests from this ground station. Try again later."},
        {503, "Signing setup bundles is not set up on this server. Nothing was changed."},
    };
    for (const auto &c : cases) {
        const Status s = onStartReply(reply(c.status, {{"error", c.text}}), kBundle);
        QCOMPARE(s.phase, Phase::Refused);
        QCOMPARE(s.words, QString::fromLatin1(c.text));   // RotorLab's words, unchanged
        QVERIFY(!s.keepPolling());
        QVERIFY(s.requestId.isEmpty());
    }
}

void ProvisionSignLogicTest::_noNetworkIsOfflineAndNotRetried()
{
    HttpReply r;
    r.netOk = false;
    r.error = QStringLiteral("Connection refused.");
    const Status s = onStartReply(r, kBundle);
    QCOMPARE(s.phase, Phase::Offline);
    QVERIFY(!s.keepPolling());
    QVERIFY(!s.words.contains(QStringLiteral("Connection refused")));   // the raw error goes to the log, not to the person
    QVERIFY(s.words.contains(QStringLiteral("could not be reached")));
    QVERIFY(s.words.contains(QStringLiteral("not changed")));
}

void ProvisionSignLogicTest::_pollWaitingKeepsTheCode()
{
    int missed = 9;
    const Status s = onPollReply(reply(202, {{"status", "waiting"}, {"expires_in", 541}, {"interval", 3}}), waiting(), kBundle,
                                 QStringLiteral("KA-0001"), 2, &missed);
    QCOMPARE(s.phase, Phase::Waiting);
    QCOMPARE(s.secondsLeft, 541);
    QCOMPARE(s.code, QStringLiteral("KBMD-RTWX"));
    QCOMPARE(missed, 0);
}

void ProvisionSignLogicTest::_oneDroppedPollIsNotAnEnding()
{
    HttpReply r;
    r.netOk = false;
    int missed = 0;
    const Status s = onPollReply(r, waiting(), kBundle, QStringLiteral("KA-0001"), 0, &missed);
    QCOMPARE(s.phase, Phase::Waiting);
    QCOMPARE(missed, 1);
}

void ProvisionSignLogicTest::_manyDroppedPollsAreOffline()
{
    HttpReply r;
    r.netOk = false;
    int missed = 0;
    Status s = waiting();
    for (int i = 0; i < 5; ++i) {
        s = onPollReply(r, s, kBundle, QStringLiteral("KA-0001"), missed, &missed);
    }
    QCOMPARE(s.phase, Phase::Offline);
    QVERIFY(!s.keepPolling());
}

void ProvisionSignLogicTest::_signedKeepsTheStatementAndSaysItIsNotAReview()
{
    int missed = 0;
    const Status s = onPollReply(reply(200, signedBody()), waiting(), kBundle, QStringLiteral("KA-0001"), 0, &missed);
    QCOMPARE(s.phase, Phase::Signed);
    QVERIFY(s.done());
    QVERIFY(s.statement.contains("\"serial\":\"KA-0001\""));
    QCOMPARE(s.kid, QStringLiteral("provision-v1"));
    QVERIFY(s.words.contains(QStringLiteral("not reviewed")));
    QVERIFY(s.words.contains(QStringLiteral("does not mean the fence was reviewed or approved")));
    // The word "approved" appears only inside that one denial.
    QVERIFY(denialLine() == s.words);
}

void ProvisionSignLogicTest::_signedForAnotherBundleOrAircraftIsNotKept()
{
    int missed = 0;
    Status s = onPollReply(reply(200, signedBody(QByteArrayLiteral("{}"))), waiting(), kBundle, QStringLiteral("KA-0001"), 0, &missed);
    QCOMPARE(s.phase, Phase::Refused);
    QVERIFY(s.statement.isEmpty());
    s = onPollReply(reply(200, signedBody(kBundle, QStringLiteral("KA-0002"))), waiting(), kBundle, QStringLiteral("KA-0001"), 0, &missed);
    QCOMPARE(s.phase, Phase::Refused);
    QVERIFY(s.statement.isEmpty());
    s = onPollReply(reply(200, {{"statement", ""}, {"signature", ""}}), waiting(), kBundle, QStringLiteral("KA-0001"), 0, &missed);
    QCOMPARE(s.phase, Phase::Refused);
}

void ProvisionSignLogicTest::_endedAnswers()
{
    int missed = 0;
    const QString sn = QStringLiteral("KA-0001");
    Status s = onPollReply(reply(410, {{"status", "declined"}, {"error", "The person declined the request."}}), waiting(), kBundle, sn, 0, &missed);
    QCOMPARE(s.phase, Phase::Declined);
    QCOMPARE(s.words, QStringLiteral("The person declined the request."));
    s = onPollReply(reply(410, {{"status", "expired"}, {"error", "The request expired before anybody submitted it. Start again."}}),
                    waiting(), kBundle, sn, 0, &missed);
    QCOMPARE(s.phase, Phase::Expired);
    s = onPollReply(reply(410, {{"status", "collected"}, {"error", "The signature was already collected. Start again for another."}}),
                    waiting(), kBundle, sn, 0, &missed);
    QCOMPARE(s.phase, Phase::Expired);
    s = onPollReply(reply(404, {{"error", "No such request"}}), waiting(), kBundle, sn, 0, &missed);
    QCOMPARE(s.phase, Phase::Refused);
    QCOMPARE(s.words, QStringLiteral("No such request"));
    QVERIFY(!s.keepPolling());
}

void ProvisionSignLogicTest::_clockRunsOut()
{
    Status s = afterSeconds(waiting(), 599);
    QCOMPARE(s.phase, Phase::Waiting);
    QCOMPARE(s.secondsLeft, 1);
    s = afterSeconds(s, 1);
    QCOMPARE(s.phase, Phase::Expired);
    QVERIFY(s.words.contains(QStringLiteral("not changed")));
    QCOMPARE(afterSeconds(Status(), 5).phase, Phase::Idle);
}
