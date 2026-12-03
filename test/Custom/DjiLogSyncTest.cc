#include "DjiLogSyncTest.h"

#include "rotorlab/DjiLogSync.h"
#include "rotorlab/FlightWatcher.h"

#include "LinkManager.h"
#include "MockConfiguration.h"
#include "MockLink.h"
#include "MultiVehicleManager.h"
#include "Vehicle.h"
#include "rotorlab/RotorLabClient.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QMap>
#include <QtCore/QSet>
#include <QtCore/QStandardPaths>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtCore/QTimeZone>
#include <QtCore/QUrl>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <atomic>
#include <memory>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

using Pick = DjiLogSync::CrewPick;

/// Every context field the sync route reads, plus the two it reads
/// itself (`sha256`, `name`): the only names a query may carry.
const QSet<QString> kServerFields = {
    QStringLiteral("name"), QStringLiteral("sha256"),
    QStringLiteral("pilot_id"), QStringLiteral("job_id"), QStringLiteral("area_id"),
    QStringLiteral("flight_type"), QStringLiteral("site"), QStringLiteral("checklist_ref"),
    QStringLiteral("finished_at"),
};

/// The 403 RotorLab 3.27.0 sends for a key without log sync, verbatim.
const char kScopeRefusal[] =
    R"({"error": "This key cannot send flight records to be filed. Log sync takes the key )"
    R"(of a RotorLab Sync device or a ground station enrolled under Organization, )"
    R"(Integrations, Devices; a key made for a device before log sync existed is replaced )"
    R"(from the same page (New key).", "area": "logsync", "code": "scope", "final": true})";

const QByteArray kFiled =
    R"({"code": "filed", "final": true, "words": "Filed, with the log attached.", "flight": {"id": 41, "ref": "F-41"}, "missing": [], "note": ""})";

/// A pick made at the start of time: it applies to every file a test writes.
Pick crewPick(int pilot = 7, const QString &type = QStringLiteral("inspection"),
              const QString &site = QStringLiteral("North pier"), qint64 atMs = 1)
{
    Pick p;
    p.pilotId = pilot;
    p.flightType = type;
    p.site = site;
    p.atMs = atMs;
    return p;
}

bool writeFile(const QString &path, const QByteArray &bytes, bool append = false)
{
    QFile f(path);
    if (!f.open(append ? (QIODevice::WriteOnly | QIODevice::Append) : QIODevice::WriteOnly)) {
        return false;
    }
    return f.write(bytes) == bytes.size();
}

bool setMtime(const QString &path, const QDateTime &when)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadWrite)) {
        return false;
    }
    return f.setFileTime(when, QFileDevice::FileModificationTime);
}

qint64 mtimeOf(const QString &path)
{
    return QFileInfo(path).lastModified().toMSecsSinceEpoch();
}

/// A reply as HttpClient::_wire() hands it over: the JSON body parsed, its
/// `error` as the error text, Retry-After when sent.
HttpReply reply(int status, const QByteArray &json, int retryAfter = -1)
{
    HttpReply r;
    r.netOk = status > 0;
    r.status = status;
    r.raw = json;
    r.body = QJsonDocument::fromJson(json).object();
    r.retryAfter = retryAfter;
    if (r.body.contains(QStringLiteral("error"))) {
        r.error = r.body.value(QStringLiteral("error")).toString();
    }
    if (!r.netOk) {
        r.error = QStringLiteral("Connection refused");
    }
    return r;
}

QString shaOf(const QByteArray &bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

/// The query as the server reads it: name -> value, in order.
QList<QPair<QString, QString>> parseQuery(const QString &query)
{
    QList<QPair<QString, QString>> out;
    for (const QString &part : query.split(QLatin1Char('&'))) {
        const qsizetype eq = part.indexOf(QLatin1Char('='));
        // The server reads '+' as a space, so an encoded value never holds one.
        out << qMakePair(part.left(eq),
                         QUrl::fromPercentEncoding(part.mid(eq + 1).toLatin1()));
    }
    return out;
}

QByteArray headerValue(const QByteArray &raw, const QByteArray &name)
{
    const qsizetype end = raw.indexOf("\r\n\r\n");
    const QList<QByteArray> lines = raw.left(end < 0 ? raw.size() : end).split('\n');
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const qsizetype colon = line.indexOf(':');
        if (colon > 0 && line.left(colon).trimmed().compare(name, Qt::CaseInsensitive) == 0) {
            return line.mid(colon + 1).trimmed();
        }
    }
    return {};
}

/// A local plain-http RotorLab stand-in: answers POST /api/v1/logs/have and
/// POST /api/v1/logs with the server's JSON, and keeps every request.
class LogStub : public QObject
{
public:
    QTcpServer        server;
    QList<QByteArray> requests;
    QByteArray        haveReply;
    QByteArray        uploadReply;

    bool listen()
    {
        QObject::connect(&server, &QTcpServer::pendingConnectionAvailable, this, [this]() {
            while (server.hasPendingConnections()) {
                _watch(server.nextPendingConnection());
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }

    QString url() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }

private:
    void _watch(QTcpSocket *s)
    {
        auto buf = std::make_shared<QByteArray>();
        QObject::connect(s, &QTcpSocket::readyRead, this, [this, s, buf]() {
            *buf += s->readAll();
            const qsizetype he = buf->indexOf("\r\n\r\n");
            if (he < 0) {
                return;
            }
            const qsizetype need = he + 4 + headerValue(*buf, "content-length").toLongLong();
            if (buf->size() < need) {
                return;
            }
            const QByteArray req = buf->left(need);
            requests << req;
            buf->clear();
            const QByteArray body = req.startsWith("POST /api/v1/logs/have ") ? haveReply : uploadReply;
            s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                     + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
            s->flush();
            s->disconnectFromHost();
        });
    }
};

} // namespace

void DjiLogSyncTest::init()
{
    UnitTest::init();
    // Never this computer's own GC settings (on Windows they are in the
    // registry, shared with an installed GC) and never its own spool.
    DjiLogSync::useSettings(false);
    QStandardPaths::setTestModeEnabled(true);
    QDir(DjiLogSync::_dir()).removeRecursively();
}

void DjiLogSyncTest::cleanup()
{
    QDir(DjiLogSync::_dir()).removeRecursively();
    QStandardPaths::setTestModeEnabled(false);
    DjiLogSync::useSettings(true);
    UnitTest::cleanup();
}

// DJIFlightRecord_*.txt, case aside; nothing else.
void DjiLogSyncTest::_nameClassifier()
{
    QVERIFY(DjiLogSync::isFlightRecordName(QStringLiteral("DJIFlightRecord_2026-12-01_[14-05-00].txt")));
    QVERIFY(DjiLogSync::isFlightRecordName(QStringLiteral("djiflightrecord_2026-12-01_[14-05-00].TXT")));
    QVERIFY(DjiLogSync::isFlightRecordName(QStringLiteral("DJIFLIGHTRECORD_x.Txt")));
    QVERIFY(DjiLogSync::isFlightRecordName(QStringLiteral("DJIFlightRecord_.txt")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QStringLiteral("DJIFlightRecord_x.txt.part")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QStringLiteral("DJIFlightRecord_x.DAT")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QStringLiteral("DJIFlightRecord_x.csv")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QStringLiteral("FlightRecord_x.txt")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QStringLiteral("DJIFlightRecordx.txt")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QStringLiteral("x_DJIFlightRecord_1.txt")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QStringLiteral("DJIFlightRecord.txt")));
    QVERIFY(!DjiLogSync::isFlightRecordName(QString()));
}

// A file still growing is not picked up; one unchanged for 10 s is. One
// level of subfolders is read, two levels are not.
void DjiLogSyncTest::_stableFileOnly()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString top = tmp.path();
    QVERIFY(QDir(top).mkpath(QStringLiteral("2026-12/deeper")));
    const QString a = top + QStringLiteral("/DJIFlightRecord_2026-12-01_[10-00-00].txt");
    const QString b = top + QStringLiteral("/2026-12/djiflightrecord_b.TXT");
    const QString c = top + QStringLiteral("/2026-12/deeper/DJIFlightRecord_c.txt");
    QVERIFY(writeFile(a, "first part"));
    QVERIFY(writeFile(b, "a finished record"));
    QVERIFY(writeFile(c, "two levels down"));
    QVERIFY(writeFile(top + QStringLiteral("/notes.txt"), "not a record"));
    QVERIFY(writeFile(top + QStringLiteral("/DJIFlightRecord_empty.txt"), QByteArray()));

    DjiLogSync s(nullptr);
    s._syncIo = true;
    s._folders = { top };
    s._clockMs = 1000000;

    s._scan();
    QCOMPARE(s._items.size(), 0);           // nothing has settled yet

