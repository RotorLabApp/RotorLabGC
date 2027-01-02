/****************************************************************************
 *
 * RotorLab GC Fleet Connector - checklists.
 *
 ****************************************************************************/

#include "FleetChecklists.h"
#include "FleetClient.h"
#include "FleetStore.h"

#include <QtCore/QJsonDocument>
#include <QtCore/QRegularExpression>
#include <QtCore/QUuid>
#include <QtCore/QUrl>
#include <QtCore/QVariantMap>

#include "QGCLoggingCategory.h"

QGC_LOGGING_CATEGORY(FleetChecklistsLog, "gcs.custom.fleet.checklists")

namespace {
constexpr int kOutboxRetryMs = 60 * 1000;
constexpr int kOutboxMax     = 200;
// Server and station name of a held run. Stored with it, never sent.
const QString kForUrl = QStringLiteral("_for_url");
const QString kForPin = QStringLiteral("_for_pin");
const QString kForStation = QStringLiteral("_for_station_id");
}

FleetChecklists::FleetChecklists(FleetClient *client, QObject *parent)
    : QObject(parent)
    , _client(client)
{
    _outboxTimer.setInterval(kOutboxRetryMs);
    connect(&_outboxTimer, &QTimer::timeout, this, &FleetChecklists::_retryOutbox);
    _outboxTimer.start();
    loadCache();

    // A run without these belongs to the current enrollment.
    if (FleetStore::enrolled()) {
        QJsonArray box = QJsonDocument::fromJson(FleetStore::outboxJson()).array();
        bool changed = false;
        for (int i = 0; i < box.size(); ++i) {
            QJsonObject o = box.at(i).toObject();
            if (!o.contains(kForUrl)) {
                _stampStation(o);
                box[i] = o;
                changed = true;
            }
        }
        if (changed) {
            FleetStore::setOutboxJson(QJsonDocument(box).toJson(QJsonDocument::Compact));
        }
    }
}

void FleetChecklists::_stampStation(QJsonObject &run)
{
    run.insert(kForUrl, FleetStore::baseUrl());
    run.insert(kForPin, FleetStore::serverPin());
    run.insert(kForStation, FleetStore::stationId());
}

bool FleetChecklists::_forThisStation(const QJsonObject &run)
{
    if (!run.contains(kForUrl)) {
        return true;        // not held yet: it is being filed now
    }
    return FleetStore::madeHere(run.value(kForUrl).toString(), run.value(kForPin).toString(),
                                run.value(kForStation).toInt());
}

void FleetChecklists::loadCache()
{
    const QByteArray raw = FleetStore::checklistTemplatesJson();
    if (raw.isEmpty()) {
        return;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(raw);
    if (!doc.isObject()) {
        return;
    }
    const QJsonObject o = doc.object();
    _source    = o.value(QStringLiteral("source")).toString();
    _templates = o.value(QStringLiteral("templates")).toArray();
    emit templatesChanged();
}

void FleetChecklists::setTemplates(const QJsonArray &templates)
{
    _source = templates.isEmpty() ? QStringLiteral("none") : QStringLiteral("rotorlab");
    _templates = templates;
    QJsonObject cache;
    cache.insert(QStringLiteral("source"), _source);
    cache.insert(QStringLiteral("templates"), _templates);
    FleetStore::setChecklistTemplatesJson(
        QJsonDocument(cache).toJson(QJsonDocument::Compact));
    emit templatesChanged();
}

void FleetChecklists::reset()
{
    _source.clear();
    _templates = {};
    _inFlight.clear();
    _held.clear();
    FleetStore::setChecklistTemplatesJson({});
    emit templatesChanged();
    emit outboxChanged();
}

bool FleetChecklists::hasTemplates(const QString &kind) const
{
    return !templates(kind).isEmpty();
}

QVariantList FleetChecklists::templates(const QString &kind) const
{
    QVariantList out;
    if (_source == QLatin1String("none")) {
        return out;
    }
    for (const QJsonValue &v : _templates) {
        const QJsonObject t = v.toObject();
        if (t.value(QStringLiteral("kind")).toString() != kind) {
            continue;
        }
        // A template switched off upstream is not offered.
        if (t.value(QStringLiteral("active")).toInt(1) == 0) {
            continue;
        }
        QVariantMap m;
        m[QStringLiteral("id")]   = t.value(QStringLiteral("id")).toInt();
        m[QStringLiteral("kind")] = t.value(QStringLiteral("kind")).toString();
        m[QStringLiteral("name")] = t.value(QStringLiteral("name")).toString();
        QStringList items;
        for (const QJsonValue &i : t.value(QStringLiteral("items")).toArray()) {
            items << i.toString();
        }
        m[QStringLiteral("items")] = items;
        out.append(m);
    }
    return out;
}

QString FleetChecklists::makeExternalRef(const QString &stationName, const QString &kind, int sysid)
{
    QString station = stationName.isEmpty() ? QStringLiteral("gc") : stationName;
    station.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_-]")), QStringLiteral("-"));
    return QStringLiteral("%1-%2-%3-%4")
        .arg(station.left(24), kind, QUuid::createUuid().toString(QUuid::Id128))
        .arg(sysid);
}

