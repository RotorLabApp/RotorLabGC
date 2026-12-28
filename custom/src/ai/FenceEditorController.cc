#include "FenceEditorController.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSettings>
#include <QtCore/QUrl>
#include <QtNetwork/QNetworkInformation>
#include <QtGui/QDesktopServices>

#include <cmath>

#include <QtCore/QSettings>
#include "FactSystem/Fact.h"
#include "FactSystem/ParameterManager.h"
#include "GeoFenceManager.h"
#include "MAVLinkProtocol.h"
#include "QGCFencePolygon.h"
#include "QmlObjectListModel.h"
#include "MultiVehicleManager.h"
#include "Vehicle.h"
#include "rotorlab/RotorLabClient.h"
#include "rotorlab/RotorLabConnector.h"

using namespace RlFence;

namespace {

const QStringList kArduParams = {QStringLiteral("FENCE_ENABLE"), QStringLiteral("FENCE_TYPE"), QStringLiteral("FENCE_ACTION"),
                                 QStringLiteral("FENCE_ALT_MAX"), QStringLiteral("FENCE_ALT_MIN"), QStringLiteral("FENCE_MARGIN"),
                                 QStringLiteral("FENCE_RADIUS")};
const QStringList kPx4Params = {QStringLiteral("GF_ACTION"), QStringLiteral("GF_MAX_HOR_DIST"), QStringLiteral("GF_MAX_VER_DIST")};

} // namespace

FenceEditorController *FenceEditorController::instance()
{
    static FenceEditorController *s = new FenceEditorController();
    return s;
}

FenceEditorController::FenceEditorController(QObject *parent) : QObject(parent)
{
    _in.fenceAction = 1;
    _timer.setInterval(1000);
    connect(&_timer, &QTimer::timeout, this, &FenceEditorController::_tick);
    if (MAVLinkProtocol *p = MAVLinkProtocol::instance()) {
        connect(p, &MAVLinkProtocol::messageReceived, this, &FenceEditorController::_onMessage);
    }
    _recompute();
}

bool FenceEditorController::available() const { return QSettings().value(QStringLiteral("RotorLab/aiStrip"), false).toBool(); }

QString FenceEditorController::planningNote() { return RlFence::planningValueNote(); }

QVariantList FenceEditorController::actions() const
{
    QVariantList out;
    const bool px4 = _in.stack == Stack::Px4;
    const struct { int value; const char *label; } ardu[] = {{1, "RTL"}, {4, "Brake"}};
    const struct { int value; const char *label; } px[] = {{3, "Return"}, {2, "Hold"}};
    for (int i = 0; i < 2; ++i) {
        const int value = px4 ? px[i].value : ardu[i].value;
        Inset inset;
        const bool known = insetFor(_in.stack, value, &inset);
        QVariantMap m;
        m[QStringLiteral("value")] = value;
        m[QStringLiteral("label")] = QString::fromLatin1(px4 ? px[i].label : ardu[i].label);
        m[QStringLiteral("available")] = known;
        const bool ceilingOff = ceilingIsOff(_in.stack, _in.fenceParams);
        m[QStringLiteral("insetText")] = !known ? QStringLiteral("No inset value")
            : ceilingOff ? QStringLiteral("%1 m inside the boundary").arg(inset.horizontalM)
                         : QStringLiteral("%1 m inside the boundary, %2 m below the ceiling").arg(inset.horizontalM).arg(inset.ceilingM);
        out.append(m);
    }
    return out;
}

QVariantList FenceEditorController::points() const
{
    QVariantList out;
    for (const auto &p : _in.boundaryLatLon) {
        QVariantMap m;
        m[QStringLiteral("lat")] = p.first;
        m[QStringLiteral("lon")] = p.second;
        out.append(m);
    }
    return out;
}

QVariantList FenceEditorController::_nedList(const QList<Ned> &ring)
{
    QVariantList out;
    for (const Ned &p : ring) {
        QVariantMap m;
        m[QStringLiteral("x")] = p.east;     // screen x is east
        m[QStringLiteral("y")] = p.north;    // QML flips north to up
        out.append(m);
    }
    return out;
}

void FenceEditorController::_recompute()
{
    _view = computeEditorView(_in);
    emit viewChanged();
    emit writeChanged();
    emit signingChanged();   // signedBundleMatches follows the bundle
}