    QVERIFY(writeFile(a, " and more", /*append*/ true));    // still being copied
    s._clockMs += DjiLogSync::kStableMs + 1000;
    s._scan();
    QCOMPARE(s._items.size(), 1);           // b settled; a changed
    QCOMPARE(s._items.at(0).name, QStringLiteral("djiflightrecord_b.TXT"));
    QCOMPARE(s._items.at(0).sha256, shaOf("a finished record"));

    s._clockMs += 5000;
    s._scan();
    QCOMPARE(s._items.size(), 1);           // a: 5 s unchanged is not enough

    s._clockMs += 6000;
    s._scan();
    QCOMPARE(s._items.size(), 2);           // a: 11 s unchanged
    QCOMPARE(s._find(shaOf("first part and more"))->path, QFileInfo(a).absoluteFilePath());

    s._clockMs += 60000;
    s._scan();
    QCOMPARE(s._items.size(), 2);           // c (two levels down), notes, the empty file: never
    QVERIFY(s.folderModel().at(0).toMap().value(QStringLiteral("present")).toBool());
}

// M2: a file dated before 2000 (robocopy stamps a partial copy 1980-01-01) is
// still being copied, however long it stands still.
void DjiLogSyncTest::_oldDateIsStillSettling()
{
    QTemporaryDir tmp;
    const QString a = tmp.filePath(QStringLiteral("DJIFlightRecord_r.txt"));
    QVERIFY(writeFile(a, "copied by robocopy"));
    QVERIFY(setMtime(a, QDateTime(QDate(1980, 1, 1), QTime(0, 0), QTimeZone::UTC)));
    QVERIFY(mtimeOf(a) < DjiLogSync::kMinMtimeMs);

    DjiLogSync s(nullptr);
    s._syncIo = true;
    s._folders = { tmp.path() };
    s._clockMs = 1000000;
    for (int i = 0; i < 4; ++i) {
        s._scan();
        s._clockMs += DjiLogSync::kStableMs + 1000;
    }
    QCOMPARE(s._items.size(), 0);

    // The copy ends and sets the real date: it settles from there.
    QVERIFY(setMtime(a, QDateTime(QDate(2026, 12, 1), QTime(14, 5), QTimeZone::UTC)));
    s._scan();
    QCOMPARE(s._items.size(), 0);
    s._clockMs += DjiLogSync::kStableMs + 1000;
    s._scan();
    QCOMPARE(s._items.size(), 1);
}

// M2: on Windows a file a writer still holds open is never finished, even at
// its full size and with its size and date standing still.
void DjiLogSyncTest::_writerHeldFileIsStillSettling()
{
#ifndef Q_OS_WIN
    QSKIP("Windows only: elsewhere size and date are the only signal");
#else
    QTemporaryDir tmp;
    const QString a = tmp.filePath(QStringLiteral("DJIFlightRecord_w.txt"));
    QVERIFY(writeFile(a, QByteArray(4096, 'x')));       // pre-sized, as CopyFile does
    const std::wstring w = QDir::toNativeSeparators(a).toStdWString();
    HANDLE h = ::CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    QVERIFY(h != INVALID_HANDLE_VALUE);
    QVERIFY(DjiLogSync::writerHolds(a));

    DjiLogSync s(nullptr);
    s._syncIo = true;
    s._folders = { tmp.path() };
    s._clockMs = 1000000;
    // Looked at every 11 s while the writer holds it; the last look is now.
    for (int i = 0; i < 4; ++i) {
        s._clockMs += DjiLogSync::kStableMs + 1000;
        s._scan();
    }
    QCOMPARE(s._items.size(), 0);

    ::CloseHandle(h);
    QVERIFY(!DjiLogSync::writerHolds(a));
    s._scan();
    QCOMPARE(s._items.size(), 0);           // settles from the last look that found it held
    s._clockMs += DjiLogSync::kStableMs + 1000;
    s._scan();
    QCOMPARE(s._items.size(), 1);
#endif
}

