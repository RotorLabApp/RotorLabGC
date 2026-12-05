/****************************************************************************
 *
 * RotorLab GC (G118): per-aircraft video feeds, the pure rules.
 *
 * A BINDING ties one video source (any source the video settings accept:
 * UDP h.264, UDP h.265, RTSP, TCP or MPEG-TS, with its URL) to one aircraft.
 * The key is G116's identity: the AUTOPILOT_VERSION hardware ID where the
 * aircraft reports one, else its MAVLink system ID.
 *
 *   - A binding with a hardware ID matches only an aircraft that reports the
 *     same ID, compared like with like (SysidLinkGuard::sameHardware). A
 *     different aircraft on the same system ID does not inherit it. Until the
 *     aircraft reports its ID the tile says it is waiting; when the IDs cannot
 *     be compared the tile says so. Nothing is decoded in either case.
 *   - A binding by system ID alone matches the aircraft on that system ID.
 *     When that aircraft reports a hardware ID, the binding takes it
 *     (learnHardwareIds), so from then on another aircraft on the system ID
 *     does not inherit the feed.
 *   - While two aircraft report one system ID (G116 SysidLinkGuard hold) the
 *     tile says "Feed held" and nothing is decoded for that system ID.
 *
 * THE PLAN (plan) is worked out again whenever anything changes. With the
 * feature off or fewer than two aircraft it is empty and video is exactly as
 * before G118. Otherwise one tile per connected aircraft:
 *
 *   - the active aircraft's bound feed is shown large in the main view (the
 *     main receiver, as today) and takes the first decode slot;
 *   - the other bound feeds decode into their tiles while slots are left
 *     (the decode cap, default 4); the rest are named placeholders.
 *
 * The main view never shows a feed under the wrong aircraft: when the active
 * aircraft's feed is held, waiting or uncertain the main view decodes nothing
 * and says why; when no feed is bound to it, only the aircraft's own stream
 * (VIDEO_STREAM_INFORMATION) may be shown, never the saved source.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QList>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVariantMap>

namespace SwarmFeed {

static constexpr int kDefaultCap = 4;
static constexpr int kMinCap     = 1;
static constexpr int kMaxCap     = 16;

int clampCap(int cap);

struct Binding {
    QString source;     ///< a VideoSettings source name (UDP h.264 ... MPEG-TS)
    QString url;        ///< as typed: "0.0.0.0:5601" for UDP and MPEG-TS, "host:port" for TCP, a full rtsp:// URL
    int     sysid = 0;  ///< the system ID when bound
    QString uid;        ///< AUTOPILOT_VERSION uid as hex, empty when not known
    QString uid2;       ///< AUTOPILOT_VERSION uid2 as hex, empty when not known
    QString label;      ///< the aircraft's name when bound (display only)

    bool hasHardwareId() const { return !uid.isEmpty() || !uid2.isEmpty(); }
    QVariantMap toMap() const;
    static Binding fromMap(const QVariantMap &map);
    bool operator==(const Binding &other) const;
};

/// The sources a binding may use: the stream sources of the video settings.
QStringList sources();
bool sourceSupported(const QString &source);
/// The receiver URI for a binding, built as VideoManager builds it for the
/// saved settings. Empty when the source or URL is not usable.
QString receiverUri(const Binding &binding);
/// Empty when the source and URL can be used, else why not, in plain words.
QString checkSource(const QString &source, const QString &url);

/// Where a receiver gets its video (review M1). UDP, UDP h.265 and MPEG-TS
/// listen on a local port: any two on one port conflict whatever the host
/// (a specific bind takes the other's datagrams). TCP connects to a host and
/// port: two on the same host and port conflict. RTSP (rounds 2 and 3): the same host, port, path and query, without user info.
struct Endpoint {
    enum class Kind { None, Udp, Tcp, Rtsp };
    Kind    kind = Kind::None;
    QString host;           ///< lower case; empty for Udp
    int     port = 0;
    QString path;           ///< RTSP only
    bool valid() const { return kind != Kind::None && port > 0; }
};
Endpoint endpointOf(const QString &uri);
bool conflicts(const Endpoint &a, const Endpoint &b);
/// "port 5601" or "192.0.2.5:5000", for texts.
QString endpointText(const Endpoint &e);
/// The first other binding whose address conflicts with binding `index`, or -1.
int conflictingBinding(const QList<Binding> &bindings, int index);
/// The name a binding was made for ("ALPHA-2", else "system ID 2").
QString bindingName(const Binding &binding);

/// The URI VideoManager builds from the saved video settings, or empty.
QString savedSourceUri(const QString &source, const QString &udpUrl, const QString &rtspUrl, const QString &tcpUrl);

/// Review M2: the active aircraft's own stream (VIDEO_STREAM_INFORMATION) is
/// not shown when its address is bound to another aircraft. Empty when it may
/// be shown, else why not.
QString vehicleStreamRefusal(const QList<Binding> &bindings, int ownBinding, const QString &activeName, const QString &uri);

/// One connected aircraft as the plan sees it.
struct Aircraft {
    int     key = 0;        ///< this connection of the aircraft (a new one on every reconnect)
    int     sysid = 0;
    QString uid;
    QString uid2;
    QString name;           ///< G116's one name
    bool    held = false;   ///< G116 SysidLinkGuard hold on its system ID
    bool    active = false;
};

enum class Match {
    No,             ///< not this aircraft's binding
    Yes,
    OtherAircraft,  ///< bound on this system ID to an aircraft with another hardware ID
    WaitingForId,   ///< bound by hardware ID; this aircraft has not reported one yet
    Uncertain,      ///< the hardware IDs cannot be compared (different kinds)
};
Match match(const Binding &binding, const Aircraft &aircraft);

enum class State {
    Main,           ///< active, bound: shown large by the main receiver
    Decode,         ///< bound, decoded into its tile
    OverCap,        ///< bound, over the decode cap: a named placeholder
    Held,           ///< two aircraft report its system ID: nothing decoded
    Waiting,        ///< bound by hardware ID, the aircraft has not reported one
    Uncertain,      ///< cannot confirm this is the bound aircraft
    OtherAircraft,  ///< the feed on its system ID belongs to another aircraft
    NoFeed,         ///< no feed bound
};
/// A short word for logs and QML ("main", "decode", ...).
QString stateKey(State state);

struct Tile {
    int     key = 0;
    int     sysid = 0;
    QString name;
    bool    active = false;
    State   state = State::NoFeed;
    int     binding = -1;   ///< index into the bindings, -1 when none
    QString uri;            ///< for Main and Decode
    QString text;           ///< what the tile says when it shows no video
    QString note;           ///< a second line ("Bound by system ID only"), or empty
};

struct Plan {
    QList<Tile> tiles;      ///< active first, then by system ID
    /// When true the main receiver follows mainUri instead of the saved
    /// source; an empty mainUri decodes nothing (mainText says why) unless
    /// allowVehicleStream lets the active aircraft's own stream through.
    bool    mainOverride = false;
    QString mainUri;
    QString mainText;
    bool    allowVehicleStream = false;
    int     decoded = 0;    ///< feeds decoded, the main view's included
    int     activeSysid = 0;    ///< the active aircraft while the override is on, else 0
    QString activeName;
    int     activeBinding = -1; ///< the active aircraft's own binding, -1 when none
};

/// Recording file names (item 4, review M3): the active aircraft's name only
/// while two or more vehicles are connected, the override is on and the main
/// view shows that aircraft's own video (its bound feed, or its own stream
/// when `vehicleStreamInUse`). Otherwise empty: names as before G118.
QString recordingTag(const Plan &plan, int vehicleCount, bool vehicleStreamInUse);

/// `savedUri` is the saved video source's URI (savedSourceUri). With one
/// aircraft the plan is empty, except (review M5) when the feature is on and
/// the saved source's address is bound to an aircraft that is not connected:
/// then the main view keeps to the lone aircraft's own video.
Plan plan(const QList<Binding> &bindings, const QList<Aircraft> &aircraft, int cap, bool enabled,
          const QString &savedUri = QString());

/// A binding by system ID alone takes the hardware ID of the aircraft it is
/// shown for (never while that system ID is held). True when one changed.
bool learnHardwareIds(QList<Binding> &bindings, const QList<Aircraft> &aircraft, const Plan &plan);

/// Texts (one place, so tests and QML agree).
QString heldText(int sysid);
QString overCapText(const QString &name, int cap);
QString waitingText(const QString &name);
QString uncertainText(const QString &name);
QString otherAircraftText(int sysid);
QString noFeedText();
QString mainShownText();
QString noFeedMainText(const QString &name);
QString noActiveText();
QString sysidOnlyNote(int sysid);
QString conflictText(const QString &name, const QString &otherName, const Endpoint &endpoint);
QString addressTakenText(const QString &otherName, const Endpoint &endpoint);
QString streamRefusedText(const QString &activeName, const QString &otherName);
QString savedSourceHeldText(const QString &name, const QString &otherName);

} // namespace SwarmFeed