void FenceEditorController::setSerial(const QString &s) { _in.aircraftSerial = s.trimmed(); emit inputChanged(); _recompute(); }
void FenceEditorController::setAssetId(int id) { _assetId = id; emit inputChanged(); }
void FenceEditorController::setProfileId(const QString &s) { _in.profileId = s.trimmed(); emit inputChanged(); _recompute(); }
void FenceEditorController::setProfileVersion(int v) { _in.profileVersion = v; emit inputChanged(); _recompute(); }

QString FenceEditorController::ceilingLine() const
{
    const QString param = ceilingParam();
    if (!_in.fenceParams.contains(param)) {
        return tr("Ceiling: not read from the aircraft yet (parameter %1). Press Read from aircraft.").arg(param);
    }
    if (ceilingIsOff(_in.stack, _in.fenceParams)) {
        // The setup file keeps its planning value for a ceiling (format frozen): the person sees it before signing.
        return _view.insetKnown ? tr("No ceiling is set on this aircraft. The setup file still carries the planning value of %1\u00a0m for a ceiling.").arg(_view.inset.ceilingM, 0, 'f', 0)
                                : tr("No ceiling is set on this aircraft.");
    }
    const double max = _in.fenceParams.value(param);
    if (!_view.insetKnown) {
        return tr("Ceiling: %1\u00a0m above the takeoff point (parameter %2).").arg(max, 0, 'f', 0).arg(param);
    }
    return tr("Ceiling: %1\u00a0m above the takeoff point (parameter %2). Planned: %3\u00a0m below it, at %4\u00a0m.")
        .arg(max, 0, 'f', 0).arg(param).arg(_view.inset.ceilingM, 0, 'f', 0).arg(max - _view.inset.ceilingM, 0, 'f', 0);
}

void FenceEditorController::setStack(const QString &s)
{
    _in.stack = s.compare(QLatin1String("PX4"), Qt::CaseInsensitive) == 0 ? Stack::Px4 : Stack::ArduCopter;
    _in.fenceAction = _in.stack == Stack::Px4 ? 3 : 1;
    emit inputChanged();
    _recompute();
}

void FenceEditorController::setFenceAction(int a) { _in.fenceAction = a; emit inputChanged(); _recompute(); }

bool FenceEditorController::mapPicturesOff(int) const
{
    if (_pictureMapMode != 0) {
        return _pictureMapMode == 2 || _pictureMapMode == 3;
    }
    QNetworkInformation *info = QNetworkInformation::instance();
    if (!info && QNetworkInformation::loadBackendByFeatures(QNetworkInformation::Feature::Reachability)) {
        info = QNetworkInformation::instance();
    }
    return info && info->reachability() == QNetworkInformation::Reachability::Disconnected;
}

QVariantList FenceEditorController::fenceLatLon() const
{
    QVariantList out;
    for (const auto &p : RlFence::fenceLatLon(_view)) {
        QVariantMap m;
        m[QStringLiteral("lat")] = p.first;
        m[QStringLiteral("lon")] = p.second;
        out.append(m);
    }
    return out;
}

QVariantMap FenceEditorController::mapStart(bool aircraftConnected, int gpsLock, double aircraftLat, double aircraftLon, double planLat, double planLon) const
{
    const RlFence::MapStart m = RlFence::mapStart(_in.boundaryLatLon, aircraftConnected, gpsLock, aircraftLat, aircraftLon, planLat, planLon);
    return {{QStringLiteral("valid"), m.valid}, {QStringLiteral("lat"), m.lat}, {QStringLiteral("lon"), m.lon}, {QStringLiteral("source"), m.source}};
}

QVariantMap FenceEditorController::addAtAircraftState(bool aircraftConnected, int gpsLock, double aircraftLat, double aircraftLon) const
{
    const RlFence::AddAtAircraft a = RlFence::addAtAircraft(aircraftConnected, gpsLock, aircraftLat, aircraftLon);
    return {{QStringLiteral("ok"), a.ok}, {QStringLiteral("reason"), a.reason}};
}

