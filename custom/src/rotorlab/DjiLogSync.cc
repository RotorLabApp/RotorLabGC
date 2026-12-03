/****************************************************************************
 *
 * RotorLab GC RotorLab Connector - DJI flight log folders (G115).
 *
 ****************************************************************************/

#include "DjiLogSync.h"
#include "FilingRules.h"
#include "RotorLabClient.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QLocale>
#include <QtCore/QSaveFile>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QThreadPool>
#include <QtCore/QTimeZone>
#include <QtCore/QUrl>
#include <QtCore/QVariantMap>
#include <QtNetwork/QNetworkReply>

#include "QGCLoggingCategory.h"

#include <algorithm>
#include <iterator>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

QGC_LOGGING_CATEGORY(DjiLogSyncLog, "gcs.custom.rotorlab.djilogs")

namespace {

constexpr auto kGroup       = "DjiLogSync";
constexpr auto kEnabled     = "enabled";
constexpr auto kFolders     = "folders";
constexpr auto kUseCrewPick = "useCrewPick";
constexpr auto kJobId       = "jobId";
constexpr auto kJobLabel    = "jobLabel";
constexpr auto kJobAt       = "jobPickedAtMs";
constexpr auto kAreaId      = "areaId";
constexpr auto kAreaLabel   = "areaLabel";
constexpr auto kAreaAt      = "areaPickedAtMs";
constexpr auto kPicklists   = "picklists";

/// 5xx, network errors and answers that are not the route's: 30 s, 1 min,
/// 5 min, then every 15 min, for ever.
const int kFailBackoffS[] = { 30, 60, 300, 900 };
/// 409 busy: 1 min, then 5, then 15, then every 15.
const int kBusyBackoffS[] = { 60, 300, 900 };
/// 429 with no Retry-After: an hour.
constexpr int kPauseDefaultS = 3600;
/// The longest the drain timer sleeps before looking again.
constexpr int kMaxSleepMs = 15 * 60 * 1000;
/// The most rows the page lists.
constexpr int kModelMax = 200;

/// The oldest RotorLab with the sync route (A311).
constexpr int kMinMajor = 3, kMinMinor = 27, kMinPatch = 0;

/// Tests turn the settings store off (DjiLogSync::useSettings).
bool g_useSettings = true;

QVariant readValue(const char *key, const QVariant &fallback = {})
{
    if (!g_useSettings) {
        return fallback;
    }
    QSettings s;
    s.beginGroup(QLatin1String(kGroup));
    return s.value(QLatin1String(key), fallback);
}

void writeValue(const char *key, const QVariant &value)
{
    if (!g_useSettings) {
        return;
    }
    QSettings s;
    s.beginGroup(QLatin1String(kGroup));
    s.setValue(QLatin1String(key), value);
    s.endGroup();
    s.sync();
}

QString stateName(DjiLogSync::State s)
{
    switch (s) {
    case DjiLogSync::State::Done:           return QStringLiteral("done");
    case DjiLogSync::State::NeedsAttention: return QStringLiteral("attention");
    case DjiLogSync::State::Sending:        return QStringLiteral("sending");
    case DjiLogSync::State::Missing:        return QStringLiteral("missing");
    case DjiLogSync::State::Waiting:        break;
    }
    return QStringLiteral("waiting");
}

DjiLogSync::State stateFrom(const QString &s)
{
    if (s == QLatin1String("done"))      return DjiLogSync::State::Done;
    if (s == QLatin1String("attention")) return DjiLogSync::State::NeedsAttention;
    if (s == QLatin1String("missing"))   return DjiLogSync::State::Missing;
    // A record that was being sent when GC stopped is work to do again: the
    // server answers a re-send of a decided log with the same answer.
    return DjiLogSync::State::Waiting;
}

/// One line as RotorLab's input rules take it: anything not printable
/// (control and format characters, lone surrogates, private use,
/// unassigned) becomes a space, whitespace runs become one space, trimmed,
/// and at most `max` code points (RotorLab refuses longer, never cuts).
QString oneLine(const QString &text, int max)
{
    QList<char32_t> cps;
    for (const uint cp : text.toUcs4()) {
        const QChar::Category c = QChar::category(char32_t(cp));
        const bool unprintable = c == QChar::Other_Control || c == QChar::Other_Format
                              || c == QChar::Other_Surrogate || c == QChar::Other_PrivateUse
                              || c == QChar::Other_NotAssigned;
        cps << (unprintable ? char32_t(' ') : char32_t(cp));
    }
    QString out = QString::fromUcs4(cps.constData(), cps.size()).simplified();
    const QList<uint> clipped = out.toUcs4();
    if (clipped.size() > max) {
        out = QString::fromUcs4(reinterpret_cast<const char32_t *>(clipped.constData()), max).trimmed();
    }
    return out;
}

bool isHex64(const QString &s)
{
    if (s.size() != 64) {
        return false;
    }
    for (const QChar c : s) {
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9'))
              || (c >= QLatin1Char('a') && c <= QLatin1Char('f')))) {
            return false;
        }
    }
    return true;
}

int backoff(const int *table, int n, int tries)
{
    return table[qBound(0, tries - 1, n - 1)];
}

QString localTime(double secs)
{
    return QLocale().toString(QDateTime::fromMSecsSinceEpoch(qint64(secs * 1000)).toLocalTime(),
                              QStringLiteral("d MMM HH:mm"));
}

} // namespace

void DjiLogSync::useSettings(bool on) { g_useSettings = on; }

bool DjiLogSync::available()
{
#ifdef Q_OS_ANDROID
    return false;
#else
    return true;
#endif
}

template <typename R>
void DjiLogSync::_run(std::function<R()> work, std::function<void(const R &)> done)
{
    if (_syncIo) {
        done(work());
        return;
    }
    // On a worker: the folders may be on a card or a share that takes a
    // minute to answer, and this thread carries the heartbeat to the aircraft.
    QPointer<DjiLogSync> self(this);
    QThreadPool::globalInstance()->start([self, work, done]() {
        const R result = work();
        QMetaObject::invokeMethod(qApp, [self, done, result]() {
            if (self) {
                done(result);
            }
        }, Qt::QueuedConnection);
    });
}

DjiLogSync::DjiLogSync(RotorLabClient *client, QObject *parent)
    : QObject(parent)
    , _client(client)
    , _cancel(std::make_shared<std::atomic_bool>(false))
    , _hasher([](const QString &p, QString *e, const std::atomic_bool *c) { return sha256File(p, e, c); })
{
    QDir().mkpath(_dir());
    _loadSettings();
    _load();

    _rescanTimer.setInterval(kRescanMs);
    connect(&_rescanTimer, &QTimer::timeout, this, &DjiLogSync::_scan);
    _settleTimer.setSingleShot(true);
    connect(&_settleTimer, &QTimer::timeout, this, &DjiLogSync::_scan);
    _scanSoon.setSingleShot(true);
    _scanSoon.setInterval(1000);
    connect(&_scanSoon, &QTimer::timeout, this, &DjiLogSync::_scan);
    _drainTimer.setSingleShot(true);
    connect(&_drainTimer, &QTimer::timeout, this, &DjiLogSync::_drain);
    connect(&_watcher, &QFileSystemWatcher::directoryChanged, this, [this]() { _scanSoon.start(); });

    if (_enabled) {
        // At start, as well as every five minutes: a watcher says nothing
        // about what arrived while GC was closed.
        _rescanTimer.start();
        QTimer::singleShot(0, this, &DjiLogSync::_scan);
    }
}

