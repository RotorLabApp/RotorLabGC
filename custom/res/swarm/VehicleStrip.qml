/****************************************************************************
 *
 * RotorLab GC (G116): the Fly view vehicle strip.
 *
 * One compact card per connected aircraft, straight from QGC's own
 * MultiVehicleManager model: its one name, flight mode, battery, link age
 * when the link is quiet, and armed state. Shown only with two or more
 * aircraft (SwarmControl.stripVisible), so a single-vehicle Fly view is
 * unchanged.
 *
 * The active aircraft has a heavy outline and the word "Active": never color
 * alone. One click, tap or Enter on a card makes it active. Each card
 * has a "Selected" check box for the selected set (MultiVehicleManager's).
 *
 * The group buttons open QGC's guided confirmation through the guided
 * actions controller; the confirmation lists every aircraft by name before
 * anything goes. The answers come back per aircraft below the buttons.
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
    id: strip

    property real maximumWidth: ScreenTools.defaultFontPixelWidth * 120

    readonly property var  _mvm:        QGroundControl.multiVehicleManager
    readonly property var  _guided:     globals.guidedControllerFlyView
    readonly property int  _clock:      SwarmControl.clock
    readonly property real _pad:        ScreenTools.defaultFontPixelWidth / 2
    readonly property var  _results:    SwarmControl.results
    readonly property bool _hasResults: _results.rows !== undefined && _results.rows.length > 0

    // Room for the group-command grid (Arm, Return, Land, Hold in a row). Where it does not fit between the tools and the
    // stock multi-vehicle panel (phone and small landscape windows), the same buttons wrap inside the strip instead of
    // running out of it, so no button lies over another one.
    readonly property bool _compact: maximumWidth < ScreenTools.defaultFontPixelWidth * 46

    width:          _compact ? maximumWidth : Math.min(maximumWidth, mainColumn.implicitWidth + _pad * 4)
    height:         mainColumn.implicitHeight + _pad * 4
    radius:         ScreenTools.defaultFontPixelHeight / 3
    color:          Qt.rgba(qgcPal.window.r, qgcPal.window.g, qgcPal.window.b, 0.9)
    border.color:   qgcPal.groupBorder
    border.width:   1

    Accessible.role:    Accessible.Grouping
    Accessible.name:    qsTr("Connected aircraft, %1").arg(_mvm.vehicles.count)

    QGCPalette { id: qgcPal; colorGroupEnabled: true }

    // Tell the main window where this strip ends (fly view coordinates), so the station's cards start
    // below it and never cover an aircraft card or its Arm, Return, Land, Hold row. The loader sits at the top margin.
    Binding {
        target:     mainWindow
        property:   "swarmStripBottom"
        value:      strip.visible ? strip.parent.y + strip.height : 0
    }

    function _isSelected(vehicleId) {
        var sel = _mvm.selectedVehicles
        for (var i = 0; i < sel.count; i++) {
            if (sel.get(i).id === vehicleId) {
                return true
            }
        }
        return false
    }

    function _toggleSelected(vehicleId) {
        if (_isSelected(vehicleId)) {
            _mvm.deselectVehicle(vehicleId)
        } else {
            _mvm.selectVehicle(vehicleId)
        }
    }

    ColumnLayout {
        id:         mainColumn
        x:          _pad * 2
        y:          _pad * 2
        width:      strip.width - _pad * 4
        spacing:    _pad * 2

        QGCFlickable {
            id:                     cardFlick
            Layout.fillWidth:       true
            Layout.preferredWidth:  cardRow.implicitWidth
            implicitHeight:         cardRow.implicitHeight
            contentWidth:           cardRow.implicitWidth
            contentHeight:          cardRow.implicitHeight
            flickableDirection:     Flickable.HorizontalFlick
            clip:                   true

            Row {
                id:         cardRow
                spacing:    _pad * 2

                Repeater {
                    model: _mvm.vehicles

                    delegate: Rectangle {
                        id: card

                        required property var object
                        readonly property var    _vehicle:   object
                        readonly property int    _sysid:     _vehicle ? _vehicle.id : 0
                        readonly property bool   _isActive:  _vehicle !== null && _mvm.activeVehicle === _vehicle
                        readonly property bool   _selected:  { _mvm.selectedVehicles.count; return _isSelected(_sysid) }
                        readonly property string _name:      { _clock; return SwarmControl.vehicleName(_sysid) }
                        readonly property string _mode:      _vehicle ? _vehicle.flightMode : ""
                        readonly property string _armedText: _vehicle && _vehicle.armed ? qsTr("Armed") : qsTr("Disarmed")
                        readonly property string _battery:   { _clock; return SwarmControl.batteryText(_vehicle) }
                        readonly property string _linkAge:   { _clock; return SwarmControl.linkAgeText(_sysid) }
                        readonly property string _nameNote:  { _clock; return SwarmControl.vehicleNameNote(_sysid) }

                        width:          cardColumn.implicitWidth + _pad * 4
                        height:         cardColumn.implicitHeight + _pad * 4
                        radius:         ScreenTools.defaultFontPixelHeight / 4
                        color:          qgcPal.windowShade
                        // The active aircraft: a heavy outline and the word "Active".
                        border.width:   _isActive ? 3 : 1
                        border.color:   _isActive ? qgcPal.text : qgcPal.groupBorder

                        activeFocusOnTab:   true
                        Accessible.role:    Accessible.Button
                        Accessible.name: {
                            var parts = [_name]
                            if (_isActive) parts.push(qsTr("active"))
                            if (_selected) parts.push(qsTr("selected"))
                            parts.push(_mode, _battery, _armedText)
                            if (_linkAge !== "") parts.push(_linkAge)
                            if (_nameNote !== "") parts.push(_nameNote)
                            return parts.join(", ")
                        }
                        Accessible.description: _isActive ? "" : qsTr("Press to make this aircraft active")
                        Accessible.onPressAction: _mvm.activeVehicle = _vehicle

                        Keys.onReturnPressed:   _mvm.activeVehicle = _vehicle
                        Keys.onEnterPressed:    _mvm.activeVehicle = _vehicle

                        // Keyboard focus: a second, dashed-looking inner outline.
                        Rectangle {
                            anchors.fill:       parent
                            anchors.margins:    3
                            radius:             parent.radius
                            color:              "transparent"
                            border.width:       2
                            border.color:       qgcPal.buttonHighlight
                            visible:            card.activeFocus
                        }

                        QGCMouseArea {
                            anchors.fill:   parent
                            onClicked: {
                                card.forceActiveFocus()
                                _mvm.activeVehicle = card._vehicle
                            }
                        }

                        ColumnLayout {
                            id:         cardColumn
                            x:          _pad * 2
                            y:          _pad * 2
                            spacing:    0

                            QGCLabel {
                                text:       card._isActive ? qsTr("%1  Active").arg(card._name) : card._name
                                font.bold:  true
                                textFormat: Text.PlainText
                            }
                            QGCLabel {
                                // Why the aircraft's registry or asset name is not used (G116 M4).
                                text:               card._nameNote
                                visible:            card._nameNote !== ""
                                wrapMode:           Text.WordWrap
                                Layout.maximumWidth: ScreenTools.defaultFontPixelWidth * 28
                                textFormat:         Text.PlainText
                            }
                            QGCLabel {
                                text:       card._mode
                                textFormat: Text.PlainText
                            }
                            QGCLabel {
                                text:       card._battery
                                textFormat: Text.PlainText
                            }
                            QGCLabel {
                                text:       card._armedText
                                font.bold:  card._vehicle && card._vehicle.armed
                                textFormat: Text.PlainText
                            }
                            QGCLabel {
                                text:       card._linkAge
                                visible:    card._linkAge !== ""
                                font.bold:  true
                                textFormat: Text.PlainText
                            }
                            QGCCheckBox {
                                text:               qsTr("Selected")
                                checked:            card._selected
                                activeFocusOnTab:   true
                                Accessible.name:    qsTr("Select %1").arg(card._name)
                                onClicked:          _toggleSelected(card._sysid)
                            }
                        }
                    }
                }
            }
        }

        // Group commands. Each opens the guided confirmation that names every
        // aircraft before anything goes. GOTO is not here: it stays one aircraft.
        GridLayout {
            visible:        !strip._compact
            columns:        5
            rowSpacing:     _pad
            columnSpacing:  _pad

            QGCLabel {
                text:       qsTr("Selected (%1):").arg(_mvm.selectedVehicles.count)
                textFormat: Text.PlainText
            }
            QGCButton {
                text:               qsTr("Arm")
                enabled:            _mvm.selectedVehicles.count > 0
                Accessible.name:    qsTr("Arm selected aircraft")
                onClicked:          _guided.confirmAction(_guided.actionMVArm, "selected")
            }
            QGCButton {
                text:               qsTr("Return")
                enabled:            _mvm.selectedVehicles.count > 0
                Accessible.name:    qsTr("Return to launch, selected aircraft")
                onClicked:          _guided.confirmAction(_guided.actionMVRTL, "selected")
            }
            QGCButton {
                text:               qsTr("Land")
                enabled:            _mvm.selectedVehicles.count > 0
                Accessible.name:    qsTr("Land selected aircraft")
                onClicked:          _guided.confirmAction(_guided.actionMVLand, "selected")
            }
            QGCButton {
                text:               qsTr("Hold")
                enabled:            _mvm.selectedVehicles.count > 0
                Accessible.name:    qsTr("Hold selected aircraft")
                onClicked:          _guided.confirmAction(_guided.actionMVPause, "selected")
            }

            QGCLabel {
                text:       qsTr("All (%1):").arg(_mvm.vehicles.count)
                textFormat: Text.PlainText
            }
            Item { implicitWidth: 1; implicitHeight: 1 }
            QGCButton {
                text:               qsTr("Return")
                Accessible.name:    qsTr("Return to launch, all aircraft")
                onClicked:          _guided.confirmAction(_guided.actionMVRTL, "all")
            }
            QGCButton {
                text:               qsTr("Land")
                Accessible.name:    qsTr("Land all aircraft")
                onClicked:          _guided.confirmAction(_guided.actionMVLand, "all")
            }
            QGCButton {
                text:               qsTr("Hold")
                Accessible.name:    qsTr("Hold all aircraft")
                onClicked:          _guided.confirmAction(_guided.actionMVPause, "all")
            }
        }

        // Compact form of the same group commands: each group wraps inside the strip.
        ColumnLayout {
            id:                 compactCmds
            Layout.fillWidth:   true
            visible:            strip._compact
            spacing:            _pad

            readonly property var _selectedButtons: [
                { text: qsTr("Arm"),    name: qsTr("Arm selected aircraft"),            action: "actionMVArm"   },
                { text: qsTr("Return"), name: qsTr("Return to launch, selected aircraft"), action: "actionMVRTL" },
                { text: qsTr("Land"),   name: qsTr("Land selected aircraft"),           action: "actionMVLand"  },
                { text: qsTr("Hold"),   name: qsTr("Hold selected aircraft"),           action: "actionMVPause" }
            ]
            readonly property var _allButtons: [
                { text: qsTr("Return"), name: qsTr("Return to launch, all aircraft"),   action: "actionMVRTL"   },
                { text: qsTr("Land"),   name: qsTr("Land all aircraft"),                action: "actionMVLand"  },
                { text: qsTr("Hold"),   name: qsTr("Hold all aircraft"),                action: "actionMVPause" }
            ]

            Flow {
                Layout.fillWidth:   true
                spacing:            _pad
                QGCLabel {
                    text:       qsTr("Selected (%1):").arg(_mvm.selectedVehicles.count)
                    textFormat: Text.PlainText
                }
                Repeater {
                    model: compactCmds._selectedButtons
                    delegate: QGCButton {
                        required property var modelData
                        text:               modelData.text
                        enabled:            _mvm.selectedVehicles.count > 0
                        Accessible.name:    modelData.name
                        onClicked:          _guided.confirmAction(_guided[modelData.action], "selected")
                    }
                }
            }
            Flow {
                Layout.fillWidth:   true
                spacing:            _pad
                QGCLabel {
                    text:       qsTr("All (%1):").arg(_mvm.vehicles.count)
                    textFormat: Text.PlainText
                }
                Repeater {
                    model: compactCmds._allButtons
                    delegate: QGCButton {
                        required property var modelData
                        text:               modelData.text
                        Accessible.name:    modelData.name
                        onClicked:          _guided.confirmAction(_guided[modelData.action], "all")
                    }
                }
            }
        }

        // G118: the per-aircraft video grid, when per-aircraft feeds are on.
        QGCCheckBox {
            visible:            SwarmVideo.gridAvailable
            text:               qsTr("Video grid")
            checked:            SwarmVideo.gridShown
            activeFocusOnTab:   true
            Accessible.name:    qsTr("Show the video grid, one tile per aircraft")
            onClicked:          SwarmVideo.gridShown = !SwarmVideo.gridShown
        }

        // The last group command's answer from each aircraft.
        ColumnLayout {
            Layout.fillWidth:   true
            visible:            _hasResults
            spacing:            0

            Accessible.role:    Accessible.Grouping
            Accessible.name:    qsTr("Command results")

            RowLayout {
                Layout.fillWidth: true
                QGCLabel {
                    Layout.fillWidth:   true
                    text:               _hasResults ? _results.line : ""
                    font.bold:          true
                    wrapMode:           Text.WordWrap
                    textFormat:         Text.PlainText
                }
                QGCButton {
                    text:               qsTr("Clear")
                    Accessible.name:    qsTr("Clear command results")
                    onClicked:          SwarmControl.dismissResults()
                }
            }
            Repeater {
                model: _hasResults ? _results.rows : []
                delegate: QGCLabel {
                    required property var modelData
                    Layout.fillWidth:   true
                    text:               modelData.text
                    wrapMode:           Text.WordWrap
                    textFormat:         Text.PlainText
                    Accessible.role:    Accessible.StaticText
                    Accessible.name:    text
                }
            }
        }
    }
}
