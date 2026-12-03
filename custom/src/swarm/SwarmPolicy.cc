/****************************************************************************
 *
 * RotorLab GC (G116): swarm control, the rules and the words.
 *
 ****************************************************************************/

#include "SwarmPolicy.h"

#include <cmath>

#include <QtCore/QCoreApplication>
#include <QtCore/QHash>

#include "MAVLinkLib.h"
#include "tak/TakCommand.h"
#include "tak/TakPolicy.h"

namespace {

QString tr(const char *text)
{
    return QCoreApplication::translate("Swarm", text);
}

QHash<int, qint64> &_gcCommandMs()
{
    static QHash<int, qint64> map;
    return map;
}

Swarm::AssetNameLookup &_assetLookup()
{
    static Swarm::AssetNameLookup lookup;
    return lookup;
}

} // namespace

namespace Swarm {

// ---------------------------------------------------------------- naming

QString resolveName(const NameSources &s)
{
    const QString callsign = s.registryCallsign.trimmed();
    if (!callsign.isEmpty()) {
        return callsign;
    }
    const QString asset = s.assetName.trimmed();
    if (!asset.isEmpty()) {
        return asset;
    }
    const QString tail = s.tail.trimmed();
    if (!tail.isEmpty()) {
        return tail;
    }
    return fallbackName(s);
}

QString fallbackName(const NameSources &s)
{
    const QString prefix = s.takPrefix.trimmed();
    if (!prefix.isEmpty()) {
        return QStringLiteral("%1-%2").arg(prefix).arg(s.sysid);
    }
    return tr("Vehicle %1").arg(s.sysid);
}

namespace {

QString askedFor(const NameSources &s)
{
    for (const QString &n : { s.registryCallsign, s.assetName, s.tail }) {
        const QString t = n.trimmed();
        if (!t.isEmpty()) {
            return t;
        }
    }
    return QString();
}

} // namespace

NameChoice chooseName(const NameSources &self, const QList<NameSources> &others)
{
    NameChoice out;
    const QString fallback = fallbackName(self);
    const QString asked = askedFor(self);
    if (asked.isEmpty()) {
        out.name = fallback;
        return out;
    }
    if (!TakPolicy::fleetCallsignNameable(asked, self.takPrefix)) {
        out.name = fallback;
        out.note = tr("\"%1\" is not used: in TAK it could read as another aircraft's address.").arg(asked);
        return out;
    }
    const QString key = Tak::normalizeName(asked);
    for (const NameSources &o : others) {
        if (o.sysid == self.sysid) {
            continue;
        }
        const QString theirs = askedFor(o);
        if (!theirs.isEmpty() && Tak::normalizeName(theirs) == key) {
            out.name = fallback;
            out.note = tr("\"%1\" is not used: another aircraft has the same name.").arg(asked);
            return out;
        }
    }
    out.name = asked;
    return out;
}

void setAssetNameLookup(AssetNameLookup lookup)
{
    _assetLookup() = std::move(lookup);
}

QString lookupAssetName(int sysid)
{
    const AssetNameLookup &lookup = _assetLookup();
    return lookup ? lookup(sysid) : QString();
}

// ---------------------------------------------------------------- strip

QString linkAgeText(qint64 ageMs, bool communicationLost)
{
    const qint64 seconds = qMax<qint64>(0, ageMs / 1000);
    if (communicationLost) {
        return tr("Link lost %1 s").arg(seconds);
    }
    if (ageMs >= kLinkAgeShowMs) {
        return tr("Link %1 s").arg(seconds);
    }
    return QString();
}

// ---------------------------------------------------------------- targets

QString verbTitle(Verb verb)
{
    switch (verb) {
    case Verb::Rtl:          return tr("Return to launch");
    case Verb::Land:         return tr("Land");
    case Verb::Hold:         return tr("Hold");
    case Verb::Arm:          return tr("Arm");
    case Verb::Disarm:       return tr("Disarm");
    case Verb::StartMission: return tr("Start mission");
    }
    return QString();
}

bool verbFromName(const QString &name, Verb &verb)
{
    const QString n = name.trimmed().toLower();
    if (n == QLatin1String("rtl"))          { verb = Verb::Rtl;          return true; }
    if (n == QLatin1String("land"))         { verb = Verb::Land;         return true; }
    if (n == QLatin1String("hold"))         { verb = Verb::Hold;         return true; }
    if (n == QLatin1String("arm"))          { verb = Verb::Arm;          return true; }
    if (n == QLatin1String("disarm"))       { verb = Verb::Disarm;       return true; }
    if (n == QLatin1String("startmission")) { verb = Verb::StartMission; return true; }
    return false;
}

bool scopeFromName(const QString &name, Scope &scope)
{
    const QString n = name.trimmed().toLower();
    if (n == QLatin1String("active"))   { scope = Scope::Active;   return true; }
    if (n == QLatin1String("selected")) { scope = Scope::Selected; return true; }
    if (n == QLatin1String("all"))      { scope = Scope::All;      return true; }
    return false;
}

QString targetLine(const QString &title, const QStringList &names,
                   int otherConnected, int otherFlying)
{
    if (names.isEmpty()) {
        return tr("%1: no aircraft").arg(title);
    }
    if (names.size() > 1) {
        return tr("%1: %2 aircraft (%3)").arg(title).arg(names.size()).arg(names.join(QStringLiteral(", ")));
    }
    if (otherConnected <= 0) {
        return tr("%1: %2").arg(title, names.first());
    }
    QString others;
    if (otherFlying > 0) {
        others = (otherFlying == 1) ? tr("1 other aircraft is flying.")
                                    : tr("%1 other aircraft are flying.").arg(otherFlying);
    } else {
        others = (otherConnected == 1) ? tr("1 other aircraft is connected and not flying.")
                                       : tr("%1 other aircraft are connected and not flying.").arg(otherConnected);
    }
    return tr("%1: %2 only. %3").arg(title, names.first(), others);
}

// ---------------------------------------------------------------- consent

bool ArmConsent::confirmFirst()
{
    if (_step != Step::Prepared) {
        return false;
    }
    _step = Step::FirstConfirmed;
    return true;
}

bool ArmConsent::confirmSecond()
{
    if (_step != Step::FirstConfirmed) {
        return false;
    }
    _step = Step::Sent;
    return true;
}

QString everyLinkLine(const QString &title, int sysid, const QStringList &links)
{
    if (links.isEmpty()) {
        return tr("%1 goes to every aircraft on system ID %2.").arg(title).arg(sysid);
    }
    return tr("%1 goes to every aircraft on system ID %2 (links %3).")
        .arg(title).arg(sysid).arg(links.join(QStringLiteral(", ")));
}

QString outcomeWord(Outcome outcome)
{
    switch (outcome) {
    case Outcome::Waiting:      return tr("waiting for an answer");
    case Outcome::Accepted:     return tr("accepted");
    case Outcome::Refused:      return tr("refused");
    case Outcome::NoAnswer:     return tr("no answer");
    case Outcome::NotSent:      return tr("not sent");
    case Outcome::AlreadyThere: return tr("already in that state");
    case Outcome::SentEveryLink: return tr("sent on every link of its system ID");
    }
    return QString();
}

Outcome outcomeForAck(int mavResult, bool noResponse)
{
    if (noResponse) {
        return Outcome::NoAnswer;
    }
    switch (mavResult) {
    case MAV_RESULT_ACCEPTED:
        return Outcome::Accepted;
    case MAV_RESULT_IN_PROGRESS:
        return Outcome::Waiting;
    default:
        return Outcome::Refused;
    }
}

// ---------------------------------------------------------------- failsafes

QList<FailsafeParam> failsafeParams(bool px4, bool ardupilot)
{
    QList<FailsafeParam> out;
    if (px4) {
        out << FailsafeParam{ tr("link loss"),   { QStringLiteral("NAV_DLL_ACT") } };
        out << FailsafeParam{ tr("low battery"), { QStringLiteral("COM_LOW_BAT_ACT") } };
    } else if (ardupilot) {
        out << FailsafeParam{ tr("link loss"),        { QStringLiteral("FS_GCS_ENABLE"), QStringLiteral("FS_GCS_ENABL") } };
        out << FailsafeParam{ tr("low battery"),      { QStringLiteral("BATT_FS_LOW_ACT") } };
        out << FailsafeParam{ tr("critical battery"), { QStringLiteral("BATT_FS_CRT_ACT") } };
    } else {
        out << FailsafeParam{ tr("link loss"),   {} };
        out << FailsafeParam{ tr("low battery"), {} };
    }
    return out;
}

QString failsafeLine(const QString &name, const QList<FailsafeReading> &readings)
{
    QStringList parts;
    for (const FailsafeReading &r : readings) {
        if (r.param.isEmpty()) {
            parts << tr("%1 not reported").arg(r.what);
        } else {
            parts << tr("%1 %2 (%3)").arg(r.what, r.value, r.param);
        }
    }
    return tr("%1 failsafe: %2").arg(name, parts.join(QStringLiteral("; ")));
}

// ---------------------------------------------------------------- alerts

QString alertText(AlertKind kind, const QString &name, const QString &detail)
{
    switch (kind) {
    case AlertKind::LinkLost:
        return tr("%1: link lost.").arg(name);
    case AlertKind::LinkRegained:
        return tr("%1: link back.").arg(name);
    case AlertKind::BatteryLow:
        return detail.isEmpty() ? tr("%1: battery low.").arg(name)
                                : tr("%1: battery low, %2.").arg(name, detail);
    case AlertKind::BatteryCritical:
        return detail.isEmpty() ? tr("%1: battery critical.").arg(name)
                                : tr("%1: battery critical, %2.").arg(name, detail);
    case AlertKind::ModeChangedOnItsOwn:
        return tr("%1 is now in %2. This change did not come from GC.").arg(name, detail);
    case AlertKind::DisarmedInFlight:
        return tr("%1 disarmed in flight.").arg(name);
    case AlertKind::Landing:
        return tr("%1 is landing.").arg(name);
    case AlertKind::Landed:
        return tr("%1 has landed.").arg(name);
    case AlertKind::DuplicateSysid:
    case AlertKind::DuplicateCleared:
        return detail;      // the full text from SysidLinkGuard
    case AlertKind::ActiveReplaced:
        return tr("Active aircraft is now %1. %2 was removed. Joystick and RC override output "
                  "is held until you confirm %1.").arg(name, detail);
    }
    return QString();
}

void noteGcCommand(int sysid, qint64 nowMs)
{
    _gcCommandMs().insert(sysid, nowMs);
}

qint64 lastGcCommandMs(int sysid)
{
    return _gcCommandMs().value(sysid, 0);
}

bool disarmedInFlight(bool flyingBefore, double heightAboveHomeM)
{
    if (!flyingBefore) {
        return false;
    }
    return !std::isfinite(heightAboveHomeM) || heightAboveHomeM > kInFlightHeightM;
}

int batteryLevel(int chargeState, double percent, double lowPercent)
{
    switch (chargeState) {
    case MAV_BATTERY_CHARGE_STATE_LOW:
        return 1;
    case MAV_BATTERY_CHARGE_STATE_CRITICAL:
    case MAV_BATTERY_CHARGE_STATE_EMERGENCY:
    case MAV_BATTERY_CHARGE_STATE_FAILED:
        return 2;
    case MAV_BATTERY_CHARGE_STATE_UNDEFINED:
        break;
    default:
        return 0;   // the aircraft reports its own state: OK, charging, unhealthy
    }
    // No charge state reported: the percent against the station's own low
    // level. Zero is what QGC holds before any battery report, so it is not read.
    if (!std::isfinite(percent) || percent <= 0.0 || percent > 100.0 || lowPercent <= 0.0) {
        return 0;
    }
    return percent <= lowPercent ? 1 : 0;
}

} // namespace Swarm