void FleetChecklists::file(const QJsonObject &run)
{
    _send(run, false);
}

void FleetChecklists::_send(const QJsonObject &run, bool fromOutbox)
{
    const QString ref = run.value(QStringLiteral("external_ref")).toString();
    const QString flightRef = run.value(QStringLiteral("flight_ref")).toString();
    if (ref.isEmpty() || flightRef.isEmpty()) {
        emit logMessage(QStringLiteral("refusing to file a checklist without its run references"));
        return;
    }
    // G130: the checklist is on disk BEFORE it is sent, as flights are. The copy goes when the server has answered.
    // Closing GC in the middle of a send then loses nothing: the next start sends it again, and the same
    // external_ref makes that one record, not two.
    if (!fromOutbox) {
        _enqueue(run);      // replaces an earlier copy of the same run, and with it any "refused" mark
    }
    if (!_client || !FleetStore::enrolled()) {
        return;
    }
    // Only to the server and station the run belongs to, and only while the client points there.
    if (!_forThisStation(run) || _client->baseUrl() != FleetStore::baseUrl()
            || _client->pinnedSpkiSha256() != FleetStore::serverPin().trimmed().toLower()) {
        return;
    }
    if (_inFlight.contains(ref)) {
        return;     // the retry timer must not send a copy that is already on its way
    }
    // Wait until the flight's report has been sent.
    if (!FleetStore::flightRefReported(flightRef) && FleetStore::reportQueued(flightRef)) {
        _held.insert(ref);
        return;
    }
    _inFlight.insert(ref);

    QJsonObject body;
    for (const QString &field : {QStringLiteral("external_ref"), QStringLiteral("template_id"),
                                 QStringLiteral("kind"), QStringLiteral("name"),
                                 QStringLiteral("completed_at"), QStringLiteral("results")}) {
        if (run.contains(field)) {
            body.insert(field, run.value(field));
        }
    }
    const QString path = QStringLiteral("/api/gc/v1/flights/%1/checklists")
        .arg(QString::fromUtf8(QUrl::toPercentEncoding(flightRef)));
    _client->post(path, body,
                  [this, run, ref](const FleetReply &r) {
        _inFlight.remove(ref);
        if (r.netOk && r.status >= 200 && r.status < 300) {
            emit logMessage(QStringLiteral("checklist %1 filed").arg(ref));
            _dropFromOutbox(ref);
            for (const QJsonValue &w : r.body.value(QStringLiteral("warnings")).toArray()) {
                emit logMessage(QStringLiteral("Fleet Server warning: %1").arg(w.toString()));
            }
            return;
        }
        if (r.status == 400) {
            // Our bug, not a transport problem. Queuing it would retry a
            // malformed request for ever.
            // Kept, not sent again: a checklist is the pilot's record and must not vanish. The pilot is told why.
            const QString why = r.body.value(QStringLiteral("error")).toString().isEmpty() ? r.error : r.body.value(QStringLiteral("error")).toString();
            _markRefused(ref, why);
            emit logMessage(QStringLiteral("the Fleet Server refused checklist %1 and it was NOT filed: %2. It is kept on this station and will not be sent again.")
                                .arg(ref, why));
            return;
        }
        // Anything else - unreachable, not started, 5xx - is worth another go.
        // A checklist is a record, not a live picture: it is still true later. It is already in the outbox.
    });
}

void FleetChecklists::_enqueue(const QJsonObject &run)
{
    QJsonArray box = QJsonDocument::fromJson(FleetStore::outboxJson()).array();
    const QString ref = run.value(QStringLiteral("external_ref")).toString();

    // Replace any earlier attempt at the same run rather than stacking copies:
    // the reference is the identity, and the newest answers are the right ones.
    for (int i = 0; i < box.size(); ++i) {
        if (box.at(i).toObject().value(QStringLiteral("external_ref")).toString() == ref) {
            box.removeAt(i);
            break;
        }
    }
    QJsonObject held = run;
    _stampStation(held);
    box.append(held);
    while (box.size() > kOutboxMax) {
        const QString dropped = box.at(0).toObject().value(QStringLiteral("external_ref")).toString();
        box.removeAt(0);
        ++_dropped;
        emit logMessage(QStringLiteral("more than %1 checklists are held on this station: the oldest, %2, was dropped and will NOT be filed")
                            .arg(kOutboxMax).arg(dropped));
    }
    FleetStore::setOutboxJson(QJsonDocument(box).toJson(QJsonDocument::Compact));
    emit logMessage(QStringLiteral("checklist %1 kept on this station until the server has answered").arg(ref));
    emit outboxChanged();
}