bool FenceEditorController::addPointAtAircraft(bool aircraftConnected, int gpsLock, double aircraftLat, double aircraftLon)
{
    if (!RlFence::addAtAircraft(aircraftConnected, gpsLock, aircraftLat, aircraftLon).ok || _in.boundaryLatLon.size() >= kMaxRingPoints) {
        return false;
    }
    addPoint(aircraftLat, aircraftLon);
    return true;
}

bool FenceEditorController::setBoundaryFromPlan(const QVariantList &coordinates)
{
    QList<QPair<double, double>> ring;
    for (const QVariant &c : coordinates) {
        const QVariantMap m = c.toMap();
        const double lat = m.value(QStringLiteral("lat")).toDouble();
        const double lon = m.value(QStringLiteral("lon")).toDouble();
        if (RlFence::usablePosition(lat, lon) && ring.size() < kMaxRingPoints) {
            ring.append({lat, lon});
        }
    }
    if (ring.size() < 3) {
        return false;
    }
    _in.boundaryLatLon = ring;
    emit inputChanged();
    _recompute();
    return true;
}

void FenceEditorController::setPoint(int index, double lat, double lon)
{
    if (index < 0 || index >= _in.boundaryLatLon.size()) {
        return;
    }
    _in.boundaryLatLon[index] = {lat, lon};
    emit inputChanged();
    _recompute();
}

void FenceEditorController::addPoint(double lat, double lon)
{
    if (_in.boundaryLatLon.size() >= kMaxRingPoints) {
        return;
    }
    _in.boundaryLatLon.append({lat, lon});
    emit inputChanged();
    _recompute();
}

void FenceEditorController::removePoint(int index)
{
    if (index < 0 || index >= _in.boundaryLatLon.size()) {
        return;
    }
    _in.boundaryLatLon.removeAt(index);
    emit inputChanged();
    _recompute();
}

void FenceEditorController::clearPoints()
{
    _in.boundaryLatLon.clear();
    emit inputChanged();
    _recompute();
}

void FenceEditorController::loadExample(int which)
{
    const auto pt = [](double n, double e) { return QPair<double, double>(36.0 + n / 111320.0, -97.0 + e / (111320.0 * 0.809)); };
    _in.boundaryLatLon.clear();
    if (which == 1) {
        _in.boundaryLatLon = {pt(0, 0), pt(0, 40), pt(45, 40), pt(45, 0)};
    } else if (which == 2) {
        _in.boundaryLatLon = {pt(0, 0), pt(200, 200), pt(0, 200), pt(200, 0)};
    } else {
        _in.boundaryLatLon = {pt(0, 0), pt(0, 150), pt(0, 300), pt(200, 300), pt(200, 150), pt(200, 0)};
    }
    emit inputChanged();
    _recompute();
}

void FenceEditorController::readFromAircraft()
{
    Vehicle *v = MultiVehicleManager::instance()->activeVehicle();
    if (!v) {
        return;
    }
    _in.stack = v->px4Firmware() ? Stack::Px4 : Stack::ArduCopter;
    if (_in.fenceAction != 1 && _in.fenceAction != 4 && _in.fenceAction != 2 && _in.fenceAction != 3) {
        _in.fenceAction = _in.stack == Stack::Px4 ? 3 : 1;
    }
    _in.fenceParams.clear();
    ParameterManager *pm = v->parameterManager();
    for (const QString &name : (_in.stack == Stack::Px4 ? kPx4Params : kArduParams)) {
        if (pm->parameterExists(MAV_COMP_ID_AUTOPILOT1, name)) {
            _in.fenceParams.insert(name, pm->getParameter(MAV_COMP_ID_AUTOPILOT1, name)->rawValue().toDouble());
        }
    }
    // The EKF origin arrives as GPS_GLOBAL_ORIGIN; ask for it once (it is not a mode command).
    v->sendMavCommand(MAV_COMP_ID_AUTOPILOT1, MAV_CMD_REQUEST_MESSAGE, false, float(MAVLINK_MSG_ID_GPS_GLOBAL_ORIGIN));
    emit inputChanged();
    _recompute();
}

void FenceEditorController::_onMessage(LinkInterface *, const mavlink_message_t &message)
{
    if (message.msgid != MAVLINK_MSG_ID_GPS_GLOBAL_ORIGIN) {
        return;
    }
    mavlink_gps_global_origin_t o;
    mavlink_msg_gps_global_origin_decode(&message, &o);
    // Only a real origin counts; (0, 0) is what an aircraft with no origin reports.
    const bool known = !(o.latitude == 0 && o.longitude == 0);
    if (known != _in.ekfOriginKnown) {
        _in.ekfOriginKnown = known;
        emit inputChanged();
        _recompute();
    }
}

