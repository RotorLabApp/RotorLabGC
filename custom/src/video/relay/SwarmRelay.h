/****************************************************************************
 *
 * RotorLab GC - G118: the per-aircraft live relay.
 *
 * Used only while the enrolled server lists "video_vehicle" AND per-aircraft
 * video is on with two or more aircraft; otherwise VideoRelay's one stream of
 * the active camera runs exactly as before.
 *
 * One live stream per aircraft feed, never a mosaic. Each stream has its own
 * worker thread, pipeline, bitrate guard, transport and LiveSession, and is
 * tied to one connection of one aircraft:
 *
 *   vehicle     the string this station sends as `vehicle` in that aircraft's
 *               /report samples. A new name while disarmed ends the stream and
 *               starts another (PATCH never changes it); while armed the
 *               stream's name is held.
 *   flight_ref  that aircraft's own armed flight, else empty.
 *   video       only the tap of the receiver that decodes that aircraft's
 *               bound feed. The pipeline is pinned to the feed's address and
 *               release() lets go of a tap before its receiver stops or moves
 *               to another aircraft. A switch of the active aircraft moves a
 *               feed between the main receiver and a tile's receiver; the
 *               stream stays and takes the new receiver's tap.
 *
 * Which aircraft are forwarded: those whose feed is bound, within the decode
 * cap, not held and not waiting for identity, and the active aircraft with no
 * bound feed while the main view shows its own RTSP or TCP camera stream and
 * every other aircraft is accounted for on another address (never UDP or
 * MPEG-TS: SwarmVideo::RelayRow::mustBind), and that fit the station's
 * bandwidth budget (the active aircraft first, then those already forwarded,
 * then by system ID). A stream costs its level's cap (Low 0.8, Medium
 * 2.5 Mb/s); Full has no cap and costs what its camera sends: an average that
 * starts at 4 Mb/s. A running Full stream is given up only after 10 s over
 * the budget, and a measurement is forgotten after 2 minutes, so the aircraft
 * is tried again. The status line names every aircraft not forwarded, and why.
 *
 * 429 "stream_cap" stops that stream until another one ends, Try again, or a
 * slow retry (after 30, 45, then every 60 s).
 *
 * sync() takes a fresh description of the feeds every time; nothing in it is
 * kept for later, so a tap pointer is never used after the change that made
 * it stale. GUI thread only.
 *
 ****************************************************************************/

#pragma once

#include "EncoderProbe.h"
#include "RelayTypes.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QVariantList>

#include <functional>

#include "video/swarm/SwarmVideo.h"

class LiveSession;
class LiveTransport;
class VideoReceiver;
class SwarmRelayTest;

class SwarmRelay : public QObject
{
    Q_OBJECT
    friend class SwarmRelayTest;

public:
    static constexpr int kDefaultBudgetMbps = 4;
    static constexpr int kMinBudgetMbps = 1;
    static constexpr int kMaxBudgetMbps = 100;
    /// What a Full stream costs against the budget until it has been measured.
    static constexpr qint64 kFullAssumedBps = 4000000;

    static int clampBudget(int mbps) { return qBound(kMinBudgetMbps, mbps, kMaxBudgetMbps); }

    /// One connected aircraft, as it is now.
    struct Feed
    {
        int key = 0;                ///< this connection of the aircraft
        int sysid = 0;
        QString name;               ///< for the operator
        QString vehicle;            ///< the report samples' `vehicle` now
        int aircraftId = 0;         ///< the roster id, 0 when GC has none
        QString flightRef;          ///< that aircraft's flight state ref
        bool armed = false;
        bool flightActive = false;  ///< the flight state is an active flight
        bool active = false;
        QString skip;               ///< not empty: why this aircraft's feed is not forwarded
        VideoPacketTap *tap = nullptr;  ///< null while its receiver does not publish the feed
        QString source;             ///< the feed's address without credentials
    };

    struct Settings
    {
        RelayQuality stationQuality = RelayQuality::Low;
        bool stationQualitySet = false;
        RelayQuality swarmQuality = RelayQuality::Low;  ///< with more than one stream
        EncoderChoice encoder;
        QString camera = QStringLiteral("main");
        int budgetMbps = kDefaultBudgetMbps;
    };

    using TransportFactory = std::function<LiveTransport *()>;

    explicit SwarmRelay(QObject *parent = nullptr);
    ~SwarmRelay() override;

