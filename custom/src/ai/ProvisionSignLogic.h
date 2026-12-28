#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include "net/HttpClient.h"

/// G124 / A339: the station's side of "send the setup bundle for signing".
///
/// RotorLab signs the bundle a person submits in their own browser; the signature says who submitted it and that it
/// is unchanged. It never says anyone reviewed, approved or cleared the fence, and a missing, slow or refused
/// signature never stops a flight. This code only reads RotorLab's replies and turns them into one status for the
/// screen. It does no network call (RotorLabClient does), holds no key and verifies no signature.
///
/// Wire:
///   POST /api/v1/aircraft/{id}/provision-signature  {serial, bundle: base64 of the exact bytes}
///        202 {request_id, submit_url, code, expires_in, interval, bundle_sha256}
///   GET  /api/v1/aircraft/{id}/provision-signature?request_id=
///        202 {status:"waiting", expires_in, interval}   200 {statement, signature, kid}
///        410 {status: expired|declined|collected, error}
namespace RlProvision {

enum class Phase {
    Idle,       ///< nothing asked
    Starting,   ///< the start request is on its way
    Waiting,    ///< show the code and the page link; poll every `intervalS`
    Signed,     ///< RotorLab's statement and signature are in hand
    Declined,   ///< the person declined
    Expired,    ///< ran out of time, replaced, or already collected
    Refused,    ///< RotorLab said no at the start (its own words are in `words`)
    Offline,    ///< the network did not answer (a later try may work; none is made automatically)
};

struct Status
{
    Phase phase = Phase::Idle;
    QString words;          ///< what the screen says for this state; RotorLab's own sentence for a refusal
    QString requestId;
    QString submitUrl;
    QString code;           ///< e.g. "KBMD-RTWX", shown to the person to compare
    int secondsLeft = 0;
    int intervalS = 3;      ///< seconds between polls (at least 1)
    QString bundleSha256;   ///< of the bytes this station sent
    QByteArray statement;   ///< RotorLab's statement text, when Signed
    QByteArray signature;
    QString kid;
    bool keepPolling() const { return phase == Phase::Waiting; }
    bool done() const { return phase != Phase::Idle && phase != Phase::Starting && phase != Phase::Waiting; }
};

/// The sentence the Signed screen carries, and the only place it may use the word "approved".
QString denialLine();

/// The start request body: {"serial": ..., "bundle": base64(bytes)}.
QJsonObject startBody(const QString &serial, const QByteArray &bundleBytes);

/// The status after the start request answered. `bundleBytes` are the bytes that were sent: the answer must name
/// their SHA-256, or nothing is waited for.
Status onStartReply(const HttpReply &reply, const QByteArray &bundleBytes);

/// The status after a poll answered. `previous` is the Waiting status being polled. A network failure keeps
/// waiting while time is left (one dropped poll is not an ending), and reports Offline once `maxMisses`
/// polls in a row failed.
Status onPollReply(const HttpReply &reply, const Status &previous, const QByteArray &bundleBytes, const QString &serial,
                   int missedBefore, int *missedNow, int maxMisses = 5);

/// The same status with `elapsedS` seconds taken off the time left; Expired when none is left.
Status afterSeconds(const Status &s, int elapsedS);

} // namespace RlProvision