void FleetChecklists::_markRefused(const QString &externalRef, const QString &why)
{
    QJsonArray box = QJsonDocument::fromJson(FleetStore::outboxJson()).array();
    for (int i = 0; i < box.size(); ++i) {
        QJsonObject o = box.at(i).toObject();
        if (o.value(QStringLiteral("external_ref")).toString() == externalRef) {
            o.insert(QStringLiteral("refused_reason"), why);
            box[i] = o;
            FleetStore::setOutboxJson(QJsonDocument(box).toJson(QJsonDocument::Compact));
            emit outboxChanged();
            return;
        }
    }
}

int FleetChecklists::refusedCount() const
{
    int n = 0;
    for (const QJsonValue &v : QJsonDocument::fromJson(FleetStore::outboxJson()).array()) {
        if (v.toObject().contains(QStringLiteral("refused_reason")) && _forThisStation(v.toObject())) {
            ++n;
        }
    }
    return n;
}

void FleetChecklists::_dropFromOutbox(const QString &externalRef)
{
    QJsonArray box = QJsonDocument::fromJson(FleetStore::outboxJson()).array();
    for (int i = 0; i < box.size(); ++i) {
        if (box.at(i).toObject().value(QStringLiteral("external_ref")).toString() == externalRef) {
            box.removeAt(i);
            FleetStore::setOutboxJson(QJsonDocument(box).toJson(QJsonDocument::Compact));
            FleetStore::pruneHeld();
            emit outboxChanged();
            return;
        }
    }
}

int FleetChecklists::outboxCount() const
{
    return QJsonDocument::fromJson(FleetStore::outboxJson()).array().size();
}

int FleetChecklists::waitingCount() const
{
    int n = 0;
    for (const QJsonValue &v : QJsonDocument::fromJson(FleetStore::outboxJson()).array()) {
        const QJsonObject o = v.toObject();
        if (!o.contains(QStringLiteral("refused_reason")) && _forThisStation(o)) {
            ++n;
        }
    }
    return n;
}

int FleetChecklists::elsewhereCount() const
{
    int n = 0;
    for (const QJsonValue &v : QJsonDocument::fromJson(FleetStore::outboxJson()).array()) {
        const QJsonObject o = v.toObject();
        if (!_forThisStation(o)) {
            ++n;
        }
    }
    return n;
}

QJsonArray FleetChecklists::elsewhereRuns() const
{
    QJsonArray out;
    for (const QJsonValue &v : QJsonDocument::fromJson(FleetStore::outboxJson()).array()) {
        QJsonObject o = v.toObject();
        if (!_forThisStation(o)) {
            o.remove(kForUrl);
            o.remove(kForPin);
            o.remove(kForStation);
            out.append(o);
        }
    }
    return out;
}

void FleetChecklists::removeElsewhere()
{
    const QJsonArray box = QJsonDocument::fromJson(FleetStore::outboxJson()).array();
    QJsonArray keep;
    for (const QJsonValue &v : box) {
        if (FleetStore::enrolled() && _forThisStation(v.toObject())) {
            keep.append(v);
        }
    }
    if (keep.size() == box.size()) {
        return;
    }
    FleetStore::setOutboxJson(keep.isEmpty() ? QByteArray() : QJsonDocument(keep).toJson(QJsonDocument::Compact));
    emit logMessage(QStringLiteral("%1 held checklist(s) removed by the user, not filed").arg(box.size() - keep.size()));
    emit outboxChanged();
}

void FleetChecklists::sendReleased()
{
    if (_held.isEmpty() || !FleetStore::enrolled()) {
        return;
    }
    const QSet<QString> held = std::exchange(_held, {});
    for (const QJsonValue &v : QJsonDocument::fromJson(FleetStore::outboxJson()).array()) {
        const QJsonObject o = v.toObject();
        if (held.contains(o.value(QStringLiteral("external_ref")).toString())
                && !o.contains(QStringLiteral("refused_reason"))) {
            _send(o, true);     // Held again while its report is queued.
        }
    }
}

void FleetChecklists::_retryOutbox()
{
    if (!FleetStore::enrolled()) {
        return;
    }
    const QJsonArray box = QJsonDocument::fromJson(FleetStore::outboxJson()).array();
    for (const QJsonValue &v : box) {
        if (v.toObject().contains(QStringLiteral("refused_reason"))) {
            continue;       // the server refused it: kept for the pilot, never sent again
        }
        // Same external_ref as the first attempt, so this corrects in place
        // rather than filing a second copy.
        _send(v.toObject(), true);
    }
}