DjiLogSync::~DjiLogSync()
{
    // A hash under way stops at its next chunk.
    if (_cancel) {
        _cancel->store(true);
    }
}

QString DjiLogSync::_dir()
{
    // Beside the flight spool, never in a folder the operator syncs.
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
           + QStringLiteral("/rotorlab-djilogs");
}

double DjiLogSync::_now() const { return double(_nowMs()) / 1000.0; }

qint64 DjiLogSync::_nowMs() const
{
    return _clockMs != 0 ? _clockMs : QDateTime::currentMSecsSinceEpoch();
}

QString DjiLogSync::_fileKey(const QString &path, qint64 size, qint64 mtimeMs)
{
    return QStringLiteral("%1|%2|%3").arg(path).arg(size).arg(mtimeMs);
}

void DjiLogSync::_log(const QString &line)
{
    // File names and states only: never the key, never file contents.
    qCDebug(DjiLogSyncLog) << line;
    emit logMessage(line);
}

// ------------------------------------------------------------------- rules

bool DjiLogSync::isFlightRecordName(const QString &fileName)
{
    return fileName.startsWith(QStringLiteral("DJIFlightRecord_"), Qt::CaseInsensitive)
        && fileName.endsWith(QStringLiteral(".txt"), Qt::CaseInsensitive)
        && fileName.size() >= int(sizeof("DJIFlightRecord_.txt") - 1)
        && !fileName.contains(QLatin1Char('/')) && !fileName.contains(QLatin1Char('\\'));
}

QString DjiLogSync::sha256File(const QString &path, QString *error, const std::atomic_bool *cancel)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {     // binary: never QIODevice::Text
        if (error) {
            *error = f.errorString();
        }
        return {};
    }
    QCryptographicHash h(QCryptographicHash::Sha256);
    // A megabyte at a time: a record can be hundreds of megabytes.
    QByteArray buf(1024 * 1024, Qt::Uninitialized);
    for (;;) {
        if (cancel && cancel->load()) {
            if (error) {
                *error = QStringLiteral("stopped");
            }
            return {};
        }
        const qint64 n = f.read(buf.data(), buf.size());
        if (n < 0) {
            if (error) {
                *error = f.errorString();
            }
            return {};
        }
        if (n == 0) {
            break;
        }
        h.addData(QByteArrayView(buf.constData(), n));
    }
    return QString::fromLatin1(h.result().toHex());
}

bool DjiLogSync::writerHolds(const QString &path)
{
#ifdef Q_OS_WIN
    // Explorer and CopyFile set the full length before the data arrives, and
    // NTFS updates the listed size and time lazily while a writer holds the
    // file, so size and time alone pass a file still being copied. An open
    // that shares reading only fails while any writer has it open.
    const std::wstring w = QDir::toNativeSeparators(path).toStdWString();
    const HANDLE h = ::CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return ::GetLastError() == ERROR_SHARING_VIOLATION;
    }
    ::CloseHandle(h);
    return false;
#else
    Q_UNUSED(path);
    return false;
#endif
}

QString DjiLogSync::finishedAtText(qint64 msSinceEpoch)
{
    return QDateTime::fromMSecsSinceEpoch(msSinceEpoch, QTimeZone::UTC)
        .toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
}

QString DjiLogSync::uploadQuery(const QString &name, const QString &sha256,
                                const QJsonObject &context, qint64 finishedAtMs)
{
    // Each value percent-encoded on its own, as postFlightLog() does: a '+'
    // or '&' in a site name must arrive as itself, not as a space or a new
    // field.
    QStringList parts;
    const auto add = [&parts](const char *key, const QString &value) {
        if (!value.isEmpty()) {
            parts << QString::fromLatin1(key) + QLatin1Char('=')
                     + QString::fromLatin1(QUrl::toPercentEncoding(value));
        }
    };
    add("name", oneLine(name, kNameMax));
    add("sha256", sha256.toLower());
    // Exactly the context fields the sync route reads. checklist_ref is not
    // sent: checklist linking is not part of DJI logs from GC (v1).
    for (const char *k : { "pilot_id", "flight_type", "site", "job_id", "area_id" }) {
        add(k, context.value(QLatin1String(k)).toString());
    }
    if (finishedAtMs > 0) {
        add("finished_at", finishedAtText(finishedAtMs));
    }
    return parts.join(QLatin1Char('&'));
}

QList<QStringList> DjiLogSync::haveBatches(const QStringList &hashes)
{
    QList<QStringList> out;
    for (qsizetype i = 0; i < hashes.size(); i += kHaveMax) {
        out << hashes.mid(i, kHaveMax);
    }
    return out;
}

QJsonObject DjiLogSync::makeContext(bool useCrewPick, const CrewPick &crew,
                                    int jobId, qint64 jobAtMs, int areaId, qint64 areaAtMs,
                                    qint64 fileMtimeMs)
{
    QJsonObject ctx;
    // A log written before the pick was made belongs to whoever flew then,
    // which this station does not know: it goes without, and RotorLab leaves
    // it in File Flights for a person rather than filing it under today's
    // pilot.
    if (useCrewPick && crew.atMs > 0 && fileMtimeMs >= crew.atMs) {
        if (crew.pilotId >= 0) {
            ctx[QStringLiteral("pilot_id")] = QString::number(crew.pilotId);
        }
        // Only a published purpose, and never "other": the sync route takes
        // no description and refuses it.
        const QString type = RotorLabFiling::normalizeFlightType(crew.flightType, QString(),
                                                                 /*forSending*/ false).type;
        if (!type.isEmpty() && type != QLatin1String("other")
            && RotorLabFiling::flightTypeCodes().contains(type)) {
            ctx[QStringLiteral("flight_type")] = type;
        }
        const QString s = oneLine(crew.site, kSiteMax);
        if (!s.isEmpty()) {
            ctx[QStringLiteral("site")] = s;
        }
    }
    if (jobId > 0 && jobAtMs > 0 && fileMtimeMs >= jobAtMs) {
        ctx[QStringLiteral("job_id")] = QString::number(jobId);
    }
    if (areaId > 0 && areaAtMs > 0 && fileMtimeMs >= areaAtMs) {
        ctx[QStringLiteral("area_id")] = QString::number(areaId);
    }
    return ctx;
}

// ---------------------------------------------------------------- settings

void DjiLogSync::_loadSettings()
{
    _folders     = readValue(kFolders).toStringList();
    _enabled     = available() && readValue(kEnabled, false).toBool() && !_folders.isEmpty();
    _useCrewPick = readValue(kUseCrewPick, true).toBool();
    _jobId       = readValue(kJobId, -1).toInt();
    _jobLabel    = readValue(kJobLabel).toString();
    _jobAtMs     = readValue(kJobAt, 0).toLongLong();
    _areaId      = readValue(kAreaId, -1).toInt();
    _areaLabel   = readValue(kAreaLabel).toString();
    _areaAtMs    = readValue(kAreaAt, 0).toLongLong();
    _loadPicklists();
}