// ----------------------------------------------------------------- signing
QString FenceEditorController::phase() const
{
    switch (_status.phase) {
    case RlProvision::Phase::Idle: return QStringLiteral("idle");
    case RlProvision::Phase::Starting: return QStringLiteral("starting");
    case RlProvision::Phase::Waiting: return QStringLiteral("waiting");
    case RlProvision::Phase::Signed: return QStringLiteral("signed");
    case RlProvision::Phase::Declined: return QStringLiteral("declined");
    case RlProvision::Phase::Expired: return QStringLiteral("ended");
    case RlProvision::Phase::Refused: return QStringLiteral("refused");
    case RlProvision::Phase::Offline: return QStringLiteral("offline");
    }
    return QStringLiteral("idle");
}

bool FenceEditorController::signedBundleMatches() const
{
    return !_signedSha.isEmpty() && _signedSha == _view.bundleSha256;
}

bool FenceEditorController::signingBusy() const
{
    return _status.phase == RlProvision::Phase::Starting || _status.phase == RlProvision::Phase::Waiting;
}

void FenceEditorController::_setStatus(const RlProvision::Status &s)
{
    _status = s;
    if (!_status.keepPolling() && _status.phase != RlProvision::Phase::Starting) {
        _timer.stop();
    }
    emit signingChanged();
}

void FenceEditorController::sendForSigning()
{
    if (signingBusy() || !_view.canSign) {
        return;
    }
    RotorLabConnector *c = RotorLabConnector::instance();
    if (!c->configured() || _assetId < 0) {
        RlProvision::Status s;
        s.phase = RlProvision::Phase::Refused;
        s.words = !c->configured() ? tr("RotorLab is not set up on this station. Nothing was sent. Set it up in Application Settings, RotorLab Connector.")
                                   : tr("Choose the aircraft in RotorLab first. Nothing was sent.");
        _setStatus(s);
        return;
    }
    _sentBundle = _view.bundle;
    _sentSerial = _in.aircraftSerial;
    _missed = 0;
    _sincePoll = 0;
    const quint64 gen = ++_generation;
    RlProvision::Status s;
    s.phase = RlProvision::Phase::Starting;
    s.words = tr("Sending the setup bundle to RotorLab.");
    _setStatus(s);
    QPointer<FenceEditorController> self(this);
    const QByteArray bundle = _sentBundle;
    c->client()->postProvisionSignature(_assetId, RlProvision::startBody(_sentSerial, bundle), [self, gen, bundle](const HttpReply &r) {
        if (!self || gen != self->_generation) {
            return;
        }
        self->_setStatus(RlProvision::onStartReply(r, bundle));
        if (self->_status.keepPolling()) {
            self->_timer.start();
        }
    });
}

void FenceEditorController::_tick()
{
    if (_status.phase != RlProvision::Phase::Waiting) {
        _timer.stop();
        return;
    }
    const RlProvision::Status after = RlProvision::afterSeconds(_status, 1);
    if (after.phase != RlProvision::Phase::Waiting) {
        ++_generation;       // a reply still on its way is dropped
        _setStatus(after);
        return;
    }
    _status = after;
    emit signingChanged();
    if (++_sincePoll >= _status.intervalS && !_pollInFlight) {
        _sincePoll = 0;
        _poll();
    }
}

void FenceEditorController::_poll()
{
    RotorLabConnector *c = RotorLabConnector::instance();
    _pollInFlight = true;
    const quint64 gen = _generation;
    QPointer<FenceEditorController> self(this);
    c->client()->getProvisionSignature(_assetId, _status.requestId, [self, gen](const HttpReply &r) {
        if (!self) {
            return;
        }
        self->_pollInFlight = false;
        if (gen != self->_generation || self->_status.phase != RlProvision::Phase::Waiting) {
            return;
        }
        int missed = 0;
        const RlProvision::Status next = RlProvision::onPollReply(r, self->_status, self->_sentBundle, self->_sentSerial, self->_missed, &missed);
        self->_missed = missed;
        self->_setStatus(next);
        if (next.phase == RlProvision::Phase::Signed) {
            self->_signedSha = next.bundleSha256;
            const QJsonObject st = QJsonDocument::fromJson(next.statement).object();
            const QDateTime when = QDateTime::fromString(st.value(QStringLiteral("issued")).toString(), Qt::ISODate).toLocalTime();
            self->_signedLine = tr("Signed by %1 at %2. Saved with this aircraft.")
                                    .arg(st.value(QStringLiteral("submitted_by")).toString(),
                                         when.isValid() ? when.toString(QStringLiteral("h:mm AP t")) : st.value(QStringLiteral("issued")).toString());
            self->_saveSigned();
            emit self->signingChanged();
        }
    });
}

