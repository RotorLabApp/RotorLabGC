#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QPair>
#include <QtCore/QString>

/// G124 (GA13, GA17): the fence editor's logic, with no UI and no signing.
///
///  - Per-action fence insets (FC-MAVLINK 5.5). They are planning values from simulator runs, never a
///    guarantee and never a limit. A stack and fence action with no value is refused: no fence is placed.
///  - The FC fence ring placed inside the operator's true boundary by that inset.
///  - The boundary ring sent with every job (3 to 64 points, local NED metres).
///  - The provisioning bundle's canonical bytes and their SHA-256 (RotorLab signs it on the server, RA27;
///    GC holds no signing key).
///
/// This code only computes and records. It does not approve a fence or a flight.
namespace RlFence {

enum class Stack { ArduCopter, Px4 };

struct Ned
{
    double north = 0;   ///< metres
    double east = 0;
};

struct Inset
{
    double horizontalM = 0;
    double ceilingM = 0;
};

constexpr int kMinRingPoints = 3;
constexpr int kMaxRingPoints = 64;

/// ArduCopter 4.7.3 FENCE_ACTION 1 (RTL) and 4 (BRAKE): 32 m; PX4 1.17 GF_ACTION 3 (Return): 41 m and
/// 2 (Hold): 43 m. Ceiling: PX4 8 m, ArduCopter 5 m (interim). Any other pair: returns false.
bool insetFor(Stack stack, int fenceAction, Inset *out);

/// The text the editor shows next to every inset.
QString planningValueNote();

/// True when the ring has 3 to 64 points, no repeated neighbor, no self-crossing and a non-zero area.
bool isSimpleRing(const QList<Ned> &ring, QString *whyNot = nullptr);

/// Signed area (square metres): positive when the ring runs counterclockwise looking down with north up
/// and east right.
double signedArea(const QList<Ned> &ring);

/// The ring moved inward by `distanceM` (mitred corners). Refuses, with a reason, when the result would
/// cross itself, leave the boundary, come within `distanceM` of it, or have no area left.
bool insetRing(const QList<Ned> &ring, double distanceM, QList<Ned> *out, QString *whyNot = nullptr);

/// Flat-earth conversion around `home`, fine for the few kilometres of a fence.
Ned toNed(double lat, double lon, double homeLat, double homeLon);
void fromNed(const Ned &p, double homeLat, double homeLon, double *lat, double *lon);

/// Everything the S11 hash covers (GOVERNOR 12 S11): the fence points and the fence parameters.
struct BundleInput
{
    QString aircraftSerial;
    Stack stack = Stack::ArduCopter;
    int fenceAction = 0;
    QList<QPair<qint32, qint32>> fencePointsE7;   ///< lat, lon in 1e-7 degrees, in order
    QMap<QString, double> fenceParams;            ///< FENCE_* or GF_* names and values
    double insetHorizontalM = 0;
    double insetCeilingM = 0;
    QString profileId;                            ///< airframe profile the bundle was built for: ASCII letters, digits, . _ -
    int profileVersion = 0;                       ///< 1 or more
};

/// Why the bundle cannot be built, or true when it can. Refuses: a profile id that is empty or has a character
/// outside letters, digits, . _ - ; a profile version below 1; an ArduPilot bundle without FENCE_ALT_MIN (the
/// module's locked set needs it, so the bundle would fail there); fewer than 3 points. No key is left out to make
/// a bundle pass.
bool bundleBuildable(const BundleInput &in, QString *whyNot = nullptr);

/// Canonical bytes: compact JSON, keys sorted (profile_id and profile_version included), parameter values as
/// fixed 6-decimal strings, points as integers. Empty when bundleBuildable() refuses. This form was confirmed
/// by RotorLab (example hash c577f514...) before anything signs it.
QByteArray canonicalBundle(const BundleInput &in);
QString bundleSha256Hex(const QByteArray &bytes);

/// The flight controller's EKF origin (GPS_GLOBAL_ORIGIN). Never the home position: every mission frame on
/// the receiving module uses the EKF origin.
struct EkfOrigin
{
    bool known = false;
    double lat = 0;
    double lon = 0;
};

/// The `boundary` job field from a ring of latitude and longitude points, converted about the EKF origin.
/// Refuses (false, with a reason, nothing written) when the origin is unknown or the ring is not valid.
bool boundaryFromLatLon(const QList<QPair<double, double>> &latLon, const EkfOrigin &origin, QByteArray *out,
                        QString *whyNot = nullptr);

/// The `boundary` sent: [{"north_m":..,"east_m":..}, ...], 3 to 64 points. Empty when not a valid ring.
QByteArray boundaryJson(const QList<Ned> &ring);

} // namespace RlFence
