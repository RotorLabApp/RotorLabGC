/****************************************************************************
 *
 * RotorLab GC (G118): per-aircraft video feeds, the pure rules.
 *
 ****************************************************************************/

#include "SwarmFeedPolicy.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QHash>
#include <QtCore/QUrl>

#include <algorithm>

#include "SysidLinkGuard.h"
#include "VideoSettings.h"

namespace SwarmFeed {

namespace {

QString tr(const char *text)
{
    return QCoreApplication::translate("SwarmFeed", text);
}

bool sameSysid(const Binding &b, const Aircraft &a)
{
    return b.sysid > 0 && b.sysid == a.sysid;
}

} // namespace

int clampCap(int cap)
{
    return std::clamp(cap, kMinCap, kMaxCap);
}

QVariantMap Binding::toMap() const
{
    QVariantMap m;
    m[QStringLiteral("source")] = source;
    m[QStringLiteral("url")] = url;
    m[QStringLiteral("sysid")] = sysid;
    m[QStringLiteral("uid")] = uid;
    m[QStringLiteral("uid2")] = uid2;
    m[QStringLiteral("label")] = label;
    return m;
}

Binding Binding::fromMap(const QVariantMap &m)
{
    Binding b;
    b.source = m.value(QStringLiteral("source")).toString();
    b.url = m.value(QStringLiteral("url")).toString().trimmed();
    b.sysid = m.value(QStringLiteral("sysid")).toInt();
    b.uid = m.value(QStringLiteral("uid")).toString().trimmed();
    b.uid2 = m.value(QStringLiteral("uid2")).toString().trimmed();
    b.label = m.value(QStringLiteral("label")).toString();
    return b;
}

bool Binding::operator==(const Binding &o) const
{
    return source == o.source && url == o.url && sysid == o.sysid && uid == o.uid && uid2 == o.uid2 && label == o.label;
}

QStringList sources()
{
    return {
        QString::fromLatin1(VideoSettings::videoSourceUDPH264),
        QString::fromLatin1(VideoSettings::videoSourceUDPH265),
        QString::fromLatin1(VideoSettings::videoSourceRTSP),
        QString::fromLatin1(VideoSettings::videoSourceTCP),
        QString::fromLatin1(VideoSettings::videoSourceMPEGTS),
    };
}

bool sourceSupported(const QString &source)
{
    return sources().contains(source);
}

QString receiverUri(const Binding &b)
{
    const QString url = b.url.trimmed();
    if (url.isEmpty() || !sourceSupported(b.source)) {
        return QString();
    }
    // The same forms VideoManager::_updateSettings builds from the saved settings.
    if (b.source == QLatin1String(VideoSettings::videoSourceUDPH264)) {
        return QStringLiteral("udp://%1").arg(url);
    }
    if (b.source == QLatin1String(VideoSettings::videoSourceUDPH265)) {
        return QStringLiteral("udp265://%1").arg(url);
    }
    if (b.source == QLatin1String(VideoSettings::videoSourceMPEGTS)) {
        return QStringLiteral("mpegts://%1").arg(url);
    }
    if (b.source == QLatin1String(VideoSettings::videoSourceTCP)) {
        return QStringLiteral("tcp://%1").arg(url);
    }
    return url;     // RTSP: the full URL as typed
}

QString checkSource(const QString &source, const QString &url)
{
    if (!sourceSupported(source)) {
        return tr("Choose a stream source.");
    }
    const QString u = url.trimmed();
    if (u.isEmpty()) {
        return tr("Enter the stream address.");
    }
    if (source == QLatin1String(VideoSettings::videoSourceRTSP)) {
        if (!u.startsWith(QStringLiteral("rtsp://"), Qt::CaseInsensitive) && !u.startsWith(QStringLiteral("rtsps://"), Qt::CaseInsensitive)) {
            return tr("An RTSP address starts with rtsp://.");
        }
        return QString();
    }
    if (u.contains(QStringLiteral("://"))) {
        return tr("Enter the address as host:port, without a scheme.");
    }
    const int colon = u.lastIndexOf(QLatin1Char(':'));
    bool ok = false;
    const int port = colon > 0 ? u.mid(colon + 1).toInt(&ok) : 0;
    if (!ok || port <= 0 || port > 65535) {
        return tr("Enter the address as host:port, for example 0.0.0.0:5601.");
    }
    return QString();
}

Endpoint endpointOf(const QString &uri)
{
    Endpoint e;
    const QString u = uri.trimmed();
    const int sep = u.indexOf(QStringLiteral("://"));
    if (sep <= 0) {
        return e;
    }
    const QString scheme = u.left(sep).toLower();
    const QString rest = u.mid(sep + 3);
    auto hostPort = [&e](const QString &hp) {
        const int colon = hp.lastIndexOf(QLatin1Char(':'));
        bool ok = false;
        const int port = colon >= 0 ? hp.mid(colon + 1).section(QLatin1Char('/'), 0, 0).toInt(&ok) : 0;
        e.host = colon >= 0 ? hp.left(colon).toLower() : QString();
        e.port = (ok && port > 0 && port <= 65535) ? port : 0;
    };
    if (scheme == QLatin1String("udp") || scheme == QLatin1String("udp265") || scheme == QLatin1String("mpegts")) {
        hostPort(rest);
        e.host.clear();         // a local port: the host does not matter
        e.kind = Endpoint::Kind::Udp;
    } else if (scheme == QLatin1String("tcp")) {
        hostPort(rest);
        e.kind = Endpoint::Kind::Tcp;
    } else if (scheme == QLatin1String("rtsp") || scheme == QLatin1String("rtsps")) {
        const QUrl url(u);
        e.host = url.host().toLower();
        e.port = url.port(scheme == QLatin1String("rtsps") ? 322 : 554);
        e.path = url.path();            // no user info; the query counts (round 3)
        if (e.path.isEmpty()) {
            e.path = QStringLiteral("/");
        }
        if (url.hasQuery()) {
            e.path += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
        }
        e.kind = Endpoint::Kind::Rtsp;
    }
    if (e.port <= 0) {
        e.kind = Endpoint::Kind::None;
    }
    return e;
}

bool conflicts(const Endpoint &a, const Endpoint &b)
{
    if (!a.valid() || !b.valid() || a.kind != b.kind || a.port != b.port) {
        return false;
    }
    switch (a.kind) {
    case Endpoint::Kind::Udp:   return true;
    case Endpoint::Kind::Tcp:   return a.host == b.host;
    case Endpoint::Kind::Rtsp:  return a.host == b.host && a.path == b.path;
    default:                    return false;
    }
}

QString endpointText(const Endpoint &e)
{
    if (e.kind == Endpoint::Kind::Udp) {
        return tr("port %1").arg(e.port);
    }
    if (e.kind == Endpoint::Kind::Rtsp) {
        return QStringLiteral("%1:%2%3").arg(e.host).arg(e.port).arg(e.path);
    }
    return QStringLiteral("%1:%2").arg(e.host).arg(e.port);
}

int conflictingBinding(const QList<Binding> &bindings, int index)
{
    if (index < 0 || index >= bindings.size()) {
        return -1;
    }
    const Endpoint mine = endpointOf(receiverUri(bindings[index]));
    for (int i = 0; i < bindings.size(); ++i) {
        if (i != index && conflicts(mine, endpointOf(receiverUri(bindings[i])))) {
            return i;
        }
    }
    return -1;
}

QString bindingName(const Binding &b)
{
    return b.label.isEmpty() ? tr("system ID %1").arg(b.sysid) : b.label;
}

QString savedSourceUri(const QString &source, const QString &udpUrl, const QString &rtspUrl, const QString &tcpUrl)
{
    // The same forms as VideoManager::_updateSettings
    if (source == QLatin1String(VideoSettings::videoSourceUDPH264)) {
        return QStringLiteral("udp://%1").arg(udpUrl);
    }
    if (source == QLatin1String(VideoSettings::videoSourceUDPH265)) {
        return QStringLiteral("udp265://%1").arg(udpUrl);
    }
    if (source == QLatin1String(VideoSettings::videoSourceMPEGTS)) {
        return QStringLiteral("mpegts://%1").arg(udpUrl);
    }
    if (source == QLatin1String(VideoSettings::videoSourceRTSP)) {
        return rtspUrl;
    }
    if (source == QLatin1String(VideoSettings::videoSourceTCP)) {
        return QStringLiteral("tcp://%1").arg(tcpUrl);
    }
    if (source == QLatin1String(VideoSettings::videoSource3DRSolo)) {
        return QStringLiteral("udp://0.0.0.0:5600");
    }
    if (source == QLatin1String(VideoSettings::videoSourceParrotDiscovery)) {
        return QStringLiteral("udp://0.0.0.0:8888");
    }
    if (source == QLatin1String(VideoSettings::videoSourceYuneecMantisG)) {
        return QStringLiteral("rtsp://192.168.42.1:554/live");
    }
    if (source == QLatin1String(VideoSettings::videoSourceHerelinkAirUnit)) {
        return QStringLiteral("rtsp://192.168.0.10:8554/H264Video");
    }
    if (source == QLatin1String(VideoSettings::videoSourceHerelinkHotspot)) {
        return QStringLiteral("rtsp://192.168.43.1:8554/fpv_stream");
    }
    return QString();
}

QString vehicleStreamRefusal(const QList<Binding> &bindings, int ownBinding, const QString &activeName, const QString &uri)
{
    const Endpoint stream = endpointOf(uri);
    for (int i = 0; i < bindings.size(); ++i) {
        if (i != ownBinding && conflicts(stream, endpointOf(receiverUri(bindings[i])))) {
            return streamRefusedText(activeName, bindingName(bindings[i]));
        }
    }
    return QString();
}

Match match(const Binding &b, const Aircraft &a)
{
    if (b.hasHardwareId()) {
        const bool aircraftHasId = !a.uid.isEmpty() || !a.uid2.isEmpty();
        if (!aircraftHasId) {
            // Most likely the bound aircraft before its AUTOPILOT_VERSION; never a guess.
            return sameSysid(b, a) ? Match::WaitingForId : Match::No;
        }
        switch (SysidLinkGuard::sameHardware(b.uid, b.uid2, a.uid, a.uid2)) {
        case SysidLinkGuard::Same::Yes:
            return Match::Yes;
        case SysidLinkGuard::Same::No:
            return sameSysid(b, a) ? Match::OtherAircraft : Match::No;
        case SysidLinkGuard::Same::Unknown:
            return sameSysid(b, a) ? Match::Uncertain : Match::No;
        }
        return Match::No;
    }
    return (b.sysid > 0 && b.sysid == a.sysid) ? Match::Yes : Match::No;
}

QString stateKey(State s)
{
    switch (s) {
    case State::Main:           return QStringLiteral("main");
    case State::Decode:         return QStringLiteral("decode");
    case State::OverCap:        return QStringLiteral("overCap");
    case State::Held:           return QStringLiteral("held");
    case State::Waiting:        return QStringLiteral("waiting");
    case State::Uncertain:      return QStringLiteral("uncertain");
    case State::OtherAircraft:  return QStringLiteral("otherAircraft");
    case State::NoFeed:         return QStringLiteral("noFeed");
    }
    return QStringLiteral("noFeed");
}

QString recordingTag(const Plan &p, int vehicleCount, bool vehicleStreamInUse)
{
    if (vehicleCount < 2 || !p.mainOverride || p.activeSysid <= 0) {
        return QString();
    }
    if (!p.mainUri.isEmpty() || (p.allowVehicleStream && vehicleStreamInUse)) {
        return p.activeName;
    }
    return QString();
}

namespace {

/// The binding of one aircraft: hardware ID bindings first, then by system ID.
int ownBinding(const QList<Binding> &bindings, const Aircraft &a, Match *worst = nullptr)
{
    Match w = Match::No;
    for (int i = 0; i < bindings.size(); ++i) {
        if (!bindings[i].hasHardwareId()) {
            continue;
        }
        const Match m = match(bindings[i], a);
        if (m == Match::Yes) {
            if (worst) {
                *worst = Match::Yes;
            }
            return i;
        }
        if (m != Match::No && w == Match::No) {
            w = m;
        }
    }
    for (int i = 0; i < bindings.size(); ++i) {
        if (!bindings[i].hasHardwareId() && match(bindings[i], a) == Match::Yes) {
            if (worst) {
                *worst = Match::Yes;
            }
            return i;
        }
    }
    if (worst) {
        *worst = w;
    }
    return -1;
}

/// Review M5: one aircraft left, and the saved source's address is bound to
/// an aircraft that is not connected. The main view keeps to the lone
/// aircraft's own video so the departed aircraft's camera is not shown as it.
Plan loneAircraftPlan(const QList<Binding> &bindings, const Aircraft &lone, const QString &savedUri)
{
    Plan out;
    const Endpoint saved = endpointOf(savedUri);
    Match worst = Match::No;
    const int own = ownBinding(bindings, lone, &worst);
    int departed = -1;
    for (int i = 0; i < bindings.size() && departed < 0; ++i) {
        // Only a binding that is surely another aircraft's
        if (i != own && match(bindings[i], lone) == Match::No && conflicts(saved, endpointOf(receiverUri(bindings[i])))) {
            departed = i;
        }
    }
    if (departed < 0) {
        return out;     // exactly as before G118
    }
    out.mainOverride = true;
    out.activeSysid = lone.sysid;
    out.activeName = lone.name;
    const QString ownUri = own >= 0 ? receiverUri(bindings[own]) : QString();
    if (lone.held) {
        out.mainText = heldText(lone.sysid);
    } else if (own >= 0 && !ownUri.isEmpty() && conflictingBinding(bindings, own) < 0) {
        out.mainUri = ownUri;
        out.activeBinding = own;
        out.decoded = 1;
    } else if (own < 0 && worst == Match::WaitingForId) {
        out.mainText = waitingText(lone.name);          // say what is known
    } else if (own < 0 && worst == Match::Uncertain) {
        out.mainText = uncertainText(lone.name);
    } else {
        out.allowVehicleStream = true;
        out.activeBinding = own;
        out.mainText = savedSourceHeldText(lone.name, bindingName(bindings[departed]));
    }
    return out;
}

} // namespace

Plan plan(const QList<Binding> &bindings, const QList<Aircraft> &aircraft, int cap, bool enabled, const QString &savedUri)
{
    Plan out;
    if (!enabled || bindings.isEmpty() || aircraft.isEmpty()) {
        return out;     // exactly as before G118
    }
    if (aircraft.size() < 2) {
        return loneAircraftPlan(bindings, aircraft.first(), savedUri);
    }
    cap = clampCap(cap);

    QList<Aircraft> order = aircraft;
    std::stable_sort(order.begin(), order.end(), [](const Aircraft &x, const Aircraft &y) {
        if (x.active != y.active) {
            return x.active;
        }
        if (x.sysid != y.sysid) {
            return x.sysid < y.sysid;
        }
        return x.key < y.key;
    });

    // Which binding each aircraft has. A binding that two aircraft match
    // (two aircraft reporting one hardware ID) is uncertain for both.
    QHash<int, int> matchCount;
    QList<int> chosen;
    QList<Match> why;
    for (const Aircraft &a : std::as_const(order)) {
        Match worst = Match::No;
        const int found = ownBinding(bindings, a, &worst);   // hardware ID first: the stronger key
        if (found >= 0) {
            matchCount[found] += 1;
        }
        chosen << found;
        why << worst;
    }

    int freeSlots = cap;
    for (int n = 0; n < order.size(); ++n) {
        const Aircraft &a = order[n];
        Tile t;
        t.key = a.key;
        t.sysid = a.sysid;
        t.name = a.name;
        t.active = a.active;
        const int b = chosen[n];
        if (a.held) {
            t.state = State::Held;
            t.text = heldText(a.sysid);
        } else if (b >= 0 && matchCount.value(b) > 1) {
            t.state = State::Uncertain;
            t.text = uncertainText(a.name);
        } else if (b >= 0 && conflictingBinding(bindings, b) >= 0) {
            // Review M1: two feeds on one address; neither is decoded.
            const int other = conflictingBinding(bindings, b);
            t.state = State::Uncertain;
            t.binding = b;
            t.text = conflictText(a.name, bindingName(bindings[other]), endpointOf(receiverUri(bindings[b])));
        } else if (b >= 0) {
            t.binding = b;
            const QString uri = receiverUri(bindings[b]);
            if (!bindings[b].hasHardwareId()) {
                t.note = sysidOnlyNote(a.sysid);
            }
            if (uri.isEmpty()) {
                t.state = State::NoFeed;
                t.text = noFeedText();
            } else if (freeSlots > 0) {
                t.state = a.active ? State::Main : State::Decode;
                t.uri = uri;
                t.text = a.active ? mainShownText() : QString();
                --freeSlots;
                ++out.decoded;
            } else {
                t.state = State::OverCap;
                t.text = overCapText(a.name, cap);
            }
        } else {
            switch (why[n]) {
            case Match::WaitingForId:
                t.state = State::Waiting;
                t.text = waitingText(a.name);
                break;
            case Match::Uncertain:
                t.state = State::Uncertain;
                t.text = uncertainText(a.name);
                break;
            case Match::OtherAircraft:
                t.state = State::OtherAircraft;
                t.text = otherAircraftText(a.sysid);
                break;
            default:
                t.state = State::NoFeed;
                t.text = noFeedText();
                break;
            }
        }
        // The active aircraft's own stream in the main view takes a slot too.
        if (a.active && (t.state == State::NoFeed || t.state == State::OtherAircraft) && freeSlots > 0) {
            --freeSlots;
            ++out.decoded;
        }
        out.tiles << t;
    }

    // The main view follows the active aircraft's own feed. With none active
    // (between a removal and the next active vehicle) it shows nothing.
    out.mainOverride = true;
    out.mainText = noActiveText();
    for (const Tile &t : std::as_const(out.tiles)) {
        if (!t.active) {
            continue;
        }
        out.mainText.clear();
        out.activeSysid = t.sysid;
        out.activeName = t.name;
        switch (t.state) {
        case State::Main:
            out.mainUri = t.uri;
            out.activeBinding = t.binding;
            break;
        case State::NoFeed:
        case State::OtherAircraft:
            // Not the saved source: in a swarm it belongs to no one aircraft.
            out.allowVehicleStream = true;
            out.mainText = noFeedMainText(t.name);
            break;
        default:
            out.mainText = t.text;
            break;
        }
        break;
    }
    return out;
}

bool learnHardwareIds(QList<Binding> &bindings, const QList<Aircraft> &aircraft, const Plan &p)
{
    bool changed = false;
    for (const Tile &t : p.tiles) {
        if (t.binding < 0 || t.binding >= bindings.size() || t.state == State::Held || t.state == State::Uncertain) {
            continue;
        }
        const auto it = std::find_if(aircraft.cbegin(), aircraft.cend(), [&t](const Aircraft &a) { return a.key == t.key; });
        if (it == aircraft.cend() || it->held) {
            continue;
        }
        Binding &b = bindings[t.binding];
        // Only add what is missing; a known ID is never replaced.
        if (b.uid.isEmpty() && !it->uid.isEmpty()) {
            b.uid = it->uid;
            changed = true;
        }
        if (b.uid2.isEmpty() && !it->uid2.isEmpty()) {
            b.uid2 = it->uid2;
            changed = true;
        }
        if (b.sysid != it->sysid) {     // matched by hardware ID under a new system ID
            b.sysid = it->sysid;
            changed = true;
        }
    }
    return changed;
}

QString heldText(int sysid)
{
    return tr("Feed held: two aircraft report system ID %1").arg(sysid);
}

QString overCapText(const QString &name, int cap)
{
    return tr("%1: not decoded, over the %2 feed limit").arg(name).arg(cap);
}

QString waitingText(const QString &name)
{
    return tr("Feed waiting: %1 has not reported its hardware ID yet").arg(name);
}

QString uncertainText(const QString &name)
{
    return tr("Feed held: cannot confirm %1 is the bound aircraft").arg(name);
}

QString otherAircraftText(int sysid)
{
    return tr("No feed: the feed bound on system ID %1 belongs to an aircraft with another hardware ID").arg(sysid);
}

QString noFeedText()
{
    return tr("No feed bound");
}

QString mainShownText()
{
    return tr("Shown in the main view");
}

QString noFeedMainText(const QString &name)
{
    return tr("No feed bound to %1").arg(name);
}

QString noActiveText()
{
    return tr("No active aircraft");
}

QString conflictText(const QString &name, const QString &otherName, const Endpoint &endpoint)
{
    return tr("Feed held: %1's feed and %2's feed use the same address (%3). Change one in Video settings.")
        .arg(name, otherName, endpointText(endpoint));
}

QString addressTakenText(const QString &otherName, const Endpoint &endpoint)
{
    return tr("%1's feed already uses this address (%2). Two feeds cannot share it.").arg(otherName, endpointText(endpoint));
}

QString streamRefusedText(const QString &activeName, const QString &otherName)
{
    return tr("%1's stream uses the port bound to %2, so it is not shown").arg(activeName, otherName);
}

QString savedSourceHeldText(const QString &name, const QString &otherName)
{
    return tr("No video for %1: the saved video source uses the address bound to %2, which is not connected").arg(name, otherName);
}

QString sysidOnlyNote(int sysid)
{
    return tr("Bound by system ID %1 only, no hardware ID reported").arg(sysid);
}

} // namespace SwarmFeed