void DjiLogSync::_loadPicklists()
{
    _jobs.clear();
    _areas.clear();
    const QJsonObject pl = QJsonDocument::fromJson(readValue(kPicklists).toByteArray()).object();
    _picklistAsOf = pl.value(QStringLiteral("as_of")).toString();
    for (const QJsonValue &v : pl.value(QStringLiteral("jobs")).toObject()
                                 .value(QStringLiteral("rows")).toArray()) {
        const QJsonObject j = v.toObject();
        QStringList label;
        for (const char *k : { "ref", "title" }) {
            const QString t = j.value(QLatin1String(k)).toString().trimmed();
            if (!t.isEmpty()) {
                label << t;
            }
        }
        QString text = label.join(QLatin1Char(' '));
        const QString client = j.value(QStringLiteral("client_name")).toString().trimmed();
        if (!client.isEmpty()) {
            text += QStringLiteral(" (%1)").arg(client);
        }
        _jobs << QVariantMap{ { QStringLiteral("id"), j.value(QStringLiteral("id")).toInt() },
                              { QStringLiteral("label"), text } };
    }
    for (const QJsonValue &v : pl.value(QStringLiteral("areas")).toObject()
                                 .value(QStringLiteral("rows")).toArray()) {
        const QJsonObject a = v.toObject();
        _areas << QVariantMap{ { QStringLiteral("id"), a.value(QStringLiteral("id")).toInt() },
                               { QStringLiteral("label"), a.value(QStringLiteral("name")).toString() } };
    }
}

void DjiLogSync::setEnabled(bool on)
{
    on = on && available() && !_folders.isEmpty();
    if (on == _enabled) {
        return;
    }
    _enabled = on;
    writeValue(kEnabled, on);
    _log(on ? QStringLiteral("DJI log folders: on") : QStringLiteral("DJI log folders: off"));
    if (on) {
        _rescanTimer.start();
        _scan();
        _drainSoon();
    } else {
        _stopWatching();
    }
    emit settingsChanged();
    emit changed();
}

void DjiLogSync::_stopWatching()
{
    const QStringList was = _watcher.directories();
    if (!was.isEmpty()) {
        _watcher.removePaths(was);
    }
    _rescanTimer.stop();
    _settleTimer.stop();
    _scanSoon.stop();
    _candidates.clear();
    _hashQueue.clear();
}

void DjiLogSync::setUseCrewPick(bool on)
{
    if (on == _useCrewPick) {
        return;
    }
    _useCrewPick = on;
    writeValue(kUseCrewPick, on);
    emit settingsChanged();
}

QString DjiLogSync::addFolder(const QString &pathOrUrl)
{
    if (!available()) {
        return tr("DJI flight logs from folders are sent from a desktop ground station only.");
    }
    QString p = pathOrUrl.trimmed();
    if (p.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)) {
        p = QUrl(p).toLocalFile();
    }
    if (p.isEmpty()) {
        return tr("Choose or type a folder.");
    }
    const QFileInfo fi(p);
    if (!fi.isDir()) {
        return tr("That folder was not found on this computer.");
    }
    p = QDir::cleanPath(fi.absoluteFilePath());
    for (const QString &f : _folders) {
        if (QDir::cleanPath(f).compare(p, Qt::CaseInsensitive) == 0) {
            return tr("That folder is already on the list.");
        }
    }
    const bool first = _folders.isEmpty();
    _folders << p;
    _present[p] = true;
    writeValue(kFolders, _folders);
    _log(QStringLiteral("DJI log folder added: %1").arg(QDir::toNativeSeparators(p)));
    emit foldersChanged();
    if (first) {
        // Off until a folder is added: the first folder turns it on.
        setEnabled(true);
    } else if (_enabled) {
        _scan();
    }
    emit settingsChanged();
    return {};
}

void DjiLogSync::removeFolder(const QString &path)
{
    if (!_folders.removeAll(path)) {
        return;
    }
    _present.remove(path);
    writeValue(kFolders, _folders);
    _log(QStringLiteral("DJI log folder removed: %1").arg(QDir::toNativeSeparators(path)));
    if (_folders.isEmpty()) {
        setEnabled(false);
    } else if (_enabled) {
        _scan();
    }
    // Records already spooled from it stay and are sent: they were finished
    // files when they were spooled.
    emit foldersChanged();
    emit settingsChanged();
}

QVariantList DjiLogSync::folderModel() const
{
    // From the last walk: never a look at the folder from here, which QML
    // calls on the GUI thread.
    QVariantList out;
    for (const QString &f : _folders) {
        out << QVariantMap{ { QStringLiteral("path"), f },
                            { QStringLiteral("display"), QDir::toNativeSeparators(f) },
                            { QStringLiteral("present"), _present.value(f, true) } };
    }
    return out;
}

void DjiLogSync::setJob(int id, const QString &label)
{
    _jobId = id > 0 ? id : -1;
    _jobLabel = _jobId > 0 ? label : QString();
    // Stamped: the job goes only with logs written from now on.
    _jobAtMs = _jobId > 0 ? _nowMs() : 0;
    writeValue(kJobId, _jobId);
    writeValue(kJobLabel, _jobLabel);
    writeValue(kJobAt, _jobAtMs);
    emit settingsChanged();
}

void DjiLogSync::setArea(int id, const QString &label)
{
    _areaId = id > 0 ? id : -1;
    _areaLabel = _areaId > 0 ? label : QString();
    _areaAtMs = _areaId > 0 ? _nowMs() : 0;
    writeValue(kAreaId, _areaId);
    writeValue(kAreaLabel, _areaLabel);
    writeValue(kAreaAt, _areaAtMs);
    emit settingsChanged();
}

QString DjiLogSync::picklistText() const
{
    if (_picklistAsOf.isEmpty()) {
        return _picklistOffline ? tr("RotorLab could not be reached, and no lists are saved yet.")
                                : QString();
    }
    const QDateTime at = QDateTime::fromString(_picklistAsOf, Qt::ISODate);
    const QString when = at.isValid()
        ? QLocale().toString(at.toLocalTime(), QStringLiteral("d MMM HH:mm"))
        : _picklistAsOf;
    return _picklistOffline
        ? tr("RotorLab could not be reached. These lists are as of %1.").arg(when)
        : tr("Lists as of %1.").arg(when);
}

void DjiLogSync::refreshPicklists()
{
    if (!_client || !_ready || _picklistsBusy) {
        return;
    }
    _picklistsBusy = true;
    emit picklistsChanged();
    const quint64 gen = _gen;
    _client->getPicklists([this, gen](const HttpReply &r) {
        if (gen != _gen) {
            return;         // asked on a key that has since changed
        }
        _picklistsBusy = false;
        if (r.status == 200 && r.body.contains(QStringLiteral("jobs"))) {
            QJsonObject keep;
            // Only what the page shows: open jobs and areas with as_of.
            keep[QStringLiteral("jobs")]  = r.body.value(QStringLiteral("jobs"));
            keep[QStringLiteral("areas")] = r.body.value(QStringLiteral("areas"));
            keep[QStringLiteral("as_of")] = r.body.value(QStringLiteral("as_of"));
            writeValue(kPicklists, QJsonDocument(keep).toJson(QJsonDocument::Compact));
            if (g_useSettings) {
                _loadPicklists();
            }
            _picklistOffline = false;
        } else {
            _picklistOffline = true;
            if (r.status == 401) {
                _queueRefusal(r);
            }
        }
        emit picklistsChanged();
        emit settingsChanged();
    });
}

// ------------------------------------------------------------------- spool