// Streamed in chunks; equal to the known value and to a hash of the bytes;
// stops when told to.
void DjiLogSyncTest::_sha256Streaming()
{
    QTemporaryDir tmp;
    const QString smallFile = tmp.filePath(QStringLiteral("abc.txt"));
    QVERIFY(writeFile(smallFile, "abc"));
    QCOMPARE(DjiLogSync::sha256File(smallFile),
             QStringLiteral("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    // Past several read chunks, not a multiple of one.
    QByteArray big;
    big.reserve(3 * 1024 * 1024 + 17);
    for (int i = 0; i < 3 * 1024 * 1024 + 17; ++i) {
        big.append(char((i * 31 + 7) & 0xff));
    }
    const QString large = tmp.filePath(QStringLiteral("big.txt"));
    QVERIFY(writeFile(large, big));
    QCOMPARE(DjiLogSync::sha256File(large), shaOf(big));

    QString err;
    QVERIFY(DjiLogSync::sha256File(tmp.filePath(QStringLiteral("gone.txt")), &err).isEmpty());
    QVERIFY(!err.isEmpty());

    std::atomic_bool stop(true);
    err.clear();
    QVERIFY(DjiLogSync::sha256File(large, &err, &stop).isEmpty());
    QVERIFY(!err.isEmpty());
}

// The record is on disk before anything is sent, comes back after a
// restart, and the same bytes are never queued twice, nor again once Done.
void DjiLogSyncTest::_spoolSurvivesRestartAndDedupes()
{
    QTemporaryDir tmp;
    const QString a = tmp.filePath(QStringLiteral("DJIFlightRecord_a.txt"));
    QVERIFY(QDir(tmp.path()).mkpath(QStringLiteral("copy")));
    const QString copy = tmp.filePath(QStringLiteral("copy/DJIFlightRecord_a.txt"));
    QVERIFY(writeFile(a, "record bytes"));
    QVERIFY(writeFile(copy, "record bytes"));
    const QString sha = shaOf("record bytes");
    const QFileInfo fa(a);
    QString id;
    {
        DjiLogSync s(nullptr);
        s._useCrewPick = true;
        s._jobId = 12;
        s._jobAtMs = 1;
        s._crew = []() { return crewPick(); };
        id = s._spool(fa.absoluteFilePath(), fa.size(), mtimeOf(a), sha);
        QCOMPARE(id, sha);
        QVERIFY(QFile::exists(DjiLogSync::_dir() + QLatin1Char('/') + id + QStringLiteral(".json")));
        // Same bytes from another folder: not queued again.
        QVERIFY(s._spool(QFileInfo(copy).absoluteFilePath(), 12, mtimeOf(copy), sha).isEmpty());
        QCOMPARE(s._items.size(), 1);
        QCOMPARE(s.waitingCount(), 1);
    }
    {
        DjiLogSync s(nullptr);
        QCOMPARE(s._items.size(), 1);
        const DjiLogSync::Item *it = s._find(id);
        QVERIFY(it);
        QCOMPARE(it->state, DjiLogSync::State::Waiting);
        QCOMPARE(it->sha256, sha);
        QCOMPARE(it->size, qint64(12));
        QCOMPARE(it->context.value(QStringLiteral("pilot_id")).toString(), QStringLiteral("7"));
        QCOMPARE(it->context.value(QStringLiteral("job_id")).toString(), QStringLiteral("12"));
        QCOMPARE(it->context.value(QStringLiteral("site")).toString(), QStringLiteral("North pier"));

        // Sent while the app stopped: comes back as work to do.
        s._find(id)->state = DjiLogSync::State::Sending;
        s._save(*s._find(id));
    }
    {
        DjiLogSync s(nullptr);
        QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
        s._onUploadReply(id, s._gen, reply(200, kFiled));
        QCOMPARE(s._find(id)->state, DjiLogSync::State::Done);
    }
    {
        DjiLogSync s(nullptr);
        QCOMPARE(s._find(id)->state, DjiLogSync::State::Done);
        QCOMPARE(s._find(id)->flightRef, QStringLiteral("F-41"));
        // Both files, looked at again: neither is queued.
        s._syncIo = true;
        s._folders = { tmp.path() };
        s._clockMs = 5000000;
        s._scan();
        s._clockMs += DjiLogSync::kStableMs + 1000;
        s._scan();
        QCOMPARE(s._items.size(), 1);
        QCOMPARE(s.waitingCount(), 0);
    }
}

// (c) A record is replaced in one step: a write that stops before the rename,
// as a crash would, leaves the old record whole and nothing else.
void DjiLogSyncTest::_recordRewriteIsAtomic()
{
    QTemporaryDir tmp;
    const QString a = tmp.filePath(QStringLiteral("DJIFlightRecord_t.txt"));
    QVERIFY(writeFile(a, "torn"));
    DjiLogSync s(nullptr);
    const QString id = s._spool(a, 4, mtimeOf(a), shaOf("torn"));
    const QString record = DjiLogSync::_dir() + QLatin1Char('/') + id + QStringLiteral(".json");
    QFile before(record);
    QVERIFY(before.open(QIODevice::ReadOnly));
    const QByteArray old = before.readAll();
    before.close();

    s._find(id)->words = QStringLiteral("changed");
    s._failBeforeCommit = true;
    s._save(*s._find(id));
    QFile after(record);
    QVERIFY(after.open(QIODevice::ReadOnly));
    QCOMPARE(after.readAll(), old);
    after.close();
    QCOMPARE(QDir(DjiLogSync::_dir()).entryList(QDir::Files).size(), 1);   // no temporary left

    s._failBeforeCommit = false;
    s._save(*s._find(id));
    DjiLogSync s2(nullptr);
    QCOMPARE(s2._find(id)->words, QStringLiteral("changed"));
    QCOMPARE(QDir(DjiLogSync::_dir()).entryList(QDir::Files).size(), 1);
}

// Each answer of POST /api/v1/logs, as the server sends it, to its state.
void DjiLogSyncTest::_answersMapToStates()
{
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("DJIFlightRecord_x.txt"));
    QVERIFY(writeFile(path, "x"));
    DjiLogSync s(nullptr);
    s._clockMs = 2000000000000;
    const QString id = s._spool(path, 1, 1, shaOf("x"));
    QSignalSpy keySpy(&s, &DjiLogSync::keyRejected);

    const auto sendAgain = [&]() {
        DjiLogSync::Item *it = s._find(id);
        it->state = DjiLogSync::State::Sending;
        it->final = false;
        it->code.clear();
        it->missing.clear();
        it->flightRef.clear();
        s._stop = DjiLogSync::Stop::None;
        s._pausedUntil = 0;
    };

    // 200: Done, with the server's words, note, missing and flight.
    const QList<QPair<QByteArray, QString>> done = {
        { R"({"code": "filed", "final": true, "flight": {"id": 41, "ref": "F-2026-0041", "flown_at": "2026-12-01 14:05", "asset_id": 3, "pilot_id": 7, "job_id": null}, "log": {"id": 9, "analysis_state": "queued", "size": 1, "sha256": "x"}, "note": "", "missing": [], "checklist_run": null, "words": "Filed, with the log attached."})",
          QStringLiteral("filed") },
        { R"({"code": "matched", "final": true, "flight": {"id": 40, "ref": "F-2026-0040"}, "log": null, "note": "", "missing": [], "words": "Already on the record: the log was linked to the flight filed before it.", "resent": true})",
          QStringLiteral("matched") },
        { R"({"code": "staged", "final": true, "flight": null, "log": null, "note": "Waiting in File Flights: No pilot was picked on the controller.", "missing": ["No pilot was picked on the controller."], "batch": "IB-3", "words": "Waiting in File Flights for a person."})",
          QStringLiteral("staged") },
        { R"({"code": "log_not_kept", "final": true, "filed_as": "filed", "flight": {"id": 42, "ref": "F-2026-0042"}, "log": null, "note": "Covered UAS logs are not kept.", "missing": [], "words": "Filed. The log was not kept."})",
          QStringLiteral("log_not_kept") },
        { R"({"code": "storage_full", "final": true, "flight": {"id": 43, "ref": "F-2026-0043"}, "log": null, "note": "Filed. The log was not kept: the organization's log storage is full.", "missing": [], "words": "Filed. The log was not kept: the organization's log storage is full."})",
          QStringLiteral("storage_full") },
        { R"({"code": "unreadable", "final": true, "flight": null, "log": null, "note": "Not a flight log RotorLab reads, so nothing was filed.", "missing": [], "words": "Not a flight log RotorLab reads, so nothing was filed."})",
          QStringLiteral("unreadable") },
    };
    for (const auto &c : done) {
        sendAgain();
        s._onUploadReply(id, s._gen, reply(200, c.first));
        const DjiLogSync::Item *it = s._find(id);
        QCOMPARE(it->state, DjiLogSync::State::Done);
        QCOMPARE(it->code, c.second);
        QVERIFY(it->final);
        QVERIFY2(!it->words.isEmpty(), qPrintable(c.second));
    }
    // staged shows what is missing; the note is shown with the words; filed
    // shows the flight reference.
    sendAgain();
    s._onUploadReply(id, s._gen, reply(200, done.at(2).first));
    QCOMPARE(s._find(id)->missing, QStringList{ QStringLiteral("No pilot was picked on the controller.") });
    QVERIFY(s.model().at(0).toMap().value(QStringLiteral("missing")).toString().contains(QStringLiteral("No pilot")));
    sendAgain();
    s._onUploadReply(id, s._gen, reply(200, done.at(3).first));
    QVERIFY(s.model().at(0).toMap().value(QStringLiteral("stateText")).toString()
                .contains(QStringLiteral("Covered UAS logs are not kept.")));
    sendAgain();
    s._onUploadReply(id, s._gen, reply(200, done.at(0).first));
    QCOMPARE(s.model().at(0).toMap().value(QStringLiteral("flightRef")).toString(), QStringLiteral("F-2026-0041"));
    QCOMPARE(s.model().at(0).toMap().value(QStringLiteral("stateText")).toString(),
             QStringLiteral("Filed, with the log attached."));

    // 401 revoked, final: everything stops, and the connector hears of it.
    sendAgain();
    s._onUploadReply(id, s._gen, reply(401, R"({"error": "Invalid or missing API key", "code": "revoked", "final": true})"));
    QCOMPARE(s._stop, DjiLogSync::Stop::Key);
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
    QCOMPARE(keySpy.count(), 1);
    s._enabled = true;
    QVERIFY(!s.stopText().isEmpty());
    s.keyVerified();
    QCOMPARE(s._stop, DjiLogSync::Stop::None);

    // 403 scope, final: stops, and the server's sentence is shown as sent.
    sendAgain();
    s._onUploadReply(id, s._gen, reply(403, kScopeRefusal));
    QCOMPARE(s._stop, DjiLogSync::Stop::Refused);
    QCOMPARE(s.stopText(), QJsonDocument::fromJson(kScopeRefusal).object()
                               .value(QStringLiteral("error")).toString());
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);

    // 403 closed: final, stops.
    sendAgain();
    s._onUploadReply(id, s._gen, reply(403, R"({"error": "This organization's plan has ended.", "code": "closed", "final": true})"));
    QCOMPARE(s._stop, DjiLogSync::Stop::Refused);
    QCOMPARE(s.stopText(), QStringLiteral("This organization's plan has ended."));

    // 404 and 405: a RotorLab from before the route; stops.
    for (int status : { 404, 405 }) {
        sendAgain();
        s._onUploadReply(id, s._gen, reply(status, R"({"error": "Not found"})"));
        QCOMPARE(s._stop, DjiLogSync::Stop::OldServer);
        QVERIFY(s.stopText().contains(QStringLiteral("3.27.0")));
        QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
    }

    // 429 daily_cap: the whole queue waits until Retry-After.
    sendAgain();
    s._onUploadReply(id, s._gen, reply(429, R"({"error": "This device has sent 500 logs today, its daily limit. It sends the rest after 00:00 UTC.", "code": "daily_cap", "final": false, "retry_after": 3000})", 120));
    QCOMPARE(s._pausedUntil, s._now() + 120);
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
    QVERIFY(s.stopText().startsWith(QStringLiteral("Paused until")));
    sendAgain();
    s._onUploadReply(id, s._gen, reply(429, R"({"error": "x", "code": "daily_cap", "final": false, "retry_after": 3000})"));
    QCOMPARE(s._pausedUntil, s._now() + 3000);

    // 400 bad_request: needs attention with the server's sentence; not final.
    sendAgain();
    s._onUploadReply(id, s._gen, reply(400, R"({"error": "job_id must be a record number", "code": "bad_request", "final": false})"));
    QCOMPARE(s._find(id)->state, DjiLogSync::State::NeedsAttention);
    QCOMPARE(s._find(id)->reason, QStringLiteral("job_id must be a record number"));
    QVERIFY(!s._find(id)->final);
    s.retry(id);
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);

    // 5xx and no answer at all: back in line with backoff, never dropped,
    // up to every 15 minutes.
    int step = 0;
    for (int wait : { 30, 60, 300, 900, 900 }) {
        sendAgain();
        s._onUploadReply(id, s._gen, (step++ % 2) ? reply(0, QByteArray())
                                                  : reply(500, R"({"error": "Internal error"})"));
        QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
        QCOMPARE(s._find(id)->nextTry, s._now() + wait);
    }
    QCOMPARE(s._items.size(), 1);

    // 413 too_large from the route: final for this file; Try again leaves it.
    sendAgain();
    s._onUploadReply(id, s._gen, reply(413, R"({"error": "Log too large (max 512 MB).", "code": "too_large", "final": true})"));
    QCOMPARE(s._find(id)->state, DjiLogSync::State::NeedsAttention);
    QVERIFY(s._find(id)->final);
    s.retry(id);
    QCOMPARE(s._find(id)->state, DjiLogSync::State::NeedsAttention);
    QVERIFY(!s.model().at(0).toMap().value(QStringLiteral("canRetry")).toBool());
    QCOMPARE(s.waitingCount(), 0);
}

// (b) A 200 or a 413 is final only when it is the route's own answer, with
// `code` and `final`. A proxy's page, a cut-off body or an older server's
// generic refusal is tried again later.
void DjiLogSyncTest::_onlyRouteAnswersAreFinal()
{
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("DJIFlightRecord_p.txt"));
    QVERIFY(writeFile(path, "p"));
    DjiLogSync s(nullptr);
    s._clockMs = 2000000000000;
    const QString id = s._spool(path, 1, 1, shaOf("p"));

    const QList<QPair<int, QByteArray>> notFinal = {
        { 200, QByteArray() },                                          // cut off
        { 200, R"({"ok": true})" },                                     // not the route
        { 200, R"({"code": "filed"})" },                                // no `final`
        { 413, "<html><body>413 Request Entity Too Large</body></html>" },   // nginx
        { 413, R"({"error": "Request body too large"})" },              // an older /api/v1
    };
    for (const auto &c : notFinal) {
        DjiLogSync::Item *it = s._find(id);
        it->state = DjiLogSync::State::Sending;
        it->failures = 0;
        s._onUploadReply(id, s._gen, reply(c.first, c.second));
        it = s._find(id);
        QVERIFY2(it->state == DjiLogSync::State::Waiting, c.second.constData());
        QVERIFY2(!it->final, c.second.constData());
        QCOMPARE(it->nextTry, s._now() + 30);
    }

    s._find(id)->state = DjiLogSync::State::Sending;
    s._onUploadReply(id, s._gen, reply(413, R"({"error": "Log too large (max 512 MB).", "code": "too_large", "final": true})"));
    QCOMPARE(s._find(id)->state, DjiLogSync::State::NeedsAttention);
    QVERIFY(s._find(id)->final);
}

