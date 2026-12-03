/****************************************************************************
 *
 * RotorLab GC (G116): two aircraft on one MAVLink system ID.
 *
 ****************************************************************************/

#include "SysidLinkGuard.h"

#include <QtCore/QCoreApplication>

SysidLinkGuard::Same SysidLinkGuard::sameHardware(const QString &uidA, const QString &uid2A,
                                                  const QString &uidB, const QString &uid2B)
{
    if (!uid2A.isEmpty() && !uid2B.isEmpty()) {
        return uid2A.compare(uid2B, Qt::CaseInsensitive) == 0 ? Same::Yes : Same::No;
    }
    if (!uidA.isEmpty() && !uidB.isEmpty()) {
        return uidA.compare(uidB, Qt::CaseInsensitive) == 0 ? Same::Yes : Same::No;
    }
    return Same::Unknown;   // uid on one link, uid2 on the other: not judged
}

void SysidLinkGuard::observeHeartbeat(quintptr linkKey, const QString &linkName, int sysid,
                                      int autopilot, int type, qint64 nowMs)
{
    SysidState &s = _bySysid[sysid];
    LinkState &l = s.links[linkKey];
    l.name = linkName;
    l.lastMs = nowMs;
    const int kind = (autopilot << 8) | (type & 0xff);
    l.kinds.append(qMakePair(nowMs, kind));
    while (!l.kinds.isEmpty() && (nowMs - l.kinds.first().first) > kKindWindowMs) {
        l.kinds.removeFirst();
    }
    if (!s.originSet) {
        s.originSet = true;
        s.originLink = linkKey;     // the link that brought the vehicle in
    }
    if (s.originLink == linkKey && s.originKinds.size() < 16) {
        s.originKinds.insert(kind);
    }
}

void SysidLinkGuard::observeHardwareId(quintptr linkKey, int sysid, const QString &uid, const QString &uid2)
{
    auto it = _bySysid.find(sysid);
    if (it == _bySysid.end()) {
        return;
    }
    auto l = it->links.find(linkKey);
    if (l == it->links.end()) {
        return;
    }
    if (!uid.isEmpty()) {
        l->uid = uid;
    }
    if (!uid2.isEmpty()) {
        l->uid2 = uid2;
    }
    if (it->originSet && it->originLink == linkKey) {
        if (it->originUid.isEmpty()) {
            it->originUid = l->uid;
        }
        if (it->originUid2.isEmpty()) {
            it->originUid2 = l->uid2;
        }
    }
}

bool SysidLinkGuard::takeIdRequest(quintptr linkKey, int sysid, qint64 nowMs)
{
    auto it = _bySysid.find(sysid);
    if (it == _bySysid.end()) {
        return false;
    }
    int recent = 0;
    for (auto l = it->links.constBegin(); l != it->links.constEnd(); ++l) {
        if ((nowMs - l->lastMs) <= kRecentMs) {
            ++recent;
        }
    }
    if (recent < 2) {
        return false;     // one link: nothing to compare, nothing extra sent
    }
    auto l = it->links.find(linkKey);
    if (l == it->links.end() || !l->uid.isEmpty() || !l->uid2.isEmpty() || l->idRequests >= kMaxIdRequests
        || (l->lastIdRequestMs != 0 && (nowMs - l->lastIdRequestMs) < kIdRequestEveryMs)) {
        return false;
    }
    l->lastIdRequestMs = nowMs;
    ++l->idRequests;
    return true;
}

QSet<int> SysidLinkGuard::_recentKinds(const LinkState &l, qint64 nowMs)
{
    QSet<int> kinds;
    for (const auto &k : l.kinds) {
        if ((nowMs - k.first) <= kKindWindowMs) {
            kinds.insert(k.second);
        }
    }
    return kinds;
}

SysidLinkGuard::Same SysidLinkGuard::_sameAircraft(const LinkState &a, const LinkState &b, qint64 nowMs)
{
    const Same ids = sameHardware(a.uid, a.uid2, b.uid, b.uid2);
    if (ids != Same::Unknown) {
        return ids;
    }
    const QSet<int> kindsA = _recentKinds(a, nowMs);
    const QSet<int> kindsB = _recentKinds(b, nowMs);
    if (!kindsA.isEmpty() && !kindsB.isEmpty() && !kindsA.intersects(kindsB)) {
        return Same::No;
    }
    return Same::Unknown;
}

