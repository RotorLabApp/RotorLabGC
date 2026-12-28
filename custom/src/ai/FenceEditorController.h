#pragma once

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QVariantList>

#include "FenceEditorLogic.h"
#include "MAVLinkLib.h"
#include "ProvisionSignLogic.h"

class LinkInterface;
class Vehicle;

/// G124: the fence and boundary editor's state for QML, as `FenceEditor`. Off unless its setting is on.
/// It reads the aircraft's fence parameters and EKF origin, shows what the fence logic computes,
/// and sends the setup bundle to RotorLab to be signed (RlProvision). It never approves a fence or a flight, never
/// holds a key and never blocks a flight: a missing or refused signature changes nothing on the aircraft.
class FenceEditorController : public QObject
{
    Q_OBJECT

    Q_PROPERTY(bool available READ available CONSTANT)
    Q_PROPERTY(QString serial READ serial WRITE setSerial NOTIFY inputChanged)
    Q_PROPERTY(int assetId READ assetId WRITE setAssetId NOTIFY inputChanged)
    Q_PROPERTY(QString profileId READ profileId WRITE setProfileId NOTIFY inputChanged)
    Q_PROPERTY(int profileVersion READ profileVersion WRITE setProfileVersion NOTIFY inputChanged)
    Q_PROPERTY(QString stack READ stack WRITE setStack NOTIFY inputChanged)
    Q_PROPERTY(int fenceAction READ fenceAction WRITE setFenceAction NOTIFY inputChanged)
    Q_PROPERTY(QVariantList actions READ actions NOTIFY inputChanged)
    Q_PROPERTY(QVariantList points READ points NOTIFY inputChanged)
    Q_PROPERTY(bool ekfOriginKnown READ ekfOriginKnown NOTIFY inputChanged)

    Q_PROPERTY(QString insetText READ insetText NOTIFY viewChanged)
    Q_PROPERTY(QString ceilingLine READ ceilingLine NOTIFY viewChanged)   ///< which ceiling: the aircraft's own ceiling parameter, and the planning inset below it
    Q_PROPERTY(bool idsValid READ idsValid NOTIFY inputChanged)           ///< serial, profile id and version are filled in and well formed
    Q_PROPERTY(QString ceilingParam READ ceilingParam NOTIFY inputChanged)
    // The map. mapPicturesOff: the device is offline, so the grid stays and says so. The picture* ones are for the picture job only:
    // a stand-in tile instead of the live map, and made-up aircraft and operator positions.
    Q_PROPERTY(bool pictureMapStandIn READ pictureMapStandIn NOTIFY inputChanged)
    Q_PROPERTY(bool pictureTilesMissing READ pictureTilesMissing NOTIFY inputChanged)   ///< picture job: half of the stand-in tiles are missing, device offline
    Q_PROPERTY(QVariantMap pictureAircraft READ pictureAircraft NOTIFY inputChanged)   ///< {valid, lat, lon, lock}
    Q_PROPERTY(QVariantMap pictureOperator READ pictureOperator NOTIFY inputChanged)   ///< {valid, lat, lon}
    Q_PROPERTY(QString pictureAssetName READ pictureAssetName NOTIFY inputChanged)   ///< picture job only: a matched aircraft name
    Q_PROPERTY(QStringList refusals READ refusals NOTIFY viewChanged)
    Q_PROPERTY(QString resultLine READ resultLine NOTIFY viewChanged)
    Q_PROPERTY(QString countLine READ countLine NOTIFY viewChanged)
    Q_PROPERTY(bool canWrite READ canWrite NOTIFY viewChanged)
    Q_PROPERTY(bool canSign READ canSign NOTIFY viewChanged)
    Q_PROPERTY(QVariantList boundary READ boundary NOTIFY viewChanged)
    Q_PROPERTY(QVariantList crossing READ crossing NOTIFY viewChanged)   ///< 1-based numbers of the two points where the boundary crosses itself, or empty
    Q_PROPERTY(QVariantList fence READ fence NOTIFY viewChanged)
    Q_PROPERTY(QVariantList fenceLatLon READ fenceLatLon NOTIFY viewChanged)   ///< the fence ring as {lat, lon} for the map
    Q_PROPERTY(QString planningNote READ planningNote CONSTANT)

