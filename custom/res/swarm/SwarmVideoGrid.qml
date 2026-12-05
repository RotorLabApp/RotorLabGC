/****************************************************************************
 *
 * RotorLab GC (G118): the Fly view video grid.
 *
 * One tile per connected aircraft while per-aircraft feeds are on and two or
 * more aircraft are connected (SwarmVideo.gridAvailable). Each tile names its
 * aircraft and shows its feed live, or says "No video", "not decoded" (over
 * the decode cap) or why the feed is held, with the link age when the link is
 * quiet. The active aircraft's feed is the large Fly view video; its tile says
 * so.
 *
 * The active tile has a heavy outline and the word "Active": never color
 * alone. One click, tap, Enter or Space on a tile makes its aircraft active
 * through G116's path (SwarmVideo.activateTile).
 *
 ****************************************************************************/

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import QGroundControl
import QGroundControl.Controls
import QGroundControl.FlightDisplay
import QGroundControl.Palette
import QGroundControl.ScreenTools

Rectangle {
    id: grid

    property real maximumWidth:  ScreenTools.defaultFontPixelWidth * 100
    property real maximumHeight: ScreenTools.defaultFontPixelHeight * 30

    readonly property real _pad:        ScreenTools.defaultFontPixelWidth / 2
    readonly property real _tileWidth:  ScreenTools.defaultFontPixelWidth * 30
    readonly property real _videoHeight: _tileWidth * 9 / 16
    readonly property int  _clock:      SwarmControl.clock

    width:          Math.min(maximumWidth, tileFlow.implicitWidth + _pad * 4)
    height:         Math.min(maximumHeight, column.implicitHeight + _pad * 4)
    radius:         ScreenTools.defaultFontPixelHeight / 3
    color:          Qt.rgba(qgcPal.window.r, qgcPal.window.g, qgcPal.window.b, 0.9)
    border.color:   qgcPal.groupBorder
    border.width:   1
    clip:           true

    Accessible.role:    Accessible.Grouping
    Accessible.name:    qsTr("Video grid, %1 aircraft").arg(SwarmVideo.tileKeys.length)

    QGCPalette { id: qgcPal; colorGroupEnabled: true }

    ColumnLayout {
        id:         column
        x:          _pad * 2
        y:          _pad * 2
        width:      grid.width - _pad * 4
        spacing:    _pad

        RowLayout {
            Layout.fillWidth: true
            QGCLabel {
                Layout.fillWidth:   true
                text:               qsTr("Video grid")
                font.bold:          true
                textFormat:         Text.PlainText
            }
            QGCButton {
                text:               qsTr("Close")
                Accessible.name:    qsTr("Close the video grid")
                onClicked:          SwarmVideo.gridShown = false
            }
        }

        QGCFlickable {
            id:                     tileFlick
            Layout.fillWidth:       true
            Layout.preferredHeight: Math.min(tileFlow.implicitHeight, grid.maximumHeight - ScreenTools.defaultFontPixelHeight * 4)
            contentWidth:           tileFlow.implicitWidth
            contentHeight:          tileFlow.implicitHeight
            clip:                   true

            Flow {
                id:         tileFlow
                width:      Math.min(grid.maximumWidth - _pad * 4, (_tileWidth + spacing) * Math.max(1, SwarmVideo.tileKeys.length))
                spacing:    _pad * 2

                Repeater {
                    model: SwarmVideo.tileKeys

                    delegate: Rectangle {
                        id: tile

                        required property var modelData
                        readonly property int    _key:      modelData
                        readonly property var    _t:        { SwarmVideo.revision; return SwarmVideo.tile(_key) }
                        readonly property int    _sysid:    _t.sysid !== undefined ? _t.sysid : 0
                        readonly property string _name:     _t.name !== undefined ? _t.name : ""
                        readonly property bool   _isActive: _t.active === true
                        readonly property string _state:    _t.state !== undefined ? _t.state : ""
                        readonly property string _status:   _t.status !== undefined ? _t.status : ""
                        readonly property string _note:     _t.note !== undefined ? _t.note : ""
                        readonly property bool   _live:     _t.decoding === true
                        readonly property string _linkAge:  { _clock; return SwarmControl.linkAgeText(_sysid) }

                        // A tile reached by Tab scrolls into view
                        onActiveFocusChanged: {
                            if (activeFocus) {
                                var top = tile.y
                                var bottom = tile.y + tile.height
                                if (top < tileFlick.contentY) {
                                    tileFlick.contentY = top
                                } else if (bottom > tileFlick.contentY + tileFlick.height) {
                                    tileFlick.contentY = bottom - tileFlick.height
                                }
                            }
                        }

                        function _activate() {
                            tile.forceActiveFocus()
                            SwarmVideo.activateTile(_key)
                        }

                        width:          _tileWidth
                        height:         tileColumn.implicitHeight + _pad * 4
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
                            if (_status !== "") parts.push(_status)
                            if (_note !== "") parts.push(_note)
                            if (_linkAge !== "") parts.push(_linkAge)
                            return parts.join(", ")
                        }
                        Accessible.description: _isActive ? "" : qsTr("Press to make this aircraft active")
                        Accessible.onPressAction: _activate()

                        Keys.onReturnPressed:   _activate()
                        Keys.onEnterPressed:    _activate()
                        Keys.onSpacePressed:    _activate()

                        // Keyboard focus: a second inner outline.
                        Rectangle {
                            anchors.fill:       parent
                            anchors.margins:    3
                            radius:             parent.radius
                            color:              "transparent"
                            border.width:       2
                            border.color:       qgcPal.buttonHighlight
                            visible:            tile.activeFocus
                            z:                  1
                        }

                        QGCMouseArea {
                            anchors.fill:   parent
                            onClicked:      tile._activate()
                        }

                        ColumnLayout {
                            id:         tileColumn
                            x:          _pad * 2
                            y:          _pad * 2
                            width:      tile.width - _pad * 4
                            spacing:    _pad / 2

                            QGCLabel {
                                Layout.fillWidth:   true
                                text:               tile._isActive ? qsTr("%1  Active").arg(tile._name) : tile._name
                                font.bold:          true
                                elide:              Text.ElideRight
                                textFormat:         Text.PlainText
                                Accessible.ignored: true    // the tile already reads it
                            }

                            Rectangle {
                                Layout.fillWidth:       true
                                Layout.preferredHeight: _videoHeight
                                color:                  "black"

                                // Only a tile whose feed is decoded has a video item; its
                                // receiver decodes into it and stops when it goes.
                                Loader {
                                    anchors.fill:   parent
                                    active:         tile._state === "decode"
                                    sourceComponent: Component {
                                        QGCVideoBackground {
                                            id:                 tileVideo
                                            objectName:         "swarmTile" + tile._key
                                            Component.onCompleted:   SwarmVideo.attachTileView(tile._key, tileVideo)
                                            Component.onDestruction: SwarmVideo.detachTileView(tile._key, tileVideo)
                                        }
                                    }
                                }

                                QGCLabel {
                                    anchors.centerIn:       parent
                                    width:                  parent.width - _pad * 4
                                    visible:                !tile._live
                                    text:                   tile._status
                                    color:                  "white"
                                    wrapMode:               Text.WordWrap
                                    horizontalAlignment:    Text.AlignHCenter
                                    textFormat:             Text.PlainText
                                    Accessible.ignored:     true
                                }
                            }

                            QGCLabel {
                                Layout.fillWidth:   true
                                text:               tile._live ? qsTr("Live") : tile._status
                                visible:            tile._live || tile._state === "main"
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                Accessible.ignored: true    // the tile already reads it
                            }
                            QGCLabel {
                                Layout.fillWidth:   true
                                text:               tile._note
                                visible:            tile._note !== ""
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                Accessible.ignored: true    // the tile already reads it
                            }
                            QGCLabel {
                                Layout.fillWidth:   true
                                text:               tile._linkAge
                                visible:            tile._linkAge !== ""
                                font.bold:          true
                                wrapMode:           Text.WordWrap
                                textFormat:         Text.PlainText
                                Accessible.ignored: true    // the tile already reads it
                            }
                        }
                    }
                }
            }
        }
    }
}