// 409 busy: the same file later, after 1, 5 and then 15 minutes.
void DjiLogSyncTest::_busyBacksOff()
{
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("DJIFlightRecord_b.txt"));
    QVERIFY(writeFile(path, "b"));
    DjiLogSync s(nullptr);
    s._clockMs = 2000000000000;
    const QString id = s._spool(path, 1, 1, shaOf("b"));
    const QByteArray busy = R"({"code": "busy", "final": false, "error": "This log is being filed now. Send it again in a minute."})";
    for (int wait : { 60, 300, 900, 900 }) {
        s._find(id)->state = DjiLogSync::State::Sending;
        s._onUploadReply(id, s._gen, reply(409, busy));
        QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
        QCOMPARE(s._find(id)->nextTry, s._now() + wait);
    }
}

// 400 short_body / hash_mismatch: re-hashed from disk and tried again, three
// tries at most, then needs attention (not final).
void DjiLogSyncTest::_shortBodyRehashesThreeTimes()
{
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("DJIFlightRecord_h.txt"));
    QVERIFY(writeFile(path, "one"));
    DjiLogSync s(nullptr);
    s._syncIo = true;
    const QString id = s._spool(path, 3, 1, shaOf("one"));

    // The file changed on disk: the new hash is what is sent next.
    QVERIFY(writeFile(path, "one, and two"));
    s._find(id)->state = DjiLogSync::State::Sending;
    s._onUploadReply(id, s._gen, reply(400, R"({"error": "The log that arrived does not match the SHA-256 sent with it. Send it again.", "code": "hash_mismatch", "final": false})"));
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
    QCOMPARE(s._find(id)->sha256, shaOf("one, and two"));
    QCOMPARE(s._find(id)->hashTries, 1);
    QVERIFY(!s._find(id)->haveAsked);
    QVERIFY(!s._find(id)->rehashing);

    const QByteArray shortBody = R"({"error": "The upload ended early: 3 of 12 bytes arrived. Send it again.", "code": "short_body", "final": false})";
    s._find(id)->state = DjiLogSync::State::Sending;
    s._onUploadReply(id, s._gen, reply(400, shortBody));
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);

    s._find(id)->state = DjiLogSync::State::Sending;
    s._onUploadReply(id, s._gen, reply(400, shortBody));
    QCOMPARE(s._find(id)->state, DjiLogSync::State::NeedsAttention);
    QVERIFY(!s._find(id)->final);
    QVERIFY(s._find(id)->reason.contains(QStringLiteral("ended early")));
}

// M1: the re-hash after a short body runs on a worker. The answer is handled
// at once, the item is held until the hash is back, and the GUI thread
// never reads the file.
void DjiLogSyncTest::_rehashRunsOffTheGuiThread()
{
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("DJIFlightRecord_slow.txt"));
    QVERIFY(writeFile(path, "slow card"));
    DjiLogSync s(nullptr);
    const QString id = s._spool(path, 9, mtimeOf(path), shaOf("slow card"));

    auto hashedOn = std::make_shared<std::atomic<QThread *>>(nullptr);
    s._hasher = [hashedOn](const QString &p, QString *e, const std::atomic_bool *c) {
        hashedOn->store(QThread::currentThread());
        QThread::msleep(400);                   // a slow card
        return DjiLogSync::sha256File(p, e, c);
    };

    s._find(id)->state = DjiLogSync::State::Sending;
    QElapsedTimer t;
    t.start();
    s._onUploadReply(id, s._gen, reply(400, R"({"error": "The upload ended early: 3 of 9 bytes arrived. Send it again.", "code": "short_body", "final": false})"));
    QVERIFY2(t.elapsed() < 300, qPrintable(QString::number(t.elapsed())));
    QVERIFY(s._find(id)->rehashing);
    QCOMPARE(s._haveAskList().size(), 0);       // held while it is read again
    QCOMPARE(s.model().at(0).toMap().value(QStringLiteral("stateText")).toString(),
             QStringLiteral("Waiting, reading the file again"));

    QTRY_VERIFY_WITH_TIMEOUT(!s._find(id)->rehashing, 10000);
    QVERIFY(hashedOn->load() != nullptr);
    QVERIFY(hashedOn->load() != QThread::currentThread());
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
}

// M1: the folder walk and the first hash run on a worker too.
void DjiLogSyncTest::_scanRunsOffTheGuiThread()
{
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("DJIFlightRecord_s.txt"));
    QVERIFY(writeFile(path, "share"));
    DjiLogSync s(nullptr);
    s._folders = { tmp.path() };
    s._clockMs = 1000000;
    auto hashedOn = std::make_shared<std::atomic<QThread *>>(nullptr);
    s._hasher = [hashedOn](const QString &p, QString *e, const std::atomic_bool *c) {
        hashedOn->store(QThread::currentThread());
        return DjiLogSync::sha256File(p, e, c);
    };

    s._scan();
    QVERIFY(s._scanBusy);                       // nothing walked on this thread
    QVERIFY(s._candidates.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(!s._scanBusy, 10000);
    QCOMPARE(s._candidates.size(), 1);

    s._clockMs += DjiLogSync::kStableMs + 1000;
    s._scan();
    QTRY_COMPARE_WITH_TIMEOUT(s._items.size(), 1, 10000);
    QVERIFY(hashedOn->load() != nullptr);
    QVERIFY(hashedOn->load() != QThread::currentThread());
}

