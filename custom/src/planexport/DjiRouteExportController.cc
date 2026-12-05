/****************************************************************************
 *
 * RotorLab GC, G119: the Plan view's export dialog (DjiRouteExportController.h).
 *
 ****************************************************************************/

#include "DjiRouteExportController.h"

#include "DjiRouteExport.h"

#include "MissionController.h"
#include "MissionSettingsItem.h"
#include "PlanMasterController.h"
#include "QmlObjectListModel.h"
#include "Vehicle.h"

#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QSaveFile>

#include <cmath>

Q_GLOBAL_STATIC(DjiRouteExportController, _djiRouteExportInstance)

DjiRouteExportController::DjiRouteExportController(QObject *parent)
    : QObject(parent)
{
}

DjiRouteExportController *DjiRouteExportController::instance()
{
    return _djiRouteExportInstance();
}

QVariantList DjiRouteExportController::models() const
{
    QVariantList out;
    for (const DjiRouteExport::DjiModel &m : DjiRouteExport::djiModels()) {
        out.append(QVariantMap{{QStringLiteral("key"), m.key}, {QStringLiteral("label"), m.label}});
    }
    return out;
}

QVariantList DjiRouteExportController::formats() const
{
    return {
        QVariantMap{{QStringLiteral("key"), QStringLiteral("kmz")},
                    {QStringLiteral("label"), tr("DJI WPML route (.kmz), preview")},
                    {QStringLiteral("about"), tr("A route file for DJI's flight apps. A preview: no file of this kind from GC has been "
                                                 "loaded on a DJI controller yet. Check every waypoint, height and action in the pilot's app before flight.")},
                    {QStringLiteral("nameFilter"), tr("DJI WPML route (*.kmz)")},
                    {QStringLiteral("suffix"), QStringLiteral("kmz")}},
        QVariantMap{{QStringLiteral("key"), QStringLiteral("kml")},
                    {QStringLiteral("label"), tr("KML route (.kml), preview")},
                    {QStringLiteral("about"), tr("A plain KML route of the plan's points and heights, with no aircraft settings. "
                                                 "A preview: an app may read its heights its own way.")},
                    {QStringLiteral("nameFilter"), tr("KML route (*.kml)")},
                    {QStringLiteral("suffix"), QStringLiteral("kml")}},
        QVariantMap{{QStringLiteral("key"), QStringLiteral("csv")},
                    {QStringLiteral("label"), tr("Litchi waypoint CSV (.csv), preview")},
                    {QStringLiteral("about"), tr("Waypoints in the layout the Litchi Mission Hub reads. A preview: check the "
                                                 "mission in Litchi before flight.")},
                    {QStringLiteral("nameFilter"), tr("Litchi waypoint CSV (*.csv)")},
                    {QStringLiteral("suffix"), QStringLiteral("csv")}},
    };
}

bool DjiRouteExportController::launchGroundKnown(PlanMasterController *pmc)
{
    if (!pmc) {
        return false;
    }
    QmlObjectListModel *const items = pmc->missionController()->visualItems();
    MissionSettingsItem *const settings = (items && items->count()) ? items->value<MissionSettingsItem *>(0) : nullptr;
    if (!settings) {
        return false;
    }
    return launchGroundKnownFrom(settings->plannedHomePositionFromVehicle(), settings->coordinate().altitude(),
                                 settings->terrainAltitude());
}

bool DjiRouteExportController::launchGroundKnownFrom(bool homeFromVehicle, double homeAltitude, double terrainAltitude)
{
    if (homeFromVehicle) {
        // The connected aircraft's own home: its height is above sea level.
        return !std::isnan(homeAltitude);
    }
    // Otherwise only the terrain service's answer counts
    // (MissionSettingsItem::_setHomeAltFromTerrain), NaN until it has one. A
    // height typed for the planned home is not used.
    return !std::isnan(terrainAltitude);
}

QVariantMap DjiRouteExportController::prepare(QObject *planMasterController, const QString &format,
                                              const QString &modelKey, bool mapping)
{
    PlanMasterController *const pmc = qobject_cast<PlanMasterController *>(planMasterController);
    if (!pmc) {
        _bytes.clear();
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), tr("There is no plan to export.")}};
    }
    const QJsonObject plan = pmc->saveToJson().object();
    const QString file = pmc->currentPlanFile();
    const QString name = file.isEmpty() ? QString() : QFileInfo(file).completeBaseName();
    return prepareFromJson(plan, name, launchGroundKnown(pmc), format, modelKey, mapping);
}

QVariantMap DjiRouteExportController::prepareFromJson(const QJsonObject &plan, const QString &planName, bool launchKnown,
                                                      const QString &format, const QString &modelKey, bool mapping)
{
    DjiRouteExport::Options opt;
    opt.model = modelKey;
    opt.name = planName;
    opt.launchKnown = launchKnown;
    opt.mapping = mapping && format == QLatin1String("kmz");
    const DjiRouteExport::Result r = DjiRouteExport::exportAs(format, plan, opt);
    QVariantList refused;
    for (const DjiRouteExport::Refusal &x : r.refused) {
        refused.append(DjiRouteExport::refusalText(x));
    }
    QVariantList notes;
    for (const QString &n : r.notes) {
        notes.append(n);
    }
    _bytes = r.ok ? r.bytes : QByteArray();
    _format = r.ok ? format : QString();
    return {
        {QStringLiteral("ok"), r.ok},
        {QStringLiteral("error"), r.error},
        {QStringLiteral("filename"), r.filename},
        {QStringLiteral("refused"), refused},
        {QStringLiteral("notes"), notes},
        {QStringLiteral("launchKnown"), launchKnown},
        {QStringLiteral("mapping"), r.mapping},
    };
}

QString DjiRouteExportController::save(const QString &filePath)
{
    if (_bytes.isEmpty() || _format.isEmpty()) {
        return tr("There is no file to save. Check the export again.");
    }
    if (filePath.isEmpty()) {
        return tr("No file name was given.");
    }
    QString path = filePath;
    if (QFileInfo(path).suffix().compare(_format, Qt::CaseInsensitive) != 0) {
        path += QLatin1Char('.') + _format;
        // The save dialog asked about replacing the name given, not this one.
        if (QFileInfo::exists(path)) {
            return tr("%1 is already there, and GC added .%2 to the name given, so nothing asked about replacing it. "
                      "Nothing was written. Save again with another name, or type the whole name with .%2 to replace that file.")
                .arg(path, _format);
        }
    }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        return tr("GC could not open %1 to write: %2").arg(path, f.errorString());
    }
    if (f.write(_bytes) != _bytes.size() || !f.commit()) {
        return tr("GC could not write %1: %2").arg(path, f.errorString());
    }
    return QString();
}
