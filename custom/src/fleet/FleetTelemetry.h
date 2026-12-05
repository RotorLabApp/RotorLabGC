/****************************************************************************
 *
 * RotorLab GC Fleet Connector - unified-server telemetry mapping.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QHash>
#include <QtCore/QJsonObject>
#include <QtCore/QObject>
#include <QtCore/QString>

class Vehicle;

class FleetTelemetry : public QObject
{
    Q_OBJECT

public:
    explicit FleetTelemetry(QObject *parent = nullptr);

    QJsonObject buildReport(const QJsonObject &runContext, int maxSamples);
    QString flightRefForChecklist(const QString &kind, int sysid,
                                  const QJsonObject &runContext);
    /// G118: the `vehicle` string this station sends for `sysid` in its
    /// /report samples now (the name its flight armed under, else its one name).
    static QString reportedVehicle(int sysid);
    /// The `vehicle` string as the server takes it (2.3.0), wherever GC forms
    /// it (reports, live, recordings): no control or invisible format
    /// characters (any Unicode "C" category), at most 80 characters.
    static QString cleanVehicle(const QString &name);

signals:
    void flightEnded(const QJsonObject &flight);

private slots:
    void _onVehicleAdded(Vehicle *vehicle);
    void _onVehicleRemoved(Vehicle *vehicle);

private:
    void _watch(Vehicle *vehicle);
    static QString _vehicleName(int sysid);

    QHash<int, QString> _uidBySysid;
};
