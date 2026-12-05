/****************************************************************************
 *
 * RotorLab GC (G118): per-aircraft video feeds and the Fly view grid.
 *
 * Off by default. With it off, or with one vehicle, video is exactly as before
 * G118: nothing here touches VideoManager. (One exception, review M5: with
 * the feature on and the saved source's address bound to an aircraft that is
 * not connected, the lone aircraft's main view keeps to its own video.)
 *
 * Supported with GC's own FFmpeg receiver (the release builds). The GStreamer
 * developer build is not supported for tiles.
 *
 * The bindings (SwarmFeedPolicy.h) live in the video settings. The plan is
 * worked out again on every vehicle, active vehicle and hold change, and once
 * a second (hardware IDs arrive after the connection):
 *
 *   - the active aircraft's bound feed goes to VideoManager's main receiver
 *     (setFeedOverride), so it shows large in the Fly view and is the one the
 *     local recording and the live relay follow, as today;
 *   - each other bound aircraft within the decode cap gets one receiver of its
 *     own, made by QGCCorePlugin::createVideoReceiver (the class the main
 *     receiver uses), decoding into its grid tile while the grid shows it;
 *   - a receiver stops when its aircraft is removed (or its feed is no longer
 *     wanted) and a new connection of the same aircraft gets one again.
 *
 * Receivers are kept for reuse once stopped, never deleted while running, so
 * connects and disconnects do not grow them. The pool holds at most the
 * decode cap's worth of receivers that are not in use.
 *
 * A tile tap makes its aircraft active through G116's path
 * (MultiVehicleManager::setActiveVehicle, which is also the operator's
 * confirmation that releases a joystick hold), and only when the tile's
 * aircraft is still the very same connected Vehicle.
 *
 ****************************************************************************/

#pragma once

#include <cstdint>
#include <functional>

#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QPair>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QVariantList>

#include "SwarmFeedPolicy.h"

class QQuickItem;
class Vehicle;
class VideoReceiver;
class SwarmVideoTest;

class SwarmVideo : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool         enabled         READ enabled        WRITE setEnabled    NOTIFY settingsChanged)
    Q_PROPERTY(int          decodeCap       READ decodeCap      WRITE setDecodeCap  NOTIFY settingsChanged)
    Q_PROPERTY(int          minCap          READ minCap         CONSTANT)
    Q_PROPERTY(int          maxCap          READ maxCap         CONSTANT)
    Q_PROPERTY(QVariantList bindings        READ bindings       NOTIFY settingsChanged)
    Q_PROPERTY(QStringList  sources         READ sources        CONSTANT)
    /// One row per connected aircraft while the feature is on with two or more:
    /// {key, sysid, name, active, state, text, note, status, decoding}.
    Q_PROPERTY(QVariantList tiles           READ tiles          NOTIFY tilesChanged)
    /// The tiles' keys, in order. It changes only when tiles come or go, so a
    /// grid built on it keeps its video items while a tile's status changes.
    Q_PROPERTY(QVariantList tileKeys        READ tileKeys       NOTIFY tileKeysChanged)
    /// Counts every tilesChanged, for QML bindings on tile(key).
    Q_PROPERTY(int          revision        READ revision       NOTIFY tilesChanged)
    Q_PROPERTY(bool         gridAvailable   READ gridAvailable  NOTIFY tilesChanged)
    Q_PROPERTY(bool         gridShown       READ gridShown      WRITE setGridShown  NOTIFY gridShownChanged)

    friend class SwarmVideoTest;

