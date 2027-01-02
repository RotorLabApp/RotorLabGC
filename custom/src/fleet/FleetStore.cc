/****************************************************************************
 *
 * RotorLab GC Fleet Connector - persistence.
 *
 ****************************************************************************/

#include "FleetStore.h"

#include <QtCore/QJsonDocument>
#include <QtCore/QSet>
#include <QtCore/QSettings>
#include <QtCore/QStringList>

#ifdef Q_OS_WIN
#include <windows.h>
#include <dpapi.h>
#endif

namespace {

constexpr auto kGroup      = "FleetConnector";
constexpr auto kBaseUrl    = "baseUrl";
constexpr auto kToken      = "token";           // DPAPI-sealed on Windows; plaintext elsewhere (see FleetStore.h)
constexpr auto kStationName = "stationName";
constexpr auto kStationId  = "stationId";
constexpr auto kServerPin  = "serverPin";       // lowercase hex SPKI SHA-256, or absent
constexpr auto kCapabilities = "serverCapabilities";   // G118: the latest answer's list
constexpr auto kRoster     = "roster";
constexpr auto kTemplates  = "checklistTemplates";
constexpr auto kReportQueue = "reportQueue";
constexpr auto kSampleSequence = "sampleSequence";
constexpr auto kFlightStates = "flightStates";
constexpr auto kFlightDetails = "flightDetails";
constexpr auto kReportedFlightRefs = "reportedFlightRefs";
constexpr auto kLastSite   = "lastSite";
constexpr auto kLastType   = "lastFlightType";
constexpr auto kLastCrew   = "lastCrew";
constexpr auto kLastAsset  = "lastAssetId";
constexpr auto kRecentSites = "recentSites";
constexpr auto kRecentCrews = "recentCrews";
constexpr auto kCrewShown  = "crewScreenShownAt";
constexpr auto kOutbox     = "outbox";
constexpr auto kLogQueue   = "logQueue";
constexpr auto kHeld       = "heldUnsent";
constexpr auto kCollectLogs = "collectLogs";

constexpr int kRecentMax = 8;
constexpr int kMaxQueuedSamples = 100000;
constexpr int kMaxReportedFlightRefs = 2048;

QVariant readValue(const char *key, const QVariant &fallback = {})
{
    QSettings s;
    s.beginGroup(QLatin1String(kGroup));
    return s.value(QLatin1String(key), fallback);
}

void writeValue(const char *key, const QVariant &value)
{
    QSettings s;
    s.beginGroup(QLatin1String(kGroup));
    s.setValue(QLatin1String(key), value);
    s.endGroup();
    // Flush now. The same lesson as the license record: a value that only
    // reaches disk on a clean exit is a value lost to the first crash, and
    // re-enrolling means a human generating another code.
    s.sync();
}

/// Push `value` to the front of a small most-recently-used list.
void noteRecent(const char *key, const QString &value)
{
    if (value.trimmed().isEmpty()) {
        return;
    }
    QStringList list = readValue(key).toStringList();
    list.removeAll(value);
    list.prepend(value);
    while (list.size() > kRecentMax) {
        list.removeLast();
    }
    writeValue(key, list);
}

} // namespace

// ---------------------------------------------------------------- token seal

