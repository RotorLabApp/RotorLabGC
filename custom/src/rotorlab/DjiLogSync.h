/****************************************************************************
 *
 * RotorLab GC RotorLab Connector - DJI flight log folders (G115).
 *
 * DJI Fly and DJI Pilot write a flight record for every flight. An operator
 * who copies those records to a folder on this computer (a laptop folder, a
 * microSD card, a shared drive) names the folder here, and GC sends each new
 * record to RotorLab, which reads the aircraft serial inside it and files the
 * flight or leaves it in File Flights saying what is missing. GC never reads,
 * decrypts, moves or deletes the operator's files; it only hashes and sends
 * them.
 *
 * A DJI controller plugged in by USB is not a folder (it is MTP), so it is
 * not watched. The settings page says so.
 *
 * Desktop only. On Android this class is built but stays off for good
 * (available() is false): there is no folder an operator copies DJI logs to
 * there, scoped storage keeps GC out of other apps' folders, and a DJI
 * controller is the RotorLab Sync app's, not this station's. The settings
 * page is not listed on Android.
 *
 * The server half is RotorLab 3.27.0's log sync API.
 *
 * The same rules as the flight spool (FlightSpool.h):
 *
 *   A record is written to disk, durably and atomically, BEFORE any network
 *   call: path, size, modified time, SHA-256 and the session context frozen
 *   at the moment it was spooled.
 *
 *   Nothing is dropped. A 5xx or a network error retries with backoff for
 *   ever; only the operator removes a record.
 *
 *   A final answer is never sent again. A record already Done (same SHA-256)
 *   is never queued again.
 *
 * And three of its own (review of G115):
 *
 *   No file is touched on the GUI thread. Walking the folders, the settle
 *   check, hashing and re-hashing run on a worker; a folder on a share that
 *   has gone away can take a minute to answer, and the GUI thread carries
 *   the heartbeat to the aircraft.
 *
 *   Nothing is scanned, hashed or sent while any aircraft is armed.
 *
 *   The crew pick (pilot, purpose, site) and the page's job and area go only
 *   with a log written at or after the moment they were picked. An older log
 *   goes without them, and RotorLab leaves it in File Flights for a person,
 *   rather than filing last month's flights under today's pilot.
 *
 * Nothing here can hold up a flight, and nothing RotorLab returns is an
 * instruction.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QFileSystemWatcher>
#include <QtCore/QHash>
#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QVariantList>

#include <atomic>
#include <functional>
#include <memory>

class RotorLabClient;
class QNetworkReply;
struct HttpReply;

class DjiLogSync : public QObject
{
    Q_OBJECT

    /// False on Android: the feature is off for good there.
    Q_PROPERTY(bool        available    READ available    CONSTANT)

    // --- settings ---
    /// Off until a folder is added; adding the first folder turns it on.
    Q_PROPERTY(bool        enabled      READ enabled      WRITE setEnabled     NOTIFY settingsChanged)
    Q_PROPERTY(QStringList folders      READ folders      NOTIFY settingsChanged)
    /// [{path, display, present}] for the page, from the last folder walk.
    Q_PROPERTY(QVariantList folderModel READ folderModel  NOTIFY foldersChanged)
    /// Send the crew screen's pilot, purpose and site with each log written
    /// after they were picked (default on).
    Q_PROPERTY(bool        useCrewPick  READ useCrewPick  WRITE setUseCrewPick NOTIFY settingsChanged)
    Q_PROPERTY(int         jobId        READ jobId        NOTIFY settingsChanged)
    Q_PROPERTY(QString     jobLabel     READ jobLabel     NOTIFY settingsChanged)
    Q_PROPERTY(int         areaId       READ areaId       NOTIFY settingsChanged)
    Q_PROPERTY(QString     areaLabel    READ areaLabel    NOTIFY settingsChanged)

    // --- the pick list from GET /api/v1/picklists, cached with its as_of ---
    Q_PROPERTY(QVariantList jobs        READ jobs         NOTIFY picklistsChanged)
    Q_PROPERTY(QVariantList areas       READ areas        NOTIFY picklistsChanged)
    /// "Lists as of 2 Dec 14:05", plus a word when RotorLab could not be reached.
    Q_PROPERTY(QString     picklistText READ picklistText NOTIFY picklistsChanged)
    Q_PROPERTY(bool        picklistsBusy READ picklistsBusy NOTIFY picklistsChanged)

    // --- the list ---
    Q_PROPERTY(QVariantList model       READ model        NOTIFY changed)
    Q_PROPERTY(int         waitingCount READ waitingCount NOTIFY changed)
    Q_PROPERTY(int         attentionCount READ attentionCount NOTIFY changed)
    /// Why nothing is being sent right now (a refused key, a daily limit,
    /// an aircraft armed), or empty.
    Q_PROPERTY(QString     stopText     READ stopText     NOTIFY changed)
    /// What the last "Refresh from RotorLab" did.
    Q_PROPERTY(QString     refreshText  READ refreshText  NOTIFY changed)
    Q_PROPERTY(bool        refreshBusy  READ refreshBusy  NOTIFY changed)

public:
    explicit DjiLogSync(RotorLabClient *client, QObject *parent = nullptr);
    ~DjiLogSync() override;

    enum class State {
        Waiting,
        Sending,
        Done,
        NeedsAttention,
        Missing,        ///< the file is no longer in its folder; back when it is
    };

    struct Item {
        QString     id;             ///< the SHA-256 at spooling; the record's file stem
        QString     path;           ///< the operator's file; only ever read
        QString     name;           ///< its file name, sent as `name`
        qint64      size = 0;
        qint64      mtimeMs = 0;    ///< modified time, ms since the epoch (UTC)
        QString     sha256;         ///< lowercase hex; re-hashed after a short body
        QJsonObject context;        ///< frozen at spooling: query field -> value
        double      created = 0;    ///< s since the epoch
        State       state = State::Waiting;
        bool        haveAsked = false;  ///< POST /logs/have asked about this hash
        bool        rehashing = false;  ///< a re-hash is running on the worker
        int         attempts = 0;
        int         failures = 0;   ///< 5xx, network errors and unshaped answers in a row
        int         busyTries = 0;  ///< 409 answers in a row
        int         hashTries = 0;  ///< 400 short_body / hash_mismatch answers
        double      nextTry = 0;    ///< s since the epoch; 0 = now
        double      lastAttempt = 0;
        int         lastStatus = 0;
        bool        final = false;  ///< never sent again
        QString     code;           ///< the server's `code`
        QString     words;          ///< the server's `words`
        QString     note;
        QStringList missing;
        QString     flightRef;      ///< the filed flight's reference
        int         flightId = -1;
        QString     reason;         ///< why it needs attention, or why it waits
        int         percent = 0;    ///< while sending
    };

    /// What the crew screen holds, and when it was picked (ms since the
    /// epoch; 0 when nothing was picked this session).
    struct CrewPick {
        int     pilotId = -1;
        QString flightType;
        QString site;
        qint64  atMs = 0;
    };

    /// Reads a file's SHA-256 (see sha256File()). Replaceable for tests. It
    /// runs on a worker thread.
    using Hasher = std::function<QString(const QString &path, QString *error,
                                         const std::atomic_bool *cancel)>;

    // --- pure rules, unit tested ---

    /// `DJIFlightRecord_*.txt`, case aside. A file name only, no path.
    static bool isFlightRecordName(const QString &fileName);
    /// Lowercase hex SHA-256 of a file, read in chunks: never the whole file
    /// in memory. Empty with `error` set when it cannot be read, or when
    /// `cancel` turns true between chunks.
    static QString sha256File(const QString &path, QString *error = nullptr,
                              const std::atomic_bool *cancel = nullptr);
    /// True when another process holds `path` open for writing (Windows: an
    /// open that denies write sharing fails with a sharing violation). Always
    /// false elsewhere, where size and modified time are the only signal.
    static bool writerHolds(const QString &path);
    /// The query for POST /api/v1/logs, percent-encoded: name, sha256, the
    /// context fields (pilot_id, flight_type, site, job_id, area_id) and
    /// finished_at. Empty values are left out. Names are exactly those
    /// the sync route reads.
    static QString uploadQuery(const QString &name, const QString &sha256,
                               const QJsonObject &context, qint64 finishedAtMs);
    /// The modified time as RotorLab takes `finished_at`: UTC, ISO 8601, Z.
    static QString finishedAtText(qint64 msSinceEpoch);
    /// `hashes` in calls of at most kHaveMax.
    static QList<QStringList> haveBatches(const QStringList &hashes);
    /// The context to freeze with a log modified at `fileMtimeMs`. The crew's
    /// pilot, purpose and site only when `useCrewPick` and the log was written
    /// at or after the crew pick; the job and the area only when it was
    /// written at or after each was picked. A purpose of "other" is left out:
    /// the sync route refuses it without its text.
    static QJsonObject makeContext(bool useCrewPick, const CrewPick &crew,
                                   int jobId, qint64 jobAtMs, int areaId, qint64 areaAtMs,
                                   qint64 fileMtimeMs);

    static constexpr int kHaveMax   = 1000;            ///< the most hashes in one `have` call
    static constexpr int kStableMs  = 10 * 1000;       ///< unchanged this long = finished
    static constexpr int kRescanMs  = 5 * 60 * 1000;   ///< full rescan, watchers miss events
    static constexpr int kHashTries = 3;               ///< short_body / hash_mismatch
    static constexpr int kSyncLimit = 50;              ///< GET /logs/sync?limit=
    static constexpr int kNameMax   = 160;             ///< `name`, at most 160 code points
    static constexpr int kSiteMax   = 120;             ///< `site`, at most 120 code points
    /// A modified time before 2000-01-01 UTC is a copy in progress (robocopy
    /// stamps a partial file 1980-01-01), never a finished DJI record.
    static constexpr qint64 kMinMtimeMs = 946684800000LL;

    /// Tests only: false keeps this class off the settings store entirely.
    static void useSettings(bool on);

    /// True where folders of DJI logs are watched: desktop builds only.
    static bool available();

    // --- settings ---
    bool        enabled() const { return _enabled; }
    void        setEnabled(bool on);
    QStringList folders() const { return _folders; }
    QVariantList folderModel() const;
    bool        useCrewPick() const { return _useCrewPick; }
    void        setUseCrewPick(bool on);
    int         jobId() const { return _jobId; }
    QString     jobLabel() const { return _jobLabel; }
    int         areaId() const { return _areaId; }
    QString     areaLabel() const { return _areaLabel; }

    QVariantList jobs() const { return _jobs; }
    QVariantList areas() const { return _areas; }
    QString     picklistText() const;
    bool        picklistsBusy() const { return _picklistsBusy; }

    QVariantList model() const;
    int         waitingCount() const;
    int         attentionCount() const;
    QString     stopText() const;
    QString     refreshText() const { return _refreshText; }
    bool        refreshBusy() const { return _refreshBusy; }

    // --- QML actions ---

    /// Add a folder: a local path or a file:// URL. Returns an empty string,
    /// or the sentence saying why it was not added. The one place a folder is
    /// looked at on the GUI thread: the operator just chose it.
    Q_INVOKABLE QString addFolder(const QString &pathOrUrl);
    Q_INVOKABLE void    removeFolder(const QString &path);
    /// -1 for none. Applies to logs written from now on.
    Q_INVOKABLE void    setJob(int id, const QString &label);
    Q_INVOKABLE void    setArea(int id, const QString &label);
    Q_INVOKABLE void    refreshPicklists();
    /// GET /api/v1/logs/sync and merge the answers by SHA-256.
    Q_INVOKABLE void    refreshFromRotorLab();
    Q_INVOKABLE void    rescanNow();
    /// Put an item that needs attention back in line. A final one stays.
    Q_INVOKABLE void    retry(const QString &id);
    /// Try now: clears waits and any stop other than a refused key.
    Q_INVOKABLE void    retryAll();
    /// Remove a record from the list. The file itself is never touched.
    Q_INVOKABLE void    forget(const QString &id);

    // --- the connector drives these ---

    /// What the crew screen holds now, and when it was picked.
    void setCrewProvider(std::function<CrewPick()> fn);
    /// Enabled, keyed and not refused. Nothing is sent otherwise.
    void setConnectorReady(bool ready);
    /// Any aircraft armed: nothing is scanned, hashed or sent, and an upload
    /// or a hash under way is stopped. Resumes when every aircraft is
    /// disarmed.
    void setFlying(bool flying);
    /// From GET /api/v1/version. A known version older than 3.27.0 sends nothing.
    void setServerVersion(const QString &version);
    /// A key just verified: a stop for a refused key is lifted.
    void keyVerified();
    /// The key changed, or was removed: every request on the old key is
    /// abandoned and its answer, if one still arrives, is ignored.
    void keyChanged();

signals:
    void changed();
    void settingsChanged();
    void foldersChanged();
    void picklistsChanged();
    void logMessage(const QString &line);
    /// 401 from RotorLab on the current key: the Device Key was refused.
    void keyRejected();
    /// RotorLab answered 200: it is reachable.
    void serverAnswered();
    /// An upload moved: `id` is the record, `percent` 0 to 100.
    void uploadProgress(const QString &id, int percent);

private:
    friend class DjiLogSyncTest;

    enum class Stop { None, Key, Refused, OldServer };

    /// What a folder walk found, made on the worker.
    struct ScanFile { QString path; qint64 size = 0; qint64 mtimeMs = 0; bool locked = false; };
    struct ScanResult {
        QList<ScanFile>       files;    ///< matching, not yet known
        QSet<QString>         listed;   ///< every matching path, known or not
        QHash<QString, bool>  present;  ///< folder -> it is there
        QStringList           watch;    ///< folders and their subfolders, to watch
    };
    /// What a hash found, made on the worker.
    struct HashResult {
        QString sha;
        QString error;
        bool    exists = false;
        bool    locked = false;
        bool    cancelled = false;
        qint64  size = -1;
        qint64  mtimeMs = 0;
    };

    static ScanResult _walk(const QStringList &folders, const QSet<QString> &known);
    static HashResult _hashJob(const QString &path, const Hasher &hasher,
                               std::shared_ptr<std::atomic_bool> cancel);

    /// Run `work` on a worker and `done` with its result on this object's
    /// thread (or both at once, in tests, with _syncIo).
    template <typename R>
    void _run(std::function<R()> work, std::function<void(const R &)> done);

    static QString _dir();
    void   _load();
    void   _loadSettings();
    void   _loadPicklists();
    void   _log(const QString &line);
    void   _save(const Item &it) const;
    /// Replace `path` with `bytes` atomically: a temporary beside it, synced
    /// to disk, then renamed over it. A crash leaves the old record or the
    /// new one, never neither.
    bool   _writeAtomic(const QString &path, const QByteArray &bytes) const;
    Item  *_find(const QString &id);
    Item  *_findBySha(const QString &sha);
    static QString _fileKey(const QString &path, qint64 size, qint64 mtimeMs);
    double _now() const;
    qint64 _nowMs() const;

    // --- watching ---
    void   _stopWatching();
    void   _scan();
    void   _applyScan(const ScanResult &r);
    void   _hashNext();
    void   _onHashed(const QString &path, qint64 size, qint64 mtimeMs, const HashResult &h);
    /// Write a record for a hashed file, durably, before any network call.
    /// Returns the item id, or empty when the same SHA-256 is already spooled.
    QString _spool(const QString &path, qint64 size, qint64 mtimeMs, const QString &sha);
    QJsonObject _context(qint64 fileMtimeMs) const;

    // --- sending ---
    void   _drainSoon();
    void   _drain();
    void   _armTimer();
    QStringList _haveAskList() const;
    void   _onHaveReply(const QStringList &asked, quint64 gen, const HttpReply &r);
    void   _upload(Item &it);
    void   _onUploadReply(const QString &id, quint64 gen, const HttpReply &r);
    /// 401, 403 and 404 stop the queue; 429 pauses it. True when handled.
    bool   _queueRefusal(const HttpReply &r);
    void   _rehash(const QString &id);
    void   _onRehashed(const QString &id, const HashResult &h);
    void   _attention(Item &it, const QString &reason, bool final);
    void   _missing(Item &it);
    void   _retryLater(Item &it, const QString &reason);
    void   _applyAnswer(Item &it, const QJsonObject &body);
    /// Stop what is on the wire: answers already sent for are ignored.
    void   _abandon();

    RotorLabClient *_client = nullptr;
    QList<Item>     _items;

    QFileSystemWatcher _watcher;
    QTimer  _rescanTimer;       ///< every kRescanMs
    QTimer  _settleTimer;       ///< a file is settling: look again
    QTimer  _scanSoon;          ///< a watcher event, debounced
    QTimer  _drainTimer;        ///< the next item due

    struct Candidate { qint64 size = -1; qint64 mtimeMs = 0; qint64 sinceMs = 0; };
    QHash<QString, Candidate> _candidates;
    QHash<QString, bool> _present;  ///< folder -> there at the last walk
    QSet<QString> _known;       ///< path|size|mtime of files already spooled or deduped
    QStringList   _hashQueue;   ///< paths stable and waiting for a hash
    bool          _hashing = false;
    QString       _hashingPath;
    bool          _scanBusy = false;
    bool          _scanAgain = false;
    std::shared_ptr<std::atomic_bool> _cancel;  ///< set to stop the worker's hash
    Hasher        _hasher;
    bool          _syncIo = false;      ///< tests: worker jobs run on the calling thread
    bool          _failBeforeCommit = false;    ///< tests: a record write stops as a crash would
    qint64        _clockMs = 0;         ///< tests: 0 = the clock

    bool        _enabled = false;
    QStringList _folders;
    bool        _useCrewPick = true;
    int         _jobId = -1;
    QString     _jobLabel;
    qint64      _jobAtMs = 0;
    int         _areaId = -1;
    QString     _areaLabel;
    qint64      _areaAtMs = 0;
    std::function<CrewPick()> _crew;

    QVariantList _jobs;
    QVariantList _areas;
    QString      _picklistAsOf;
    bool         _picklistOffline = false;
    bool         _picklistsBusy = false;

    bool    _ready = false;
    bool    _flying = false;
    bool    _sending = false;
    bool    _startingUpload = false;    ///< inside postDjiLog(): an answer now is a local failure
    bool    _oldServer = false;
    Stop    _stop = Stop::None;
    QString _stopReason;
    double  _pausedUntil = 0;
    QString _pauseReason;
    double  _queueRetryAt = 0;  ///< after a failed `have` question
    int     _queueFailures = 0;
    QString _refreshText;
    bool    _refreshBusy = false;
    /// Bumped when the key changes and when an aircraft arms: an answer
    /// carrying an older number belongs to requests that were abandoned.
    quint64 _gen = 0;
    QPointer<QNetworkReply> _inFlight;
};