    // Sending for signing.
    Q_PROPERTY(QString phase READ phase NOTIFY signingChanged)
    Q_PROPERTY(QString signingWords READ signingWords NOTIFY signingChanged)
    Q_PROPERTY(QString code READ code NOTIFY signingChanged)
    Q_PROPERTY(QString submitUrl READ submitUrl NOTIFY signingChanged)
    Q_PROPERTY(int secondsLeft READ secondsLeft NOTIFY signingChanged)
    Q_PROPERTY(QString signedLine READ signedLine NOTIFY signingChanged)
    Q_PROPERTY(bool signedBundleMatches READ signedBundleMatches NOTIFY signingChanged)
    Q_PROPERTY(bool signingBusy READ signingBusy NOTIFY signingChanged)

    // Writing the fence with the stock fence upload.
    Q_PROPERTY(QString writeWords READ writeWords NOTIFY writeChanged)
    Q_PROPERTY(bool writeBusy READ writeBusy NOTIFY writeChanged)
    Q_PROPERTY(QString writeBlockedReason READ writeBlockedReason NOTIFY writeChanged)
    Q_PROPERTY(QString writeConfirmText READ writeConfirmText NOTIFY viewChanged)

public:
    static FenceEditorController *instance();
    explicit FenceEditorController(QObject *parent = nullptr);

    bool available() const;
    QString serial() const { return _in.aircraftSerial; }
    int assetId() const { return _assetId; }
    QString profileId() const { return _in.profileId; }
    int profileVersion() const { return _in.profileVersion; }
    QString stack() const { return _in.stack == RlFence::Stack::Px4 ? QStringLiteral("PX4") : QStringLiteral("ArduCopter"); }
    int fenceAction() const { return _in.fenceAction; }
    QVariantList actions() const;
    QVariantList points() const;
    bool ekfOriginKnown() const { return _in.ekfOriginKnown; }
    void setSerial(const QString &s);
    void setAssetId(int id);
    void setProfileId(const QString &s);
    void setProfileVersion(int v);
    void setStack(const QString &s);
    void setFenceAction(int a);

    QString insetText() const { return _view.insetText; }
    bool pictureMapStandIn() const { return _pictureMapMode == 1 || _pictureMapMode == 2; }
    /// Picture job only: 0 live map, 1 stand-in tiles, 2 stand-in tiles with half missing and offline, 3 live map with the offline line.
    void setPictureMapMode(int mode) { _pictureMapMode = mode; emit inputChanged(); }
    bool pictureTilesMissing() const { return _pictureMapMode == 2; }
    QVariantMap pictureAircraft() const { return _pictureAircraft; }
    QVariantMap pictureOperator() const { return _pictureOperator; }
    /// True when the live map has nothing to show: the picture job asked for it, or the device is offline.
    Q_INVOKABLE bool mapPicturesOff(int refresh = 0) const;
    QString pictureAssetName() const { return _pictureAssetName; }
    QString ceilingParam() const { return _in.stack == RlFence::Stack::Px4 ? QStringLiteral("GF_MAX_VER_DIST") : QStringLiteral("FENCE_ALT_MAX"); }
    QString ceilingLine() const;
    bool idsValid() const { return !_in.aircraftSerial.isEmpty() && !_in.profileId.isEmpty() && _in.profileVersion > 0 && RlFence::typedProblems(_in).isEmpty(); }
    QStringList refusals() const { return _view.refusals; }
    QString resultLine() const { return _view.resultLine; }
    QString countLine() const { return _view.countLine; }
    bool canWrite() const { return _view.canWrite; }
    bool canSign() const { return _view.canSign; }
    QVariantList boundary() const { return _nedList(_view.boundaryNed); }
    QVariantList crossing() const { return _view.crossingA > 0 ? QVariantList{_view.crossingA, _view.crossingB} : QVariantList(); }
    QVariantList fence() const { return _nedList(_view.fenceNed); }
    QVariantList fenceLatLon() const;
    static QString planningNote();