QByteArray FleetStore::_seal(const QString &plain)
{
    const QByteArray raw = plain.toUtf8();
    if (raw.isEmpty()) {
        return {};
    }
#ifdef Q_OS_WIN
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE *>(const_cast<char *>(raw.constData()));
    in.cbData = static_cast<DWORD>(raw.size());

    DATA_BLOB out{};
    // CRYPTPROTECT_UI_FORBIDDEN: this runs on timers and must never block on a
    // prompt. User-scoped by default, so the ini is useless to another account.
    if (::CryptProtectData(&in, L"RotorLab GC Fleet Connector", nullptr, nullptr,
                           nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        const QByteArray sealed(reinterpret_cast<const char *>(out.pbData),
                                static_cast<int>(out.cbData));
        ::LocalFree(out.pbData);
        return sealed;
    }
    // Sealing failed. Storing the token in the clear instead would silently
    // downgrade the protection we promised, so store nothing and let the
    // operator re-enroll.
    return {};
#else
    // Not Windows: the token is stored as is (plaintext). On Android the
    // settings file is in app-private storage; on Linux and macOS only the
    // user account's file permissions protect it. Encrypting here without an
    // OS key store would only put the key beside the thing it encrypts.
    return raw;
#endif
}

QString FleetStore::_unseal(const QByteArray &sealed)
{
    if (sealed.isEmpty()) {
        return {};
    }
#ifdef Q_OS_WIN
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE *>(const_cast<char *>(sealed.constData()));
    in.cbData = static_cast<DWORD>(sealed.size());

    DATA_BLOB out{};
    if (::CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr,
                             CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        const QString plain = QString::fromUtf8(reinterpret_cast<const char *>(out.pbData),
                                                static_cast<int>(out.cbData));
        ::SecureZeroMemory(out.pbData, out.cbData);
        ::LocalFree(out.pbData);
        return plain;
    }
    return {};
#else
    return QString::fromUtf8(sealed);
#endif
}

// ---------------------------------------------------------------- identity

QString FleetStore::baseUrl()                       { return readValue(kBaseUrl).toString(); }
void    FleetStore::setBaseUrl(const QString &url)  { writeValue(kBaseUrl, url); }

QString FleetStore::token()
{
    return _unseal(readValue(kToken).toByteArray());
}

void FleetStore::setToken(const QString &token)
{
    writeValue(kToken, _seal(token));
}

QString FleetStore::stationName()                        { return readValue(kStationName).toString(); }
void    FleetStore::setStationName(const QString &name)  { writeValue(kStationName, name); }

int     FleetStore::stationId()                          { return readValue(kStationId, 0).toInt(); }
void    FleetStore::setStationId(int id)                 { writeValue(kStationId, id); }

QString FleetStore::serverPin()                          { return readValue(kServerPin).toString(); }
void    FleetStore::setServerPin(const QString &pin)     { writeValue(kServerPin, pin); }

QStringList FleetStore::serverCapabilities()                        { return readValue(kCapabilities).toStringList(); }
void        FleetStore::setServerCapabilities(const QStringList &n) { writeValue(kCapabilities, n); }
bool        FleetStore::serverHasCapability(const QString &name)    { return serverCapabilities().contains(name); }

QStringList FleetStore::capabilitiesIn(const QJsonObject &answer)
{
    QStringList names;
    const QJsonArray list = answer.value(QStringLiteral("capabilities")).toArray();
    for (const QJsonValue &v : list) {
        if (v.isString() && !v.toString().isEmpty()) {
            names << v.toString();
        }
    }
    return names;
}

bool    FleetStore::enrolled()                           { return !token().isEmpty(); }

// ---------------------------------------------------------------- caches

QByteArray FleetStore::rosterJson()                         { return readValue(kRoster).toByteArray(); }
void       FleetStore::setRosterJson(const QByteArray &j)   { writeValue(kRoster, j); }

QByteArray FleetStore::checklistTemplatesJson()                       { return readValue(kTemplates).toByteArray(); }
void       FleetStore::setChecklistTemplatesJson(const QByteArray &j) { writeValue(kTemplates, j); }

bool FleetStore::enqueueReportSamples(QJsonArray samples)
{
    QJsonArray queue = QJsonDocument::fromJson(readValue(kReportQueue).toByteArray()).array();
    if (queue.size() + samples.size() > kMaxQueuedSamples) {
        return false;
    }

    qint64 sequence = readValue(kSampleSequence, 0).toLongLong();
    for (int i = 0; i < samples.size(); ++i) {
        QJsonObject sample = samples.at(i).toObject();
        sample.insert(QStringLiteral("seq"), double(++sequence));
        queue.append(sample);
    }
    writeValue(kSampleSequence, sequence);
    writeValue(kReportQueue, QJsonDocument(queue).toJson(QJsonDocument::Compact));
    return true;
}

QJsonArray FleetStore::reportBatch(int maxSamples)
{
    const QJsonArray queue = QJsonDocument::fromJson(readValue(kReportQueue).toByteArray()).array();
    QJsonArray batch;
    const int count = qMin(qMax(maxSamples, 0), queue.size());
    for (int i = 0; i < count; ++i) {
        batch.append(queue.at(i));
    }
    return batch;
}

void FleetStore::acknowledgeReportSamples(int count)
{
    QJsonArray queue = QJsonDocument::fromJson(readValue(kReportQueue).toByteArray()).array();
    const int removeCount = qMin(qMax(count, 0), queue.size());
    for (int i = 0; i < removeCount; ++i) {
        queue.removeAt(0);
    }
    writeValue(kReportQueue, QJsonDocument(queue).toJson(QJsonDocument::Compact));
}

QJsonObject FleetStore::flightState(int sysid)
{
    const QJsonObject states =
        QJsonDocument::fromJson(readValue(kFlightStates).toByteArray()).object();
    return states.value(QString::number(sysid)).toObject();
}

void FleetStore::setFlightState(int sysid, const QJsonObject &state)
{
    QJsonObject states =
        QJsonDocument::fromJson(readValue(kFlightStates).toByteArray()).object();
    states.insert(QString::number(sysid), state);
    writeValue(kFlightStates, QJsonDocument(states).toJson(QJsonDocument::Compact));
}

QJsonArray FleetStore::pendingFlightDetails()
{
    return QJsonDocument::fromJson(readValue(kFlightDetails).toByteArray()).array();
}

void FleetStore::enqueueFlightDetails(const QJsonObject &details)
{
    QJsonArray queue = pendingFlightDetails();
    const QString ref = details.value(QStringLiteral("flight_ref")).toString();
    if (ref.isEmpty()) {
        return;
    }
    for (const QJsonValue &value : queue) {
        if (value.toObject().value(QStringLiteral("flight_ref")).toString() == ref) {
            return;
        }
    }
    queue.append(details);
    writeValue(kFlightDetails, QJsonDocument(queue).toJson(QJsonDocument::Compact));
}

void FleetStore::completeFlightDetails(const QString &flightRef)
{
    QJsonArray queue = pendingFlightDetails();
    for (int i = queue.size() - 1; i >= 0; --i) {
        if (queue.at(i).toObject().value(QStringLiteral("flight_ref")).toString() == flightRef) {
            queue.removeAt(i);
        }
    }
    writeValue(kFlightDetails, QJsonDocument(queue).toJson(QJsonDocument::Compact));
}

bool FleetStore::flightRefReported(const QString &flightRef)
{
    return QJsonDocument::fromJson(readValue(kReportedFlightRefs).toByteArray())
        .array().contains(QJsonValue(flightRef));
}

bool FleetStore::reportQueued(const QString &flightRef)
{
    for (const QJsonValue &v : QJsonDocument::fromJson(readValue(kReportQueue).toByteArray()).array()) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("armed")).toBool() && o.value(QStringLiteral("flight_ref")).toString() == flightRef) {
            return true;
        }
    }
    return false;
}

