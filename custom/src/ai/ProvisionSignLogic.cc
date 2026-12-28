#include "ProvisionSignLogic.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QJsonDocument>

#include <QtCore/QLoggingCategory>

#include <algorithm>

namespace RlProvision {

Q_LOGGING_CATEGORY(ProvisionSignLog, "RotorLab.ProvisionSign")

namespace {

QString serverWords(const HttpReply &r)
{
    const QString e = r.body.value(QStringLiteral("error")).toString().trimmed();
    if (!e.isEmpty()) {
        return e;
    }
    if (!r.error.trimmed().isEmpty()) {
        return r.error.trimmed();
    }
    return QObject::tr("RotorLab answered %1 and gave no reason.").arg(r.status);
}

Status make(Phase p, const QString &words, const Status &base = {})
{
    Status s = base;
    s.phase = p;
    s.words = words;
    return s;
}

QString sha(const QByteArray &b)
{
    return QString::fromLatin1(QCryptographicHash::hash(b, QCryptographicHash::Sha256).toHex());
}

} // namespace

QString denialLine()
{
    return QObject::tr("RotorLab has not reviewed this bundle. The signature records who submitted it and that it is "
                       "unchanged. It does not mean the fence was reviewed or approved.");
}

QJsonObject startBody(const QString &serial, const QByteArray &bundleBytes)
{
    QJsonObject o;
    o.insert(QStringLiteral("serial"), serial);
    o.insert(QStringLiteral("bundle"), QString::fromLatin1(bundleBytes.toBase64()));
    return o;
}

Status onStartReply(const HttpReply &reply, const QByteArray &bundleBytes)
{
    if (!reply.netOk) {
        // The raw network error is for the log, not for the person.
        qCWarning(ProvisionSignLog) << "provision-signature start: no answer:" << reply.error.trimmed();
        return make(Phase::Offline, QObject::tr("RotorLab could not be reached. Nothing was sent. The fence on the aircraft "
                                                "is not changed."));
    }
    if (reply.status != 202) {
        // RotorLab's own words, no waiting state, no automatic retry.
        return make(Phase::Refused, serverWords(reply));
    }
    const QJsonObject b = reply.body;
    Status s;
    s.phase = Phase::Waiting;
    s.requestId = b.value(QStringLiteral("request_id")).toString();
    s.submitUrl = b.value(QStringLiteral("submit_url")).toString();
    s.code = b.value(QStringLiteral("code")).toString();
    s.secondsLeft = b.value(QStringLiteral("expires_in")).toInt(0);
    s.intervalS = std::max(1, b.value(QStringLiteral("interval")).toInt(3));
    s.bundleSha256 = b.value(QStringLiteral("bundle_sha256")).toString().toLower();
    if (s.requestId.isEmpty() || s.submitUrl.isEmpty() || s.code.isEmpty() || s.secondsLeft <= 0) {
        return make(Phase::Refused, QObject::tr("RotorLab's answer to the request was incomplete. Nothing is waiting."));
    }
    if (s.bundleSha256 != sha(bundleBytes)) {
        return make(Phase::Refused, QObject::tr("RotorLab's answer names a different bundle than the one sent. Nothing was "
                                                "signed and nothing is waiting."));
    }
    s.words = QObject::tr("Open the page, compare the code, and submit. %1 s left.").arg(s.secondsLeft);
    return s;
}

Status onPollReply(const HttpReply &reply, const Status &previous, const QByteArray &bundleBytes, const QString &serial,
                   int missedBefore, int *missedNow, int maxMisses)
{
    int missed = 0;
    const auto finish = [&](const Status &s) {
        if (missedNow) {
            *missedNow = missed;
        }
        return s;
    };
    if (!reply.netOk) {
        missed = missedBefore + 1;
        if (missed >= maxMisses) {
            return finish(make(Phase::Offline, QObject::tr("RotorLab stopped answering. The request may still be open in "
                                                           "the browser; start again when the connection is back. The "
                                                           "fence on the aircraft is not changed."), previous));
        }
        return finish(previous);
    }
    if (reply.status == 202) {
        Status s = previous;
        s.phase = Phase::Waiting;
        const int left = reply.body.value(QStringLiteral("expires_in")).toInt(previous.secondsLeft);
        s.secondsLeft = std::max(0, left);
        s.intervalS = std::max(1, reply.body.value(QStringLiteral("interval")).toInt(previous.intervalS));
        return finish(s);
    }
    if (reply.status == 200) {
        const QByteArray statement = reply.body.value(QStringLiteral("statement")).toString().toUtf8();
        const QJsonObject st = QJsonDocument::fromJson(statement).object();
        if (statement.isEmpty() || reply.body.value(QStringLiteral("signature")).toString().isEmpty()
            || st.value(QStringLiteral("bundle_sha256")).toString().toLower() != sha(bundleBytes)
            || st.value(QStringLiteral("serial")).toString() != serial) {
            // A statement that does not name this bundle and this aircraft is never kept.
            return finish(make(Phase::Refused, QObject::tr("RotorLab's signature does not name the bundle and aircraft "
                                                           "that were sent. It was not kept."), previous));
        }
        Status s = previous;
        s.phase = Phase::Signed;
        s.statement = statement;
        s.signature = reply.body.value(QStringLiteral("signature")).toString().toUtf8();
        s.kid = reply.body.value(QStringLiteral("kid")).toString();
        s.words = denialLine();
        return finish(s);
    }
    const QString word = reply.body.value(QStringLiteral("status")).toString();
    if (reply.status == 410 && word == QLatin1String("declined")) {
        return finish(make(Phase::Declined, serverWords(reply), previous));
    }
    if (reply.status == 410) {
        return finish(make(Phase::Expired, serverWords(reply), previous));
    }
    // Any other answer (404, 403, 429, 503 ...): RotorLab's words, no retry.
    return finish(make(Phase::Refused, serverWords(reply), previous));
}

Status afterSeconds(const Status &s, int elapsedS)
{
    if (s.phase != Phase::Waiting) {
        return s;
    }
    Status n = s;
    n.secondsLeft = std::max(0, s.secondsLeft - std::max(0, elapsedS));
    if (n.secondsLeft == 0) {
        n.phase = Phase::Expired;
        n.words = QObject::tr("The request ran out of time before it was submitted. Start again if you still want a "
                              "signature. The fence on the aircraft is not changed.");
    }
    return n;
}

} // namespace RlProvision
