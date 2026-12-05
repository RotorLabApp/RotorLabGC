/****************************************************************************
 *
 * RotorLab GC (G117): swarm planning, the rules and the words.
 *
 * Pure functions with no Vehicle, link or UI, so each rule is tested on its
 * own. SwarmPlanning applies them to the connected aircraft.
 *
 * Wording rule (decision 613): guidance, never authorization. A spacing
 * result is a warning about the paths in the plans. Timing is not known from
 * a plan, so no text says the aircraft will or will not meet, and nothing
 * here says a plan or an operation is permitted.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QString>
#include <QtCore/QStringList>

namespace SwarmPlan {

// ------------------------------------------------------- the group seam (6)

/// One leg of a group: a slot label, its plan, and the sortie it flies under
/// when the server knows one. Each leg stays an ordinary single-vehicle plan
/// (decision 846).
struct Leg {
    QString     slotLabel;
    QString     planName;
    QJsonObject plan;
    QString     sortieId;       ///< empty until the group pull fills it
};

/// A source of N legs. Today SwarmPlanning feeds it from the crew's own rows;
/// the later group pull from the server (RotorLab 3.32.0) will be a second
/// source. A leg from any source is still assigned to an aircraft by hand.
class LegSource
{
public:
    virtual ~LegSource() = default;
    virtual QList<Leg> legs() const = 0;
};

// ---------------------------------------------------------- assignment (1)

/// What a `.plan` says about itself.
struct PlanInfo {
    bool    ok = false;
    QString error;              ///< why it cannot be used, when !ok
    int     firmware = 0;       ///< MAV_AUTOPILOT the plan was made for
    int     vehicleType = 0;    ///< MAV_TYPE the plan was made for
};

/// Read a native QGC `.plan` object (the inner object, not a server envelope).
PlanInfo readPlan(const QJsonObject &plan);

/// Empty when a plan made for (planFirmware, planVehicleType) may go to an
/// aircraft of (vehicleFirmware, vehicleType), by the same rule as QGC's own
/// upload (firmware class and vehicle class; a VTOL plan on a VTOL-capable
/// plane). Otherwise the plain warning, e.g.
/// "Plan is for a PX4 fixed wing; ALPHA-2 is a PX4 multi-rotor. Not uploaded until the plan is changed."
QString typeMismatch(const QString &aircraftName, int planFirmware, int planVehicleType,
                     int vehicleFirmware, int vehicleType, bool vehicleVtolCapable);

// --------------------------------------------------------------- upload (2)

enum class Upload { None, Uploading, Uploaded, Refused, NoAnswer, Failed, NotSent };

/// "not uploaded", "uploading", "uploaded", "refused", "no answer", "failed", "not sent".
QString uploadWord(Upload upload);

/// "Uploading to ALPHA-2"
QString uploadingText(const QString &aircraftName);

// -------------------------------------------------------- summary gate (3)

/// Start stays unavailable until the crew has opened the upload summary since
/// the last change to any assignment or upload.
class SummaryGate
{
public:
    /// An assignment or an upload result changed.
    void changed() { ++_changes; }
    /// The crew opened (or read again) the summary as it is now.
    void read() { _readAt = _changes; _everRead = true; }
    /// True only when the summary was read after the last change.
    bool current() const { return _everRead && _readAt == _changes; }
    quint64 generation() const { return _changes; }
private:
    quint64 _changes = 0;
    quint64 _readAt = 0;
    bool    _everRead = false;
};

// -------------------------------------------------------------- spacing (4)

/// One mission item as sent, numbered as the Plan view numbers it (the
/// planned home is 0, the first item after it is 1).
struct Item {
    int    seq = 0;
    int    command = 0;     ///< MAV_CMD
    int    frame = 0;       ///< MAV_FRAME
    double lat = 0;
    double lon = 0;
    double alt = 0;
};

/// The commands an aircraft flies to or through: they make the path.
bool isPathCommand(int command);

/// One aircraft's uploaded plan and its home.
struct Track {
    QString     name;
    QList<Item> items;
    bool        homeValid = false;  ///< home latitude and longitude known
    double      homeLat = 0;
    double      homeLon = 0;
    double      homeAltAmsl = 0;    ///< NaN when the home altitude is not known
};

struct Limits {
    double horizontalM = 30.0;
    double verticalM   = 15.0;
};

constexpr double kDefaultHorizontalM = 30.0;
constexpr double kDefaultVerticalM   = 15.0;

struct Finding {
    enum class Kind { Close, SharedTakeoff, NotChecked, ReturnNotChecked };
    Kind    kind = Kind::Close;
    int     a = -1;                 ///< index into the tracks
    int     b = -1;
    double  horizontalM = 0;
    double  verticalM = 0;
    int     nearSeq = 0;            ///< near this item of track a (Close)
    QString text;
};

/// For every pair of tracks: where their paths come within both distances
/// (the closest place, one finding per pair), a shared takeoff point within
/// the horizontal distance, or "not checked: altitude frame" when a pair
/// cannot be compared in one altitude frame. Never silent on a pair it could
/// not check: a plan that ends in return to launch gets "return path not
/// checked" for each pair, since the return altitude is not in the plan.
///
/// Two plans that both fly relative to their own homes: the homes' altitudes
/// come from GPS, so the vertical distance is widened by the difference of
/// the two home altitudes.
QList<Finding> checkSpacing(const QList<Track> &tracks, const Limits &limits);

/// "ALPHA-1 and ALPHA-2 paths come within 12 m horizontally and 5 m vertically
///  near waypoint 4 of ALPHA-1. Check altitude bands or timing."
QString closeText(const QString &a, const QString &b, double horizontalM, double verticalM, int nearSeq);
QString takeoffText(const QString &a, const QString &b, double horizontalM);
QString notCheckedText(const QString &a, const QString &b, const QString &why);
QString returnNotCheckedText(const QString &a, const QString &b, const QStringList &returning);
/// True when the plan's last flown item is return to launch.
bool endsWithReturn(const QList<Item> &items);

/// Why a track's altitudes cannot be put in one frame, or empty when they can.
QString frameProblem(const Track &track);

// ------------------------------------------------------- summary words (3)

/// Waypoints in the plan: items the aircraft flies to or through.
int waypointCount(const QList<Item> &items);
/// "Takeoff to 30 m above home", or "No takeoff item".
QString takeoffWords(const QList<Item> &items);
/// "Return to launch", "Land", or "Ends at item 7 (no land or return item)".
QString endWords(const QList<Item> &items);

} // namespace SwarmPlan