// M1: while any aircraft is armed nothing is walked, hashed or sent; an
// upload under way is dropped and its answer ignored. All of it resumes at
// the disarm.
void DjiLogSyncTest::_nothingWhileArmed()
{
    QTemporaryDir tmp;
    const QString a = tmp.filePath(QStringLiteral("DJIFlightRecord_a.txt"));
    const QString b = tmp.filePath(QStringLiteral("DJIFlightRecord_b.txt"));
    QVERIFY(writeFile(a, "spooled before the arm"));
    QVERIFY(writeFile(b, "found during the flight"));
    RotorLabClient client;
    client.setBaseUrl(QStringLiteral("http://127.0.0.1:9"));
    DjiLogSync s(&client);
    s._syncIo = true;
    s._enabled = true;
    s._folders = { tmp.path() };
    s._clockMs = 1000000;
    const QString id = s._spool(a, 22, mtimeOf(a), shaOf("spooled before the arm"));

    s._find(id)->state = DjiLogSync::State::Sending;      // an upload under way
    const quint64 before = s._gen;
    s.setFlying(true);
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
    QVERIFY(s._gen != before);
    s._onUploadReply(id, before, reply(200, kFiled));   // its late answer
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
    QVERIFY(s.stopText().contains(QStringLiteral("armed")));

    s._ready = true;
    s._drain();
    QVERIFY(!s._sending);                       // no `have`, no upload

    s._scan();
    s._clockMs += DjiLogSync::kStableMs + 1000;
    s._scan();
    QVERIFY(s._candidates.isEmpty());           // no walk
    QCOMPARE(s._items.size(), 1);

    s._candidates[QFileInfo(b).absoluteFilePath()] = { 23, mtimeOf(b), 0 };
    s._hashQueue << QFileInfo(b).absoluteFilePath();
    s._hashNext();
    QVERIFY(!s._hashing);                       // no hash
    QCOMPARE(s._items.size(), 1);
    s._hashQueue.clear();
    s._candidates.clear();

    // Disarmed: the folders are walked again (and nothing is sent until the
    // connector is ready).
    s._ready = false;
    s.setFlying(false);
    QVERIFY(s.stopText().isEmpty());
    QCOMPARE(s._candidates.size(), 1);
    s._clockMs += DjiLogSync::kStableMs + 1000;
    s._scan();
    QCOMPARE(s._items.size(), 2);
}

// QGC removes a vehicle when its last link closes, which happens in flight.
// A vehicle removed while armed is "lost while armed" and still counts as
// armed: DJI log sync (and every other anyArmed() consumer) keeps waiting.
void DjiLogSyncTest::_vehicleLostWhileArmedResumes()
{
    QFile::remove(FlightWatcher::pendingPath());
    FlightWatcher w;
    DjiLogSync s(nullptr);
    s._enabled = true;
    connect(&w, &FlightWatcher::armedChanged, &s, &DjiLogSync::setFlying);
    w._setArmed(7, true, QGeoCoordinate());     // as the arming edge records it
    QVERIFY(s._flying);
    QSignalSpy armed(&w, &FlightWatcher::armedChanged);
    QSignalSpy lost(&w, &FlightWatcher::lostChanged);

    w._vehicleGone(7);
    QVERIFY(w.anyArmed());                  // still flying, as far as GC knows
    QVERIFY(s._flying);
    QCOMPARE(armed.count(), 0);
    QCOMPARE(lost.count(), 1);
    QCOMPARE(w.lostWhileArmed(), QList<int>{ 7 });

    // Gone again, or a vehicle never seen: no change.
    w._vehicleGone(7);
    w._vehicleGone(42);
    QCOMPARE(lost.count(), 1);
    QVERIFY(w.anyArmed());
    QFile::remove(FlightWatcher::pendingPath());
}

// The same vehicle back, once its first heartbeat is read. Still armed
// carries on the same sortie. Disarmed ends it with the landing not seen:
// no landing time, never filed as complete, and the next arm is a new
// sortie.
void DjiLogSyncTest::_lostVehicleBackTakesItsRealState()
{
    QFile::remove(FlightWatcher::pendingPath());
    FlightWatcher w;
    QList<FlightWatcher::Flight> unseen;
    QList<FlightWatcher::Flight> complete;
    connect(&w, &FlightWatcher::landingUnseen, this, [&unseen](const FlightWatcher::Flight &f) { unseen << f; });
    connect(&w, &FlightWatcher::flightComplete, this, [&complete](const FlightWatcher::Flight &f) { complete << f; });
    w._setArmed(7, true, QGeoCoordinate());     // as the arming edge records it
    const QDateTime takeoff = w._live.value(7).takeoffAt;
    w._vehicleGone(7);
    w._vehicleBack(7, /*armedNow*/ true);
    QVERIFY(w.anyArmed());
    QVERIFY(w.lostWhileArmed().isEmpty());
    QCOMPARE(w._live.value(7).takeoffAt, takeoff);      // the same sortie
    QVERIFY(!w._live.value(7).landingAt.isValid());

    w._vehicleGone(7);
    w._vehicleBack(7, /*armedNow*/ false);
    QVERIFY(!w.anyArmed());
    QVERIFY(w.lostWhileArmed().isEmpty());
    QVERIFY(!w._live.contains(7));                      // the next arm is a new sortie
    QCOMPARE(unseen.size(), 1);
    QVERIFY(unseen.at(0).landingUnknown);
    QVERIFY(!unseen.at(0).landingAt.isValid());         // never the reconnect time
    QCOMPARE(unseen.at(0).takeoffAt, takeoff);
    QVERIFY(unseen.at(0).lastSeenAt.isValid());
    w._settle();
    QVERIFY(complete.isEmpty());                        // nothing filed with a made-up end
    QVERIFY(FlightWatcher::loadPending(FlightWatcher::pendingPath()).isEmpty());
    QFile::remove(FlightWatcher::pendingPath());
}

// The operator confirms it landed: it stops counting, and its sortie ends
// with the landing not seen, for a person to complete.
void DjiLogSyncTest::_lostVehicleConfirmedLanded()
{
    QFile::remove(FlightWatcher::pendingPath());
    FlightWatcher w;
    DjiLogSync s(nullptr);
    s._enabled = true;
    connect(&w, &FlightWatcher::armedChanged, &s, &DjiLogSync::setFlying);
    QList<FlightWatcher::Flight> unseen;
    QList<FlightWatcher::Flight> complete;
    connect(&w, &FlightWatcher::landingUnseen, this, [&unseen](const FlightWatcher::Flight &f) { unseen << f; });
    connect(&w, &FlightWatcher::flightComplete, this, [&complete](const FlightWatcher::Flight &f) { complete << f; });
    w._setArmed(7, true, QGeoCoordinate());     // as the arming edge records it
    w._vehicleGone(7);
    QVERIFY(s._flying);

    w.confirmLanded(8);                     // not lost: nothing
    QVERIFY(w.anyArmed());
    w.confirmLanded(7);
    QVERIFY(!w.anyArmed());
    QVERIFY(!s._flying);
    QVERIFY(w.lostWhileArmed().isEmpty());
    QCOMPARE(unseen.size(), 1);
    QVERIFY(unseen.at(0).landingUnknown);
    QVERIFY(!unseen.at(0).landingAt.isValid());
    QVERIFY(!w._settleTimer.isActive());
    w._settle();
    QVERIFY(complete.isEmpty());
    QFile::remove(FlightWatcher::pendingPath());
}

// Two hours after the loss it stops counting, with a line in the log, and
// the sortie ends with the landing not seen.
void DjiLogSyncTest::_lostVehicleReleasedAfterTwoHours()
{
    QFile::remove(FlightWatcher::pendingPath());
    FlightWatcher w;
    QSignalSpy logged(&w, &FlightWatcher::logMessage);
    QList<FlightWatcher::Flight> unseen;
    connect(&w, &FlightWatcher::landingUnseen, this, [&unseen](const FlightWatcher::Flight &f) { unseen << f; });
    w._clockMs = 1000000;
    w._setArmed(7, true, QGeoCoordinate());     // as the arming edge records it
    w._vehicleGone(7);
    QVERIFY(w._lostTimer.isActive());

    w._clockMs += FlightWatcher::kLostHoldMs - 1;
    w._checkLost();
    QVERIFY(w.anyArmed());
    QVERIFY(unseen.isEmpty());

    w._clockMs += 1;
    w._checkLost();
    QVERIFY(!w.anyArmed());
    QVERIFY(w.lostWhileArmed().isEmpty());
    QVERIFY(!w._lostTimer.isActive());
    QCOMPARE(unseen.size(), 1);
    QVERIFY(unseen.at(0).landingUnknown);
    QVERIFY(!unseen.at(0).landingAt.isValid());
    QVERIFY(logged.last().at(0).toString().contains(QStringLiteral("two hours")));
    QFile::remove(FlightWatcher::pendingPath());
}

