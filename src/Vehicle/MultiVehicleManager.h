/****************************************************************************
 *
 * (c) 2009-2024 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/


/// @file
///     @author Don Gagne <don@thegagnes.com>

#pragma once

#include <QtCore/QObject>
#include <QtCore/QLoggingCategory>
#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QStringList>

#include <atomic>

#include "MAVLinkLib.h"
#include "SysidLinkGuard.h"

class LinkInterface;
class Vehicle;
class QmlObjectListModel;
class QTimer;

Q_DECLARE_LOGGING_CATEGORY(MultiVehicleManagerLog)

class MultiVehicleManager : public QObject
{
    Q_OBJECT
    Q_MOC_INCLUDE("QmlObjectListModel.h")
    Q_MOC_INCLUDE("LinkInterface.h")
    Q_MOC_INCLUDE("Vehicle.h")
    Q_PROPERTY(bool                 activeVehicleAvailable          READ _getActiveVehicleAvailable                                         NOTIFY activeVehicleAvailableChanged)
    Q_PROPERTY(bool                 parameterReadyVehicleAvailable  READ _getParameterReadyVehicleAvailable                                 NOTIFY parameterReadyVehicleAvailableChanged)
    Q_PROPERTY(Vehicle              *activeVehicle                  READ activeVehicle                      WRITE setActiveVehicle          NOTIFY activeVehicleChanged)
    Q_PROPERTY(QmlObjectListModel   *vehicles                       READ vehicles                                                           CONSTANT)
    Q_PROPERTY(QmlObjectListModel   *selectedVehicles               READ selectedVehicles                                                   CONSTANT)
    Q_PROPERTY(Vehicle              *offlineEditingVehicle          READ offlineEditingVehicle                                              CONSTANT)

public:
    explicit MultiVehicleManager(QObject *parent = nullptr);
    ~MultiVehicleManager();

    static MultiVehicleManager *instance();
    static void registerQmlTypes();

    void init();
    Q_INVOKABLE Vehicle *getVehicleById(int vehicleId) const;
    Q_INVOKABLE void      selectVehicle(int vehicleId);
    Q_INVOKABLE void    deselectVehicle(int vehicleId);
    Q_INVOKABLE void    deselectAllVehicles();
    QmlObjectListModel *vehicles() const { return _vehicles; }
    QmlObjectListModel *selectedVehicles() const { return _selectedVehicles; }
    Vehicle *offlineEditingVehicle() const { return _offlineEditingVehicle; }
    Vehicle *activeVehicle() const { return _activeVehicle; }
    void setActiveVehicle(Vehicle *vehicle);

    /// RotorLab GC (G116): two aircraft are using `sysid` on this station
    /// (SysidLinkGuard). Every command to it is held while this is true.
    bool sysidDuplicate(int sysid) const;
    QString sysidDuplicateText(int sysid) const;
    /// G118: what this station knows of the aircraft on `sysid` (its links
    /// and AUTOPILOT_VERSION hardware IDs), the key of a per-aircraft feed.
    SysidLinkGuard::Identity sysidIdentity(int sysid) const { return _sysidGuard.identity(sysid); }
    /// G116: send one COMMAND_LONG to `sysid` on EVERY link that carries it
    /// (RTL, LAND and HOLD while two aircraft share it, so both get them).
    /// Returns the names of the links it went on.
    QStringList sendCommandOnEveryLink(int sysid, int command,
                                       float param1, float param2, float param3, float param4,
                                       float param5, float param6, float param7);

    /// G116: after a removal moved the active vehicle to another aircraft,
    /// joystick and RC-override output is held until the operator confirms
    /// the new active vehicle (or picks one).
    bool manualControlHeld() const { return _manualControlHeld.load(); }
    Q_INVOKABLE void confirmActiveVehicle();

signals:
    void vehicleAdded(Vehicle *vehicle);
    void vehicleRemoved(Vehicle *vehicle);
    void activeVehicleAvailableChanged(bool activeVehicleAvailable);
    void parameterReadyVehicleAvailableChanged(bool parameterReadyVehicleAvailable);
    void activeVehicleChanged(Vehicle *activeVehicle);
    /// G116: a duplicated system ID was found (`duplicate` true) or has ended.
    void sysidDuplicateChanged(int sysid, bool duplicate, const QString &text);
    /// G116: removing `removedSysid`, the active vehicle, made `newActive` active.
    void activeVehicleReplaced(int removedSysid, Vehicle *newActive);
    void manualControlHeldChanged(bool held);

private slots:
    void _deleteVehiclePhase1(Vehicle *vehicle); /// This slot is connected to the Vehicle::allLinksDestroyed signal such that the Vehicle is deleted and all other right things happen when the Vehicle goes away.
    void _deleteVehiclePhase2(Vehicle *vehicle);
    void _setActiveVehiclePhase2(Vehicle *vehicle);
    void _vehicleParametersReadyChanged(bool parametersReady);
    void _sendGCSHeartbeat();
    void _vehicleHeartbeatInfo(LinkInterface *link, int vehicleId, int componentId, int vehicleFirmwareType, int vehicleType);
    void _requestProtocolVersion(unsigned version) const; /// This slot is connected to the Vehicle::requestProtocolVersion signal such that the vehicle manager tries to switch MAVLink to v2 if all vehicles support it
    void _guardMessage(LinkInterface *link, const mavlink_message_t &message);   ///< G116: SysidLinkGuard (detects only)

private:
    bool _vehicleExists(int vehicleId);
    bool _vehicleSelected(int vehicleId);
    void _setActiveVehicle(Vehicle *vehicle);
    bool _getActiveVehicleAvailable() const { return _activeVehicleAvailable; }
    void _setActiveVehicleAvailable(bool activeVehicleAvailable);
    bool _getParameterReadyVehicleAvailable() const { return _parameterReadyVehicleAvailable; }
    void _setParameterReadyVehicleAvailable(bool parametersReady);

    QTimer *_gcsHeartbeatTimer = nullptr;           ///< Timer to emit heartbeats
    QmlObjectListModel *_vehicles = nullptr;
    QmlObjectListModel *_selectedVehicles = nullptr;
    Vehicle *_offlineEditingVehicle = nullptr;      ///< Disconnected vechicle used for offline editing
    bool _activeVehicleAvailable = false;           ///< true: An active vehicle is available
    bool _parameterReadyVehicleAvailable = false;   ///< true: An active vehicle with ready parameters is available
    Vehicle *_activeVehicle = nullptr;              ///< Currently active vehicle from a ui perspective
    QList<int> _ignoreVehicleIds;                   ///< List of vehicle id for which we ignore further communication
    bool _initialized = false;
    SysidLinkGuard _sysidGuard;                     ///< G116: two aircraft on one system ID
    QHash<quintptr, QPointer<QObject>> _guardLinks;
    QHash<int, SysidLinkGuard::Identity> _removedIdentity;    ///< phase 1 to phase 2 of a removal
    /// QGC's MAVLink forwarding links: never used to send to an aircraft.
    static bool _isForwardingLink(const LinkInterface *link);
    friend class SwarmControlTest;   ///< the LinkInterface for each guarded link
    friend class SwarmVideoTest;     ///< G118: the joystick hold a tile tap releases
    std::atomic<bool> _manualControlHeld{false};
    void _setManualControlHeld(bool held);
    void _updateDuplicate(int sysid);

    static constexpr int kGCSHeartbeatRateMSecs = 1000;  ///< Heartbeat rate
    static constexpr qint64 kEveryLinkFreshMs = 3500;    ///< G116: the stale-check limit (Swarm::kStaleLinkMs)
};
