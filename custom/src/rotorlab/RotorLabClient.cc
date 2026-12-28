/****************************************************************************
 *
 * RotorLab GC RotorLab Connector - the calls, over the shared transport.
 *
 ****************************************************************************/

#include "RotorLabClient.h"

#include <QtCore/QJsonArray>
#include <QtCore/QStringList>
#include <QtCore/QUrl>

RotorLabClient::RotorLabClient(QObject *parent)
    : HttpClient(TlsPolicy::PublicCa, parent)
{
}

RotorLabClient::~RotorLabClient() = default;

void RotorLabClient::getVersion(Handler done)
{
    // The correct probe: unmetered, needs only the `status` scope, and costs
    // the customer nothing. Never verify a key with a filing call.
    get(QStringLiteral("/api/v1/version"), std::move(done));
}

void RotorLabClient::getUsage(Handler done)
{
    get(QStringLiteral("/api/v1/usage"), std::move(done));
}

void RotorLabClient::getPilots(Handler done)
{
    get(QStringLiteral("/api/v1/pilots"), std::move(done));
}

void RotorLabClient::getAircraft(Handler done)
{
    get(QStringLiteral("/api/v1/aircraft"), std::move(done));
}

void RotorLabClient::getChecklists(Handler done)
{
    get(QStringLiteral("/api/v1/checklists"), std::move(done));
}

void RotorLabClient::postFlight(const QJsonObject &body, Handler done)
{
    post(QStringLiteral("/api/v1/flights"), body, std::move(done), 30000);
}

void RotorLabClient::postChecklist(const QJsonObject &body, Handler done)
{
    post(QStringLiteral("/api/v1/checklists"), body, std::move(done), 30000);
}

void RotorLabClient::getMissions(int pilotId, Handler done)
{
    QString path = QStringLiteral("/api/v1/missions");
    if (pilotId >= 0) {
        path += QStringLiteral("?pilot_id=%1").arg(pilotId);
    }
    get(path, std::move(done));
}

void RotorLabClient::getSorties(const QString &day, int assetId, Handler done)
{
    QStringList query;
    if (!day.isEmpty()) {
        query << QStringLiteral("day=%1").arg(day);
    }
    if (assetId >= 0) {
        query << QStringLiteral("asset_id=%1").arg(assetId);
    }
    QString path = QStringLiteral("/api/v1/sorties");
    if (!query.isEmpty()) {
        path += QLatin1Char('?') + query.join(QLatin1Char('&'));
    }
    get(path, std::move(done));
}

void RotorLabClient::getMissionPlan(int missionId, Handler done)
{
    // A survey plan is bigger than a status blob, and this is a file rather
    // than a field, so give it longer than the 15 s default before giving up.
    get(QStringLiteral("/api/v1/missions/%1/plan").arg(missionId), std::move(done), 30000);
}

void RotorLabClient::getMissionGroups(Handler done)
{
    get(QStringLiteral("/api/v1/missions/groups"), std::move(done));
}

void RotorLabClient::getMissionGroup(int groupId, Handler done)
{
    get(QStringLiteral("/api/v1/missions/groups/%1").arg(groupId), std::move(done));
}

void RotorLabClient::getAuthorization(int authorisationId, Handler done)
{
    get(QStringLiteral("/api/v1/authorizations/%1").arg(authorisationId), std::move(done));
}

void RotorLabClient::getHealth(Handler done)
{
    get(QStringLiteral("/api/v1/health"), std::move(done));
}

void RotorLabClient::getWorkorders(Handler done)
{
    get(QStringLiteral("/api/v1/workorders"), std::move(done));
}

QNetworkReply *RotorLabClient::postFlightLog(int flightId, const QString &filePath,
                                            const QString &displayName,
                                            Handler done, Progress progress)
{
    // The numeric flight id, never the external_ref - the endpoint takes one
    // and not the other. `name` is display-only and is percent-encoded because
    // it is whatever the autopilot called the file.
    const QString path = QStringLiteral("/api/v1/flights/%1/log?name=%2")
        .arg(flightId)
        .arg(QString::fromUtf8(QUrl::toPercentEncoding(displayName)));
    return postFile(path, filePath, std::move(done), std::move(progress));
}

void RotorLabClient::getPicklists(Handler done)
{
    get(QStringLiteral("/api/v1/picklists"), std::move(done));
}

void RotorLabClient::postLogsHave(const QStringList &sha256s, Handler done)
{
    post(QStringLiteral("/api/v1/logs/have"),
         { { QStringLiteral("sha256"), QJsonArray::fromStringList(sha256s) } },
         std::move(done), 30000);
}

void RotorLabClient::getLogSync(int limit, Handler done)
{
    get(QStringLiteral("/api/v1/logs/sync?limit=%1").arg(limit), std::move(done));
}

QNetworkReply *RotorLabClient::postDjiLog(const QString &query, const QString &filePath,
                                         Handler done, Progress progress)
{
    // The raw record, streamed from disk by postFile(), with an idle timeout
    // rather than a deadline: a large record over a slow link still finishes.
    return postFile(QStringLiteral("/api/v1/logs?") + query, filePath, std::move(done),
                    std::move(progress));
}

void RotorLabClient::postProvisionSignature(int assetId, const QJsonObject &body, Handler done)
{
    post(QStringLiteral("/api/v1/aircraft/%1/provision-signature").arg(assetId), body, std::move(done), 30000);
}

void RotorLabClient::getProvisionSignature(int assetId, const QString &requestId, Handler done)
{
    get(QStringLiteral("/api/v1/aircraft/%1/provision-signature?request_id=%2")
            .arg(assetId).arg(QString::fromLatin1(QUrl::toPercentEncoding(requestId))),
        std::move(done), 15000);
}