// R4-1, with a real Vehicle from MockLink. QGC adds a vehicle before it reads
// the heartbeat that made it, so at vehicleAdded armed() is always false. An
// aircraft lost while armed stays lost while armed until that first
// heartbeat; then its real state applies. MockLink comes back disarmed, so
// the sortie ends with the landing not seen and nothing is filed.
void DjiLogSyncTest::_reconnectWaitsForFirstHeartbeat()
{
    QFile::remove(FlightWatcher::pendingPath());
    MultiVehicleManager *const mvm = MultiVehicleManager::instance();
    QVERIFY(mvm);
    QTRY_COMPARE_WITH_TIMEOUT(mvm->vehicles()->count(), 0, 5000);

    FlightWatcher w;
    QList<FlightWatcher::Flight> unseen;
    QList<FlightWatcher::Flight> complete;
    connect(&w, &FlightWatcher::landingUnseen, this, [&unseen](const FlightWatcher::Flight &f) { unseen << f; });
    connect(&w, &FlightWatcher::flightComplete, this, [&complete](const FlightWatcher::Flight &f) { complete << f; });
    QSignalSpy armedEdges(&w, &FlightWatcher::armedChanged);

    const auto startMock = [](SharedLinkInterfacePtr &link) {
        MockConfiguration *const c = new MockConfiguration(QStringLiteral("G115 lost while armed"));
        SharedLinkConfigurationPtr cfg(c);
        c->setDynamic(true);
        c->setIncrementVehicleId(false);        // the same aircraft both times
        if (LinkManager::instance()->createConnectedLink(cfg) && cfg->link()) {
            link = LinkManager::instance()->sharedLinkInterfacePointerForLink(cfg->link());
        }
    };

    SharedLinkInterfacePtr link;
    startMock(link);
    QVERIFY(link);
    QTRY_VERIFY_WITH_TIMEOUT(mvm->activeVehicle() != nullptr, 10000);
    Vehicle *const v = mvm->activeVehicle();
    const int sysid = v->id();
    v->setArmed(true, false);
    QTRY_VERIFY_WITH_TIMEOUT(w.anyArmed(), 10000);
    const QDateTime takeoff = w._live.value(sysid).takeoffAt;

    // The link closes in flight: QGC removes the vehicle.
    link->disconnect();
    link.reset();
    QTRY_COMPARE_WITH_TIMEOUT(mvm->vehicles()->count(), 0, 10000);
    QVERIFY(w.anyArmed());
    QCOMPARE(w.lostWhileArmed(), QList<int>{ sysid });

    // It reappears. At vehicleAdded nothing is known yet: still lost while
    // armed, and no disarm edge.
    bool added = false, lostAtAdd = false, armedAtAdd = false;
    const int edgesBefore = int(armedEdges.count());
    const QMetaObject::Connection watchAdd =
        connect(mvm, &MultiVehicleManager::vehicleAdded, this, [&](Vehicle *) {
            added = true;
            lostAtAdd = w.lostWhileArmed().contains(sysid);
            armedAtAdd = w.anyArmed();
        });
    SharedLinkInterfacePtr link2;
    startMock(link2);
    QVERIFY(link2);
    QTRY_VERIFY_WITH_TIMEOUT(added, 10000);
    disconnect(watchAdd);
    QVERIFY(lostAtAdd);
    QVERIFY(armedAtAdd);

    // Its first heartbeat says disarmed: the sortie ends, landing not seen.
    QTRY_VERIFY_WITH_TIMEOUT(!w.anyArmed(), 10000);
    QCOMPARE(int(armedEdges.count()), edgesBefore + 1);     // one edge, the real one
    QVERIFY(w.lostWhileArmed().isEmpty());
    QCOMPARE(unseen.size(), 1);
    QVERIFY(unseen.at(0).landingUnknown);
    QVERIFY(!unseen.at(0).landingAt.isValid());
    QCOMPARE(unseen.at(0).takeoffAt, takeoff);
    w._settle();
    QVERIFY(complete.isEmpty());
    QVERIFY(FlightWatcher::loadPending(FlightWatcher::pendingPath()).isEmpty());

    link2->disconnect();
    link2.reset();
    QTRY_COMPARE_WITH_TIMEOUT(mvm->vehicles()->count(), 0, 10000);
    QFile::remove(FlightWatcher::pendingPath());
}

// Only the autopilot's own HEARTBEAT decides a returning vehicle. A camera,
// gimbal or companion computer heartbeat on the same system, or one from
// another system, leaves it lost while armed; the sortie carries on.
void DjiLogSyncTest::_onlyTheAutopilotHeartbeatDecides()
{
    QFile::remove(FlightWatcher::pendingPath());
    FlightWatcher w;
    QList<FlightWatcher::Flight> unseen;
    connect(&w, &FlightWatcher::landingUnseen, this, [&unseen](const FlightWatcher::Flight &f) { unseen << f; });
    const int autopilot = MAV_COMP_ID_AUTOPILOT1;
    w._setArmed(7, true, QGeoCoordinate());     // as the arming edge records it
    w._vehicleGone(7);

    for (int compid : { int(MAV_COMP_ID_CAMERA), int(MAV_COMP_ID_GIMBAL),
                        int(MAV_COMP_ID_ONBOARD_COMPUTER) }) {
        QVERIFY(!w._heartbeatBack(7, 7, compid, autopilot, /*armedNow*/ false));
    }
    QVERIFY(!w._heartbeatBack(7, 9, autopilot, autopilot, false));     // another system
    QVERIFY(w.anyArmed());
    QCOMPARE(w.lostWhileArmed(), QList<int>{ 7 });
    QVERIFY(unseen.isEmpty());

    // The autopilot's own heartbeat, disarmed: now it ends, landing not seen.
    QVERIFY(w._heartbeatBack(7, 7, autopilot, autopilot, false));
    QVERIFY(!w.anyArmed());
    QCOMPARE(unseen.size(), 1);
    QVERIFY(!unseen.at(0).landingAt.isValid());
    QFile::remove(FlightWatcher::pendingPath());
}

// One vehicle lost and the other disarmed: still armed until the lost one
// is resolved.
void DjiLogSyncTest::_lostAndDisarmedStillArmed()
{
    QFile::remove(FlightWatcher::pendingPath());
    FlightWatcher w;
    DjiLogSync s(nullptr);
    s._enabled = true;
    connect(&w, &FlightWatcher::armedChanged, &s, &DjiLogSync::setFlying);
    w._setArmed(7, true, QGeoCoordinate());     // as the arming edge records it
    w._setArmed(8, true, QGeoCoordinate());
    w._vehicleGone(7);
    w._setArmed(8, false, QGeoCoordinate());
    QVERIFY(w.anyArmed());
    QVERIFY(s._flying);

    w.confirmLanded(7);
    QVERIFY(!w.anyArmed());
    QVERIFY(!s._flying);
    QFile::remove(FlightWatcher::pendingPath());
}

// (a) An answer to a request made on the old key, arriving after the key
// changed, never marks the new key refused.
void DjiLogSyncTest::_oldKeyAnswersAreIgnored()
{
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("DJIFlightRecord_k.txt"));
    QVERIFY(writeFile(path, "k"));
    DjiLogSync s(nullptr);
    const QString id = s._spool(path, 1, 1, shaOf("k"));
    QSignalSpy keySpy(&s, &DjiLogSync::keyRejected);
    const QByteArray revoked = R"({"error": "Invalid or missing API key", "code": "revoked", "final": true})";

    s._find(id)->state = DjiLogSync::State::Sending;
    s._sending = true;
    const quint64 oldKey = s._gen;
    s.keyChanged();
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);
    QVERIFY(!s._sending);

    s._onUploadReply(id, oldKey, reply(401, revoked));
    s._onHaveReply({ shaOf("k") }, oldKey, reply(401, revoked));
    QCOMPARE(s._stop, DjiLogSync::Stop::None);
    QCOMPARE(keySpy.count(), 0);
    QCOMPARE(s._find(id)->state, DjiLogSync::State::Waiting);

    // The same answer on the current key still counts.
    s._find(id)->state = DjiLogSync::State::Sending;
    s._onUploadReply(id, s._gen, reply(401, revoked));
    QCOMPARE(s._stop, DjiLogSync::Stop::Key);
    QCOMPARE(keySpy.count(), 1);
}