void FleetStore::markFlightRefsReported(const QStringList &flightRefs)
{
    if (flightRefs.isEmpty()) {
        return;                         // G118 round 4: nothing to write
    }
    QJsonArray refs =
        QJsonDocument::fromJson(readValue(kReportedFlightRefs).toByteArray()).array();
    bool added = false;
    for (const QString &ref : flightRefs) {
        if (!ref.isEmpty() && !refs.contains(QJsonValue(ref))) {
            refs.append(ref);
            added = true;
        }
    }
    if (!added) {
        return;
    }
    while (refs.size() > kMaxReportedFlightRefs) {
        refs.removeAt(0);
    }
    writeValue(kReportedFlightRefs, QJsonDocument(refs).toJson(QJsonDocument::Compact));
}

void FleetStore::resetStationState()
{
    for (const char *key : {kRoster, kTemplates, kReportQueue, kSampleSequence,
                            kFlightStates, kFlightDetails, kReportedFlightRefs,
                            kLogQueue, kCapabilities}) {
        writeValue(key, {});
    }
    setLastAssetId(-1);
}

QByteArray FleetStore::outboxJson()                         { return readValue(kOutbox).toByteArray(); }
void       FleetStore::setOutboxJson(const QByteArray &j)   { writeValue(kOutbox, j); }