void FenceEditorController::_saveSigned()
{
    // The statement is kept as the exact text RotorLab sent (those are the bytes that were signed).
    QSettings s;
    s.beginGroup(QStringLiteral("RotorLab/fenceBundles/%1").arg(_sentSerial));
    s.setValue(QStringLiteral("bundle"), _sentBundle.toBase64());
    s.setValue(QStringLiteral("statement"), _status.statement);
    s.setValue(QStringLiteral("signature"), _status.signature);
    s.setValue(QStringLiteral("kid"), _status.kid);
    s.endGroup();
}

void FenceEditorController::cancelSigning()
{
    if (!signingBusy()) {
        return;
    }
    ++_generation;
    _timer.stop();
    RlProvision::Status s = _status;
    s.phase = RlProvision::Phase::Expired;
    s.words = tr("You stopped waiting. Nothing was signed here. If the page is still open in your browser, closing it ends the request.");
    _setStatus(s);
}

void FenceEditorController::openPage()
{
    if (_status.phase == RlProvision::Phase::Waiting && !_status.submitUrl.isEmpty()) {
        QDesktopServices::openUrl(QUrl(_status.submitUrl));
    }
}

// ------------------------------------------------------------ write the fence
QString FenceEditorController::writeBlockedReason() const
{
    if (!_view.refusals.isEmpty()) {
        return _view.refusals.first();
    }
    Vehicle *v = MultiVehicleManager::instance()->activeVehicle();
    if (!v) {
        return tr("No aircraft is connected. Connect to the aircraft to write the fence.");
    }
    if (!v->geoFenceManager() || !v->geoFenceManager()->supported()) {
        return tr("This aircraft does not take a fence from the ground station.");
    }
    if (v->armed()) {
        return tr("The aircraft is armed. Write the fence on the ground; nothing was changed.");
    }
    if (_writeBusy) {
        return tr("A fence is being written.");
    }
    return {};
}

QString FenceEditorController::writeConfirmText() const
{
    return tr("This replaces the fence now on the aircraft with the %1 fence points shown. The mission and rally points are not "
              "changed. Click Ok to write the fence.").arg(_view.fencePointsE7.size());
}

void FenceEditorController::writeFenceToAircraft()
{
    const QString blocked = writeBlockedReason();
    if (!blocked.isEmpty()) {
        _writeWords = blocked;
        emit writeChanged();
        return;
    }
    Vehicle *v = MultiVehicleManager::instance()->activeVehicle();
    GeoFenceManager *gm = v->geoFenceManager();
    QmlObjectListModel polygons;
    QmlObjectListModel circles;
    auto *poly = new QGCFencePolygon(true, &polygons);
    for (const auto &p : _view.fencePointsE7) {
        poly->appendVertex(QGeoCoordinate(p.first / 1e7, p.second / 1e7));
    }
    polygons.append(poly);
    _writeBusy = true;
    _writeWords = tr("Writing the fence to the aircraft.");
    emit writeChanged();
    connect(gm, &PlanManager::sendComplete, this, &FenceEditorController::_onWriteComplete, Qt::UniqueConnection);
    connect(gm, &PlanManager::error, this, &FenceEditorController::_onWriteError, Qt::UniqueConnection);
    // The manager copies the polygons; the breach return point is left unset, as the stock fence tool does when none is placed.
    gm->sendToVehicle(QGeoCoordinate(), polygons, circles);
    polygons.clearAndDeleteContents();
}