// (d) A spooled file that leaves its folder is "File no longer in the
// folder": neither waiting nor needing attention, kept across a restart, and
// sent again by itself when it is back, where it was or somewhere else.
void DjiLogSyncTest::_missingFileWaitsForItsFolder()
{
    QTemporaryDir tmp;
    QVERIFY(QDir(tmp.path()).mkpath(QStringLiteral("card")));
    const QString a = tmp.filePath(QStringLiteral("card/DJIFlightRecord_a.txt"));
    const QString b = tmp.filePath(QStringLiteral("card/DJIFlightRecord_b.txt"));
    QVERIFY(writeFile(a, "first log"));
    QVERIFY(writeFile(b, "second log"));
    RotorLabClient client;
    client.setBaseUrl(QStringLiteral("http://127.0.0.1:9"));
    QString idA, idB;
    {
        DjiLogSync s(&client);
        idA = s._spool(QFileInfo(a).absoluteFilePath(), 9, mtimeOf(a), shaOf("first log"));
        idB = s._spool(QFileInfo(b).absoluteFilePath(), 10, mtimeOf(b), shaOf("second log"));
        QVERIFY(QFile::remove(a));
        QVERIFY(QFile::remove(b));
        s._upload(*s._find(idA));       // the open fails before anything is sent
        s._upload(*s._find(idB));
        QCOMPARE(s._find(idA)->state, DjiLogSync::State::Missing);
        QCOMPARE(s._find(idB)->state, DjiLogSync::State::Missing);
        QCOMPARE(s.waitingCount(), 0);
        QCOMPARE(s.attentionCount(), 0);
        const QVariantMap row = s.model().at(0).toMap();
        QCOMPARE(row.value(QStringLiteral("state")).toString(), QStringLiteral("missing"));
        QCOMPARE(row.value(QStringLiteral("stateText")).toString(), QStringLiteral("File no longer in the folder"));
        QVERIFY(!row.value(QStringLiteral("canRetry")).toBool());
    }
    DjiLogSync s(&client);
    s._syncIo = true;
    s._folders = { tmp.path() };
    s._clockMs = 1000000;
    QCOMPARE(s._find(idA)->state, DjiLogSync::State::Missing);

    // a is back where it was.
    QVERIFY(writeFile(a, "first log"));
    s._scan();
    QCOMPARE(s._find(idA)->state, DjiLogSync::State::Waiting);

    // b is back under another folder (the card came back as another drive).
    QVERIFY(QDir(tmp.path()).mkpath(QStringLiteral("other")));
    const QString b2 = tmp.filePath(QStringLiteral("other/DJIFlightRecord_b.txt"));
    QVERIFY(writeFile(b2, "second log"));
    s._scan();
    s._clockMs += DjiLogSync::kStableMs + 1000;
    s._scan();
    QCOMPARE(s._find(idB)->state, DjiLogSync::State::Waiting);
    QCOMPARE(s._find(idB)->path, QFileInfo(b2).absoluteFilePath());
    QCOMPARE(s._items.size(), 2);
}

// At most 1000 hashes a `have` question; an answer marks what is held Done.
void DjiLogSyncTest::_haveBatching()
{
    QStringList hashes;
    for (int i = 0; i < 2500; ++i) {
        hashes << shaOf(QByteArray::number(i));
    }
    const QList<QStringList> batches = DjiLogSync::haveBatches(hashes);
    QCOMPARE(batches.size(), 3);
    QCOMPARE(batches.at(0).size(), 1000);
    QCOMPARE(batches.at(1).size(), 1000);
    QCOMPARE(batches.at(2).size(), 500);
    QCOMPARE(batches.at(2).last(), hashes.last());
    QCOMPARE(DjiLogSync::haveBatches(hashes.mid(0, 1000)).size(), 1);
    QVERIFY(DjiLogSync::haveBatches({}).isEmpty());

    DjiLogSync s(nullptr);
    for (int i = 0; i < 1500; ++i) {       // in memory only: no 1500 files
        DjiLogSync::Item it;
        it.id = it.sha256 = hashes.at(i);
        it.created = i;
        s._items << it;
    }
    QCOMPARE(s._haveAskList().size(), DjiLogSync::kHaveMax);
    s._items.clear();

    QTemporaryDir tmp;
    QStringList ids;
    for (const char *b : { "h0", "h1", "h2" }) {
        const QString p = tmp.filePath(QStringLiteral("DJIFlightRecord_%1.txt").arg(QLatin1String(b)));
        QVERIFY(writeFile(p, b));
        ids << s._spool(p, 2, 1, shaOf(b));
    }
    const QStringList asked = s._haveAskList();
    QCOMPARE(asked, ids);
    s._onHaveReply(asked, s._gen, reply(200, QStringLiteral(R"({"have": ["%1"]})").arg(ids.at(1)).toUtf8()));
    QCOMPARE(s._find(ids.at(1))->state, DjiLogSync::State::Done);
    QCOMPARE(s._find(ids.at(1))->words, QStringLiteral("Already on RotorLab."));
    QCOMPARE(s._find(ids.at(0))->state, DjiLogSync::State::Waiting);
    QVERIFY(s._find(ids.at(0))->haveAsked);
    QVERIFY(s._haveAskList().isEmpty());
}

// The query carries exactly the names the sync route reads, each
// value percent-encoded so '+', '&' and spaces arrive as themselves.
void DjiLogSyncTest::_queryNamesAndEncoding()
{
    const QJsonObject ctx = DjiLogSync::makeContext(
        true, crewPick(7, QStringLiteral("Public safety"), QStringLiteral("Pier 4 & 5 + east\n‎")),
        12, 1, 3, 1, 1000);
    const qint64 finished = QDateTime(QDate(2026, 12, 1), QTime(14, 5, 0), QTimeZone::UTC)
                                .toMSecsSinceEpoch();
    const QString sha = shaOf("q").toUpper();
    const QString q = DjiLogSync::uploadQuery(QStringLiteral("DJIFlightRecord_2026-12-01_[14-05-00].txt"),
                                              sha, ctx, finished);
    QVERIFY(!q.contains(QLatin1Char(' ')));
    QVERIFY(!q.contains(QLatin1Char('+')));
    QVERIFY(q.contains(QStringLiteral("%2B")));
    QVERIFY(q.contains(QStringLiteral("%26")));

    const QList<QPair<QString, QString>> got = parseQuery(q);
    QStringList names;
    QMap<QString, QString> v;
    for (const auto &kv : got) {
        names << kv.first;
        v[kv.first] = kv.second;
        QVERIFY2(kServerFields.contains(kv.first), qPrintable(kv.first));
    }
    QCOMPARE(names, (QStringList{ QStringLiteral("name"), QStringLiteral("sha256"),
                                  QStringLiteral("pilot_id"), QStringLiteral("flight_type"),
                                  QStringLiteral("site"), QStringLiteral("job_id"),
                                  QStringLiteral("area_id"), QStringLiteral("finished_at") }));
    QCOMPARE(v.value(QStringLiteral("name")), QStringLiteral("DJIFlightRecord_2026-12-01_[14-05-00].txt"));
    QCOMPARE(v.value(QStringLiteral("sha256")), sha.toLower());
    QCOMPARE(v.value(QStringLiteral("pilot_id")), QStringLiteral("7"));
    QCOMPARE(v.value(QStringLiteral("flight_type")), QStringLiteral("public_safety"));
    QCOMPARE(v.value(QStringLiteral("site")), QStringLiteral("Pier 4 & 5 + east"));
    QCOMPARE(v.value(QStringLiteral("job_id")), QStringLiteral("12"));
    QCOMPARE(v.value(QStringLiteral("area_id")), QStringLiteral("3"));
    QCOMPARE(v.value(QStringLiteral("finished_at")), QStringLiteral("2026-12-01T14:05:00Z"));

    // Left out: no pilot, "other" (the route refuses it without its text),
    // an unknown purpose, and everything from the crew when it is not used.
    QJsonObject c2 = DjiLogSync::makeContext(true, crewPick(-1, QStringLiteral("other"), QString()),
                                             -1, 0, -1, 0, 1000);
    QVERIFY(c2.isEmpty());
    c2 = DjiLogSync::makeContext(true, crewPick(3, QStringLiteral("banner tow"), QStringLiteral("  ")),
                                 -1, 0, -1, 0, 1000);
    QCOMPARE(c2.keys(), QStringList{ QStringLiteral("pilot_id") });
    c2 = DjiLogSync::makeContext(true, crewPick(3, QStringLiteral("mapping"), QString()), -1, 0, -1, 0, 1000);
    QCOMPARE(c2.value(QStringLiteral("flight_type")).toString(), QStringLiteral("survey"));
    c2 = DjiLogSync::makeContext(false, crewPick(3, QStringLiteral("survey"), QStringLiteral("Pier")),
                                 5, 1, -1, 0, 1000);
    QCOMPARE(c2.keys(), QStringList{ QStringLiteral("job_id") });
    QCOMPARE(parseQuery(DjiLogSync::uploadQuery(QStringLiteral("n.txt"), shaOf("q"), {}, 0)).size(), 2);

    // A site longer than the route takes is cut to 120 characters, not refused.
    const QString longSite(300, QLatin1Char('s'));
    QCOMPARE(DjiLogSync::makeContext(true, crewPick(-1, QString(), longSite), -1, 0, -1, 0, 1000)
                 .value(QStringLiteral("site")).toString().size(), DjiLogSync::kSiteMax);
}

