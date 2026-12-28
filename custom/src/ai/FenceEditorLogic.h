#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QPair>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include "FenceLogic.h"

/// G124: everything the fence editor screen shows, computed from what the person entered. No UI, no network,
/// no aircraft. The words are the approved v3 mockup's (decision 922dp). Insets are planning values, never a
/// limit and never a guarantee; nothing here approves a fence or a flight.
namespace RlFence {

struct EditorInput
{
    Stack stack = Stack::ArduCopter;
    int fenceAction = 0;
    QList<QPair<double, double>> boundaryLatLon;   ///< what the person drew or loaded, in order
    QString aircraftSerial;
    QString profileId;
    int profileVersion = 0;
    QMap<QString, double> fenceParams;             ///< the aircraft's FENCE_* or GF_* values
    bool ekfOriginKnown = false;
};

struct EditorView
{
    bool insetKnown = false;
    Inset inset;
    QString insetText;                    ///< "32 m inside the boundary, 5 m below the ceiling. Planning value ..."
    QStringList refusals;                 ///< in words, first one gets the focus; empty when nothing blocks
    QList<Ned> boundaryNed;               ///< metres about the boundary's centre, for drawing
    QList<Ned> fenceNed;                  ///< empty when refused
    QList<QPair<qint32, qint32>> fencePointsE7;
    QString resultLine;                   ///< "Fence: 6 points, 32 m inside the boundary."
    QString countLine;                    ///< "6 of 64"
    bool canWrite = false;                ///< no refusal: the fence can be placed and the bundle built
    bool canSign = false;
    QByteArray bundle;                    ///< canonical bytes, empty when canSign is false
    QString bundleSha256;
    int crossingA = 0, crossingB = 0;     ///< 1-based point numbers of the first crossing, 0 when none
    double centerLat = 0, centerLon = 0;  ///< the point boundaryNed and fenceNed are measured from
};

/// Whether the aircraft's own ceiling is switched off. known is false when the parameters needed were not read.
/// PX4: GF_MAX_VER_DIST is 0. ArduPilot: FENCE_ENABLE is 0, or the altitude bit (1) of FENCE_TYPE is not set.
bool ceilingIsOff(Stack stack, const QMap<QString, double> &params, bool *known = nullptr);

/// The two segment pairs of a ring that cross, as 1-based point numbers (segment i runs from point i to i+1).
bool firstCrossing(const QList<Ned> &ring, int *pointA, int *pointB);

/// What is wrong with the typed serial, profile id and profile version, in words (empty when all three are fine).
QStringList typedProblems(const EditorInput &in);

EditorView computeEditorView(const EditorInput &in);

/// The fence ring as latitude and longitude, from the view's metres about its centre (empty when the fence is not drawn).
QList<QPair<double, double>> fenceLatLon(const EditorView &view);

/// A usable position: finite, inside the valid range, and not the 0,0 a missing fix reports.
bool usablePosition(double lat, double lon);

struct MapStart
{
    bool valid = false;
    double lat = 0, lon = 0;
    QString source;      ///< "boundary", "aircraft", "plan" or "none"
};
/// Where the map opens: on the boundary if there is one, else on the aircraft if it has a 3D GPS fix, else where the
/// Plan map last was; never at 0,0 (valid is false when none of the three is usable).
MapStart mapStart(const QList<QPair<double, double>> &boundary, bool aircraftConnected, int aircraftGpsLock,
                  double aircraftLat, double aircraftLon, double planLat, double planLon);

struct AddAtAircraft
{
    bool ok = false;
    QString reason;      ///< in words, empty when ok
};
/// "Add point at aircraft": needs a connected aircraft with a 3D GPS fix (lock 3 or more) and a usable position.
AddAtAircraft addAtAircraft(bool aircraftConnected, int aircraftGpsLock, double aircraftLat, double aircraftLon);

} // namespace RlFence
