/****************************************************************************
 *
 * (c) 2009-2024 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QLoggingCategory>
#include <QtCore/QMap>
#include <QtCore/QObject>
#include <QtCore/QTimer>

#include <atomic>

#include "MAVLinkLib.h"

class MockLink;

Q_DECLARE_LOGGING_CATEGORY(MockLinkMissionItemHandlerLog)

class MockLinkMissionItemHandler : public QObject
{
    Q_OBJECT

public:
    MockLinkMissionItemHandler(MockLink *mockLink);
    ~MockLinkMissionItemHandler();

    // Prepares for destruction on correct thread
    void shutdown();

    /// Called to handle mission item related messages. All messages should be passed to this method.
    /// It will handle the appropriate set.
    ///     @return true: message handled
    bool handleMessage(const mavlink_message_t &msg);

    enum FailureMode_t {
        FailNone,                           // No failures
        FailReadRequestListNoResponse,      // Don't send MISSION_COUNT in response to MISSION_REQUEST_LIST
        FailReadRequestListFirstResponse,   // Don't send MISSION_COUNT in response to first MISSION_REQUEST_LIST, allow subsequent to go through
        FailReadRequest0NoResponse,         // Don't send MISSION_ITEM in response to MISSION_REQUEST item 0
        FailReadRequest1NoResponse,         // Don't send MISSION_ITEM in response to MISSION_REQUEST item 1
        FailReadRequest1FirstResponse,      // Don't send MISSION_ITEM in response to MISSION_REQUEST item 1 on first try, allow subsequent request to go through
        FailReadRequest0IncorrectSequence,  // Respond to MISSION_REQUEST 0 with incorrect sequence number in  MISSION_ITEM
        FailReadRequest1IncorrectSequence,  // Respond to MISSION_REQUEST 1 with incorrect sequence number in  MISSION_ITEM
        FailReadRequest0ErrorAck,           // Respond to MISSION_REQUEST 0 with MISSION_ACK error
        FailReadRequest1ErrorAck,           // Respond to MISSION_REQUEST 1 bogus MISSION_ACK error
        FailWriteMissionCountNoResponse,    // Don't respond to MISSION_COUNT with MISSION_REQUEST 0
        FailWriteMissionCountFirstResponse, // Don't respond to first MISSION_COUNT with MISSION_REQUEST 0, respond to subsequent MISSION_COUNT requests
        FailWriteRequest1NoResponse,        // Don't respond to MISSION_ITEM 0 with MISSION_REQUEST 1
        FailWriteRequest0IncorrectSequence, // Item 0 MISSION_REQUEST sent has wrong sequence number
        FailWriteRequest1IncorrectSequence, // Item 1 MISSION_REQUEST sent has wrong sequence number
        FailWriteRequest0ErrorAck,          // Instead of sending MISSION_REQUEST 0, send MISSION_ACK error
        FailWriteRequest1ErrorAck,          // Instead of sending MISSION_REQUEST 1, send MISSION_ACK error
        FailWriteFinalAckNoResponse,        // Don't send the final MISSION_ACK
        FailWriteFinalAckErrorAck,          // Send an error as the final MISSION_ACK
        FailWriteFinalAckMissingRequests,   // Send the MISSION_ACK before all items have been requested
        FailWriteEmptyListFirstAckLost,     // Don't send the MISSION_ACK for the first MISSION_COUNT 0, ack subsequent ones (lost ack, G92)
        FailWriteRequest1Delayed,           // Send MISSION_REQUEST 1 only after _writeRequestDelayMs, once (lost requests healed by vehicle retry, G93)
        FailWriteRequest1NoResponseStaysBusy, // Never send MISSION_REQUEST 1 and keep the upload open like PX4 does, until cancelled (G93)
    };

    /// Delay used by FailWriteRequest1Delayed: longer than one PlanManager ack timeout (1.5 s), shorter than PX4's 5 s
    static constexpr int _writeRequestDelayMs = 2500;

    /// Sets a failure mode for unit testing
    ///     @param failureMode Type of failure to simulate
    ///     @param failureAckResult Error to send if one the ack error modes
    void setFailureMode(FailureMode_t failureMode, MAV_MISSION_RESULT failureAckResult);

    /// Called to send a MISSION_ACK message while the MissionManager is in idle state
    void sendUnexpectedMissionAck(MAV_MISSION_RESULT ackType);

    /// Called to send a MISSION_ITEM message while the MissionManager is in idle state
    void sendUnexpectedMissionItem();

    /// Called to send a MISSION_REQUEST message while the MissionManager is in idle state
    void sendUnexpectedMissionRequest();

    /// Reset the state of the MissionItemHandler to no items, no transactions in progress.
    void reset() { _missionItems.clear(); }

    void setSendHomePositionOnEmptyList(bool sendHomePositionOnEmptyList) { _sendHomePositionOnEmptyList = sendHomePositionOnEmptyList; }

    /// Emulates PX4 v1.15 with an upload of staleType still open (MAVLINK_WPM_STATE_GETLIST, seq > 0) whose transfer
    /// partner is partnerSystemId/partnerComponentId (-1: this ground station). Every MISSION_COUNT is answered with
    /// MISSION_ACK MAV_MISSION_ERROR stamped with staleType and addressed to that partner ("WPM: REJ. CMD: Busy"), until
    /// the partner sends MISSION_ACK MAV_MISSION_OPERATION_CANCELLED for staleType. MAV_MISSION_TYPE_ENUM_END clears it.
    void setBusyStaleTransfer(MAV_MISSION_TYPE staleType, int partnerSystemId = -1, int partnerComponentId = -1);
    bool busyStaleTransfer() const { return _staleTransferType != MAV_MISSION_TYPE_ENUM_END; }

    /// Drop (lose) the next MISSION_ACK MAV_MISSION_OPERATION_CANCELLED from the ground station
    void setDropNextCancel(bool drop) { _dropNextCancel = drop; }

    /// Number of MISSION_ACK MAV_MISSION_OPERATION_CANCELLED received from the ground station
    int cancelAckCount() const { return _cancelAckCount; }

    /// Number of MISSION_COUNT messages received from the ground station
    int missionCountCount() const { return _missionCountCount; }

    /// MISSION_SET_CURRENT messages received, and the last seq asked for (-1: none)
    int missionSetCurrentCount() const { return _missionSetCurrentCount; }
    int lastMissionSetCurrentSeq() const { return _lastMissionSetCurrentSeq; }

private slots:
    void _missionItemResponseTimeout();

private:
    void _handleMissionRequestList(const mavlink_message_t &msg);
    void _handleMissionRequest(const mavlink_message_t &msg);
    void _handleMissionItem(const mavlink_message_t &msg);
    void _handleMissionCount(const mavlink_message_t &msg);
    void _handleMissionClearAll(const mavlink_message_t &msg);
    void _handleMissionAck(const mavlink_message_t &msg);
    void _sendAckForType(MAV_MISSION_RESULT ackType, MAV_MISSION_TYPE missionType, uint8_t targetSystem, uint8_t targetComponent) const;
    void _requestNextMissionItem(int sequenceNumber);
    void _sendAck(MAV_MISSION_RESULT ackType) const;
    void _startMissionItemResponseTimer();

    MockLink *_mockLink = nullptr;

    int _writeSequenceCount = 0;    ///< Numbers of items about to be written
    int _writeSequenceIndex = 0;    ///< Current index being reqested

    typedef QMap<uint16_t, mavlink_mission_item_int_t> MissionItemList_t;

    MAV_MISSION_TYPE _requestType = MAV_MISSION_TYPE_MISSION;
    MissionItemList_t _missionItems;
    MissionItemList_t _fenceItems;
    MissionItemList_t _rallyItems;

    QTimer _missionItemResponseTimer;
    FailureMode_t _failureMode = FailNone;
    MAV_MISSION_RESULT _failureAckResult;
    bool _sendHomePositionOnEmptyList = false;
    bool _failReadRequestListFirstResponse = true;
    bool _failReadRequest1FirstResponse = true;
    bool _failWriteMissionCountFirstResponse = true;
    bool _failWriteEmptyListFirstAck = true;
    bool _failWriteRequest1Delay = true;
    std::atomic<int> _staleTransferType{MAV_MISSION_TYPE_ENUM_END};
    std::atomic<int> _stalePartnerSystemId{0};
    std::atomic<int> _stalePartnerComponentId{0};
    std::atomic<bool> _dropNextCancel{false};
    std::atomic<int> _cancelAckCount{0};
    std::atomic<int> _missionCountCount{0};
    std::atomic<int> _missionSetCurrentCount{0};
    std::atomic<int> _lastMissionSetCurrentSeq{-1};
};