// M3: the crew pick goes only with a log written at or after it was made,
// and the page's job and area only with a log written after each was
// picked. An older log goes without them.
void DjiLogSyncTest::_crewPickOnlyForLaterLogs()
{
    const Pick pick = crewPick(7, QStringLiteral("survey"), QStringLiteral("Pier"), 1000000);
    const qint64 jobAt = 2000000, areaAt = 500000;

    QJsonObject c = DjiLogSync::makeContext(true, pick, 12, jobAt, 3, areaAt, 999999);
    QCOMPARE(c.keys(), QStringList{ QStringLiteral("area_id") });          // written before the pick
    c = DjiLogSync::makeContext(true, pick, 12, jobAt, 3, areaAt, 1000000);
    QCOMPARE(c.keys(), (QStringList{ QStringLiteral("area_id"), QStringLiteral("flight_type"),
                                     QStringLiteral("pilot_id"), QStringLiteral("site") }));
    c = DjiLogSync::makeContext(true, pick, 12, jobAt, 3, areaAt, 2000000);
    QVERIFY(c.contains(QStringLiteral("job_id")));
    // No pick this session, and a job or area with no time: nothing.
    c = DjiLogSync::makeContext(true, crewPick(7, QStringLiteral("survey"), QStringLiteral("Pier"), 0),
                                12, 0, 3, 0, 5000000);
    QVERIFY(c.isEmpty());

    // Through the spool: a backlog file from last month and one from after
    // the pick. Only the second names the pilot.
    QTemporaryDir tmp;
    const QString old = tmp.filePath(QStringLiteral("DJIFlightRecord_old.txt"));
    const QString fresh = tmp.filePath(QStringLiteral("DJIFlightRecord_new.txt"));
    QVERIFY(writeFile(old, "last month"));
    QVERIFY(writeFile(fresh, "this afternoon"));
    const QDateTime pickedAt(QDate(2026, 12, 1), QTime(12, 0), QTimeZone::UTC);
    QVERIFY(setMtime(old, pickedAt.addDays(-30)));
    QVERIFY(setMtime(fresh, pickedAt.addSecs(3 * 3600)));

    DjiLogSync s(nullptr);
    s._useCrewPick = true;
    s._crew = [pickedAt]() {
        return crewPick(7, QStringLiteral("survey"), QStringLiteral("Pier"), pickedAt.toMSecsSinceEpoch());
    };
    const QString idOld = s._spool(old, 10, mtimeOf(old), shaOf("last month"));
    const QString idNew = s._spool(fresh, 14, mtimeOf(fresh), shaOf("this afternoon"));
    QVERIFY(s._find(idOld)->context.isEmpty());
    QCOMPARE(s._find(idNew)->context.value(QStringLiteral("pilot_id")).toString(), QStringLiteral("7"));
    QVERIFY(!DjiLogSync::uploadQuery(s._find(idOld)->name, idOld, s._find(idOld)->context, mtimeOf(old))
                 .contains(QStringLiteral("pilot_id")));
}

// The crew pick is frozen with each log when it is spooled.
void DjiLogSyncTest::_contextFrozenPerLog()
{
    QTemporaryDir tmp;
    const QString a = tmp.filePath(QStringLiteral("DJIFlightRecord_a.txt"));
    const QString b = tmp.filePath(QStringLiteral("DJIFlightRecord_b.txt"));
    QVERIFY(writeFile(a, "aa"));
    QVERIFY(writeFile(b, "bb"));
    int pilot = 7;
    QString site = QStringLiteral("North pier");
    QString idA, idB;
    {
        DjiLogSync s(nullptr);
        s._useCrewPick = true;
        s._crew = [&pilot, &site]() { return crewPick(pilot, QStringLiteral("survey"), site); };
        idA = s._spool(a, 2, mtimeOf(a), shaOf("aa"));
        pilot = 9;
        site = QStringLiteral("South gate");
        idB = s._spool(b, 2, mtimeOf(b), shaOf("bb"));
        QCOMPARE(s._find(idA)->context.value(QStringLiteral("pilot_id")).toString(), QStringLiteral("7"));
        QCOMPARE(s._find(idA)->context.value(QStringLiteral("site")).toString(), QStringLiteral("North pier"));
        QCOMPARE(s._find(idB)->context.value(QStringLiteral("pilot_id")).toString(), QStringLiteral("9"));
    }
    DjiLogSync s(nullptr);
    pilot = 11;
    s._crew = [&pilot]() { return crewPick(pilot); };
    const DjiLogSync::Item *it = s._find(idA);
    QCOMPARE(it->context.value(QStringLiteral("pilot_id")).toString(), QStringLiteral("7"));
    const QString q = DjiLogSync::uploadQuery(it->name, it->sha256, it->context, it->mtimeMs);
    QVERIFY(q.contains(QStringLiteral("pilot_id=7&")));
    QVERIFY(q.contains(QStringLiteral("site=North%20pier")));
}

// Through a local stand-in for RotorLab: `have` first, then only the log it
// does not hold, streamed raw with the bearer key and the query.
void DjiLogSyncTest::_stubRoundTrip()
{
    QTemporaryDir tmp;
    const QString a = tmp.filePath(QStringLiteral("DJIFlightRecord_a.txt"));
    const QString b = tmp.filePath(QStringLiteral("DJIFlightRecord_b.txt"));
    static const char rawA[] = "DJI record A, bytes as recorded \x00\x01\x02";
    const QByteArray bytesA(rawA, sizeof(rawA) - 1);
    QVERIFY(writeFile(a, bytesA));
    QVERIFY(writeFile(b, "DJI record B"));
    const QString shaA = shaOf(bytesA);
    const QString shaB = shaOf("DJI record B");

    LogStub stub;
    QVERIFY(stub.listen());
    stub.haveReply = QStringLiteral(R"({"have": ["%1"]})").arg(shaB).toUtf8();
    stub.uploadReply = QStringLiteral(R"({"code": "filed", "final": true, "flight": {"id": 41, "ref": "F-2026-0041"}, "log": {"id": 9}, "note": "", "missing": [], "sha256": "%1", "words": "Filed, with the log attached."})").arg(shaA).toUtf8();

    RotorLabClient client;
    client.setBaseUrl(stub.url());
    client.setToken(QStringLiteral("rl_test_0000"));
    DjiLogSync s(&client);
    s._enabled = true;
    s._useCrewPick = true;
    s._jobId = -1;
    s._areaId = 3;
    s._areaAtMs = 1;
    s._crew = []() { return crewPick(7, QStringLiteral("inspection"), QStringLiteral("Pier 4 + 5 & east")); };
    const qint64 mtime = mtimeOf(a);
    s._spool(a, bytesA.size(), mtime, shaA);
    s._spool(b, 12, mtimeOf(b), shaB);
    s.setConnectorReady(true);

    QTRY_VERIFY_WITH_TIMEOUT(s._find(shaA)->state == DjiLogSync::State::Done, 15000);
    QCOMPARE(s._find(shaA)->code, QStringLiteral("filed"));
    QCOMPARE(s._find(shaA)->flightRef, QStringLiteral("F-2026-0041"));
    QCOMPARE(s._find(shaB)->state, DjiLogSync::State::Done);
    QCOMPARE(s._find(shaB)->words, QStringLiteral("Already on RotorLab."));

    QCOMPARE(stub.requests.size(), 2);          // one question, one upload: B is never sent
    const QByteArray have = stub.requests.at(0);
    QVERIFY(have.startsWith("POST /api/v1/logs/have "));
    const QJsonArray asked = QJsonDocument::fromJson(have.mid(have.indexOf("\r\n\r\n") + 4))
                                 .object().value(QStringLiteral("sha256")).toArray();
    QCOMPARE(asked.size(), 2);

    const QByteArray up = stub.requests.at(1);
    const QByteArray line = up.left(up.indexOf("\r\n"));
    QVERIFY2(line.startsWith("POST /api/v1/logs?name=DJIFlightRecord_a.txt&sha256=" + shaA.toLatin1()
                             + "&pilot_id=7&flight_type=inspection&site="), line.constData());
    // On the wire, as the server reads it: '+' and '&' in the
    // site arrive as themselves.
    const QByteArray target = line.mid(5, line.lastIndexOf(' ') - 5);
    QVERIFY(!target.contains('+'));
    QMap<QString, QString> wire;
    for (const auto &kv : parseQuery(QString::fromLatin1(target.mid(target.indexOf('?') + 1)))) {
        wire[kv.first] = kv.second;
    }
    QCOMPARE(wire.keys(), (QStringList{ QStringLiteral("area_id"), QStringLiteral("finished_at"),
                                        QStringLiteral("flight_type"), QStringLiteral("name"),
                                        QStringLiteral("pilot_id"), QStringLiteral("sha256"),
                                        QStringLiteral("site") }));
    QCOMPARE(wire.value(QStringLiteral("site")), QStringLiteral("Pier 4 + 5 & east"));
    QCOMPARE(wire.value(QStringLiteral("area_id")), QStringLiteral("3"));
    QCOMPARE(wire.value(QStringLiteral("finished_at")), DjiLogSync::finishedAtText(mtime));
    QCOMPARE(headerValue(up, "authorization"), QByteArray("Bearer rl_test_0000"));
    QCOMPARE(headerValue(up, "content-type"), QByteArray("application/octet-stream"));
    QCOMPARE(up.mid(up.indexOf("\r\n\r\n") + 4), bytesA);
}