public:
    /// `persist` false: nothing is read from or written to the settings (tests).
    explicit SwarmVideo(QObject *parent = nullptr, bool persist = true);
    ~SwarmVideo() override;

    static SwarmVideo *instance();

    bool         enabled() const { return _enabled; }
    void         setEnabled(bool on);
    int          decodeCap() const { return _cap; }
    void         setDecodeCap(int cap);
    int          minCap() const { return SwarmFeed::kMinCap; }
    int          maxCap() const { return SwarmFeed::kMaxCap; }
    QVariantList bindings() const;
    QStringList  sources() const { return SwarmFeed::sources(); }
    QVariantList tiles() const { return _tileRows; }
    QVariantList tileKeys() const { return _tileKeys; }
    int          revision() const { return _revision; }
    /// One tile's row (see `tiles`), or an empty map.
    Q_INVOKABLE QVariantMap tile(int key) const;
    bool         gridAvailable() const { return !_plan.tiles.isEmpty(); }
    bool         gridShown() const { return _gridShown; }
    void         setGridShown(bool shown);

    /// Bind `source` and `url` to the connected aircraft on `sysid` (its
    /// hardware ID when it reports one) or, with none connected, to `sysid`
    /// alone. Returns an empty string, or why the binding was refused.
    /// `expectedId`, when not empty, is the hardware ID the picker showed: the
    /// binding is refused when the aircraft on `sysid` no longer reports it.
    Q_INVOKABLE QString addBinding(int sysid, const QString &source, const QString &url,
                                   const QString &expectedId = QString());
    Q_INVOKABLE void    removeBinding(int index);
    /// The connected aircraft for the binding picker: {sysid, name, idText}.
    Q_INVOKABLE QVariantList connectedAircraft() const;
    /// A tile was tapped: make its aircraft active through G116's path.
    /// False when the tile's aircraft is gone or was replaced.
    Q_INVOKABLE bool activateTile(int key);
    /// The tile's video item, for its receiver to decode into.
    Q_INVOKABLE void attachTileView(int key, QQuickItem *item);
    Q_INVOKABLE void detachTileView(int key, QQuickItem *item);

    /// Work the plan out again and apply it.
    void refresh();

    // ------------------------------------------------ the live relay (G118)
    /// One connected aircraft as the per-aircraft live relay sees it.
    struct RelayRow {
        int                     key = 0;        ///< this connection of the aircraft
        int                     sysid = 0;
        QString                 name;           ///< G116's one name
        bool                    active = false;
        bool                    armed = false;
        SwarmFeed::State        state = SwarmFeed::State::NoFeed;
        QString                 uri;            ///< for Main and Decode
        /// For Decode: the feed's own receiver, null while it has none. Main is
        /// shown by VideoManager's main receiver.
        QPointer<VideoReceiver> receiver;
        /// The active aircraft with no bound feed, while the main view shows its
        /// own camera stream (`uri`) under the identity and port rules.
        bool                    ownStream = false;
        /// With ownStream: GC cannot be sure that what arrives there is this
        /// aircraft's alone, so it is forwarded only once its feed is bound.
        /// A UDP or MPEG-TS address takes any sender's packets. An RTSP or TCP
        /// one counts only while every other connected aircraft is accounted
        /// for by a bound or announced stream on another address.
        bool                    mustBind = false;
    };
    /// Per-aircraft video is on with two or more aircraft.
    bool relaySwarm() const { return _enabled && !_plan.tiles.isEmpty(); }
    QList<RelayRow> relayRows() const;
    /// The Decode feeds the relay forwards: their receivers run even while no
    /// grid tile shows them. Empty (the default): receivers as before.
    void setRelayDemand(const QSet<int> &keys);

    const SwarmFeed::Plan &currentPlan() const { return _plan; }
    /// The name recording file names carry now, or empty (SwarmFeed::recordingTag).
    QString recordingTag() const { return _recordingTag; }
    /// While the override is on, the aircraft whose video the main view (and
    /// so the recording) shows; 0 otherwise (review M4).
    int recordingSysid() const { return _recordingSysid; }
    /// True while the override is on: the recorder follows recordingSysid(),
    /// which is 0 when no aircraft is active (round 2, item 3).
    bool recordingFollow() const { return _recordingFollow; }
    /// Following with two or more aircraft connected (round 2, item 5).
    bool recordingSwarm() const { return _recordingFollow && _recordingSwarm; }
    /// During recordingTargetChanged only: the main source is about to change,
    /// so the recorder drops the old stream's packets (round 2, item 4).
    bool recordingGate() const { return _recordingGate; }

signals:
    void settingsChanged();
    void tilesChanged();
    void tileKeysChanged();
    void gridShownChanged();
    /// The recording tag or the recorded aircraft changed (VideoRecorder, M4).
    void recordingTargetChanged();
    /// The gate asked for in the last recordingTargetChanged, decided once
    /// every slot of that change ran: `release` true when the main video did
    /// not restart (rounds 3 and 4), false when it did.
    void recordingGateDecided(bool release);
    /// The video of connection `key` is about to leave the receiver that carries
    /// it (stopped, or the main view moves on). Emitted before the change, for
    /// a direct connection: the relay lets go of that receiver's tap first.
    void relayFeedReleasing(int key);
    /// After every refresh and every receiver change: relayRows() may differ.
    void relayChanged();