bool DjiLogSync::_writeAtomic(const QString &path, const QByteArray &bytes) const
{
    // QSaveFile writes a temporary beside the target, syncs it to disk on
    // commit and renames it over the target in one step (MoveFileEx with
    // replace on Windows, rename(2) elsewhere). A crash at any point leaves
    // the old record or the new one; there is never a moment with neither.
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        qCWarning(DjiLogSyncLog) << "cannot write" << path << f.errorString();
        return false;
    }
    if (f.write(bytes) != bytes.size()) {
        f.cancelWriting();
        return false;
    }
    if (_failBeforeCommit) {
        f.cancelWriting();      // tests: as a crash before the rename
        return false;
    }
    if (!f.commit()) {
        qCWarning(DjiLogSyncLog) << "cannot replace" << path << f.errorString();
        return false;
    }
#ifndef Q_OS_WIN
    // The rename itself reaches the disk only with the directory.
    const QByteArray dir = QFile::encodeName(QFileInfo(path).absolutePath());
    const int fd = ::open(dir.constData(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
#endif
    return true;
}

void DjiLogSync::_save(const Item &it) const
{
    QJsonObject o;
    o[QStringLiteral("id")]          = it.id;
    o[QStringLiteral("path")]        = it.path;
    o[QStringLiteral("name")]        = it.name;
    o[QStringLiteral("size")]        = double(it.size);
    o[QStringLiteral("mtime_ms")]    = double(it.mtimeMs);
    o[QStringLiteral("sha256")]      = it.sha256;
    o[QStringLiteral("context")]     = it.context;
    o[QStringLiteral("created")]     = it.created;
    o[QStringLiteral("state")]       = stateName(it.state == State::Sending ? State::Waiting : it.state);
    o[QStringLiteral("have_asked")]  = it.haveAsked;
    o[QStringLiteral("attempts")]    = it.attempts;
    o[QStringLiteral("failures")]    = it.failures;
    o[QStringLiteral("busy_tries")]  = it.busyTries;
    o[QStringLiteral("hash_tries")]  = it.hashTries;
    o[QStringLiteral("next_try")]    = it.nextTry;
    o[QStringLiteral("last_attempt")] = it.lastAttempt;
    o[QStringLiteral("last_status")] = it.lastStatus;
    o[QStringLiteral("final")]       = it.final;
    o[QStringLiteral("code")]        = it.code;
    o[QStringLiteral("words")]       = it.words;
    o[QStringLiteral("note")]        = it.note;
    o[QStringLiteral("missing")]     = QJsonArray::fromStringList(it.missing);
    o[QStringLiteral("flight_ref")]  = it.flightRef;
    o[QStringLiteral("flight_id")]   = it.flightId;
    o[QStringLiteral("reason")]      = it.reason;
    if (!_writeAtomic(_dir() + QLatin1Char('/') + it.id + QStringLiteral(".json"),
                      QJsonDocument(o).toJson(QJsonDocument::Compact))) {
        qCWarning(DjiLogSyncLog) << "cannot write the record for" << it.name;
    }
}

void DjiLogSync::_load()
{
    const QFileInfoList files =
        QDir(_dir()).entryInfoList({ QStringLiteral("*.json") }, QDir::Files, QDir::Name);
    for (const QFileInfo &fi : files) {
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        Item it;
        it.id          = o.value(QStringLiteral("id")).toString();
        it.path        = o.value(QStringLiteral("path")).toString();
        it.name        = o.value(QStringLiteral("name")).toString();
        it.size        = qint64(o.value(QStringLiteral("size")).toDouble());
        it.mtimeMs     = qint64(o.value(QStringLiteral("mtime_ms")).toDouble());
        it.sha256      = o.value(QStringLiteral("sha256")).toString();
        it.context     = o.value(QStringLiteral("context")).toObject();
        it.created     = o.value(QStringLiteral("created")).toDouble();
        it.state       = stateFrom(o.value(QStringLiteral("state")).toString());
        it.haveAsked   = o.value(QStringLiteral("have_asked")).toBool();
        it.attempts    = o.value(QStringLiteral("attempts")).toInt();
        it.failures    = o.value(QStringLiteral("failures")).toInt();
        it.busyTries   = o.value(QStringLiteral("busy_tries")).toInt();
        it.hashTries   = o.value(QStringLiteral("hash_tries")).toInt();
        it.nextTry     = o.value(QStringLiteral("next_try")).toDouble();
        it.lastAttempt = o.value(QStringLiteral("last_attempt")).toDouble();
        it.lastStatus  = o.value(QStringLiteral("last_status")).toInt();
        it.final       = o.value(QStringLiteral("final")).toBool();
        it.code        = o.value(QStringLiteral("code")).toString();
        it.words       = o.value(QStringLiteral("words")).toString();
        it.note        = o.value(QStringLiteral("note")).toString();
        for (const QJsonValue &v : o.value(QStringLiteral("missing")).toArray()) {
            it.missing << v.toString();
        }
        it.flightRef   = o.value(QStringLiteral("flight_ref")).toString();
        it.flightId    = o.value(QStringLiteral("flight_id")).toInt(-1);
        it.reason      = o.value(QStringLiteral("reason")).toString();
        // The id becomes part of a file path: only ever a SHA-256.
        if (!isHex64(it.id) || it.id != fi.completeBaseName() || it.sha256.isEmpty()) {
            continue;
        }
        _known.insert(_fileKey(it.path, it.size, it.mtimeMs));
        _items.append(it);
    }
}

DjiLogSync::Item *DjiLogSync::_find(const QString &id)
{
    for (Item &it : _items) {
        if (it.id == id) {
            return &it;
        }
    }
    return nullptr;
}

DjiLogSync::Item *DjiLogSync::_findBySha(const QString &sha)
{
    for (Item &it : _items) {
        if (it.sha256 == sha || it.id == sha) {
            return &it;
        }
    }
    return nullptr;
}

QJsonObject DjiLogSync::_context(qint64 fileMtimeMs) const
{
    CrewPick crew;
    if (_useCrewPick && _crew) {
        crew = _crew();
    }
    return makeContext(_useCrewPick, crew, _jobId, _jobAtMs, _areaId, _areaAtMs, fileMtimeMs);
}

void DjiLogSync::setCrewProvider(std::function<CrewPick()> fn)
{
    _crew = std::move(fn);
}

QString DjiLogSync::_spool(const QString &path, qint64 size, qint64 mtimeMs, const QString &sha)
{
    _known.insert(_fileKey(path, size, mtimeMs));
    // The same bytes already spooled, from here or another folder, in any
    // state: never queued twice, and never again once Done. A record whose
    // file went missing takes the new place (a card back as another drive).
    if (Item *was = _findBySha(sha)) {
        if (was->state == State::Missing) {
            was->path = path;
            was->name = QFileInfo(path).fileName();
            was->size = size;
            was->mtimeMs = mtimeMs;
            was->state = State::Waiting;
            was->reason.clear();
            was->nextTry = 0;
            _save(*was);
            _log(QStringLiteral("DJI log found again: %1").arg(was->name));
            emit changed();
            _drainSoon();
        }
        return {};
    }
    Item it;
    it.id      = sha;
    it.path    = path;
    it.name    = QFileInfo(path).fileName();
    it.size    = size;
    it.mtimeMs = mtimeMs;
    it.sha256  = sha;
    // Frozen now, by the log's own time: a later change of pilot on the crew
    // screen is a later flight, and an earlier log never takes this pick.
    it.context = _context(mtimeMs);
    it.created = _now();
    _save(it);          // on disk before any network call
    _items.append(it);
    _log(QStringLiteral("DJI log spooled: %1 (%2 bytes)").arg(it.name).arg(size));
    emit changed();
    _drainSoon();
    return it.id;
}

// ---------------------------------------------------------------- watching

DjiLogSync::ScanResult DjiLogSync::_walk(const QStringList &folders, const QSet<QString> &known)
{
    // On the worker. Every look at the operator's folders happens here.
    ScanResult r;
    const auto look = [&r, &known](const QFileInfo &fi) {
        if (!isFlightRecordName(fi.fileName()) || fi.size() <= 0) {
            return;
        }
        const QString path = fi.absoluteFilePath();
        r.listed.insert(path);
        const qint64 size = fi.size();
        const qint64 mtime = fi.lastModified().toMSecsSinceEpoch();
        if (known.contains(_fileKey(path, size, mtime))) {
            return;
        }
        r.files << ScanFile{ path, size, mtime, writerHolds(path) };
    };
    for (const QString &f : folders) {
        const QDir d(f);
        const bool present = d.exists();
        r.present[f] = present;
        if (!present) {
            continue;
        }
        r.watch << d.absolutePath();
        for (const QFileInfo &fi : d.entryInfoList(QDir::Files)) {
            look(fi);
        }
        // One level of subfolders.
        for (const QFileInfo &sub : d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            r.watch << sub.absoluteFilePath();
            for (const QFileInfo &fi : QDir(sub.absoluteFilePath()).entryInfoList(QDir::Files)) {
                look(fi);
            }
        }
    }
    return r;
}

DjiLogSync::HashResult DjiLogSync::_hashJob(const QString &path, const Hasher &hasher,
                                            std::shared_ptr<std::atomic_bool> cancel)
{
    // On the worker. Not while a writer holds the file, and the file looked
    // at again afterwards: anything that changed means it is not finished.
    HashResult h;
    if (writerHolds(path)) {
        h.exists = true;
        h.locked = true;
        return h;
    }
    h.sha = hasher(path, &h.error, cancel.get());
    h.cancelled = cancel && cancel->load();
    const QFileInfo fi(path);
    h.exists = fi.exists();
    if (h.exists) {
        h.size = fi.size();
        h.mtimeMs = fi.lastModified().toMSecsSinceEpoch();
        h.locked = writerHolds(path);
    }
    return h;
}

void DjiLogSync::rescanNow()
{
    _scan();
}

void DjiLogSync::_scan()
{
    if (_flying) {
        return;             // looked at again once every aircraft is disarmed
    }
    if (_scanBusy) {
        _scanAgain = true;
        return;
    }
    _scanBusy = true;
    const QStringList folders = _folders;
    const QSet<QString> known = _known;
    _run<ScanResult>([folders, known]() { return _walk(folders, known); },
                     [this](const ScanResult &r) { _applyScan(r); });
}

void DjiLogSync::_applyScan(const ScanResult &r)
{
    _scanBusy = false;
    if (_flying) {
        _scanAgain = false;
        return;
    }
    if (_present != r.present) {
        _present = r.present;
        emit foldersChanged();
    }
    if (_enabled) {
        const QStringList watched = _watcher.directories();
        QStringList add, drop;
        for (const QString &d : r.watch) {
            if (!watched.contains(d)) {
                add << d;
            }
        }
        for (const QString &d : watched) {
            if (!r.watch.contains(d)) {
                drop << d;
            }
        }
        if (!drop.isEmpty()) {
            _watcher.removePaths(drop);
        }
        if (!add.isEmpty()) {
            _watcher.addPaths(add);
        }
    }

    // A file that was gone is back where it was.
    bool back = false;
    for (Item &it : _items) {
        if (it.state == State::Missing && r.listed.contains(it.path)) {
            it.state = State::Waiting;
            it.reason.clear();
            it.nextTry = 0;
            _save(it);
            back = true;
        }
    }
    if (back) {
        emit changed();
        _drainSoon();
    }

    const qint64 now = _nowMs();
    QSet<QString> seen;
    bool settling = false;
    for (const ScanFile &f : r.files) {
        if (_known.contains(_fileKey(f.path, f.size, f.mtimeMs))) {
            continue;
        }
        seen.insert(f.path);
        Candidate &c = _candidates[f.path];
        // Settling until nothing writes it, it has a real date (robocopy
        // stamps a partial file 1980-01-01) and its size and date have stood
        // still for 10 seconds.
        if (f.locked || f.mtimeMs < kMinMtimeMs || c.size != f.size || c.mtimeMs != f.mtimeMs) {
            c = { f.size, f.mtimeMs, now };
            settling = true;
            continue;
        }
        if (now - c.sinceMs < kStableMs) {
            settling = true;
            continue;
        }
        if (f.path != _hashingPath && !_hashQueue.contains(f.path)) {
            _hashQueue << f.path;
        }
    }
    for (auto it = _candidates.begin(); it != _candidates.end();) {
        it = seen.contains(it.key()) ? std::next(it) : _candidates.erase(it);
    }
    if (settling && _enabled) {
        _settleTimer.start(kStableMs + 500);
    }
    _hashNext();
    if (_scanAgain) {
        _scanAgain = false;
        _scan();
    }
}

void DjiLogSync::_hashNext()
{
    if (_hashing || _flying || _hashQueue.isEmpty()) {
        return;
    }
    const QString path = _hashQueue.takeFirst();
    const Candidate c = _candidates.value(path);
    if (c.size < 0) {
        _hashNext();
        return;
    }
    _hashing = true;
    _hashingPath = path;
    const Hasher hasher = _hasher;
    const std::shared_ptr<std::atomic_bool> cancel = _cancel;
    const qint64 size = c.size, mtime = c.mtimeMs;
    _run<HashResult>([path, hasher, cancel]() { return _hashJob(path, hasher, cancel); },
                     [this, path, size, mtime](const HashResult &h) { _onHashed(path, size, mtime, h); });
}

void DjiLogSync::_onHashed(const QString &path, qint64 size, qint64 mtimeMs, const HashResult &h)
{
    _hashing = false;
    _hashingPath.clear();
    const QString name = QFileInfo(path).fileName();      // the string only, no disk
    if (h.cancelled || _flying) {
        // Stopped for a flight: the candidate stays and is hashed afterwards.
    } else if (h.locked) {
        _candidates.remove(path);       // settles again from the next walk
    } else if (h.sha.isEmpty()) {
        _log(QStringLiteral("DJI log not read: %1: %2").arg(name, h.error));
        _candidates.remove(path);
    } else if (!h.exists || h.size != size || h.mtimeMs != mtimeMs) {
        // Changed while it was being read: it settles again first.
        _candidates.remove(path);
        _scanSoon.start();
    } else {
        _candidates.remove(path);
        _spool(path, size, mtimeMs, h.sha);
    }
    _hashNext();
}

// ----------------------------------------------------------------- sending

void DjiLogSync::setConnectorReady(bool ready)
{
    if (ready == _ready) {
        return;
    }
    _ready = ready;
    if (ready) {
        _drainSoon();
    }
    emit changed();
}

void DjiLogSync::setFlying(bool flying)
{
    if (flying == _flying) {
        return;
    }
    _flying = flying;
    if (flying) {
        // Nothing on the link that carries telemetry and video, and nothing
        // reading a card, while anything is armed.
        _cancel->store(true);
        _cancel = std::make_shared<std::atomic_bool>(false);
        _hashQueue.clear();
        _settleTimer.stop();
        _scanSoon.stop();
        _drainTimer.stop();
        _abandon();
        _log(QStringLiteral("DJI logs: an aircraft is armed; nothing is sent until every "
                            "aircraft is disarmed"));
    } else {
        if (_enabled) {
            _scan();
        }
        _drainSoon();
    }
    emit changed();
}

void DjiLogSync::setServerVersion(const QString &version)
{
    const bool old = !version.isEmpty()
        && !RotorLabFiling::versionAtLeast(version, kMinMajor, kMinMinor, kMinPatch);
    if (old != _oldServer) {
        _oldServer = old;
        emit changed();
    }
    _drainSoon();
}

void DjiLogSync::keyVerified()
{
    if (_stop != Stop::None) {
        _stop = Stop::None;
        _stopReason.clear();
        emit changed();
    }
    _drainSoon();
}

void DjiLogSync::keyChanged()
{
    // A 401 for a request made on the old key must never mark the new key
    // refused: every answer still on its way is from an older generation.
    _abandon();
}

void DjiLogSync::_abandon()
{
    ++_gen;
    if (_inFlight) {
        QNetworkReply *const r = _inFlight;
        _inFlight.clear();
        r->abort();         // its answer carries the old generation and is ignored
    }
    _sending = false;
    _refreshBusy = false;
    _picklistsBusy = false;
    for (Item &it : _items) {
        if (it.state == State::Sending) {
            it.state = State::Waiting;
            it.percent = 0;
        }
    }
    emit changed();
}

void DjiLogSync::_drainSoon()
{
    if (!_client) {
        return;
    }
    QTimer::singleShot(0, this, &DjiLogSync::_drain);
}

QStringList DjiLogSync::_haveAskList() const
{
    QStringList out;
    QSet<QString> seen;
    for (const Item &it : _items) {
        if (it.state == State::Waiting && !it.haveAsked && !it.rehashing && !seen.contains(it.sha256)) {
            seen.insert(it.sha256);
            out << it.sha256;
            if (out.size() >= kHaveMax) {
                break;
            }
        }
    }
    return out;
}

void DjiLogSync::_drain()
{
    // Not ready, stopped, armed or switched off: whatever lifts that calls
    // _drainSoon(), so there is nothing to wait for here.
    if (_sending || _flying || !_client || !_enabled || !_ready || _oldServer
        || _stop != Stop::None) {
        return;
    }
    const double now = _now();
    if (now < _pausedUntil || now < _queueRetryAt) {
        _armTimer();
        return;
    }

    // Ask first: anything the organization already holds is not uploaded.
    const QStringList ask = _haveAskList();
    if (!ask.isEmpty()) {
        _sending = true;
        const quint64 gen = _gen;
        _client->postLogsHave(ask, [this, ask, gen](const HttpReply &r) { _onHaveReply(ask, gen, r); });
        return;
    }

    // Oldest first.
    Item *next = nullptr;
    for (Item &it : _items) {
        if (it.state == State::Waiting && !it.rehashing && it.nextTry <= now
            && (!next || it.created < next->created)) {
            next = &it;
        }
    }
    if (!next) {
        _armTimer();
        return;
    }
    _upload(*next);
}

void DjiLogSync::_armTimer()
{
    // Wake when the first waiting item is due, and not before a pause or a
    // queue backoff ends.
    bool any = false;
    double due = 0;
    for (const Item &it : _items) {
        if (it.state == State::Waiting && !it.rehashing) {
            due = any ? qMin(due, it.nextTry) : it.nextTry;
            any = true;
        }
    }
    if (!any) {
        return;
    }
    due = qMax(due, qMax(_pausedUntil, _queueRetryAt));
    const qint64 ms = std::clamp(qint64((due - _now()) * 1000), qint64(1000), qint64(kMaxSleepMs));
    _drainTimer.start(int(ms));
}

void DjiLogSync::_onHaveReply(const QStringList &asked, quint64 gen, const HttpReply &r)
{
    if (gen != _gen) {
        return;             // asked on a key that has since changed, or before an arm
    }
    _sending = false;
    const QSet<QString> askedSet(asked.cbegin(), asked.cend());
    if (r.status == 200) {
        QSet<QString> held;
        for (const QJsonValue &v : r.body.value(QStringLiteral("have")).toArray()) {
            held.insert(v.toString().toLower());
        }
        for (Item &it : _items) {
            if (it.state != State::Waiting || !askedSet.contains(it.sha256)) {
                continue;
            }
            it.haveAsked = true;
            if (held.contains(it.sha256)) {
                it.state = State::Done;
                it.final = true;
                it.code = QStringLiteral("already");
                it.words = tr("Already on RotorLab.");
                _save(it);
                _log(QStringLiteral("DJI log already on RotorLab: %1").arg(it.name));
            }
        }
        _queueFailures = 0;
        _queueRetryAt = 0;
        emit serverAnswered();
    } else if (_queueRefusal(r)) {
        // stopped or paused; nothing asked is marked
    } else if (r.status == 400) {
        // The question itself was refused. The upload answers for itself
        // (a decided log is answered as it was), so go on without it.
        for (Item &it : _items) {
            if (it.state == State::Waiting && askedSet.contains(it.sha256)) {
                it.haveAsked = true;
            }
        }
        _log(QStringLiteral("DJI logs: RotorLab refused the have question: %1")
                 .arg(RotorLabFiling::clipServerText(r.error)));
    } else {
        // 5xx or no answer: ask again later; nothing is lost.
        ++_queueFailures;
        _queueRetryAt = _now() + backoff(kFailBackoffS, 4, _queueFailures);
        _log(QStringLiteral("DJI logs: the have question got HTTP %1; asking again later")
                 .arg(r.status));
    }
    emit changed();
    _drainSoon();
}

void DjiLogSync::_upload(Item &it)
{
    it.state = State::Sending;
    it.percent = 0;
    ++it.attempts;
    it.lastAttempt = _now();
    emit changed();

    const QString id = it.id;
    const QString query = uploadQuery(it.name, it.sha256, it.context, it.mtimeMs);
    const quint64 gen = _gen;
    _sending = true;
    // A file that is not there is told by postFile(), which opens it before
    // anything is sent and answers at once: no look at the folder from here.
    _startingUpload = true;
    QNetworkReply *const reply = _client->postDjiLog(query, it.path,
        [this, id, gen](const HttpReply &r) { _onUploadReply(id, gen, r); },
        [this, id, gen](qint64 sent, qint64 total) {
            if (gen != _gen) {
                return;
            }
            Item *p = _find(id);
            if (!p || total <= 0) {
                return;
            }
            const int pct = int(std::clamp(sent * 100 / total, qint64(0), qint64(100)));
            if (pct != p->percent) {
                p->percent = pct;
                emit uploadProgress(id, pct);
                emit changed();
            }
        });
    _startingUpload = false;
    if (reply && gen == _gen) {
        _inFlight = reply;
    }
}

bool DjiLogSync::_queueRefusal(const HttpReply &r)
{
    const QString code = r.body.value(QStringLiteral("code")).toString();
    if (r.status == 401) {
        // Revoked or unknown key, final: stop sending everything. The
        // connector shows the key problem on its page.
        _stop = Stop::Key;
        _stopReason = tr("RotorLab refused this Device Key, so no DJI flight logs are sent. "
                         "Enter a new key on the RotorLab Connector page.");
        _log(QStringLiteral("DJI logs: 401 from RotorLab, sending stopped"));
        emit keyRejected();
        emit changed();
        return true;
    }
    if (r.status == 403) {
        // `scope` (a key made before log sync existed), `closed`, or another
        // refusal of the key: the server's sentence, as it was sent.
        _stop = Stop::Refused;
        const QString said = RotorLabFiling::clipServerText(r.error);
        _stopReason = said.isEmpty() ? tr("RotorLab refused DJI flight logs from this station.") : said;
        _log(QStringLiteral("DJI logs: 403 (%1) from RotorLab, sending stopped")
                 .arg(code.isEmpty() ? QStringLiteral("no code") : code));
        emit changed();
        return true;
    }
    if (r.status == 404 || r.status == 405) {
        // A RotorLab from before the sync route.
        _stop = Stop::OldServer;
        _stopReason = tr("This RotorLab does not take DJI flight logs yet. It needs RotorLab "
                         "%1.%2.%3 or later.").arg(kMinMajor).arg(kMinMinor).arg(kMinPatch);
        emit changed();
        return true;
    }
    if (r.status == 429) {
        // The device's daily limit: the whole queue waits until Retry-After.
        int wait = r.retryAfter;
        if (wait <= 0) {
            wait = r.body.value(QStringLiteral("retry_after")).toInt(kPauseDefaultS);
        }
        if (wait <= 0) {
            wait = kPauseDefaultS;
        }
        _pausedUntil = _now() + wait;
        _pauseReason = RotorLabFiling::clipServerText(r.error);
        _log(QStringLiteral("DJI logs: daily limit, paused for %1 s").arg(wait));
        emit changed();
        return true;
    }
    return false;
}

void DjiLogSync::_attention(Item &it, const QString &reason, bool final)
{
    it.state = State::NeedsAttention;
    it.reason = reason;
    it.final = it.final || final;
    it.percent = 0;
    _save(it);
    _log(QStringLiteral("DJI log needs attention: %1: %2").arg(it.name, reason));
    emit changed();
}

void DjiLogSync::_missing(Item &it)
{
    // Not a fault to fix item by item: it waits, and goes again by itself
    // when a walk finds it (or the same bytes) again.
    it.state = State::Missing;
    it.reason = tr("File no longer in the folder");
    it.percent = 0;
    it.rehashing = false;
    _save(it);
    _log(QStringLiteral("DJI log not in its folder now: %1").arg(it.name));
    emit changed();
}

void DjiLogSync::_retryLater(Item &it, const QString &reason)
{
    ++it.failures;
    it.state = State::Waiting;
    it.percent = 0;
    it.nextTry = _now() + backoff(kFailBackoffS, 4, it.failures);
    it.reason = reason;
    _save(it);
}

void DjiLogSync::_applyAnswer(Item &it, const QJsonObject &body)
{
    it.code = body.value(QStringLiteral("code")).toString();
    it.words = body.value(QStringLiteral("words")).toString();
    it.note = RotorLabFiling::clipServerText(body.value(QStringLiteral("note")).toString());
    it.missing.clear();
    for (const QJsonValue &v : body.value(QStringLiteral("missing")).toArray()) {
        it.missing << RotorLabFiling::clipServerText(v.toString());
    }
    const QJsonObject flight = body.value(QStringLiteral("flight")).toObject();
    it.flightRef = flight.value(QStringLiteral("ref")).toString();
    it.flightId = flight.value(QStringLiteral("id")).toInt(-1);
    if (it.words.isEmpty()) {
        it.words = tr("Sent.");
    }
}

void DjiLogSync::_onUploadReply(const QString &id, quint64 gen, const HttpReply &r)
{
    if (gen != _gen) {
        return;             // sent on a key that has since changed, or before an arm
    }
    const bool local = _startingUpload;     // postFile() refused before sending
    _sending = false;
    _inFlight.clear();
    Item *p = _find(id);
    if (!p) {
        _drainSoon();
        return;
    }
    Item &it = *p;
    it.lastStatus = r.status;
    it.percent = 0;
    const QString code = r.body.value(QStringLiteral("code")).toString();
    const QString said = RotorLabFiling::clipServerText(r.error);
    // The route's own answer carries `code` and `final`. Anything else (a proxy's page, a cut-off body, an
    // older server's generic refusal) is never taken as final.
    const bool routeAnswer = r.body.contains(QStringLiteral("code"))
                          && r.body.contains(QStringLiteral("final"));

    if (local) {
        if (r.error.startsWith(QStringLiteral("cannot read"))) {
            _missing(it);
        } else {
            _retryLater(it, said);
        }
    } else if (r.status == 200) {
        if (routeAnswer && r.body.value(QStringLiteral("final")).toBool()) {
            // filed, matched, staged, log_not_kept, storage_full, unreadable:
            // every one is final.
            _applyAnswer(it, r.body);
            it.state = State::Done;
            it.final = true;
            it.failures = 0;
            it.busyTries = 0;
            it.reason.clear();
            _save(it);
            _log(QStringLiteral("DJI log %1: %2").arg(it.name, it.code));
            emit serverAnswered();
        } else {
            _retryLater(it, tr("RotorLab's answer was not complete. GC sends this log again later."));
        }
    } else if (_queueRefusal(r)) {
        // Stopped or paused; this one goes back in line with the rest.
        it.state = State::Waiting;
        _save(it);
    } else if (r.status == 413) {
        if (routeAnswer) {
            _attention(it, said.isEmpty() ? tr("RotorLab does not take a file this large.") : said,
                       /*final*/ true);
        } else {
            _retryLater(it, tr("The server did not take a file this large (HTTP 413). GC tries "
                               "again later."));
        }
    } else if (r.status == 409) {
        // Being filed now from another copy: the same file again later.
        ++it.busyTries;
        it.state = State::Waiting;
        it.nextTry = _now() + backoff(kBusyBackoffS, 3, it.busyTries);
        _save(it);
    } else if (r.status == 400 && (code == QLatin1String("short_body")
                                   || code == QLatin1String("hash_mismatch"))) {
        ++it.hashTries;
        if (it.hashTries >= kHashTries) {
            _attention(it, said.isEmpty() ? tr("The log did not arrive whole.") : said, false);
        } else {
            it.state = State::Waiting;
            _save(it);
            _rehash(it.id);     // on the worker; it goes again once that is back
        }
    } else if (r.status >= 400 && r.status < 500) {
        _attention(it, said.isEmpty() ? tr("RotorLab refused this log (HTTP %1).").arg(r.status)
                                      : said, false);
    } else {
        // 5xx, or no answer at all: retry with backoff, never dropped.
        _retryLater(it, r.netOk ? tr("RotorLab answered with a server error (HTTP %1).").arg(r.status)
                                : said);
    }
    emit changed();
    _drainSoon();
}

void DjiLogSync::_rehash(const QString &id)
{
    Item *p = _find(id);
    if (!p) {
        return;
    }
    // Read the file again from disk before the next try, on the worker: what
    // arrived did not match the hash sent with it. The item is held until it
    // is back.
    p->rehashing = true;
    const QString path = p->path;
    const Hasher hasher = _hasher;
    const std::shared_ptr<std::atomic_bool> cancel = _cancel;
    _run<HashResult>([path, hasher, cancel]() { return _hashJob(path, hasher, cancel); },
                     [this, id](const HashResult &h) { _onRehashed(id, h); });
}

void DjiLogSync::_onRehashed(const QString &id, const HashResult &h)
{
    Item *p = _find(id);
    if (!p) {
        return;
    }
    p->rehashing = false;
    if (h.cancelled) {
        // Stopped for a flight: sent again after, and re-hashed then if asked.
    } else if (!h.exists) {
        _missing(*p);
        return;
    } else if (h.locked) {
        p->nextTry = _now() + 60;   // something writes it again: later
    } else if (h.sha.isEmpty()) {
        _attention(*p, tr("The file could not be read again (%1).").arg(h.error), false);
        return;
    } else if (h.sha != p->sha256) {
        _log(QStringLiteral("DJI log %1 changed on disk; its hash is updated").arg(p->name));
        p->sha256 = h.sha;
        p->haveAsked = false;
        p->size = h.size;
        p->mtimeMs = h.mtimeMs;
        _known.insert(_fileKey(p->path, p->size, p->mtimeMs));
    }
    _save(*p);
    emit changed();
    _drainSoon();
}

// -------------------------------------------------------------- the page

void DjiLogSync::retry(const QString &id)
{
    Item *p = _find(id);
    if (!p || p->final || p->state != State::NeedsAttention) {
        return;
    }
    p->state = State::Waiting;
    p->reason.clear();
    p->nextTry = 0;
    p->hashTries = 0;
    p->busyTries = 0;
    p->failures = 0;
    _save(*p);
    emit changed();
    _drainSoon();
}

void DjiLogSync::retryAll()
{
    if (_stop == Stop::Refused || _stop == Stop::OldServer) {
        _stop = Stop::None;
        _stopReason.clear();
    }
    _queueRetryAt = 0;
    for (Item &it : _items) {
        if (it.state == State::Waiting && it.nextTry > 0) {
            it.nextTry = 0;
            _save(it);
        }
    }
    emit changed();
    _drainSoon();
}

void DjiLogSync::forget(const QString &id)
{
    for (qsizetype i = 0; i < _items.size(); ++i) {
        const Item &it = _items.at(i);
        if (it.id == id && it.state != State::Sending) {
            QFile::remove(_dir() + QLatin1Char('/') + id + QStringLiteral(".json"));
            // Looked at afresh by the next walk.
            _known.remove(_fileKey(it.path, it.size, it.mtimeMs));
            _items.removeAt(i);
            emit changed();
            return;
        }
    }
}

void DjiLogSync::refreshFromRotorLab()
{
    if (!_client || !_ready || _refreshBusy) {
        if (!_ready) {
            _refreshText = tr("Connect the RotorLab Connector first.");
            emit changed();
        }
        return;
    }
    _refreshBusy = true;
    emit changed();
    const quint64 gen = _gen;
    _client->getLogSync(kSyncLimit, [this, gen](const HttpReply &r) {
        if (gen != _gen) {
            return;
        }
        _refreshBusy = false;
        if (r.status != 200) {
            if (!_queueRefusal(r)) {
                _refreshText = r.netOk
                    ? tr("RotorLab answered HTTP %1.").arg(r.status)
                    : tr("RotorLab could not be reached.");
            } else {
                _refreshText = stopText();
            }
            emit changed();
            return;
        }
        int merged = 0;
        for (const QJsonValue &v : r.body.value(QStringLiteral("results")).toArray()) {
            const QJsonObject a = v.toObject();
            Item *p = _findBySha(a.value(QStringLiteral("sha256")).toString().toLower());
            if (!p || p->state == State::Sending || a.value(QStringLiteral("code")).toString().isEmpty()) {
                continue;
            }
            _applyAnswer(*p, a);
            p->state = State::Done;
            p->final = true;
            p->reason.clear();
            _save(*p);
            ++merged;
        }
        _refreshText = tr("Updated from RotorLab at %1: %n log(s) matched.", nullptr, merged)
                           .arg(localTime(_now()));
        emit serverAnswered();
        emit changed();
    });
}

int DjiLogSync::waitingCount() const
{
    int n = 0;
    for (const Item &it : _items) {
        n += (it.state == State::Waiting || it.state == State::Sending) ? 1 : 0;
    }
    return n;
}

int DjiLogSync::attentionCount() const
{
    int n = 0;
    for (const Item &it : _items) {
        n += it.state == State::NeedsAttention ? 1 : 0;
    }
    return n;
}

QString DjiLogSync::stopText() const
{
    if (!_enabled) {
        return {};
    }
    if (_stop != Stop::None) {
        return _stopReason;
    }
    if (_oldServer) {
        return tr("This RotorLab does not take DJI flight logs yet. It needs RotorLab %1.%2.%3 "
                  "or later.").arg(kMinMajor).arg(kMinMinor).arg(kMinPatch);
    }
    if (_flying) {
        return tr("An aircraft is armed. DJI flight logs are looked for and sent once every "
                  "aircraft is disarmed.");
    }
    if (_pausedUntil > _now()) {
        const QString when = localTime(_pausedUntil);
        return _pauseReason.isEmpty() ? tr("Paused until %1.").arg(when)
                                      : tr("Paused until %1. %2").arg(when, _pauseReason);
    }
    return {};
}

QVariantList DjiLogSync::model() const
{
    QList<const Item *> rows;
    for (const Item &it : _items) {
        rows << &it;
    }
    std::sort(rows.begin(), rows.end(), [](const Item *a, const Item *b) {
        return a->mtimeMs != b->mtimeMs ? a->mtimeMs > b->mtimeMs : a->created > b->created;
    });
    QVariantList out;
    const double now = _now();
    for (const Item *it : rows) {
        if (out.size() >= kModelMax) {
            break;
        }
        QString text;
        switch (it->state) {
        case State::Waiting:
            text = it->rehashing         ? tr("Waiting, reading the file again")
                 : it->nextTry > now     ? tr("Waiting, next try at %1").arg(localTime(it->nextTry))
                                         : tr("Waiting");
            break;
        case State::Sending:
            text = tr("Sending, %1%").arg(it->percent);
            break;
        case State::Done:
            text = it->words;
            if (!it->note.isEmpty() && it->note != it->words) {
                text += QLatin1Char(' ') + it->note;
            }
            break;
        case State::NeedsAttention:
            text = tr("Needs attention: %1").arg(it->reason);
            break;
        case State::Missing:
            text = tr("File no longer in the folder");
            break;
        }
        out << QVariantMap{
            { QStringLiteral("id"),        it->id },
            { QStringLiteral("name"),      it->name },
            { QStringLiteral("size"),      double(it->size) },
            { QStringLiteral("state"),     stateName(it->state) },
            { QStringLiteral("stateText"), text },
            { QStringLiteral("percent"),   it->percent },
            { QStringLiteral("missing"),   it->code == QLatin1String("staged")
                                               ? it->missing.join(QLatin1Char(' ')) : QString() },
            { QStringLiteral("flightRef"), it->flightRef },
            { QStringLiteral("final"),     it->final },
            { QStringLiteral("canRetry"),  it->state == State::NeedsAttention && !it->final },
            { QStringLiteral("lastError"), it->state == State::Waiting ? it->reason : QString() },
        };
    }
    return out;
}