SysidLinkGuard::Same SysidLinkGuard::_isOrigin(const SysidState &s, quintptr key, const LinkState &l, qint64 nowMs)
{
    if (s.originSet && s.originLink != 0 && key == s.originLink) {
        return Same::Yes;
    }
    const Same ids = sameHardware(s.originUid, s.originUid2, l.uid, l.uid2);
    if (ids != Same::Unknown) {
        return ids;
    }
    const QSet<int> kinds = _recentKinds(l, nowMs);
    if (!kinds.isEmpty() && !s.originKinds.isEmpty() && !kinds.intersects(s.originKinds)) {
        return Same::No;
    }
    return Same::Unknown;
}

SysidLinkGuard::Duplicate SysidLinkGuard::duplicate(int sysid, qint64 nowMs) const
{
    Duplicate out;
    const auto it = _bySysid.constFind(sysid);
    if (it == _bySysid.constEnd()) {
        return out;
    }
    QList<QPair<quintptr, const LinkState *>> recent;
    for (auto l = it->links.constBegin(); l != it->links.constEnd(); ++l) {
        if ((nowMs - l->lastMs) <= kRecentMs) {
            recent << qMakePair(l.key(), &l.value());
        }
    }
    const auto found = [&out](const QString &a, const QString &b) {
        out.found = true;
        // A stable order, so the message does not flip between links.
        out.linkA = a < b ? a : b;
        out.linkB = a < b ? b : a;
    };
    for (int i = 0; i < recent.size(); ++i) {
        for (int j = i + 1; j < recent.size(); ++j) {
            if (_sameAircraft(*recent.at(i).second, *recent.at(j).second, nowMs) == Same::No) {
                found(recent.at(i).second->name, recent.at(j).second->name);
                return out;
            }
        }
    }
    // Against the aircraft GC knew first, heard recently or not (R2).
    for (const auto &r : recent) {
        if (_isOrigin(*it, r.first, *r.second, nowMs) == Same::No) {
            const QString originName = it->links.contains(it->originLink)
                ? it->links.value(it->originLink).name
                : QCoreApplication::translate("SysidLinkGuard", "the first link");
            found(originName, r.second->name);
            return out;
        }
    }
    return out;
}

bool SysidLinkGuard::updateHold(int sysid, qint64 nowMs)
{
    auto it = _bySysid.find(sysid);
    if (it == _bySysid.end()) {
        return false;
    }
    const bool wasHeld = it->held;
    const QString wasText = it->text;

    bool originRecent = false;
    bool allOrigin = true;
    bool anyRecent = false;
    bool anyNotOrigin = false;
    for (auto l = it->links.constBegin(); l != it->links.constEnd(); ++l) {
        if ((nowMs - l->lastMs) > kRecentMs) {
            continue;
        }
        anyRecent = true;
        const Same o = _isOrigin(*it, l.key(), l.value(), nowMs);
        if (o != Same::Yes) {
            allOrigin = false;
        }
        if (o == Same::No) {
            anyNotOrigin = true;
        }
        if (it->originLink != 0 && l.key() == it->originLink) {
            originRecent = true;
        }
    }

    const Duplicate d = duplicate(sysid, nowMs);
    if (d.found) {
        it->held = true;
        it->text = (originRecent || !anyNotOrigin) ? duplicateText(sysid, d.linkA, d.linkB) : newcomerText(sysid);
    } else if (it->held) {
        // The hold ends only when every link still heard is the aircraft GC
        // knew first (R2).
        if (anyRecent && allOrigin) {
            it->held = false;
            it->text = clearedText(sysid);
        } else {
            it->text = anyNotOrigin ? newcomerText(sysid) : unconfirmedText(sysid);
        }
    }
    return it->held != wasHeld || it->text != wasText;
}

bool SysidLinkGuard::held(int sysid) const
{
    const auto it = _bySysid.constFind(sysid);
    return it != _bySysid.constEnd() && it->held;
}

