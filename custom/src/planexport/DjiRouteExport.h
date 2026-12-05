/****************************************************************************
 *
 * RotorLab GC, G119 (decision 855, decision 866): the Plan view's exports
 * for other flight apps, a port of RotorLab's planner export so it
 * runs offline. Three formats from the plan as GC saves it (.plan JSON):
 *
 *   kmz  DJI WPML (wpmz/template.kml and wpmz/waylines.wpml in a ZIP), a
 *        preview untested with a DJI controller.
 *   kml  a plain KML route (OGC KML 2.2) of the plan's points and heights.
 *   csv  a Litchi waypoint CSV in the layout the Litchi Mission Hub reads.
 *
 * GC never controls DJI aircraft: these only write a file for the pilot's
 * own app. What a format cannot carry is refused in words, each refusal a
 * `what` and the places it sits (`where`), never dropped without a word.
 * Every file written must equal RotorLab's for the shared test set
 * (test/Custom/dji-export-set, README.txt there): same file name, same
 * bytes, the same refusals (what and where) in the same order. The `why`
 * words and the notes are GC's own.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QPair>
#include <QtCore/QString>
#include <QtCore/QStringList>

namespace DjiRouteExport {

/// One kind of thing a format cannot carry, with every place it sits.
struct Refusal {
    QString     what;
    QString     why;
    QStringList where;
};

/// An aircraft and camera the DJI file names (DJI WPML Common Elements,
/// wpml:droneInfo and wpml:payloadInfo). Naming one here says nothing about
/// whether a file was ever flown with it.
struct DjiModel {
    QString key;
    QString label;
    int     drone = 0;
    int     sub = -1;           ///< -1: no wpml:droneSubEnumValue
    int     payload = 0;
    QString image;              ///< wpml:imageFormat list, comma separated
    bool    hasPitch = false;   ///< a published gimbal pitch range
    double  pitchMin = 0;
    double  pitchMax = 0;
    bool    dock = false;
};

struct Options {
    QString model;              ///< a DjiModel key (kmz only)
    QString name;               ///< the plan's name; the file name comes from it
    qint64  nowMs = -1;         ///< file times, ms since 1970 UTC; -1: now
    bool    launchKnown = true; ///< false: the launch point's ground height is not known
    bool    mapping = false;    ///< kmz: ask for DJI's area route (mapping2d)
};

struct Result {
    bool            ok = false;
    QString         error;          ///< set when the file is refused whole
    QString         filename;
    QByteArray      bytes;          ///< the file itself
    QByteArray      templateKml;    ///< kmz: wpmz/template.kml
    QByteArray      waylinesWpml;   ///< kmz: wpmz/waylines.wpml
    QList<Refusal>  refused;
    QStringList     notes;
    bool            mapping = false;
};

const QList<DjiModel>& djiModels();
QStringList formatKeys();                           ///< kmz, kml, csv

/// A refusal as one sentence: what, where (the first twelve places, then a
/// count), and why.
QString refusalText(const Refusal& r);

/// Writes `format` (kmz, kml or csv) from a .plan JSON object.
Result exportAs(const QString& format, const QJsonObject& plan, const Options& opt);

/// GC's sequence number of each top-level mission item (home 0, first item 1).
QList<int> itemNumbers(const QJsonArray& items);

// Helpers the test checks on their own.
quint32     crc32(const QByteArray& data);
QByteArray  zipStore(const QList<QPair<QString, QByteArray>>& files, qint64 whenMs);
QString     jsNumber(double v);                     ///< JavaScript String(number)
QString     jsFixed(double v, int digits);          ///< JavaScript Number.prototype.toFixed
double      jsRound(double v);                      ///< JavaScript Math.round
QString     fileStem(const QString& name);

} // namespace DjiRouteExport