void FenceEditorController::_onWriteComplete(bool error)
{
    if (!_writeBusy) {
        return;
    }
    _writeBusy = false;
    _writeWords = error ? tr("The aircraft did not take the fence. The fence on the aircraft may be unchanged or incomplete; read it back before relying on it.")
                        : tr("Fence written: %1 points. The aircraft's own fence settings are not changed by this.").arg(_view.fencePointsE7.size());
    emit writeChanged();
}

void FenceEditorController::_onWriteError(int, const QString &message)
{
    if (_writeBusy) {
        _writeWords = tr("The aircraft reported a problem writing the fence: %1").arg(message);
        emit writeChanged();
    }
}

void FenceEditorController::setUpPicture(const QString &state)
{
    ++_generation;
    _timer.stop();
    _status = RlProvision::Status();
    _signedSha.clear();
    _signedLine.clear();
    _writeWords.clear();
    _in.aircraftSerial = QStringLiteral("KA-0001");
    _in.profileId = QStringLiteral("kestrel-x4");
    _in.profileVersion = 2;
    _in.stack = Stack::ArduCopter;
    _in.fenceAction = 1;
    _in.fenceParams = {{QStringLiteral("FENCE_ENABLE"), 1.0}, {QStringLiteral("FENCE_TYPE"), 7.0},
                       {QStringLiteral("FENCE_ALT_MIN"), 0.0}, {QStringLiteral("FENCE_ALT_MAX"), 60.0}};
    _in.ekfOriginKnown = true;
    _pictureAssetName.clear();
    if (state == QLatin1String("matched")) {
        _pictureAssetName = tr("Kestrel X4 (KA-0001)");        // the matched aircraft's name, for the picture only
    }
    if (state == QLatin1String("ceilingoff")) {
        _in.fenceParams.insert(QStringLiteral("FENCE_ENABLE"), 0.0);   // the aircraft's ceiling is switched off
    } else if (state == QLatin1String("ceilingunread")) {
        _in.fenceParams.clear();                                       // parameters not read from the aircraft yet
    }
    if (state == QLatin1String("empty")) {
        _in.boundaryLatLon.clear();
        _in.ekfOriginKnown = false;
    } else if (state == QLatin1String("crossing")) {
        loadExample(2);
    } else {
        loadExample(0);
    }
    if (state == QLatin1String("waiting")) {
        _status.phase = RlProvision::Phase::Waiting;
        _status.code = QStringLiteral("KBMD-RTWX");
        _status.secondsLeft = 541;
        _status.words = tr("Open the page, compare the code, and submit.");
    } else if (state == QLatin1String("signed")) {
        _status.phase = RlProvision::Phase::Signed;
        _status.words = RlProvision::denialLine();
        _signedLine = tr("Signed by Sam Okafor at 2:11 PM CST. Saved with this aircraft.");
        _signedSha = _view.bundleSha256;
    } else if (state == QLatin1String("refused")) {
        _status.phase = RlProvision::Phase::Refused;
        _status.words = tr("RotorLab does not take setup files for signing yet. Nothing was changed.");
    } else if (state == QLatin1String("offline")) {
        _status.phase = RlProvision::Phase::Offline;
        _status.words = tr("RotorLab could not be reached. Nothing was sent. The fence on the aircraft is not changed.");
    }
    // The map: every picture uses the stand-in tile, except "nomap" (no map pictures) and "mapnofix" (aircraft without a 3D fix).
    _pictureMapMode = state == QLatin1String("nomap") ? 2 : 1;
    double cLat = 36.0, cLon = -97.0;
    if (!_in.boundaryLatLon.isEmpty()) {
        cLat = cLon = 0;
        for (const auto &p : _in.boundaryLatLon) { cLat += p.first; cLon += p.second; }
        cLat /= _in.boundaryLatLon.size();
        cLon /= _in.boundaryLatLon.size();
    }
    _pictureAircraft = {{QStringLiteral("valid"), true}, {QStringLiteral("lat"), cLat + 0.0003}, {QStringLiteral("lon"), cLon - 0.0008},
                        {QStringLiteral("lock"), state == QLatin1String("mapnofix") ? 2 : 3}};
    _pictureOperator = {{QStringLiteral("valid"), true}, {QStringLiteral("lat"), cLat - 0.0014}, {QStringLiteral("lon"), cLon + 0.0011}};
    emit inputChanged();
    _recompute();
    emit signingChanged();
}