QString SysidLinkGuard::holdText(int sysid) const
{
    const auto it = _bySysid.constFind(sysid);
    return it != _bySysid.constEnd() ? it->text : QString();
}

QList<quintptr> SysidLinkGuard::links(int sysid) const
{
    const auto it = _bySysid.constFind(sysid);
    return it != _bySysid.constEnd() ? it->links.keys() : QList<quintptr>();
}

QList<quintptr> SysidLinkGuard::freshLinks(int sysid, qint64 nowMs, qint64 maxAgeMs) const
{
    QList<quintptr> out;
    const auto it = _bySysid.constFind(sysid);
    if (it == _bySysid.constEnd()) {
        return out;
    }
    for (auto l = it->links.constBegin(); l != it->links.constEnd(); ++l) {
        if (l->lastMs > 0 && (nowMs - l->lastMs) <= maxAgeMs) {
            out << l.key();
        }
    }
    return out;
}

SysidLinkGuard::Identity SysidLinkGuard::identity(int sysid) const
{
    Identity id;
    const auto it = _bySysid.constFind(sysid);
    if (it == _bySysid.constEnd()) {
        return id;
    }
    id.links = it->links.keys();
    id.uid = it->originUid;
    id.uid2 = it->originUid2;
    for (auto l = it->links.constBegin(); l != it->links.constEnd(); ++l) {
        if (id.uid.isEmpty()) {
            id.uid = l->uid;
        }
        if (id.uid2.isEmpty()) {
            id.uid2 = l->uid2;
        }
    }
    return id;
}

bool SysidLinkGuard::sameIdentity(const Identity &a, const Identity &b)
{
    for (const quintptr key : a.links) {
        if (b.links.contains(key)) {
            return true;
        }
    }
    return sameHardware(a.uid, a.uid2, b.uid, b.uid2) == Same::Yes;
}

QString SysidLinkGuard::linkName(int sysid, quintptr linkKey) const
{
    const auto it = _bySysid.constFind(sysid);
    return it != _bySysid.constEnd() ? it->links.value(linkKey).name : QString();
}

void SysidLinkGuard::forgetSysid(int sysid)
{
    _bySysid.remove(sysid);
}

void SysidLinkGuard::forgetLink(quintptr linkKey)
{
    for (auto it = _bySysid.begin(); it != _bySysid.end(); ++it) {
        it->links.remove(linkKey);
        if (it->originLink == linkKey) {
            it->originLink = 0;     // the origin's types and IDs are kept
        }
    }
}

QString SysidLinkGuard::duplicateText(int sysid, const QString &linkA, const QString &linkB)
{
    return QCoreApplication::translate("SysidLinkGuard",
               "Two aircraft are using system ID %1 (links: %2, %3). "
               "GC holds commands to system ID %1 until only one aircraft uses it. "
               "Return to launch, Land and Hold go to every aircraft on system ID %1.")
        .arg(sysid).arg(linkA, linkB);
}

QString SysidLinkGuard::newcomerText(int sysid)
{
    return QCoreApplication::translate("SysidLinkGuard",
               "The aircraft now on system ID %1 is not the one this station was flying. "
               "GC holds commands to system ID %1. Return to launch, Land and Hold go to every "
               "aircraft on system ID %1.")
        .arg(sysid);
}

QString SysidLinkGuard::unconfirmedText(int sysid)
{
    return QCoreApplication::translate("SysidLinkGuard",
               "GC cannot confirm that the aircraft now on system ID %1 is the one this station was "
               "flying. GC holds commands to system ID %1. Return to launch, Land and Hold go to every "
               "aircraft on system ID %1.")
        .arg(sysid);
}

QString SysidLinkGuard::clearedText(int sysid)
{
    return QCoreApplication::translate("SysidLinkGuard",
               "Only the aircraft this station was flying is using system ID %1 now. "
               "GC sends commands to it again.")
        .arg(sysid);
}

QString SysidLinkGuard::goneText(int sysid)
{
    return QCoreApplication::translate("SysidLinkGuard",
               "System ID %1 is no longer connected.").arg(sysid);
}

QString SysidLinkGuard::holdReason(int sysid)
{
    return QCoreApplication::translate("SysidLinkGuard",
               "two aircraft are using system ID %1; commands to it are held").arg(sysid);
}