QByteArray FleetStore::logQueueJson()                       { return readValue(kLogQueue).toByteArray(); }
void       FleetStore::setLogQueueJson(const QByteArray &j) { writeValue(kLogQueue, j); }

bool FleetStore::collectLogsAutomatically()             { return readValue(kCollectLogs, true).toBool(); }
void FleetStore::setCollectLogsAutomatically(bool on)   { writeValue(kCollectLogs, on); }

// ---------------------------------------------------------------- run context

QString FleetStore::lastSite()                          { return readValue(kLastSite).toString(); }
void    FleetStore::setLastSite(const QString &site)    { writeValue(kLastSite, site); noteRecent(kRecentSites, site); }

QString FleetStore::lastFlightType()                    { return readValue(kLastType).toString(); }
void    FleetStore::setLastFlightType(const QString &t) { writeValue(kLastType, t); }

QString FleetStore::lastCrew()                          { return readValue(kLastCrew).toString(); }
void    FleetStore::setLastCrew(const QString &crew)    { writeValue(kLastCrew, crew); noteRecent(kRecentCrews, crew); }

int     FleetStore::lastAssetId()                       { return readValue(kLastAsset, -1).toInt(); }
void    FleetStore::setLastAssetId(int id)              { writeValue(kLastAsset, id); }

QStringList FleetStore::recentSites()                   { return readValue(kRecentSites).toStringList(); }
void        FleetStore::noteSite(const QString &site)   { noteRecent(kRecentSites, site); }
QStringList FleetStore::recentCrews()                   { return readValue(kRecentCrews).toStringList(); }
void        FleetStore::noteCrew(const QString &crew)   { noteRecent(kRecentCrews, crew); }

qint64 FleetStore::crewScreenShownAt()                  { return readValue(kCrewShown, 0).toLongLong(); }
void   FleetStore::setCrewScreenShownAt(qint64 epoch)   { writeValue(kCrewShown, epoch); }

// ---------------------------------------------------------------- teardown

void FleetStore::clearAll()
{
    QSettings s;
    s.beginGroup(QLatin1String(kGroup));
    s.remove(QString());        // the whole group
    s.endGroup();
    s.sync();
}

void FleetStore::clearForDisconnect()
{
    const QByteArray outbox = outboxJson();
    const QByteArray held = readValue(kHeld).toByteArray();
    clearAll();
    if (!outbox.isEmpty()) {
        setOutboxJson(outbox);
    }
    if (!held.isEmpty()) {
        writeValue(kHeld, held);
    }
}

// ---------------------------------------------------------------- held unsent

bool FleetStore::sameServer(const QString &url, const QString &pin, const QString &otherUrl, const QString &otherPin)
{
    // Compare pins when both have one, else addresses.
    if (!pin.isEmpty() && !otherPin.isEmpty()) {
        return pin.compare(otherPin, Qt::CaseInsensitive) == 0;
    }
    return !url.isEmpty() && url.compare(otherUrl, Qt::CaseInsensitive) == 0;
}

bool FleetStore::madeHere(const QString &url, const QString &pin, int station)
{
    // Same server and same station number.
    return enrolled() && station == stationId() && sameServer(url, pin, baseUrl(), serverPin());
}

