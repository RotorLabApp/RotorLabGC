/****************************************************************************
 *
 * RotorLab GC - DJI flight logs settings page (G115).
 *
 * Folders on this computer where DJI flight records are copied (a laptop
 * folder, a microSD card, a shared drive). Each new record is sent to
 * RotorLab on the RotorLab Connector's Device Key, and RotorLab files the
 * flight or leaves it in File Flights saying what is missing. In order: the
 * switch, the folders, what is sent with each log, and the list.
 *
 * Binds to `DjiLogSync` (rotorlab/DjiLogSync.h). It shows file names and
 * sizes only, never file contents, and never the key. Nothing here can hold
 * up a flight.
 *
 ****************************************************************************/

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts

import QGroundControl
import QGroundControl.Controls
import QGroundControl.Palette
import QGroundControl.ScreenTools

Rectangle {
    id:             root
    color:          qgcPal.window
    anchors.fill:   parent

    property real   _pad:       ScreenTools.defaultFontPixelWidth
    property string _addError:  ""

    QGCPalette { id: qgcPal; colorGroupEnabled: true }

    readonly property color _noteColor:  page.noteColor
    readonly property color _warnColor:  page.warnColor
    readonly property color _okColor:    page.okColor

    readonly property bool _connectorReady: RotorLabConnector.enabled && RotorLabConnector.configured

    function _sizeText(bytes) {
        if (bytes >= 1024 * 1024) {
            return qsTr("%1 MB").arg((bytes / (1024 * 1024)).toFixed(1))
        }
        return qsTr("%1 KB").arg(Math.max(1, Math.round(bytes / 1024)))
    }

    // [{id: -1, label: "None"}] then the cached list, plus the saved pick when
    // the list no longer has it (offline, or a job closed since).
    function _choices(rows, pickId, pickLabel) {
        var out = [{ id: -1, label: qsTr("None") }]
        var found = false
        for (var i = 0; i < rows.length; i++) {
            out.push(rows[i])
            if (rows[i].id === pickId) {
                found = true
            }
        }
        if (pickId > 0 && !found) {
            out.push({ id: pickId, label: pickLabel !== "" ? pickLabel : qsTr("Record %1").arg(pickId) })
        }
        return out
    }

    function _indexOf(list, id) {
        for (var i = 0; i < list.length; i++) {
            if (list[i].id === id) {
                return i
            }
        }
        return 0
    }

    function _addFolder(path) {
        _addError = DjiLogSync.addFolder(path)
        if (_addError === "") {
            folderField.text = ""
        }
    }

    Component.onCompleted: DjiLogSync.refreshPicklists()

    function confirmLanded(sysid, name) {
        mainWindow.showMessageDialog(
            qsTr("Has %1 landed?").arg(name),
            qsTr("Confirm only when you know %1 is on the ground. Sync, log collection and the " +
                 "other things that wait while an aircraft is armed start again. Its flight is not " +
                 "filed with a made-up landing time.").arg(name),
            Dialog.Cancel | Dialog.Ok,
            function() { RotorLabConnector.confirmLanded(sysid) })
    }

    component Card: ColumnLayout {
        property alias title: _h.text
        default property alias content: _body.data
        Layout.fillWidth:   true
        spacing:            ScreenTools.defaultFontPixelHeight / 3
        QGCLabel {
            id:                 _h
            Layout.fillWidth:   true
            wrapMode:           Text.WordWrap
            font.bold:          true
            font.pointSize:     ScreenTools.defaultFontPointSize + 1
        }
        Rectangle {
            Layout.fillWidth:   true
            color:              qgcPal.windowShade
            border.color:       qgcPal.groupBorder
            border.width:       1
            radius:             ScreenTools.defaultFontPixelHeight / 2
            implicitHeight:     _body.implicitHeight + _pad * 2
            ColumnLayout {
                id:         _body
                x:          _pad
                y:          _pad
                width:      parent.width - _pad * 2
                spacing:    ScreenTools.defaultFontPixelHeight / 2
            }
        }
    }

    component Note: QGCLabel {
        Layout.fillWidth: true
        wrapMode:         Text.WordWrap
        textFormat:       Text.PlainText
        color:            _noteColor
    }

    QGCFileDialog {
        id:             folderDialog
        title:          qsTr("Choose a folder with DJI flight logs")
        selectFolder:   true
        onAcceptedForLoad: (file) => root._addFolder(file)
    }

    RLPageLayout {
        id:             page
        anchors.fill:   parent

        ColumnLayout {
            Layout.fillWidth:   true
            spacing:            ScreenTools.defaultFontPixelHeight

            // ------------------------------------------------ 1. the switch

            Card {
                title: qsTr("DJI flight logs")

                QGCLabel {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: qsTr("Sends the flight records DJI Fly and DJI Pilot write to RotorLab, from folders " +
                               "on this computer. RotorLab reads the aircraft serial in each record and files " +
                               "the flight, or leaves it in File Flights and says what is missing.")
                }
                Note {
                    text: qsTr("A DJI controller plugged in by USB is not a folder on this computer, so GC " +
                               "cannot read it there. Copy the logs to a folder, a microSD card or a shared " +
                               "drive, and add that folder below.")
                }
                QGCCheckBox {
                    text:      qsTr("Send DJI flight logs from these folders")
                    checked:   DjiLogSync.enabled
                    enabled:   DjiLogSync.folders.length > 0
                    onClicked: DjiLogSync.enabled = checked
                }
                Note {
                    visible: DjiLogSync.folders.length === 0
                    text:    qsTr("Off until a folder is added.")
                }
                QGCLabel {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    visible:  !root._connectorReady
                    color:    _warnColor
                    text:     qsTr("Logs are sent on the RotorLab Connector's Device Key. Turn on the RotorLab " +
                                   "Connector and enter its key first. Logs found before then wait here.")
                }
                Note {
                    text: qsTr("Nothing here can hold up a flight. GC only reads these files: it never moves, " +
                               "changes or deletes them.")
                }
            }

            // ------------------------------------------------ 2. folders

            Card {
                title: qsTr("Folders")

                Repeater {
                    model: DjiLogSync.folderModel
                    RowLayout {
                        Layout.fillWidth: true
                        QGCLabel {
                            Layout.fillWidth: true
                            wrapMode:   Text.WrapAtWordBoundaryOrAnywhere
                            textFormat: Text.PlainText
                            text:       modelData.display
                        }
                        QGCLabel {
                            visible: !modelData.present
                            color:   _warnColor
                            text:    qsTr("Not found right now")
                        }
                        QGCButton {
                            text:      qsTr("Remove")
                            onClicked: DjiLogSync.removeFolder(modelData.path)
                        }
                    }
                }

                GridLayout {
                    id:               addRow
                    Layout.fillWidth: true
                    columns:          page.narrow ? 1 : 3
                    columnSpacing:    _pad
                    rowSpacing:       _pad / 2
                    TextField {
                        id:                     folderField
                        Layout.fillWidth:       true
                        Layout.minimumWidth:    ScreenTools.defaultFontPixelWidth * 12
                        Layout.preferredHeight: ScreenTools.defaultFontPixelHeight * 2
                        placeholderText:        qsTr("Folder path, or Browse")
                        color:                  page.inputTextColor
                        placeholderTextColor:   page.placeholderColor
                        selectByMouse:          true
                        leftPadding:            ScreenTools.defaultFontPixelWidth
                        onAccepted:             root._addFolder(text)
                        background: Rectangle {
                            color:        page.inputColor
                            radius:       4
                            border.width: folderField.activeFocus ? 2 : 1
                            border.color: folderField.activeFocus ? page.focusColor : page.inputBorderColor
                        }
                    }
                    QGCButton {
                        text:      qsTr("Browse")
                        onClicked: folderDialog.openForLoad()
                    }
                    QGCButton {
                        text:      qsTr("Add folder")
                        enabled:   folderField.text.trim().length > 0
                        onClicked: root._addFolder(folderField.text)
                    }
                }
                QGCLabel {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    visible:  root._addError !== ""
                    color:    _warnColor
                    text:     root._addError
                }
                Note {
                    text: qsTr("GC looks in each folder and one level of subfolders for files named " +
                               "DJIFlightRecord_….txt. A file is sent once it has not changed for 10 seconds, " +
                               "so a file still being copied is never sent half written. GC looks again " +
                               "every 5 minutes, and at once when a folder changes.")
                }
                RowLayout {
                    QGCButton {
                        text:      qsTr("Look now")
                        enabled:   DjiLogSync.enabled
                        onClicked: DjiLogSync.rescanNow()
                    }
                }
            }

            // ------------------------------------------------ 3. context

            Card {
                title: qsTr("Sent with each log")

                QGCCheckBox {
                    text:      qsTr("Use the current crew pick for pilot, purpose and site")
                    checked:   DjiLogSync.useCrewPick
                    onClicked: DjiLogSync.useCrewPick = checked
                }
                Note {
                    text: DjiLogSync.useCrewPick
                          ? qsTr("A log written after the crew screen was answered takes the pilot, purpose " +
                                 "and site picked there. A log written before that goes without them, and " +
                                 "RotorLab leaves it in File Flights for a person to finish. A later change " +
                                 "of pilot does not change logs already found.")
                          : qsTr("No pilot, purpose or site is sent. RotorLab leaves a log with no pilot in " +
                                 "File Flights for a person to finish.")
                }

                GridLayout {
                    id:               pickGrid
                    Layout.fillWidth: true
                    columns:          page.narrow ? 1 : 2
                    columnSpacing:    _pad * 2
                    rowSpacing:       _pad / 2

                    QGCLabel {
                        Layout.preferredWidth: page.narrow ? -1 : page.labelColumnWidth(pickGrid.width)
                        wrapMode: Text.WordWrap
                        text:     qsTr("Job")
                    }
                    QGCComboBox {
                        id:                  jobBox
                        Layout.fillWidth:    true
                        Layout.maximumWidth: page.fieldMaxWidthFor(pickGrid.width, pickGrid.columnSpacing)
                        property var choices: root._choices(DjiLogSync.jobs, DjiLogSync.jobId, DjiLogSync.jobLabel)
                        model:               choices
                        textRole:            "label"
                        currentIndex:        root._indexOf(choices, DjiLogSync.jobId)
                        onActivated: (index) => DjiLogSync.setJob(choices[index].id, choices[index].label)
                    }

                    QGCLabel {
                        Layout.preferredWidth: page.narrow ? -1 : page.labelColumnWidth(pickGrid.width)
                        wrapMode: Text.WordWrap
                        text:     qsTr("Operating area")
                    }
                    QGCComboBox {
                        id:                  areaBox
                        Layout.fillWidth:    true
                        Layout.maximumWidth: page.fieldMaxWidthFor(pickGrid.width, pickGrid.columnSpacing)
                        property var choices: root._choices(DjiLogSync.areas, DjiLogSync.areaId, DjiLogSync.areaLabel)
                        model:               choices
                        textRole:            "label"
                        currentIndex:        root._indexOf(choices, DjiLogSync.areaId)
                        onActivated: (index) => DjiLogSync.setArea(choices[index].id, choices[index].label)
                    }
                }
                Note {
                    visible: DjiLogSync.picklistText !== ""
                    text:    DjiLogSync.picklistText
                }
                RowLayout {
                    QGCButton {
                        text:      qsTr("Refresh lists")
                        enabled:   root._connectorReady && !DjiLogSync.picklistsBusy
                        onClicked: DjiLogSync.refreshPicklists()
                    }
                }
                Note {
                    text: qsTr("The job and area are optional. Each goes only with logs written after you " +
                               "pick it.")
                }
            }

            // ------------------------------------------------ 4. the list

            Card {
                title: qsTr("DJI flight logs found")

                QGCLabel {
                    Layout.fillWidth: true
                    wrapMode:   Text.WordWrap
                    textFormat: Text.PlainText
                    visible:    DjiLogSync.stopText !== ""
                    color:      _warnColor
                    text:       DjiLogSync.stopText
                }

                // An aircraft lost while armed still counts as armed: sync,
                // log collection and the rest wait until it is back or the
                // operator confirms it has landed.
                Repeater {
                    model: RotorLabConnector.lostVehicles
                    RowLayout {
                        Layout.fillWidth: true
                        QGCLabel {
                            Layout.fillWidth: true
                            wrapMode:   Text.WordWrap
                            textFormat: Text.PlainText
                            color:      _warnColor
                            text:       modelData.text
                        }
                        QGCButton {
                            text:      qsTr("It has landed")
                            onClicked: root.confirmLanded(modelData.sysid, modelData.name)
                        }
                    }
                }
                QGCLabel {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: DjiLogSync.waitingCount > 0
                          ? qsTr("%n log(s) waiting to send.", "", DjiLogSync.waitingCount)
                          : qsTr("Nothing waiting to send.")
                }
                QGCLabel {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    visible:  DjiLogSync.attentionCount > 0
                    color:    _warnColor
                    text:     qsTr("%n log(s) need attention. Each one says why.", "", DjiLogSync.attentionCount)
                }
                RowLayout {
                    Layout.fillWidth: true
                    QGCButton {
                        text:      qsTr("Try now")
                        enabled:   root._connectorReady && DjiLogSync.waitingCount > 0
                        onClicked: DjiLogSync.retryAll()
                    }
                    QGCButton {
                        text:      qsTr("Refresh from RotorLab")
                        enabled:   root._connectorReady && !DjiLogSync.refreshBusy
                        onClicked: DjiLogSync.refreshFromRotorLab()
                    }
                }
                Note {
                    visible: DjiLogSync.refreshText !== ""
                    text:    DjiLogSync.refreshText
                }

                Repeater {
                    model: DjiLogSync.model
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 0
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: _pad
                            QGCLabel {
                                Layout.fillWidth: true
                                wrapMode:   Text.WrapAtWordBoundaryOrAnywhere
                                textFormat: Text.PlainText
                                text:       modelData.name + "  (" + root._sizeText(modelData.size) + ")"
                            }
                            QGCButton {
                                visible:   modelData.canRetry
                                text:      qsTr("Try again")
                                onClicked: DjiLogSync.retry(modelData.id)
                            }
                            QGCButton {
                                visible:   modelData.state === "done" || modelData.state === "attention"
                                           || modelData.state === "missing"
                                text:      qsTr("Remove")
                                onClicked: DjiLogSync.forget(modelData.id)
                            }
                        }
                        QGCLabel {
                            Layout.fillWidth: true
                            wrapMode:   Text.WrapAtWordBoundaryOrAnywhere
                            textFormat: Text.PlainText
                            color:      modelData.state === "attention" || modelData.state === "missing" ? _warnColor
                                        : modelData.state === "done" ? qgcPal.text : _noteColor
                            text:       modelData.stateText
                        }
                        Note {
                            visible: modelData.missing !== ""
                            text:    modelData.missing
                        }
                        Note {
                            visible: modelData.flightRef !== ""
                            text:    qsTr("Flight %1").arg(modelData.flightRef)
                        }
                        Note {
                            visible: modelData.lastError !== ""
                            text:    modelData.lastError
                        }
                    }
                }
                Note {
                    text: qsTr("Remove takes a log off this list only. The file in its folder is not touched, " +
                               "and nothing in RotorLab changes.")
                }
            }
        }
    }
}