    QString phase() const;
    QString signingWords() const { return _status.words; }
    QString code() const { return _status.code; }
    QString submitUrl() const { return _status.submitUrl; }
    int secondsLeft() const { return _status.secondsLeft; }
    QString signedLine() const { return _signedLine; }
    /// True when the bundle RotorLab signed is exactly the bundle on screen now. While false, "Send for signing"
    /// is the main button and "Write fence to aircraft" the second.
    bool signedBundleMatches() const;
    bool signingBusy() const;
    QString writeWords() const { return _writeWords; }
    bool writeBusy() const { return _writeBusy; }
    /// Why the fence cannot be written now, in words; empty when it can. Refusals of the editor come first.
    QString writeBlockedReason() const;
    /// What the confirmation says before the stock upload runs.
    QString writeConfirmText() const;

    Q_INVOKABLE void setPoint(int index, double lat, double lon);
    Q_INVOKABLE void addPoint(double lat, double lon);
    Q_INVOKABLE void removePoint(int index);
    Q_INVOKABLE void clearPoints();
    /// Where the map opens ({valid, lat, lon, source}); see RlFence::mapStart. The aircraft values come from the active vehicle,
    /// the plan values from where the Plan map last was.
    Q_INVOKABLE QVariantMap mapStart(bool aircraftConnected, int gpsLock, double aircraftLat, double aircraftLon, double planLat, double planLon) const;
    /// "Add point at aircraft": enabled (ok) or off with its reason in words.
    Q_INVOKABLE QVariantMap addAtAircraftState(bool aircraftConnected, int gpsLock, double aircraftLat, double aircraftLon) const;
    /// Adds the aircraft's position as the next boundary point when RlFence::addAtAircraft allows it; returns whether it did.
    Q_INVOKABLE bool addPointAtAircraft(bool aircraftConnected, int gpsLock, double aircraftLat, double aircraftLon);
    /// The Plan view's polygon fence as the starting boundary: a list of {lat, lon}. Replaces the points only when there are
    /// at least three usable ones; returns whether it did.
    Q_INVOKABLE bool setBoundaryFromPlan(const QVariantList &coordinates);
    /// Reads FENCE_* or GF_* from the active aircraft, and asks it for its EKF origin.
    Q_INVOKABLE void readFromAircraft();
    Q_INVOKABLE void sendForSigning();
    Q_INVOKABLE void cancelSigning();
    Q_INVOKABLE void openPage();
    /// After the person confirmed: replaces the fence on the active aircraft through the stock fence upload
    /// (GeoFenceManager::sendToVehicle), the same path the Plan view uses. The mission and rally points are not touched.
    Q_INVOKABLE void writeFenceToAircraft();

    /// For the picture job only (test/Custom/FenceEditorPictureTest): puts the editor in a named state with made-up
    /// data: empty, drawn, crossing, waiting, signed, refused, offline. Nothing is sent and nothing is saved.
    void setUpPicture(const QString &state);

    /// For tests and the visual read: a fixed boundary. 0 = six points 300 m by 200 m, 1 = 40 m by 45 m (too small),
    /// 2 = a boundary that crosses itself.
    Q_INVOKABLE void loadExample(int which);

signals:
    void inputChanged();
    void viewChanged();
    void signingChanged();
    void writeChanged();

private slots:
    void _onMessage(LinkInterface *link, const mavlink_message_t &message);
    void _tick();
    void _onWriteComplete(bool error);
    void _onWriteError(int code, const QString &message);

private:
    void _recompute();
    void _setStatus(const RlProvision::Status &s);
    void _poll();
    void _saveSigned();
    static QVariantList _nedList(const QList<RlFence::Ned> &ring);

    RlFence::EditorInput _in;
    RlFence::EditorView _view;
    int _assetId = -1;
    QString _pictureAssetName;
    int _pictureMapMode = 0;      ///< 0 live map, 1 stand-in tiles (picture job), 2 stand-in tiles with half missing and the device offline (picture job)
    QVariantMap _pictureAircraft;
    QVariantMap _pictureOperator;
    RlProvision::Status _status;
    QByteArray _sentBundle;
    QString _sentSerial;
    QString _signedSha;
    QString _signedLine;
    bool _pollInFlight = false;
    bool _writeBusy = false;
    QString _writeWords;
    int _missed = 0;
    int _sincePoll = 0;
    quint64 _generation = 0;    ///< a reply for an older request is dropped
    QTimer _timer;
};
