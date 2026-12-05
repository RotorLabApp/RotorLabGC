/****************************************************************************
 *
 * RotorLab GC (G117): plans for each aircraft, in the Plan view.
 *
 * Shown only with two or more aircraft connected (SwarmControl.stripVisible),
 * so the single-vehicle Plan view is unchanged. One row per connected
 * aircraft, named by G116's one name. The crew assigns each plan by hand,
 * uploads each to its own aircraft, opens the upload summary, and starts one
 * aircraft or the selected set through G116's named confirmation.
 *
 * Spacing results are warnings only.
 *
 * G117 part 2: "Pull group from RotorLab" reads a mission group (reads only).
 * Each pulled leg is assigned to an aircraft by hand from that aircraft's row
 * ("From group"); the planned aircraft, the facts, the pilots' words and the
 * authorization's recorded number are information only.
 *
 ****************************************************************************/

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import QGroundControl
import QGroundControl.Controls
import QGroundControl.Palette
import QGroundControl.ScreenTools

Rectangle {
    id: panel

    property var planMasterController: null     ///< the Plan view's own controller, for "From editor"
    signal closeRequested()

    readonly property real _pad:        ScreenTools.defaultFontPixelWidth
    readonly property var  _rows:       SwarmPlanning.rows
    readonly property var  _summary:    SwarmPlanning.summary
    readonly property var  _results:    SwarmControl.results
    readonly property bool _hasResults: _results.rows !== undefined && _results.rows.length > 0
    property bool   _showSummary:   false
    property string _note:          ""
    property var    _confirm:       null        ///< {token, title, message, second}
    property int    _librarySysid:  0
    property int    _groupSysid:    0
    property bool   _showGroups:    false
    readonly property var  _group:  SwarmGroupPull.group
    readonly property bool _hasGroup: SwarmGroupPull.hasGroup
    property int    _fileSysid:     0

    color:          Qt.rgba(qgcPal.window.r, qgcPal.window.g, qgcPal.window.b, 0.95)
    border.color:   qgcPal.groupBorder
    border.width:   1
    radius:         ScreenTools.defaultFontPixelHeight / 3

    Accessible.role:    Accessible.Grouping
    Accessible.name:    qsTr("Plans for each aircraft")

    QGCPalette { id: qgcPal; colorGroupEnabled: true }

    Connections {
        target: SwarmPlanning
        function onMessage(text) { panel._note = text }
    }

    function _showResult(text) {
        _note = text
    }

    function _openConfirm(map) {
        if (!map.ok) {
            _note = map.reason
            return
        }
        _confirm = { token: map.token, title: map.title, message: map.message, second: false }
    }

    QGCFileDialog {
        id:             fileDialog
        folder:         QGroundControl.settingsManager.appSettings.missionSavePath
        nameFilters:    [ qsTr("Plan Files (*.plan)") ]
        onAcceptedForLoad: (file) => {
            var why = SwarmPlanning.assignFile(panel._fileSysid, file)
            panel._note = why
            close()
        }
    }

    QGCFlickable {
        anchors.fill:       parent
        anchors.margins:    _pad
        contentHeight:      mainColumn.implicitHeight
        clip:               true

        ColumnLayout {
            id:         mainColumn
            width:      parent.width
            spacing:    _pad / 2

            RowLayout {
                Layout.fillWidth: true
                QGCLabel {
                    Layout.fillWidth:   true
                    text:               qsTr("Plans for each aircraft")
                    font.pointSize:     ScreenTools.mediumFontPointSize
                    Accessible.role:    Accessible.Heading
                }
                QGCButton {
                    text:       qsTr("Close")
                    onClicked:  panel.closeRequested()
                }
            }

            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                textFormat:         Text.PlainText
                text:               qsTr("Assign one plan to each aircraft by hand. Each upload goes only to the aircraft it was assigned to. Spacing results are warnings only.")
            }

            // Spacing distances (settings, kept on this computer)
            RowLayout {
                Layout.fillWidth: true
                spacing: _pad
                QGCLabel { text: qsTr("Spacing warning within") }
                QGCTextField {
                    id:                     hField
                    Layout.preferredWidth:  ScreenTools.defaultFontPixelWidth * 7
                    text:                   SwarmPlanning.spacingHorizontalM.toFixed(0)
                    inputMethodHints:       Qt.ImhFormattedNumbersOnly
                    Accessible.name:        qsTr("Horizontal spacing distance in meters")
                    onEditingFinished:      SwarmPlanning.spacingHorizontalM = parseFloat(text)
                }
                QGCLabel { text: qsTr("m horizontally and") }
                QGCTextField {
                    id:                     vField
                    Layout.preferredWidth:  ScreenTools.defaultFontPixelWidth * 7
                    text:                   SwarmPlanning.spacingVerticalM.toFixed(0)
                    inputMethodHints:       Qt.ImhFormattedNumbersOnly
                    Accessible.name:        qsTr("Vertical spacing distance in meters")
                    onEditingFinished:      SwarmPlanning.spacingVerticalM = parseFloat(text)
                }
                QGCLabel { text: qsTr("m vertically") }
            }

            // ------------------------------------------------ mission group from RotorLab
            ColumnLayout {
                Layout.fillWidth:   true
                spacing:            _pad / 4

                Flow {
                    Layout.fillWidth:   true
                    spacing:            _pad / 2
                    QGCButton {
                        text:       qsTr("Pull group from RotorLab")
                        enabled:    !SwarmGroupPull.busy
                        Accessible.name: qsTr("List the mission groups on RotorLab")
                        onClicked: {
                            panel._showGroups = true
                            SwarmGroupPull.refreshGroups()
                        }
                    }
                    QGCButton {
                        text:       qsTr("Close group")
                        visible:    panel._hasGroup
                        onClicked: {
                            panel._groupSysid = 0
                            SwarmGroupPull.clearGroup()
                        }
                    }
                }
                QGCLabel {
                    Layout.fillWidth:   true
                    visible:            SwarmGroupPull.status !== ""
                    wrapMode:           Text.WordWrap
                    textFormat:         Text.PlainText
                    text:               SwarmGroupPull.status
                }
                Flow {
                    Layout.fillWidth:   true
                    spacing:            _pad / 2
                    visible:            panel._showGroups && SwarmGroupPull.groups.length > 0
                    Repeater {
                        model: panel._showGroups ? SwarmGroupPull.groups : []
                        QGCButton {
                            text:       qsTr("%1 (%2)").arg(modelData.name).arg(modelData.detail)
                            textFormat: Text.PlainText
                            enabled:    !SwarmGroupPull.busy
                            Accessible.name: qsTr("Pull mission group %1").arg(modelData.name)
                            onClicked: {
                                panel._showGroups = false
                                panel._groupSysid = 0
                                SwarmGroupPull.pullGroup(modelData.id)
                            }
                        }
                    }
                }

                // The pulled group: information, then its legs.
                Rectangle {
                    Layout.fillWidth:   true
                    visible:            panel._hasGroup
                    implicitHeight:     groupColumn.implicitHeight + _pad
                    color:              "transparent"
                    border.color:       qgcPal.groupBorder
                    border.width:       1
                    radius:             ScreenTools.defaultFontPixelHeight / 4
                    Accessible.role:    Accessible.Grouping
                    Accessible.name:    panel._hasGroup ? qsTr("Mission group %1").arg(panel._group.name) : ""

                    ColumnLayout {
                        id:                 groupColumn
                        anchors.left:       parent.left
                        anchors.right:      parent.right
                        anchors.top:        parent.top
                        anchors.margins:    _pad / 2
                        spacing:            _pad / 4

                        QGCLabel {
                            Layout.fillWidth:   true
                            font.bold:          true
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            text:               panel._hasGroup
                                                ? (panel._group.jobTitle !== "" ? qsTr("Group: %1 (job: %2)").arg(panel._group.name).arg(panel._group.jobTitle)
                                                                                : qsTr("Group: %1").arg(panel._group.name))
                                                : ""
                        }
                        QGCLabel {
                            Layout.fillWidth:   true
                            visible:            panel._hasGroup && panel._group.notes !== ""
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            text:               panel._hasGroup ? panel._group.notes : ""
                        }
                        QGCLabel {
                            Layout.fillWidth:   true
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            font.pointSize:     ScreenTools.smallFontPointSize
                            text:               panel._hasGroup ? panel._group.info : ""
                        }
                        Repeater {
                            model: panel._hasGroup ? panel._group.authorization : []
                            QGCLabel {
                                Layout.fillWidth:   true
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                text:               modelData
                            }
                        }
                        QGCLabel {
                            Layout.fillWidth:   true
                            visible:            panel._hasGroup && panel._group.authorizationNote !== ""
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            text:               panel._hasGroup ? panel._group.authorizationNote : ""
                        }
                        Repeater {
                            model: panel._hasGroup ? panel._group.pilots : []
                            QGCLabel {
                                Layout.fillWidth:   true
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                text:               modelData
                            }
                        }
                        Repeater {
                            model: panel._hasGroup ? panel._group.facts : []
                            QGCLabel {
                                Layout.fillWidth:   true
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                text:               qsTr("Look at: %1").arg(modelData)
                            }
                        }
                        Repeater {
                            model: panel._hasGroup ? panel._group.legs : []
                            ColumnLayout {
                                Layout.fillWidth:   true
                                spacing:            0
                                QGCLabel {
                                    Layout.fillWidth:   true
                                    font.bold:          true
                                    wrapMode:           Text.WordWrap
                                    textFormat:         Text.PlainText
                                    text:               modelData.missionName !== ""
                                                        ? qsTr("Leg %1: %2").arg(modelData.label).arg(modelData.missionName)
                                                        : qsTr("Leg %1").arg(modelData.label)
                                }
                                QGCLabel {
                                    Layout.fillWidth:   true
                                    visible:            modelData.planStatus !== ""
                                    wrapMode:           Text.WordWrap
                                    textFormat:         Text.PlainText
                                    color:              modelData.ready ? qgcPal.text : qgcPal.warningText
                                    text:               modelData.planStatus
                                }
                                QGCLabel {
                                    Layout.fillWidth:   true
                                    visible:            modelData.sortieText !== ""
                                    wrapMode:           Text.WordWrap
                                    textFormat:         Text.PlainText
                                    text:               modelData.sortieText
                                }
                                QGCLabel {
                                    Layout.fillWidth:   true
                                    visible:            modelData.aircraftText !== ""
                                    wrapMode:           Text.WordWrap
                                    textFormat:         Text.PlainText
                                    font.pointSize:     ScreenTools.smallFontPointSize
                                    text:               modelData.aircraftText
                                }
                                QGCLabel {
                                    Layout.fillWidth:   true
                                    wrapMode:           Text.WordWrap
                                    textFormat:         Text.PlainText
                                    text:               modelData.assignedTo !== ""
                                                        ? qsTr("Assigned to %1").arg(modelData.assignedTo)
                                                        : (modelData.ready ? qsTr("Not assigned. Use From group on an aircraft's row.") : "")
                                    visible:            text !== ""
                                }
                            }
                        }
                        QGCLabel {
                            Layout.fillWidth:   true
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            font.pointSize:     ScreenTools.smallFontPointSize
                            visible:            panel._hasGroup && panel._group.note !== ""
                            text:               panel._hasGroup ? panel._group.note : ""
                        }
                    }
                }
            }

            // ------------------------------------------------ one row per aircraft
            Repeater {
                model: panel._rows

                Rectangle {
                    Layout.fillWidth:   true
                    implicitHeight:     rowColumn.implicitHeight + _pad
                    color:              "transparent"
                    border.color:       (modelData.mark !== "" || modelData.mismatch !== "") ? qgcPal.warningText : qgcPal.groupBorder
                    border.width:       (modelData.mark !== "" || modelData.mismatch !== "") ? 2 : 1
                    radius:             ScreenTools.defaultFontPixelHeight / 4

                    Accessible.role:    Accessible.Grouping
                    Accessible.name:    modelData.name

                    ColumnLayout {
                        id:                 rowColumn
                        anchors.left:       parent.left
                        anchors.right:      parent.right
                        anchors.top:        parent.top
                        anchors.margins:    _pad / 2
                        spacing:            _pad / 4

                        RowLayout {
                            Layout.fillWidth: true
                            QGCCheckBox {
                                text:               qsTr("Selected")
                                checked:            modelData.selected
                                enabled:            modelData.hasPlan
                                Accessible.name:    qsTr("Select %1 for start").arg(modelData.name)
                                onClicked:          SwarmPlanning.setSelected(modelData.sysid, checked)
                            }
                            QGCLabel {
                                text:           modelData.name
                                font.bold:      true
                                textFormat:     Text.PlainText
                            }
                            QGCLabel {
                                Layout.fillWidth:   true
                                elide:              Text.ElideRight
                                textFormat:         Text.PlainText
                                text:               modelData.hasPlan ? modelData.headline : qsTr("No plan assigned")
                            }
                        }

                        QGCLabel {
                            Layout.fillWidth:   true
                            visible:            modelData.slotLabel !== undefined && modelData.slotLabel !== ""
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            text:               visible ? (modelData.sortieId !== ""
                                                           ? qsTr("Group leg %1, sortie %2").arg(modelData.slotLabel).arg(modelData.sortieId)
                                                           : qsTr("Group leg %1").arg(modelData.slotLabel))
                                                        : ""
                        }

                        // Why nothing goes to this aircraft until the crew assigns again.
                        QGCLabel {
                            Layout.fillWidth:   true
                            visible:            modelData.mark !== ""
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            color:              qgcPal.warningText
                            text:               qsTr("Held: %1. Nothing is uploaded or started for this row until the plan is assigned again.").arg(modelData.mark)
                        }
                        QGCLabel {
                            Layout.fillWidth:   true
                            visible:            modelData.mismatch !== ""
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            color:              qgcPal.warningText
                            text:               modelData.mismatch
                        }
                        QGCLabel {
                            Layout.fillWidth:   true
                            visible:            modelData.hasPlan
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            text:               modelData.status
                        }
                        Repeater {
                            model: modelData.warnings
                            QGCLabel {
                                Layout.fillWidth:   true
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                color:              qgcPal.warningText
                                text:               qsTr("Warning: %1").arg(modelData)
                            }
                        }

                        Flow {
                            Layout.fillWidth:   true
                            spacing:            _pad / 2
                            QGCButton {
                                text:       qsTr("From file")
                                visible:    modelData.connected
                                Accessible.name: qsTr("Assign a plan file to %1").arg(modelData.name)
                                onClicked: {
                                    panel._fileSysid = modelData.sysid
                                    fileDialog.openForLoad()
                                }
                            }
                            QGCButton {
                                text:       qsTr("From library")
                                visible:    modelData.connected
                                Accessible.name: qsTr("Assign a RotorLab library mission to %1").arg(modelData.name)
                                onClicked:  panel._librarySysid = (panel._librarySysid === modelData.sysid ? 0 : modelData.sysid)
                            }
                            QGCButton {
                                text:       qsTr("From group")
                                visible:    modelData.connected && panel._hasGroup
                                Accessible.name: qsTr("Assign a pulled group leg to %1").arg(modelData.name)
                                onClicked:  panel._groupSysid = (panel._groupSysid === modelData.sysid ? 0 : modelData.sysid)
                            }
                            QGCButton {
                                text:       qsTr("From editor")
                                visible:    modelData.connected
                                Accessible.name: qsTr("Assign the plan in the editor to %1").arg(modelData.name)
                                onClicked:  panel._note = SwarmPlanning.assignEditor(modelData.sysid, panel.planMasterController)
                            }
                            QGCButton {
                                text:       qsTr("Assign again")
                                visible:    modelData.hasPlan && modelData.mark !== "" && modelData.connected
                                Accessible.name: qsTr("Assign the plan again to %1").arg(modelData.name)
                                onClicked:  panel._note = SwarmPlanning.reassign(modelData.sysid)
                            }
                            QGCButton {
                                text:       qsTr("Upload to %1").arg(modelData.name)
                                visible:    modelData.hasPlan
                                enabled:    modelData.canUpload
                                onClicked:  panel._note = SwarmPlanning.upload(modelData.sysid)
                            }
                            QGCButton {
                                text:       qsTr("Start %1").arg(modelData.name)
                                visible:    modelData.hasPlan
                                enabled:    modelData.canStart
                                onClicked:  panel._openConfirm(SwarmPlanning.prepareStart(modelData.sysid))
                            }
                            QGCButton {
                                text:       qsTr("Remove plan")
                                visible:    modelData.hasPlan
                                onClicked:  SwarmPlanning.clearAssignment(modelData.sysid)
                            }
                        }
                        QGCLabel {
                            Layout.fillWidth:   true
                            visible:            modelData.hasPlan && !modelData.canStart
                            wrapMode:           Text.WordWrap
                            textFormat:         Text.PlainText
                            font.pointSize:     ScreenTools.smallFontPointSize
                            text:               qsTr("Start not available: %1").arg(modelData.startRefusal)
                        }

                        // Pulled group legs, for this row only. The crew picks one.
                        ColumnLayout {
                            Layout.fillWidth:   true
                            visible:            panel._groupSysid === modelData.sysid && panel._hasGroup
                            QGCLabel {
                                Layout.fillWidth:   true
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                text:               qsTr("Pick a leg for %1:").arg(modelData.name)
                            }
                            Repeater {
                                model: (panel._groupSysid === modelData.sysid && panel._hasGroup) ? panel._group.legs : []
                                QGCButton {
                                    property int rowSysid: panel._groupSysid
                                    visible:    modelData.ready
                                    textFormat: Text.PlainText
                                    text:       modelData.assignedTo !== ""
                                                ? qsTr("%1: %2 (assigned to %3)").arg(modelData.label).arg(modelData.missionName).arg(modelData.assignedTo)
                                                : qsTr("%1: %2").arg(modelData.label).arg(modelData.missionName)
                                    onClicked: {
                                        var why = SwarmGroupPull.assignLeg(rowSysid, modelData.slotId)
                                        panel._groupSysid = 0
                                        panel._note = why
                                    }
                                }
                            }
                        }

                        // RotorLab mission library, for this row only.
                        ColumnLayout {
                            Layout.fillWidth:   true
                            visible:            panel._librarySysid === modelData.sysid
                            RowLayout {
                                Layout.fillWidth: true
                                QGCLabel {
                                    Layout.fillWidth:   true
                                    wrapMode:           Text.WordWrap
                                    textFormat:         Text.PlainText
                                    text:               RotorLabConnector.missions.length === 0
                                                        ? RotorLabConnector.missionsEmptyText
                                                        : qsTr("Pick a mission for %1:").arg(modelData.name)
                                }
                                QGCButton {
                                    text:       qsTr("Refresh")
                                    enabled:    !RotorLabConnector.missionsBusy
                                    onClicked:  RotorLabConnector.refreshMissions()
                                }
                            }
                            Repeater {
                                model: panel._librarySysid === modelData.sysid ? RotorLabConnector.missions : []
                                QGCButton {
                                    property int rowSysid: panel._librarySysid
                                    text:       modelData.name
                                    enabled:    !RotorLabConnector.missionsBusy
                                    textFormat: Text.PlainText
                                    onClicked: {
                                        SwarmPlanning.expectLibraryPlan(rowSysid, modelData.id)
                                        RotorLabConnector.loadMission(modelData.id)
                                        panel._librarySysid = 0
                                        panel._note = qsTr("Downloading \"%1\"").arg(modelData.name)
                                    }
                                }
                            }
                        }
                    }
                }
            }

            QGCLabel {
                Layout.fillWidth:   true
                visible:            panel._note !== ""
                wrapMode:           Text.WordWrap
                textFormat:         Text.PlainText
                text:               panel._note
            }

            Flow {
                Layout.fillWidth:   true
                spacing:            _pad / 2
                QGCButton {
                    text:       qsTr("Upload each plan to its aircraft")
                    onClicked:  SwarmPlanning.uploadAll()
                }
                QGCButton {
                    text:       qsTr("Open upload summary")
                    onClicked: {
                        SwarmPlanning.openSummary()
                        panel._showSummary = true
                    }
                }
                QGCButton {
                    text:       qsTr("Start selected")
                    onClicked:  panel._openConfirm(SwarmPlanning.prepareStartSelected())
                }
            }

            // ------------------------------------------------ upload summary
            ColumnLayout {
                Layout.fillWidth:   true
                visible:            panel._showSummary
                spacing:            _pad / 4

                QGCLabel {
                    text:               qsTr("Upload summary")
                    font.bold:          true
                    Accessible.role:    Accessible.Heading
                }
                RowLayout {
                    Layout.fillWidth:   true
                    visible:            !SwarmPlanning.summaryCurrent
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        textFormat:         Text.PlainText
                        color:              qgcPal.warningText
                        text:               qsTr("Changed since you opened it. Start stays unavailable until you read it again.")
                    }
                    QGCButton {
                        text:       qsTr("Read again")
                        onClicked:  SwarmPlanning.openSummary()
                    }
                }
                GridLayout {
                    Layout.fillWidth:   true
                    columns:            7
                    columnSpacing:      _pad
                    QGCLabel { text: qsTr("Aircraft");  font.bold: true }
                    QGCLabel { text: qsTr("Plan");      font.bold: true }
                    QGCLabel { text: qsTr("Waypoints"); font.bold: true }
                    QGCLabel { text: qsTr("Takeoff");   font.bold: true }
                    QGCLabel { text: qsTr("End");       font.bold: true }
                    QGCLabel { text: qsTr("Upload");    font.bold: true }
                    QGCLabel { text: qsTr("Spacing warnings"); font.bold: true }
                    Repeater {
                        model: panel._summary.rows !== undefined ? panel._summary.rows : []
                        delegate: Repeater {
                            property var r: modelData
                            model: [ r.name, r.planName, r.waypoints, r.takeoff, r.end, r.result, r.spacing ]
                            QGCLabel {
                                Layout.maximumWidth:    ScreenTools.defaultFontPixelWidth * 24
                                wrapMode:               Text.WordWrap
                                textFormat:             Text.PlainText
                                text:                   modelData
                            }
                        }
                    }
                }
                QGCLabel {
                    Layout.fillWidth:   true
                    visible:            panel._summary.warnings !== undefined && panel._summary.warnings.length === 0
                    wrapMode:           Text.WordWrap
                    textFormat:         Text.PlainText
                    text:               qsTr("No spacing warnings for the uploaded plans.")
                }
                Repeater {
                    model: panel._summary.warnings !== undefined ? panel._summary.warnings : []
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        textFormat:         Text.PlainText
                        color:              qgcPal.warningText
                        text:               qsTr("Warning: %1").arg(modelData)
                    }
                }
                QGCLabel {
                    Layout.fillWidth:   true
                    wrapMode:           Text.WordWrap
                    textFormat:         Text.PlainText
                    font.pointSize:     ScreenTools.smallFontPointSize
                    text:               panel._summary.note !== undefined ? panel._summary.note : ""
                }
            }

            // ------------------------------------------------ start confirmation
            Rectangle {
                Layout.fillWidth:   true
                visible:            panel._confirm !== null
                implicitHeight:     confirmColumn.implicitHeight + _pad
                color:              "transparent"
                border.color:       qgcPal.warningText
                border.width:       2
                radius:             ScreenTools.defaultFontPixelHeight / 4
                Accessible.role:    Accessible.AlertMessage
                Accessible.name:    panel._confirm ? panel._confirm.title : ""

                ColumnLayout {
                    id:                 confirmColumn
                    anchors.left:       parent.left
                    anchors.right:      parent.right
                    anchors.top:        parent.top
                    anchors.margins:    _pad / 2
                    QGCLabel {
                        text:       panel._confirm ? panel._confirm.title : ""
                        font.bold:  true
                    }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        textFormat:         Text.PlainText
                        text:               panel._confirm ? panel._confirm.message : ""
                    }
                    RowLayout {
                        QGCButton {
                            text:       panel._confirm && panel._confirm.second ? qsTr("Confirm again") : qsTr("Confirm")
                            onClicked: {
                                var c = panel._confirm
                                var r = c.second ? SwarmControl.confirmSecond(c.token) : SwarmControl.confirm(c.token)
                                if (r.ok && r.needsSecond === true) {
                                    panel._confirm = { token: c.token, title: r.title, message: r.message, second: true }
                                } else {
                                    panel._confirm = null
                                    panel._note = r.ok ? "" : r.reason
                                }
                            }
                        }
                        QGCButton {
                            text:       qsTr("Cancel")
                            onClicked: {
                                SwarmControl.cancel(panel._confirm.token)
                                panel._confirm = null
                            }
                        }
                    }
                }
            }

            // ------------------------------------------------ per-aircraft start results
            ColumnLayout {
                Layout.fillWidth:   true
                visible:            panel._hasResults
                QGCLabel {
                    Layout.fillWidth:   true
                    wrapMode:           Text.WordWrap
                    textFormat:         Text.PlainText
                    font.bold:          true
                    text:               panel._results.line !== undefined ? panel._results.line : ""
                }
                Repeater {
                    model: panel._hasResults ? panel._results.rows : []
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        textFormat:         Text.PlainText
                        text:               modelData.text
                    }
                }
                QGCButton {
                    text:       qsTr("Dismiss results")
                    onClicked:  SwarmControl.dismissResults()
                }
            }
        }
    }
}
