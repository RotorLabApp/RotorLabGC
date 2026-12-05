/****************************************************************************
 *
 * RotorLab GC, G119: the Plan view's "Export for DJI or Litchi (preview)"
 * dialog, as the QML context property `DjiRouteExport`.
 *
 * It takes the plan as GC would save it (PlanMasterController::saveToJson),
 * says whether GC knows the launch point's ground height, runs the converter
 * (DjiRouteExport.h) and keeps the file until the person saves it. What the
 * format cannot carry is listed first; the person saves anyway or cancels.
 *
 * Every word the dialog shows says this is a preview, untested with a DJI
 * controller. GC never controls DJI aircraft: this only writes a file.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QJsonObject>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QVariantList>
#include <QtCore/QVariantMap>

class PlanMasterController;

class DjiRouteExportController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList models  READ models  CONSTANT)
    Q_PROPERTY(QVariantList formats READ formats CONSTANT)

public:
    explicit DjiRouteExportController(QObject *parent = nullptr);
    static DjiRouteExportController *instance();

    /// [{key, label}] of the aircraft and camera the DJI file can name.
    QVariantList models() const;
    /// [{key, label, about, nameFilter, suffix}] of the three formats.
    QVariantList formats() const;

    /// Builds the file from the Plan view's plan and keeps it for save().
    /// Returns {ok, error, filename, refused: [line], notes: [line],
    /// launchKnown}.
    Q_INVOKABLE QVariantMap prepare(QObject *planMasterController, const QString &format,
                                    const QString &modelKey, bool mapping);

    /// Writes the file prepare() built. Returns "" or GC's words for why not.
    Q_INVOKABLE QString save(const QString &filePath);

    // The same as prepare() from a plan object (the test's way in).
    QVariantMap prepareFromJson(const QJsonObject &plan, const QString &planName, bool launchKnown,
                                const QString &format, const QString &modelKey, bool mapping);

    /// Whether GC knows the launch point's ground height: the connected
    /// aircraft's home, or the terrain service's height at the planned home.
    /// A height typed for the planned home is not used: it may not be the
    /// ground's height there.
    static bool launchGroundKnown(PlanMasterController *pmc);
    /// The rule launchGroundKnown() applies to the plan's settings item.
    static bool launchGroundKnownFrom(bool homeFromVehicle, double homeAltitude, double terrainAltitude);

private:
    QByteArray  _bytes;
    QString     _format;
};