namespace {

/// Flight refs of armed samples and of details.
QSet<QString> flightsIn(const QJsonArray &samples, const QJsonArray &details)
{
    QSet<QString> refs;
    for (const QJsonValue &v : samples) {
        const QJsonObject o = v.toObject();
        const QString ref = o.value(QStringLiteral("flight_ref")).toString();
        if (!ref.isEmpty() && o.value(QStringLiteral("armed")).toBool()) {
            refs.insert(ref);
        }
    }
    for (const QJsonValue &v : details) {
        const QString ref = v.toObject().value(QStringLiteral("flight_ref")).toString();
        if (!ref.isEmpty()) {
            refs.insert(ref);
        }
    }
    return refs;
}

QJsonArray readArray(const char *key)
{
    return QJsonDocument::fromJson(readValue(key).toByteArray()).array();
}

void writeArray(const char *key, const QJsonArray &a)
{
    writeValue(key, a.isEmpty() ? QByteArray() : QJsonDocument(a).toJson(QJsonDocument::Compact));
}

/// True when `run` of the checklist outbox was made under the bucket's sign-in.
bool inBucket(const QJsonObject &run, const QJsonObject &b)
{
    return run.value(QStringLiteral("_for_station_id")).toInt() == b.value(QStringLiteral("station_id")).toInt()
        && FleetStore::sameServer(run.value(QStringLiteral("_for_url")).toString(), run.value(QStringLiteral("_for_pin")).toString(),
                                  b.value(QStringLiteral("url")).toString(), b.value(QStringLiteral("pin")).toString());
}

void append(QJsonObject &bucket, const QString &key, const QJsonArray &more)
{
    QJsonArray a = bucket.value(key).toArray();
    for (const QJsonValue &v : more) {
        a.append(v);
    }
    bucket.insert(key, a);
}

} // namespace

int FleetStore::unsentFlightReports()
{
    return flightsIn(readArray(kReportQueue), readArray(kFlightDetails)).size();
}

void FleetStore::holdUnsent()
{
    if (baseUrl().isEmpty()) {
        return;
    }
    const QJsonArray queue = readArray(kReportQueue);
    const QJsonArray details = readArray(kFlightDetails);
    const QJsonArray logs = readArray(kLogQueue);
    const QSet<QString> flights = flightsIn(queue, details);
    // Keep only samples that belong to a flight.
    QJsonArray samples;
    for (const QJsonValue &v : queue) {
        if (flights.contains(v.toObject().value(QStringLiteral("flight_ref")).toString())) {
            samples.append(v);
        }
    }

    QJsonObject mine;
    mine.insert(QStringLiteral("url"), baseUrl());
    mine.insert(QStringLiteral("pin"), serverPin());
    mine.insert(QStringLiteral("station_id"), stationId());
    bool checklists = false;
    for (const QJsonValue &v : QJsonDocument::fromJson(outboxJson()).array()) {
        checklists = checklists || inBucket(v.toObject(), mine);
    }
    if (samples.isEmpty() && details.isEmpty() && logs.isEmpty() && !checklists) {
        return;
    }

    QJsonArray held = readArray(kHeld);
    QJsonObject bucket = mine;
    for (int i = held.size() - 1; i >= 0; --i) {
        const QJsonObject b = held.at(i).toObject();
        if (b.value(QStringLiteral("station_id")).toInt() == stationId()
                && sameServer(b.value(QStringLiteral("url")).toString(), b.value(QStringLiteral("pin")).toString(), baseUrl(), serverPin())) {
            bucket = b;
            held.removeAt(i);
        }
    }
    const QString current = token();
    if (!current.isEmpty()) {
        bucket.insert(QStringLiteral("proof"), QString::fromLatin1(_seal(current).toBase64()));
    }
    append(bucket, QStringLiteral("samples"), samples);
    append(bucket, QStringLiteral("details"), details);
    append(bucket, QStringLiteral("logs"), logs);
    append(bucket, QStringLiteral("reported"), readArray(kReportedFlightRefs));
    held.append(bucket);
    writeArray(kHeld, held);
    // Clear the live queues.
    writeArray(kReportQueue, {});
    writeArray(kFlightDetails, {});
    writeArray(kLogQueue, {});
}

bool FleetStore::earlierSignIn(const QString &url, const QString &pin, QString *proof, int *station)
{
    const QJsonArray held = readArray(kHeld);
    for (int i = held.size() - 1; i >= 0; --i) {
        const QJsonObject b = held.at(i).toObject();
        if (!sameServer(b.value(QStringLiteral("url")).toString(), b.value(QStringLiteral("pin")).toString(), url, pin)) {
            continue;
        }
        const QString token = _unseal(QByteArray::fromBase64(b.value(QStringLiteral("proof")).toString().toLatin1()));
        if (token.isEmpty()) {
            continue;
        }
        *proof = token;
        *station = b.value(QStringLiteral("station_id")).toInt();
        return true;
    }
    return false;
}