private slots:
    void _vehicleAdded(Vehicle *vehicle);
    void _vehicleRemoved(Vehicle *vehicle);

private:
    struct Feed {
        int                    key = 0;
        int                    sysid = 0;
        QString                uri;
        QPointer<VideoReceiver> receiver;
        QPointer<QQuickItem>   item;
        void                  *sink = nullptr;
        bool                   starting = false;
        bool                   decoding = false;
    };

    QList<SwarmFeed::Aircraft> _aircraft() const;
    SwarmFeed::Aircraft _describe(Vehicle *vehicle, int key) const;
    Vehicle *_vehicleForKey(int key) const;
    int _keyFor(Vehicle *vehicle) const;
    void _apply(const SwarmFeed::Plan &plan);
    void _publishTiles();
    void _save();
    void _load();

    // receivers
    void _startFeed(Feed &feed);
    void _stopFeed(Feed feed);
    void _bindView(Feed &feed);
    void _releaseView(Feed &feed);
    void _attachSink(Feed &feed);
    void _detachSink(Feed &feed);
    VideoReceiver *_takeReceiver();
    void _returnReceiver(VideoReceiver *receiver);
    void _wireReceiver(VideoReceiver *receiver);
    Feed *_feedFor(VideoReceiver *receiver);
    uint32_t _timeoutFor(const QString &uri) const;

    bool                        _persist = true;
    bool                        _enabled = false;
    int                         _cap = SwarmFeed::kDefaultCap;
    bool                        _gridShown = false;
    QList<SwarmFeed::Binding>   _bindings;

    QList<QPair<QPointer<Vehicle>, int>> _keys;     ///< each connection's key
    int                         _nextKey = 1;

    SwarmFeed::Plan             _plan;
    QVariantList                _tileRows;
    QVariantList                _tileKeys;
    int                         _revision = 0;
    QString                     _recordingTag;
    int                         _recordingSysid = 0;
    bool                        _recordingFollow = false;
    bool                        _recordingSwarm = false;
    bool                        _recordingGate = false;
    bool                        _recordingGateAsked = false;
    quint64                     _gateAsk = 0;
    bool                        _gateWaiting = false;       ///< a gate asked, not yet decided
    quint64                     _gateRestartsBefore = 0;    ///< the restart count at the earliest undecided ask
    bool _activeSettled() const;
    quint64 _restartCount() const;
    void _setRecordingTarget(bool follow, int sysid, bool swarm, const QString &tag, bool gate);
    QHash<int, Feed>            _feeds;             ///< key: the aircraft connection
    QHash<int, QPointer<QQuickItem>> _views;        ///< the grid tiles' video items, by key
    QList<QPointer<VideoReceiver>> _idle;           ///< stopped, ready for reuse
    QList<QPointer<VideoReceiver>> _stopping;       ///< asked to stop, not yet stopped
    QList<VideoReceiver *>      _wired;
    QSet<int>                   _relayDemand;       ///< keys the relay forwards
    QTimer                      _tick;

    // Test hooks. Tests describe the aircraft, count starts and stops and
    // see what the main view is given, without network streams.
    std::function<SwarmFeed::Aircraft(Vehicle *, int)>  _describeHook;
    std::function<void(int key, const QString &uri)>    _startHook;
    std::function<void(int key)>                        _stopHook;
    std::function<void(const SwarmFeed::Plan &)>        _mainHook;
    std::function<VideoReceiver *()>                    _receiverFactory;
    std::function<QString()>                            _savedUriHook;
    std::function<bool()>                               _vehicleStreamHook;
    std::function<quint64()>                            _restartCountHook;
    std::function<QString(Vehicle *)>                   _ownStreamHook;         ///< the main view's own stream
    std::function<QString(Vehicle *)>                   _announcedStreamHook;   ///< an aircraft's camera stream

    QString _savedUri() const;
    QString _ownStream(Vehicle *vehicle) const;
    QString _announcedStream(Vehicle *vehicle) const;
    bool _ownStreamIsItsOwn(int key, const QString &uri) const;
    bool _streamEnabled() const;
    void _videoSettingsChanged();
    QString _portInUseText(const Feed &feed) const;
};
