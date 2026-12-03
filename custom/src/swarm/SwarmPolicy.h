/****************************************************************************
 *
 * RotorLab GC (G116): swarm control, the rules and the words.
 *
 * Pure functions with no Vehicle, link or UI, so each rule is tested on its
 * own. SwarmControl applies them to the connected aircraft.
 *
 * Wording rule (decision 613): guidance, never authorization. Nothing here
 * says an operation is permitted, and GC adds no gate on how many aircraft
 * one pilot flies.
 *
 ****************************************************************************/

#pragma once

#include <functional>

#include <QtCore/QList>
#include <QtCore/QString>
#include <QtCore/QStringList>

namespace Swarm {

// ---------------------------------------------------------------- naming (5)

/// Where an aircraft's one name can come from, in the order they are tried.
struct NameSources {
    int     sysid = 0;
    QString registryCallsign;   ///< the station's Fleet registry (TAK page) callsign
    QString assetName;          ///< resolved RotorLab registry asset name (AirframeResolver)
    QString tail;               ///< the station's Fleet registry tail number
    QString takPrefix;          ///< this station's TAK callsign prefix (G47)
};

/// The name an aircraft asks for: the registry callsign the operator gave it,
/// else its resolved asset name, else its tail, else `<PREFIX>-<sysid>` as in
/// G47 (ALPHA-2), else "Vehicle <sysid>" when the station has no prefix.
/// Unchecked: chooseName decides whether it may be used.
QString resolveName(const NameSources &sources);

/// `<PREFIX>-<sysid>`, or "Vehicle <sysid>" when the station has no prefix.
QString fallbackName(const NameSources &sources);

struct NameChoice {
    QString name;
    QString note;       ///< why the asked-for name is not used, or empty
};

/// The name shown and published to TAK (G116 M4). The asked-for name is used
/// only when TAK addressing could take it as this aircraft's name
/// (TakPolicy::fleetCallsignNameable with this station's prefix: not
/// PREFIX-N shaped, not digits only, no reserved word) and no other connected
/// aircraft asks for the same name. Otherwise `<PREFIX>-<sysid>`, with a note.
NameChoice chooseName(const NameSources &self, const QList<NameSources> &others);

/// The resolved RotorLab asset name for a sysid, or empty. Set by the app
/// (CustomPlugin) to ask the RotorLab Connector; empty when unset.
using AssetNameLookup = std::function<QString(int sysid)>;
void setAssetNameLookup(AssetNameLookup lookup);
QString lookupAssetName(int sysid);

// -------------------------------------------------------------- strip (1)

/// The strip shows only with two or more aircraft, so a single-vehicle Fly
/// view is unchanged.
inline bool stripVisible(int connectedCount) { return connectedCount >= 2; }

/// "Link 4 s" once the link is quiet for kLinkAgeShowMs, "Link lost 12 s"
/// once QGC calls the link lost; empty while the link is current.
QString linkAgeText(qint64 ageMs, bool communicationLost);

/// A link quiet longer than this, or one QGC reports lost, is stale: no
/// command goes to that aircraft. Matches QGC's own comm-lost limit.
constexpr qint64 kStaleLinkMs   = 3500;
constexpr qint64 kLinkAgeShowMs = 2000;

// --------------------------------------------------------- targets (2, 3)

enum class Verb { Rtl, Land, Hold, Arm, Disarm, StartMission };
enum class Scope { Active, Selected, All };

/// "Return to launch", "Land", "Hold", "Arm", "Disarm", "Start mission".
QString verbTitle(Verb verb);
bool verbFromName(const QString &name, Verb &verb);
bool scopeFromName(const QString &name, Scope &scope);

/// The target line every confirmation starts with:
///   one aircraft            "Return to launch: ALPHA-2"
///   several                 "Return to launch: 3 aircraft (ALPHA-1, ALPHA-2, ALPHA-4)"
/// With two or more aircraft connected and a single target, the line also
/// says the others are left alone:
///   "Land: ALPHA-2 only. 2 other aircraft are flying."
QString targetLine(const QString &title, const QStringList &names,
                   int otherConnected, int otherFlying);

// ------------------------------------------------- group arm (3), results

/// Group arm takes two separate confirmations. The plan moves only forward:
/// Prepared -> FirstConfirmed -> Sent. Any other order is refused.
class ArmConsent
{
public:
    enum class Step { Prepared, FirstConfirmed, Sent };
    /// First slide. True when it moved the plan on.
    bool confirmFirst();
    /// Second slide. True only straight after the first.
    bool confirmSecond();
    Step step() const { return _step; }
private:
    Step _step = Step::Prepared;
};

/// Whether a verb needs the second confirmation for this many targets.
inline bool needsSecondConfirmation(Verb verb, int targetCount)
{
    return verb == Verb::Arm && targetCount >= 2;
}

enum class Outcome { Waiting, Accepted, Refused, NoAnswer, NotSent, AlreadyThere, SentEveryLink };

/// RTL, LAND and HOLD: while two aircraft share a system ID these go on every
/// link of it, so both aircraft get them (R1). Every other verb is held.
inline bool isRecoveryVerb(Verb verb)
{
    return verb == Verb::Rtl || verb == Verb::Land || verb == Verb::Hold;
}

/// "Return to launch goes to every aircraft on system ID 2 (links Radio A, Radio B)."
QString everyLinkLine(const QString &title, int sysid, const QStringList &links);

/// "accepted", "refused", "no answer", "not sent", "already in that state",
/// "waiting for an answer".
QString outcomeWord(Outcome outcome);

/// Map a COMMAND_ACK as QGC reports it (Vehicle::mavCommandResult) to an
/// outcome. IN_PROGRESS keeps waiting.
Outcome outcomeForAck(int mavResult, bool noResponse);

// ---------------------------------------------------------- failsafes (4)

/// A configured failsafe action as read from the aircraft's own parameters.
struct FailsafeReading {
    QString what;           ///< "link loss", "low battery", "critical battery"
    QString param;          ///< the parameter it came from, empty when not reported
    QString value;          ///< the parameter's own enum text or value
};

/// The parameters each autopilot reports its failsafe actions in, in the
/// order tried: ArduPilot FS_GCS_ENABLE (FS_GCS_ENABL on Plane),
/// BATT_FS_LOW_ACT, BATT_FS_CRT_ACT; PX4 NAV_DLL_ACT, COM_LOW_BAT_ACT.
struct FailsafeParam { QString what; QStringList candidates; };
QList<FailsafeParam> failsafeParams(bool px4, bool ardupilot);

/// "ALPHA-2: link loss Return mode (NAV_DLL_ACT); low battery not reported"
QString failsafeLine(const QString &name, const QList<FailsafeReading> &readings);

// ------------------------------------------------------------- alerts (4)

enum class AlertKind { LinkLost, LinkRegained, BatteryLow, BatteryCritical,
                       ModeChangedOnItsOwn, DisarmedInFlight, Landing, Landed,
                       DuplicateSysid, DuplicateCleared, ActiveReplaced };

QString alertText(AlertKind kind, const QString &name, const QString &detail = QString());

/// Battery level from QGC's battery facts: MAV_BATTERY_CHARGE_STATE when the
/// aircraft reports one, else the percent against the station's low level.
/// 0 normal, 1 low, 2 critical.
int batteryLevel(int chargeState, double percent, double lowPercent);

/// Disarm in flight (G116 M5), decided from the state just before the disarm:
/// the aircraft was flying then (`flyingBefore`: flying, or flying within the
/// last kFlyingRecentMs, since ArduPilot clears flying in the same heartbeat
/// before the armed state), and its height above home was above
/// kInFlightHeightM when known.
constexpr qint64 kFlyingRecentMs  = 3000;
constexpr double kInFlightHeightM = 5.0;
bool disarmedInFlight(bool flyingBefore, double heightAboveHomeM);

/// A mode change counts as the aircraft's own when GC asked for no mode
/// change on it within this window.
constexpr qint64 kOwnModeChangeWindowMs = 10000;

/// GC is about to command `sysid` (guided actions, group commands, TAK
/// markers through Guided::dispatch). Milliseconds since the epoch.
void noteGcCommand(int sysid, qint64 nowMs);
qint64 lastGcCommandMs(int sysid);
inline bool modeChangeWasOwn(qint64 lastGcRequestMs, qint64 nowMs)
{
    return lastGcRequestMs <= 0 || (nowMs - lastGcRequestMs) > kOwnModeChangeWindowMs;
}

} // namespace Swarm