    /// The feeds of SwarmVideo's rows now: report name, flight, roster id and,
    /// where a receiver publishes the aircraft's feed, its tap.
    static QList<Feed> feedsFrom(const QList<SwarmVideo::RelayRow> &rows, VideoReceiver *mainReceiver, int decodeCap,
                                 const QVariantList &roster);
    /// The id of the one roster aircraft with this name (any case), else 0.
    static int rosterId(const QVariantList &roster, const QString &name);
    static QString skipReason(SwarmFeed::State state, int sysid, int decodeCap);

    void sync(const QList<Feed> &feeds, const Settings &settings);
    /// Let go of connection `key`'s tap now (before its receiver changes).
    void release(int key);
    /// End every stream (DELETE, best effort) and forget what stopped them.
    void stopAll();
    /// 401 or revoked: abort, no DELETE.
    void revoke();
    /// The operator's "Try again".
    void retry();

    /// The connections the relay wants decoded.
    QSet<int> wantedKeys() const { return _wanted; }
    int streamCount() const { return int(_streams.size()); }
    /// True while the active aircraft's stream holds its receiver's tap.
    bool activeAttached() const;
    bool forwarding() const;
    bool canRetry() const { return !_failed.isEmpty() || !_capped.isEmpty(); }
    QString statusText() const;
    QString chipText() const;
    /// Why connection `key` is not forwarded, or empty.
    QString reasonFor(int key) const;
    /// For the tests.
    LiveSession *session(int key) const;
    RelayQuality qualityOf(int key) const;
    void setTransportFactory(TransportFactory factory) { _factory = std::move(factory); }
    void setBackoffScheduleMs(const QList<int> &ms) { _backoffMs = ms; }
    void setCapRetryScheduleMs(const QList<int> &ms) { _capRetryMs = ms; }

    static QString budgetReason(int budgetMbps);
    static QString streamCapReason();
    /// `other` (its name and system ID) is forwarded as `vehicle` already.
    static QString sameNameReason(const QString &other, int otherSysid, const QString &vehicle);
    static QString bindReason();
    static QString noStreamReason();
    static QString encoderReason();

signals:
    void changed();
    /// Something sync() must look at again with a fresh description.
    void syncWanted();
    /// A stream got a 401: the station is no longer enrolled.
    void revoked();

private:
    struct Stream;
    struct Note
    {
        int key = 0;
        QString name;
        QString reason;
    };

    Stream *_create(const Feed &feed, const QString &vehicle, RelayQuality quality, const Settings &settings);
    void _end(int key, bool abort);
    void _attach(Stream *s, const Feed &feed, const Settings &settings);
    void _detach(Stream *s);
    void _setQuality(Stream *s, RelayQuality quality, const EncoderChoice &encoder);
    void _applyGuard(Stream *s);
    void _onSession(Stream *s);
    void _onOverloaded(Stream *s, bool failed);
    void _slotFreed();
    void _requestSync();
    void _addCapped(int key);
    void _measureFull(int key, double bps);
    double _fullCost(int key);

    TransportFactory _factory;
    QList<int> _backoffMs;
    QHash<int, Stream *> _streams;      ///< key: the aircraft connection
    QHash<int, QString> _failed;        ///< stopped until Try again
    QSet<int> _capped;                  ///< 429 "stream_cap", until another stream ends
    QSet<int> _steppedDown;             ///< the CPU cap's Medium to Low
    struct Measure
    {
        double bps = 0;
        qint64 atMs = 0;
    };
    QHash<int, Measure> _fullBps;       ///< measured rate of a Full stream
    QElapsedTimer _clock;
    qint64 _fullSustainMs = 10000;      ///< over the budget this long before it is given up
    qint64 _fullExpiryMs = 120000;      ///< then forgotten, and the aircraft tried again
    QList<int> _capRetryMs = {30000, 45000, 60000};
    int _capRetryIndex = 0;
    QSet<int> _wasCapped;
    QTimer _capTimer;
    QHash<int, std::pair<QString, VideoTapCodec>> _codecs;     ///< by source
    QSet<int> _wanted;
    QList<Note> _notes;                 ///< aircraft not forwarded, from the last sync
    QHash<int, QString> _names;
    int _total = 0;                     ///< aircraft in the last sync
    QString _server;
    bool _syncPosted = false;
};