void FleetStore::restoreHeld(int earlier)
{
    // Checklists get the new station number.
    QJsonArray box = QJsonDocument::fromJson(outboxJson()).array();
    for (int i = 0; i < box.size(); ++i) {
        QJsonObject run = box.at(i).toObject();
        if (run.value(QStringLiteral("_for_station_id")).toInt() == earlier
                && sameServer(run.value(QStringLiteral("_for_url")).toString(), run.value(QStringLiteral("_for_pin")).toString(),
                              baseUrl(), serverPin())) {
            run.insert(QStringLiteral("_for_station_id"), stationId());
            run.remove(QStringLiteral("refused_reason"));
            box[i] = run;
        }
    }
    if (!box.isEmpty()) {
        setOutboxJson(QJsonDocument(box).toJson(QJsonDocument::Compact));
    }

    QJsonArray keep;
    for (const QJsonValue &v : readArray(kHeld)) {
        const QJsonObject b = v.toObject();
        if (b.value(QStringLiteral("station_id")).toInt() != earlier
                || !sameServer(b.value(QStringLiteral("url")).toString(), b.value(QStringLiteral("pin")).toString(),
                               baseUrl(), serverPin())) {
            keep.append(b);
            continue;
        }
        QStringList reported;
        for (const QJsonValue &r : b.value(QStringLiteral("reported")).toArray()) {
            reported << r.toString();
        }
        markFlightRefsReported(reported);
        const QJsonArray samples = b.value(QStringLiteral("samples")).toArray();
        if (!samples.isEmpty() && !enqueueReportSamples(samples)) {     // Sequence numbers are assigned anew.
            keep.append(b);
            continue;
        }
        for (const QJsonValue &d : b.value(QStringLiteral("details")).toArray()) {
            enqueueFlightDetails(d.toObject());
        }
        QJsonArray logs = readArray(kLogQueue);
        for (const QJsonValue &l : b.value(QStringLiteral("logs")).toArray()) {
            logs.append(l);
        }
        writeArray(kLogQueue, logs);
    }
    writeArray(kHeld, keep);
}

void FleetStore::pruneHeld()
{
    const QJsonArray box = QJsonDocument::fromJson(outboxJson()).array();
    QJsonArray keep;
    const QJsonArray held = readArray(kHeld);
    for (const QJsonValue &v : held) {
        const QJsonObject b = v.toObject();
        bool something = !b.value(QStringLiteral("samples")).toArray().isEmpty()
                      || !b.value(QStringLiteral("details")).toArray().isEmpty()
                      || !b.value(QStringLiteral("logs")).toArray().isEmpty();
        for (const QJsonValue &run : box) {
            something = something || inBucket(run.toObject(), b);
        }
        if (something) {
            keep.append(b);
        }
    }
    if (keep.size() != held.size()) {
        writeArray(kHeld, keep);
    }
}

void FleetStore::removeHeld()
{
    writeArray(kHeld, {});
}

QJsonArray FleetStore::heldForExport()
{
    QJsonArray out;
    for (const QJsonValue &v : readArray(kHeld)) {
        QJsonObject b = v.toObject();
        b.remove(QStringLiteral("proof"));
        out.append(b);
    }
    return out;
}

int FleetStore::heldFlightReports()
{
    int n = 0;
    for (const QJsonValue &v : readArray(kHeld)) {
        const QJsonObject b = v.toObject();
        n += flightsIn(b.value(QStringLiteral("samples")).toArray(), b.value(QStringLiteral("details")).toArray()).size();
    }
    return n;
}

int FleetStore::heldFlightLogs()
{
    int n = 0;
    for (const QJsonValue &v : readArray(kHeld)) {
        n += v.toObject().value(QStringLiteral("logs")).toArray().size();
    }
    return n;
}
