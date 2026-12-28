/****************************************************************************
 *
 * RotorLab GC (G124): the fence and boundary editor, to the approved v3 mockup (decision 922dp).
 *
 * Two rings: the boundary (what the person drew or loaded, solid line, square handles) and the fence (the boundary
 * moved inward by a planning value, dashed line, round handles). The picture follows the point table, which is
 * always editable as numbers. Insets are planning values from simulation: never a limit, never a guarantee.
 * Binds to `FenceEditor` (ai/FenceEditorController.h). Nothing here approves a fence or a flight, and a missing
 * or refused signature changes nothing on the aircraft.
 *
 ****************************************************************************/

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs
import QtQuick.Shapes
import QtPositioning

import QGroundControl
import QGroundControl.Controls
import QGroundControl.FlightMap
import QGroundControl.Palette
import QGroundControl.ScreenTools

Rectangle {
    id:             root
    color:          qgcPal.window
    anchors.fill:   parent

    readonly property real _pad:    ScreenTools.defaultFontPixelWidth
    readonly property bool _narrow: width < ScreenTools.defaultFontPixelWidth * 90
    // While no signed bundle matches the one on screen, "Send for signing" is the main button.
    readonly property bool _sendIsMain: !FenceEditor.signedBundleMatches
    readonly property color _warnColor: qgcPal.colorRed
    property string scaleBarText: ""
    // Extent of a ring in meters, as words ("410 m by 290 m"), from the same numbers the picture uses.
    function _extent(ring) {
        if (!ring || ring.length < 1) { return "" }
        var minX = 1e9, maxX = -1e9, minY = 1e9, maxY = -1e9
        for (var i = 0; i < ring.length; i++) {
            minX = Math.min(minX, ring[i].x); maxX = Math.max(maxX, ring[i].x)
            minY = Math.min(minY, ring[i].y); maxY = Math.max(maxY, ring[i].y)
        }
        return qsTr("%1 m by %2 m").arg(Math.round(maxX - minX)).arg(Math.round(maxY - minY))
    }
    // The fence ring in the accent color of the approved mockup (shape still tells the rings apart).
    // A 2 px ring in a color that shows on both themes; drawn just outside the control, only for keyboard focus.
    component FocusRing: Rectangle {
        QGCPalette { id: ringPal }
        anchors.fill:       parent
        anchors.margins:    -3
        color:              "transparent"
        border.width:       2
        border.color:       ringPal.window.hslLightness < 0.5 ? "#ffcc4d" : "#0b4fb3"
        radius:             4
        z:                  100
        visible:            parent && (parent.visualFocus === true || parent.activeFocus === true)
        Accessible.ignored: true
        // Keyboard focus moving to a control that is below or above the visible part scrolls the page to it.
        onVisibleChanged: {
            if (!visible || !parent || !flick) { return }
            var top = parent.mapToItem(flick.contentItem, 0, 0).y - root._pad * 2
            var bottom = parent.mapToItem(flick.contentItem, 0, parent.height).y + root._pad * 2
            if (top < flick.contentY) {
                flick.contentY = Math.max(0, top)
            } else if (bottom > flick.contentY + flick.height) {
                flick.contentY = Math.max(0, Math.min(flick.contentHeight - flick.height, bottom - flick.height))
            }
        }
    }
    readonly property color _fenceColor: qgcPal.window.hslLightness < 0.5 ? "#7db3ff" : "#0f5bc0"
    property bool _editIds: false
    readonly property bool _idsReadOnly: FenceEditor.idsValid && !_editIds
    readonly property bool _hasShape: FenceEditor.points.length >= 3

    // ---- the map: GC's own FlightMap under the two rings (a stand-in tile in the picture job, the grid when the device is offline)
    property int _rev: 0                     // bumped whenever something the overlay is drawn from moves
    property int _netTick: 0
    Timer { interval: 5000; running: true; repeat: true; onTriggered: root._netTick++ }
    readonly property bool _mapOffline: FenceEditor.mapPicturesOff(_netTick)
    readonly property bool _mapStandIn: FenceEditor.pictureMapStandIn
    readonly property bool _mapReal: !_mapStandIn
    readonly property var  _map: mapLoader.item
    property var   _vehicle: QGroundControl.multiVehicleManager.activeVehicle
    readonly property bool _acConnected: _mapStandIn ? FenceEditor.pictureAircraft.valid === true : _vehicle !== null
    readonly property int  _gpsLock: _mapStandIn ? (FenceEditor.pictureAircraft.lock || 0) : (_vehicle && _vehicle.gps ? _vehicle.gps.lock.rawValue : 0)
    readonly property real _acLat: _mapStandIn ? (FenceEditor.pictureAircraft.lat || 0) : (_vehicle ? _vehicle.coordinate.latitude : 0)
    readonly property real _acLon: _mapStandIn ? (FenceEditor.pictureAircraft.lon || 0) : (_vehicle ? _vehicle.coordinate.longitude : 0)
    readonly property var  _gcs: QGroundControl.qgcPositionManger.gcsPosition
    readonly property bool _opValid: _mapStandIn ? FenceEditor.pictureOperator.valid === true : (_gcs && _gcs.isValid)
    readonly property real _opLat: _mapStandIn ? (FenceEditor.pictureOperator.lat || 0) : (_opValid ? _gcs.latitude : 0)
    readonly property real _opLon: _mapStandIn ? (FenceEditor.pictureOperator.lon || 0) : (_opValid ? _gcs.longitude : 0)
    readonly property var  _addState: FenceEditor.addAtAircraftState(_acConnected, _gpsLock, _acLat, _acLon)
    readonly property bool _acShown: _acConnected && (_acLat !== 0 || _acLon !== 0)
    // Stand-in projection (picture job only): the boundary, the aircraft and the operator fill the middle of the box.
    function _siBox() {
        var pts = FenceEditor.points, minLa = 90, maxLa = -90, minLo = 180, maxLo = -180
        for (var i = 0; i < pts.length; i++) { minLa = Math.min(minLa, pts[i].lat); maxLa = Math.max(maxLa, pts[i].lat); minLo = Math.min(minLo, pts[i].lon); maxLo = Math.max(maxLo, pts[i].lon) }
        if (pts.length === 0) { minLa = maxLa = _acLat; minLo = maxLo = _acLon }
        minLa = Math.min(minLa, _acLat, _opLat); maxLa = Math.max(maxLa, _acLat, _opLat)
        minLo = Math.min(minLo, _acLon, _opLon); maxLo = Math.max(maxLo, _acLon, _opLon)
        return { la: (minLa + maxLa) / 2, lo: (minLo + maxLo) / 2, span: Math.max(maxLa - minLa, (maxLo - minLo) * Math.cos((minLa + maxLa) * Math.PI / 360), 0.0004) }
    }
    function _px(lat, lon) {   // geographic -> pixel inside the map box
        var r = _rev
        if (_map) { var p = _map.fromCoordinate(QtPositioning.coordinate(lat, lon), false); return Qt.point(p.x, p.y) }
        var b = _siBox(), k = Math.min(mapBox.width, mapBox.height) * 0.72 / b.span
        return Qt.point(mapBox.width / 2 + (lon - b.lo) * Math.cos(b.la * Math.PI / 180) * k, mapBox.height / 2 - (lat - b.la) * k)
    }
    function _coordAt(x, y) {  // pixel -> {lat, lon}
        if (_map) { var c = _map.toCoordinate(Qt.point(x, y), false); return { lat: c.latitude, lon: c.longitude } }
        var b = _siBox(), k = Math.min(mapBox.width, mapBox.height) * 0.72 / b.span
        return { lat: b.la - (y - mapBox.height / 2) / k, lon: b.lo + (x - mapBox.width / 2) / (k * Math.cos(b.la * Math.PI / 180)) }
    }
    function _openMapAtStart() {
        if (!_map) { return }
        var pts = FenceEditor.points
        var plan = QGroundControl.flightMapPosition
        var st = FenceEditor.mapStart(_acConnected, _gpsLock, _acLat, _acLon, plan.isValid ? plan.latitude : 0, plan.isValid ? plan.longitude : 0)
        if (!st.valid) { return }
        _map.center = QtPositioning.coordinate(st.lat, st.lon)
        if (st.source === "boundary" && pts.length >= 2) {
            var minLa = 90, maxLa = -90, minLo = 180, maxLo = -180
            for (var i = 0; i < pts.length; i++) { minLa = Math.min(minLa, pts[i].lat); maxLa = Math.max(maxLa, pts[i].lat); minLo = Math.min(minLo, pts[i].lon); maxLo = Math.max(maxLo, pts[i].lon) }
            var padLa = Math.max((maxLa - minLa) * 0.25, 0.0002), padLo = Math.max((maxLo - minLo) * 0.25, 0.0002)
            _map.setVisibleRegion(QtPositioning.rectangle(QtPositioning.coordinate(maxLa + padLa, minLo - padLo), QtPositioning.coordinate(minLa - padLa, maxLo + padLo)))
        } else if (st.source === "aircraft") {
            _map.zoomLevel = QGroundControl.flightMapInitialZoom
        } else {
            _map.zoomLevel = QGroundControl.flightMapZoom
        }
    }
    function _centerOnBoundary() {
        var pts = FenceEditor.points
        if (!_map || pts.length < 1) { return }
        var minLa = 90, maxLa = -90, minLo = 180, maxLo = -180
        for (var i = 0; i < pts.length; i++) { minLa = Math.min(minLa, pts[i].lat); maxLa = Math.max(maxLa, pts[i].lat); minLo = Math.min(minLo, pts[i].lon); maxLo = Math.max(maxLo, pts[i].lon) }
        _map.center = QtPositioning.coordinate((minLa + maxLa) / 2, (minLo + maxLo) / 2)
        if (pts.length >= 2) {
            var padLa = Math.max((maxLa - minLa) * 0.25, 0.0002), padLo = Math.max((maxLo - minLo) * 0.25, 0.0002)
            _map.setVisibleRegion(QtPositioning.rectangle(QtPositioning.coordinate(maxLa + padLa, minLo - padLo), QtPositioning.coordinate(minLa - padLa, maxLo + padLo)))
        }
    }
    Connections {
        target: FenceEditor
        function onInputChanged() { root._rev++ }
        function onViewChanged() { root._rev++ }
    }
    // Refusals are plain text until the person has entered or pressed something: an empty page is not a failure.
    readonly property bool _started: FenceEditor.points.length > 0 || FenceEditor.phase !== "idle"
    readonly property color _refusalColor: _started ? _warnColor : qgcPal.text
    readonly property bool _fieldTall: _narrow
    readonly property real _target: _narrow ? Math.max(ScreenTools.defaultFontPixelHeight * 2.6, 44) : 0
    // The size of a point handle and a map button: never zero (a desktop mouse still needs something to grab).
    readonly property real _hit: Math.max(_target, ScreenTools.defaultFontPixelHeight * 2.2, 32)
    // Outlines of at least 3:1 against the page, in both themes (the stock ones are about 1.1:1).
    readonly property color _outline: Qt.rgba(qgcPal.text.r, qgcPal.text.g, qgcPal.text.b, 0.62)
    function _secondsText(s) { return s >= 60 ? qsTr("%1 min %2 s left").arg(Math.floor(s / 60)).arg(s % 60) : qsTr("%1 s left").arg(s) }
    function _isCrossing(row) { var c = FenceEditor.crossing; return c.length === 2 && (row + 1 === c[0] || row + 1 === c[1]) }

    QGCPalette { id: qgcPal; colorGroupEnabled: true }

    QGCFlickable {
        id:             flick
        objectName:     "pageFlick"
        anchors.fill:   parent
        contentWidth:   width
        // The children's own extent, not the layout's reported height: the last lines must always be reachable.
        contentHeight:  Math.max(page.height, page.implicitHeight, page.childrenRect.height) + _pad * 3
        clip:           true

        ColumnLayout {
            id:         page
            x:          _pad
            y:          _pad
            width:      parent.width - _pad * 2
            spacing:    _pad

            QGCLabel {
                text:               qsTr("Fence and boundary")
                font.pointSize:     ScreenTools.largeFontPointSize
                font.bold:          true
                Accessible.role:    Accessible.Heading
            }
            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                text:               FenceEditor.planningNote
            }

            GridLayout {
                Layout.fillWidth:   true
                columns:            root._narrow ? 1 : 2
                columnSpacing:      _pad * 2
                rowSpacing:         _pad

                // ------------------------------------------------ the picture (left on desktop, top on a phone)
                ColumnLayout {
                    Layout.fillWidth:       true
                    Layout.preferredWidth:  1
                    Layout.alignment:       Qt.AlignTop
                    Layout.fillHeight:      !root._narrow      // desktop: the map uses the height of the column
                    spacing:                _pad / 2

                    Rectangle {
                        Layout.fillWidth:   true
                        Layout.fillHeight:  !root._narrow
                        Layout.maximumHeight: root._narrow ? 100000 : Math.max(root.height - ScreenTools.defaultFontPixelHeight * 10, 320)
                        Layout.preferredHeight: root._narrow ? Math.max(220, Math.min(root.height * 0.4, ScreenTools.defaultFontPixelHeight * 22)) : Math.max(ScreenTools.defaultFontPixelHeight * 24, 280)
                        color:              qgcPal.windowShade
                        border.color:       qgcPal.groupBorder
                        Accessible.role:    Accessible.Graphic
                        Accessible.name:    qsTr("Picture of the boundary and the fence. The point table has the same numbers.")

                        // ---- the map and the two rings over it
                        Item {
                            id:             mapBox
                            objectName:     "mapBox"
                            anchors.fill:   parent
                            anchors.margins: 1
                            clip:           true
                            onWidthChanged:  root._rev++
                            onHeightChanged: root._rev++
                            Accessible.role: Accessible.Graphic
                            Accessible.name: qsTr("Map of the boundary and the fence. The point table has the same numbers.")

                            // The grid sits BEHIND the map: wherever a tile is missing (not saved, no network) it shows through.
                            Canvas {
                                anchors.fill:   parent
                                Accessible.ignored: true
                                onWidthChanged:  requestPaint()
                                onHeightChanged: requestPaint()
                                onPaint: {
                                    var ctx = getContext("2d")
                                    ctx.reset()
                                    ctx.fillStyle = qgcPal.windowShade
                                    ctx.fillRect(0, 0, width, height)
                                    ctx.strokeStyle = qgcPal.groupBorder
                                    ctx.lineWidth = 1
                                    for (var gx = 0; gx < width; gx += 20) { ctx.beginPath(); ctx.moveTo(gx + 0.5, 0); ctx.lineTo(gx + 0.5, height); ctx.stroke() }
                                    for (var gy = 0; gy < height; gy += 20) { ctx.beginPath(); ctx.moveTo(0, gy + 0.5); ctx.lineTo(width, gy + 0.5); ctx.stroke() }
                                }
                            }
                            // GC's own map, with the map type chosen in its settings. Its background is clear, so the grid shows where a tile is missing.
                            Loader {
                                id:             mapLoader
                                anchors.fill:   parent
                                active:         root._mapReal
                                sourceComponent: FlightMap {
                                    mapName:        "FenceEditor"
                                    objectName:     "fenceMap"
                                    color:          "transparent"
                                    allowGCSLocationCenter:     false
                                    allowVehicleLocationCenter: false
                                    Component.onCompleted:      Qt.callLater(root._openMapAtStart)
                                    onCenterChanged:            root._rev++
                                    onZoomLevelChanged:         root._rev++
                                    onWidthChanged:             root._rev++
                                    onHeightChanged:            root._rev++
                                    onMapClicked: (position) => {
                                        var c = root._coordAt(position.x, position.y)
                                        FenceEditor.addPoint(c.lat, c.lon)
                                    }
                                }
                            }
                            // The stand-in tiles of the picture job (no network there). Offline picture: every other tile is missing.
                            Item {
                                anchors.fill:   parent
                                visible:        root._mapStandIn
                                Accessible.ignored: true
                                Repeater {
                                    model: 24
                                    Rectangle {
                                        readonly property int _col: index % 6
                                        readonly property int _row: Math.floor(index / 6)
                                        visible:    !FenceEditor.pictureTilesMissing || (_col + _row) % 2 === 0
                                        x: _col * parent.width / 6; y: _row * parent.height / 4
                                        width: parent.width / 6; height: parent.height / 4
                                        color: (_col + _row) % 2 === 0 ? (qgcPal.window.hslLightness < 0.5 ? "#2c3a2f" : "#cfdccb") : (qgcPal.window.hslLightness < 0.5 ? "#33433a" : "#c3d4c0")
                                        border.width: 1; border.color: qgcPal.groupBorder
                                    }
                                }
                                QGCLabel { anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 4; text: qsTr("stand-in tiles"); opacity: 0.6; font.pointSize: ScreenTools.smallFontPointSize }
                            }

                            // The rings: boundary solid, fence dashed, in screen pixels re-derived from the coordinates.
                            Shape {
                                id:             rings
                                anchors.fill:   parent
                                property var    boundaryPts: { var r = root._rev; var p = FenceEditor.points, o = []; for (var i = 0; i < p.length; i++) { o.push(root._px(p[i].lat, p[i].lon)) } if (o.length > 2) { o.push(o[0]) } return o }
                                property var    fencePts: { var r = root._rev; var p = FenceEditor.fenceLatLon, o = []; for (var i = 0; i < p.length; i++) { o.push(root._px(p[i].lat, p[i].lon)) } if (o.length > 2) { o.push(o[0]) } return o }
                                // Light (or dark, in the dark theme) edge under both lines: readable on dark trees and on bright concrete.
                                ShapePath {
                                    strokeColor:    Qt.rgba(qgcPal.window.r, qgcPal.window.g, qgcPal.window.b, 0.9)
                                    strokeWidth:    6
                                    fillColor:      "transparent"
                                    PathPolyline { path: rings.boundaryPts }
                                }
                                ShapePath {
                                    strokeColor:    Qt.rgba(qgcPal.window.r, qgcPal.window.g, qgcPal.window.b, 0.9)
                                    strokeWidth:    6
                                    fillColor:      "transparent"
                                    PathPolyline { path: rings.fencePts }
                                }
                                ShapePath {
                                    strokeColor:    qgcPal.text
                                    strokeWidth:    2
                                    fillColor:      "transparent"
                                    PathPolyline { path: rings.boundaryPts }
                                }
                                ShapePath {
                                    strokeColor:    root._fenceColor
                                    strokeWidth:    2
                                    strokeStyle:    ShapePath.DashLine
                                    dashPattern:    [4, 3]
                                    fillColor:      "transparent"
                                    PathPolyline { path: rings.fencePts }
                                }
                            }
                            // Fence handles: round, never draggable.
                            Repeater {
                                model: FenceEditor.fenceLatLon.length
                                Rectangle {
                                    readonly property point _p: { var r = root._rev; return root._px(FenceEditor.fenceLatLon[index].lat, FenceEditor.fenceLatLon[index].lon) }
                                    x: _p.x - width / 2; y: _p.y - height / 2; width: 10; height: 10; radius: 5
                                    color: root._fenceColor
                                    Accessible.ignored: true
                                }
                            }
                            // Boundary handles: square, numbered, dragged with the mouse or a finger. The table follows and stays editable.
                            Repeater {
                                model: FenceEditor.points.length
                                Item {
                                    id: handle
                                    objectName: "boundaryHandle" + index
                                    readonly property point _p: { var r = root._rev; return root._px(FenceEditor.points[index].lat, FenceEditor.points[index].lon) }
                                    x: _p.x - width / 2; y: _p.y - height / 2
                                    width: root._hit; height: root._hit
                                    Accessible.role: Accessible.Button
                                    Accessible.name: qsTr("Boundary point %1. Drag to move it. The table can set it with numbers.").arg(index + 1)
                                    Rectangle { anchors.centerIn: parent; width: 12; height: 12; color: qgcPal.text; border.width: 2; border.color: qgcPal.window }
                                    QGCLabel { x: parent.width / 2 + 8; y: parent.height / 2 - 20; text: String(index + 1); font.bold: true; style: Text.Outline; styleColor: qgcPal.window }
                                    MouseArea {
                                        anchors.fill:   parent
                                        preventStealing: true
                                        onPositionChanged: (mouse) => {
                                            if (!pressed) { return }
                                            var q = mapToItem(mapBox, mouse.x, mouse.y)
                                            var c = root._coordAt(q.x, q.y)
                                            FenceEditor.setPoint(index, c.lat, c.lon)
                                        }
                                    }
                                }
                            }
                            // The aircraft and the operator, named in words (not by color alone).
                            Item {
                                visible:    root._acShown
                                readonly property point _p: { var r = root._rev; return root._px(root._acLat, root._acLon) }
                                x: _p.x; y: _p.y
                                Accessible.name: qsTr("Aircraft position")
                                Rectangle { x: -7; y: -7; width: 14; height: 14; rotation: 45; color: "#ffb000"; border.width: 2; border.color: "#202020" }
                                QGCLabel { x: 12; y: -8; text: qsTr("Aircraft"); font.bold: true; style: Text.Outline; styleColor: qgcPal.window }
                            }
                            Item {
                                visible:    root._opValid
                                readonly property point _p: { var r = root._rev; return root._px(root._opLat, root._opLon) }
                                x: _p.x; y: _p.y
                                Accessible.name: qsTr("Your position")
                                Rectangle { x: -6; y: -6; width: 12; height: 12; radius: 6; color: "#2f9e44"; border.width: 2; border.color: "#202020" }
                                QGCLabel { x: 12; y: -8; text: qsTr("You"); font.bold: true; style: Text.Outline; styleColor: qgcPal.window }
                            }
                            // Center buttons, one each.
                            Row {
                                anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 4   // not over the point numbers at the top
                                spacing: 4
                                QGCButton {
                                    FocusRing {}
                                    height:     root._hit
                                    text:       qsTr("Center on boundary")
                                    visible:    FenceEditor.points.length > 0
                                    enabled:    root._map !== null
                                    onClicked:  root._centerOnBoundary()
                                }
                                QGCButton {
                                    FocusRing {}
                                    height:     root._hit
                                    text:       qsTr("Center on aircraft")
                                    enabled:    root._acShown && root._map !== null
                                    onClicked:  root._map.center = QtPositioning.coordinate(root._acLat, root._acLon)
                                }
                                QGCButton {
                                    FocusRing {}
                                    height:     root._hit
                                    text:       qsTr("Center on me")
                                    visible:    root._opValid
                                    enabled:    root._map !== null
                                    onClicked:  root._map.center = QtPositioning.coordinate(root._opLat, root._opLon)
                                }
                            }
                            QGCLabel {
                                anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 6
                                visible:    FenceEditor.points.length < 3 && !root._mapStandIn
                                text:       qsTr("Click or tap the map to add a boundary point.")
                                style:      Text.Outline; styleColor: qgcPal.window
                            }
                        }
                    }
                    // The legend: a swatch and words for each ring (color is never the only difference).
                    Flow {
                        Layout.fillWidth:   true
                        spacing:            _pad * 2
                        Row {
                            spacing: _pad / 2
                            Canvas {
                                width: 34; height: 14
                                anchors.verticalCenter: parent.verticalCenter
                                Accessible.ignored: true
                                onPaint: {
                                    var c = getContext("2d"); c.reset()
                                    c.strokeStyle = qgcPal.text; c.fillStyle = qgcPal.text; c.lineWidth = 2.5
                                    c.beginPath(); c.moveTo(0, 7); c.lineTo(34, 7); c.stroke()
                                    c.fillRect(12, 2, 10, 10)
                                }
                            }
                            QGCLabel { text: qsTr("Boundary (what you drew): solid line, square handles") }
                        }
                        Row {
                            spacing: _pad / 2
                            Canvas {
                                width: 34; height: 14
                                anchors.verticalCenter: parent.verticalCenter
                                Accessible.ignored: true
                                Connections { target: root; function on_FenceColorChanged() { requestPaint() } }
                                onPaint: {
                                    var c = getContext("2d"); c.reset()
                                    c.strokeStyle = root._fenceColor; c.fillStyle = root._fenceColor; c.lineWidth = 2.5
                                    c.setLineDash([6, 4])
                                    c.beginPath(); c.moveTo(0, 7); c.lineTo(34, 7); c.stroke()
                                    c.setLineDash([])
                                    c.beginPath(); c.arc(17, 7, 5, 0, Math.PI * 2); c.fill()
                                }
                            }
                            QGCLabel {
                                text: FenceEditor.fence.length > 0
                                      ? qsTr("Fence (%1 inside): dashed line, round handles").arg(FenceEditor.resultLine.match(/([0-9.]+ m) inside/) ? FenceEditor.resultLine.match(/([0-9.]+ m) inside/)[1] : "")
                                      : qsTr("Fence: not drawn until the boundary is valid")
                            }
                        }
                    }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        visible:            root._mapOffline
                        text:               qsTr("Offline: only saved map pictures are shown. The points are still right.")
                    }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        font.pointSize:     ScreenTools.smallFontPointSize
                        text:               qsTr("Map pictures can be off by several meters. Check the points against the ground.")
                    }
                    Loader {
                        Layout.fillWidth:   true
                        active:             root._narrow
                        visible:            active
                        sourceComponent:    actionsBlock
                    }
                }

                // ------------------------------------------------ the panel
                ColumnLayout {
                    Layout.fillWidth:       true
                    Layout.preferredWidth:  1
                    Layout.alignment:       Qt.AlignTop
                    spacing:                _pad

                    // 1. aircraft and profile
                    QGCLabel { text: qsTr("Aircraft and profile"); font.bold: true; font.pointSize: ScreenTools.mediumFontPointSize; Layout.topMargin: _pad; Accessible.role: Accessible.Heading }
                    GridLayout {
                        Layout.fillWidth:   true
                        columns:            2
                        columnSpacing:      _pad
                        rowSpacing:         _pad / 2
                        QGCLabel { text: qsTr("Serial") }
                        QGCLabel { visible: root._idsReadOnly; font.bold: true; text: FenceEditor.serial; Accessible.name: qsTr("Aircraft serial %1").arg(FenceEditor.serial) }
                                                QGCTextField {
                                                    FocusRing {}
                            visible: !root._idsReadOnly
                            Layout.fillWidth: true
                            Layout.minimumHeight: root._target
                            background: Rectangle { color: qgcPal.window; border.width: 1; border.color: root._outline; radius: 2 }
                            text: FenceEditor.serial
                            onEditingFinished: FenceEditor.serial = text
                            Accessible.name: qsTr("Aircraft serial")
                        }
                        QGCLabel { text: qsTr("RotorLab aircraft") }
                        QGCComboBox {
                            FocusRing {}
                            id: assetBox
                            Layout.fillWidth: true
                            Layout.minimumHeight: root._target
                            // The matched aircraft's name, or plain words that there is none; bordered like the table.
                            // QGCComboBox draws alternateText (when set) or currentText; displayText is not drawn by its contentItem.
                            alternateText: currentIndex >= 0 ? ""
                                         : (FenceEditor.pictureAssetName.length > 0 ? FenceEditor.pictureAssetName
                                         : (count === 0 ? qsTr("Not matched to a RotorLab aircraft") : qsTr("Not matched to a RotorLab aircraft. Choose one.")))
                            background: Rectangle { color: qgcPal.window; border.width: 1; border.color: root._outline; radius: 2 }
                            model: RotorLabConnector.assets
                            textRole: "name"
                            onActivated: FenceEditor.assetId = model[currentIndex].id
                            Accessible.name: qsTr("RotorLab aircraft")
                        }
                        QGCLabel { text: qsTr("Profile") }
                        QGCLabel { visible: root._idsReadOnly; font.bold: true; text: qsTr("%1, version %2").arg(FenceEditor.profileId).arg(FenceEditor.profileVersion) }
                        RowLayout {
                            visible: !root._idsReadOnly
                            Layout.fillWidth: true
                            QGCTextField {
                                FocusRing {}
                                Layout.fillWidth: true
                                Layout.minimumHeight: root._target
                                background: Rectangle { color: qgcPal.window; border.width: 1; border.color: root._outline; radius: 2 }
                                text: FenceEditor.profileId
                                placeholderText: qsTr("Profile id")
                                onEditingFinished: FenceEditor.profileId = text
                                Accessible.name: qsTr("Airframe profile id")
                            }
                            QGCTextField {
                                FocusRing {}
                                Layout.preferredWidth: ScreenTools.defaultFontPixelWidth * 6
                                Layout.minimumHeight: root._target
                                background: Rectangle { color: qgcPal.window; border.width: 1; border.color: root._outline; radius: 2 }
                                text: FenceEditor.profileVersion > 0 ? FenceEditor.profileVersion : ""
                                placeholderText: qsTr("Ver.")
                                inputMethodHints: Qt.ImhDigitsOnly
                                onEditingFinished: FenceEditor.profileVersion = parseInt(text) || 0
                                Accessible.name: qsTr("Profile version")
                            }
                        }
                        QGCLabel { text: qsTr("Stack") }
                        QGCLabel { text: FenceEditor.stack }
                    }
                    QGCButton {
                        FocusRing {}
                        visible:    root._idsReadOnly
                        Layout.minimumHeight: root._target
                        text:       qsTr("Change profile")
                        Accessible.name: qsTr("Change the aircraft serial or the profile")
                        onClicked:  root._editIds = true
                    }
                    QGCButton {
                        FocusRing {}
                        visible:    !root._idsReadOnly && root._editIds && FenceEditor.idsValid
                        Layout.minimumHeight: root._target
                        text:       qsTr("Done")
                        onClicked:  root._editIds = false
                    }
                    QGCButton {
                        FocusRing {}
                        objectName: "readButton"
                        Layout.minimumHeight: root._target
                        text:       qsTr("Read from aircraft")
                        onClicked:  FenceEditor.readFromAircraft()
                    }

                    // 2. fence action
                    QGCLabel { text: qsTr("Fence action"); font.bold: true; font.pointSize: ScreenTools.mediumFontPointSize; Layout.topMargin: _pad; Accessible.role: Accessible.Heading }
                    ButtonGroup { id: actionGroup }
                    Repeater {
                        model: FenceEditor.actions
                        delegate: ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            QGCRadioButton {
                                FocusRing {}
                                id:         actionRadio
                                objectName: "actionRadio" + index
                                ButtonGroup.group: actionGroup
                                Layout.minimumHeight: root._target
                                leftPadding: ScreenTools.defaultFontPixelWidth * 0.5
                                // Own indicator: a ring in the text color, filled only when chosen, in both themes.
                                indicator: Rectangle {
                                    implicitWidth:  ScreenTools.radioButtonIndicatorSize
                                    implicitHeight: width
                                    radius:         height / 2
                                    color:          "transparent"
                                    border.width:   2
                                    border.color:   qgcPal.text
                                    opacity:        parent.enabled ? 1 : 0.5
                                    x:              parent.leftPadding
                                    y:              parent.height / 2 - height / 2
                                    Rectangle {
                                        anchors.centerIn:   parent
                                        width:              parent.width * 0.5
                                        height:             width
                                        radius:             height / 2
                                        color:              qgcPal.text
                                        visible:            parent.parent.checked
                                    }
                                }
                                contentItem: Text {
                                    text:               actionRadio.text
                                    font.family:        actionRadio.font.family
                                    font.pointSize:     actionRadio.font.pointSize
                                    color:              qgcPal.text
                                    opacity:            actionRadio.enabled ? 1.0 : 0.4
                                    verticalAlignment:  Text.AlignVCenter
                                    leftPadding:        actionRadio.indicator.width + ScreenTools.defaultFontPixelWidth * 1.2
                                }
                                text:       modelData.label
                                enabled:    modelData.available
                                Binding on checked { value: FenceEditor.fenceAction === modelData.value; restoreMode: Binding.RestoreNone }
                                onClicked:  FenceEditor.fenceAction = modelData.value
                            }
                            QGCLabel {
                                Layout.fillWidth:   true
                                Layout.leftMargin:  ScreenTools.defaultFontPixelWidth * 4
                                wrapMode:           Text.WordWrap
                                text:               modelData.insetText
                            }
                        }
                    }

                    // Which ceiling: the aircraft's own ceiling parameter, and the planning inset below it.
                    QGCLabel { text: qsTr("Ceiling"); font.bold: true; font.pointSize: ScreenTools.mediumFontPointSize; Layout.topMargin: _pad; Accessible.role: Accessible.Heading }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        text:               FenceEditor.ceilingLine
                    }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        text:               qsTr("The ceiling inset is a planning value too. Same note applies: not a limit and not a guarantee.")
                    }

                    // 3. boundary points: the same columns for every row
                    QGCLabel { text: qsTr("Boundary points"); font.bold: true; font.pointSize: ScreenTools.mediumFontPointSize; Layout.topMargin: _pad; Accessible.role: Accessible.Heading }
                    QGCLabel { text: FenceEditor.countLine }
                    // One layout for every row, so points 4 to 6 (and any other) use the same columns as 1 to 3.
                    RowLayout {
                        Layout.fillWidth:   true
                        spacing:            _pad
                        visible:            FenceEditor.points.length > 0
                        QGCLabel { text: qsTr("Point"); font.bold: true; Layout.preferredWidth: ScreenTools.defaultFontPixelWidth * 9 }
                        QGCLabel { text: qsTr("Latitude"); font.bold: true; Layout.fillWidth: true; Layout.preferredWidth: 1 }
                        QGCLabel { text: qsTr("Longitude"); font.bold: true; Layout.fillWidth: true; Layout.preferredWidth: 1 }
                        Item { Layout.preferredWidth: ScreenTools.defaultFontPixelWidth * 10 }
                    }
                    Repeater {
                        model: FenceEditor.points.length
                        delegate: RowLayout {
                            id:                 pointRow
                            Layout.fillWidth:   true
                            spacing:            _pad
                            readonly property int row: index
                            ColumnLayout {
                                Layout.preferredWidth: ScreenTools.defaultFontPixelWidth * 9
                                spacing: 0
                                QGCLabel { text: String(pointRow.row + 1) }
                                QGCLabel { text: qsTr("crosses"); visible: root._isCrossing(pointRow.row); color: root._warnColor; font.bold: true }
                            }
                            QGCTextField {
                                FocusRing {}
                                objectName:         "latField" + pointRow.row
                                Layout.fillWidth:   true
                                Layout.preferredWidth: 1
                                Layout.minimumHeight: root._target
                                background: Rectangle { color: qgcPal.window; border.width: 1; border.color: root._outline; radius: 2 }
                                text:               FenceEditor.points[pointRow.row].lat.toFixed(7)
                                inputMethodHints:   Qt.ImhFormattedNumbersOnly
                                Accessible.name:    qsTr("Latitude of point %1").arg(pointRow.row + 1)
                                onEditingFinished: {
                                    var v = parseFloat(text)
                                    if (!isNaN(v)) FenceEditor.setPoint(pointRow.row, v, FenceEditor.points[pointRow.row].lon)
                                }
                            }
                            QGCTextField {
                                FocusRing {}
                                Layout.fillWidth:   true
                                Layout.preferredWidth: 1
                                Layout.minimumHeight: root._target
                                background: Rectangle { color: qgcPal.window; border.width: 1; border.color: root._outline; radius: 2 }
                                text:               FenceEditor.points[pointRow.row].lon.toFixed(7)
                                inputMethodHints:   Qt.ImhFormattedNumbersOnly
                                Accessible.name:    qsTr("Longitude of point %1").arg(pointRow.row + 1)
                                onEditingFinished: {
                                    var v = parseFloat(text)
                                    if (!isNaN(v)) FenceEditor.setPoint(pointRow.row, FenceEditor.points[pointRow.row].lat, v)
                                }
                            }
                            QGCButton {
                                FocusRing {}
                                Layout.preferredWidth: ScreenTools.defaultFontPixelWidth * 10
                                Layout.minimumHeight: root._target
                                text:               qsTr("Delete")
                                Accessible.name:    qsTr("Delete point %1").arg(pointRow.row + 1)
                                onClicked:          FenceEditor.removePoint(pointRow.row)
                            }
                        }
                    }
                    RowLayout {
                        spacing: _pad * 2
                        QGCButton {
                            FocusRing {}
                            Layout.minimumHeight: root._target
                            text:       qsTr("Add point")
                            enabled:    FenceEditor.points.length < 64
                            onClicked: {
                                var n = FenceEditor.points.length
                                var last = n > 0 ? FenceEditor.points[n - 1] : { lat: 0, lon: 0 }
                                FenceEditor.addPoint(last.lat, last.lon)
                            }
                        }
                        QGCButton {
                            FocusRing {}
                            objectName: "addAtAircraftButton"
                            Layout.minimumHeight: root._target
                            text:       qsTr("Add point at aircraft")
                            enabled:    root._addState.ok === true && FenceEditor.points.length < 64
                            onClicked:  FenceEditor.addPointAtAircraft(root._acConnected, root._gpsLock, root._acLat, root._acLon)
                        }
                        QGCButton {
                            FocusRing {}
                            Layout.minimumHeight: root._target
                            text:       qsTr("Clear")
                            onClicked:  FenceEditor.clearPoints()
                        }
                    }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        visible:            root._addState.ok !== true
                        text:               qsTr("\"Add point at aircraft\" is off. %1").arg(root._addState.reason)
                    }

                    Loader {
                        Layout.fillWidth:   true
                        active:             !root._narrow
                        visible:            active
                        sourceComponent:    actionsBlock
                    }

                    // Writing and signing
                    QGCLabel { text: qsTr("Writing and signing"); font.bold: true; font.pointSize: ScreenTools.mediumFontPointSize; Layout.topMargin: _pad; Accessible.role: Accessible.Heading }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        text:               qsTr("The AI module guides this aircraft only while the fence on it matches a signed setup bundle. Sending needs internet and can be done before you go to the field. You compare a code, then submit in your browser. A missing or refused signature changes nothing on the aircraft.")
                    }
                    Item { objectName: "pageEnd"; Layout.preferredHeight: 1; Layout.fillWidth: true }
                }
            }
        }
    }

    // Result, refusals, the two buttons and the answer to "Send for signing": one block, directly under the picture on a
    // narrow screen and in the panel otherwise, so what just happened is always next to what was pressed.
    Component {
        id: actionsBlock
        ColumnLayout {
            id: block
            width:   parent ? parent.width : implicitWidth
            spacing: _pad

            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                visible:            FenceEditor.resultLine.length > 0
                text:               FenceEditor.resultLine
                Accessible.role:    Accessible.StaticText
            }
            // Refusals: red text with a word "Problem:" ahead of it (never color alone), plain until the person has started.
            Repeater {
                model: FenceEditor.refusals
                delegate: QGCLabel {
                    Layout.fillWidth:   true
                    wrapMode:           Text.WordWrap
                    color:              root._refusalColor
                    font.bold:          root._started
                    text:               (root._started ? qsTr("Problem: ") : "") + modelData
                    Accessible.role:    Accessible.AlertMessage
                    Accessible.name:    text
                }
            }
            // The one consequence to know before pressing Write.
            Rectangle {
                Layout.fillWidth:   true
                visible:            root._sendIsMain && FenceEditor.writeBlockedReason.length === 0
                implicitHeight:     warnText.implicitHeight + root._pad
                color:              "transparent"
                border.width:       1
                border.color:       root._outline
                radius:             3
                QGCLabel {
                    id:             warnText
                    anchors.fill:   parent
                    anchors.margins: root._pad / 2
                    wrapMode:       Text.WordWrap
                    text:           qsTr("No signed bundle matches this fence yet. If you write it now, the AI module will decline to guide this aircraft.")
                    Accessible.role: Accessible.StaticText
                }
            }
            RowLayout {
                Layout.fillWidth:   true
                spacing:            _pad
                QGCButton {
                    FocusRing {}
                    id:             sendButton
                    objectName:     "sendButton"
                    Layout.minimumHeight: root._target
                    text:           qsTr("Send for signing")
                    primary:        root._sendIsMain
                    enabled:        FenceEditor.canSign && !FenceEditor.signingBusy
                    background:     Rectangle { color: sendButton.primary ? qgcPal.buttonHighlight : qgcPal.button; border.width: 2; border.color: root._outline; radius: 3; opacity: sendButton.enabled ? 1 : 0.8 }
                    Accessible.description: enabled ? "" : qsTr("Off until the fence is valid and a RotorLab aircraft is chosen.")
                    onClicked:      FenceEditor.sendForSigning()
                }
                QGCButton {
                    FocusRing {}
                    id:             writeButton
                    Layout.minimumHeight: root._target
                    text:           qsTr("Write fence to aircraft")
                    primary:        !root._sendIsMain
                    enabled:        FenceEditor.writeBlockedReason.length === 0
                    background:     Rectangle { color: writeButton.primary ? qgcPal.buttonHighlight : qgcPal.button; border.width: 2; border.color: root._outline; radius: 3; opacity: writeButton.enabled ? 1 : 0.8 }
                    Accessible.description: FenceEditor.writeBlockedReason
                    // The stock fence upload, behind a confirmation.
                    onClicked: mainWindow.showMessageDialog(qsTr("Write fence to aircraft"),
                                                            FenceEditor.writeConfirmText,
                                                            Dialog.Ok | Dialog.Cancel,
                                                            function() { FenceEditor.writeFenceToAircraft() })
                }
            }
            // Why a button is off, in words, directly under it (a refusal above already says it when there is one).
            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                visible:            FenceEditor.writeBlockedReason.length > 0 && FenceEditor.refusals.indexOf(FenceEditor.writeBlockedReason) < 0
                text:               qsTr("Write fence to aircraft is off: %1").arg(FenceEditor.writeBlockedReason)
            }
            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                visible:            !sendButton.enabled && !FenceEditor.signingBusy && FenceEditor.refusals.length === 0 && FenceEditor.phase === "idle"
                text:               qsTr("Send for signing is off: choose the RotorLab aircraft first.")
            }
            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                visible:            FenceEditor.writeWords.length > 0
                text:               FenceEditor.writeWords
                Accessible.role:    Accessible.StaticText
            }

            // The answer to "Send for signing" (waiting with the code, refused, no connection, signed, stopped).
            Rectangle {
                id:                 statusBox
                Layout.fillWidth:   true
                visible:            FenceEditor.phase !== "idle"
                readonly property bool bad: FenceEditor.phase === "refused" || FenceEditor.phase === "offline"
                implicitHeight:     statusCol.implicitHeight + root._pad * 2
                color:              bad ? Qt.rgba(root._warnColor.r, root._warnColor.g, root._warnColor.b, 0.12) : "transparent"
                border.width:       2
                border.color:       bad ? root._warnColor : root._outline
                radius:             3
                activeFocusOnTab:   true
                Accessible.role:    bad ? Accessible.AlertMessage : Accessible.StaticText
                Accessible.name:    statusCol.accessibleText
                Accessible.focusable: true

                Connections {
                    target: FenceEditor
                    function onSigningChanged() {
                        if (FenceEditor.phase === "idle") { return }
                        // Bring the answer into view and let focus (and so a screen reader) land on it once per change of phase.
                        if (statusBox.lastPhase !== FenceEditor.phase) {
                            statusBox.lastPhase = FenceEditor.phase
                            Qt.callLater(function() {
                                var y = statusBox.mapToItem(flick.contentItem, 0, 0).y
                                flick.contentY = Math.max(0, Math.min(y - root._pad, flick.contentHeight - flick.height))
                                statusBox.forceActiveFocus()
                            })
                        }
                    }
                }
                property string lastPhase: ""

                ColumnLayout {
                    id:             statusCol
                    anchors.fill:   parent
                    anchors.margins: root._pad
                    spacing:        root._pad / 2
                    readonly property string accessibleText: {
                        if (FenceEditor.phase === "waiting") {
                            return qsTr("Waiting. Code %1. %2").arg(FenceEditor.code.replace("-", " dash ").split("").join(" ")).arg(root._secondsText(FenceEditor.secondsLeft))
                        }
                        if (FenceEditor.phase === "signed") { return FenceEditor.signedLine + " " + FenceEditor.signingWords }
                        return FenceEditor.signingWords
                    }

                    // Signed: the fact first (bold), then the denial sentence unchanged.
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        visible:            FenceEditor.phase === "signed"
                        font.bold:          true
                        font.pointSize:     ScreenTools.mediumFontPointSize
                        text:               FenceEditor.signedLine
                    }
                    QGCLabel {
                        Layout.fillWidth:   true
                        wrapMode:           Text.WordWrap
                        font.bold:          statusBox.bad
                        text:               (statusBox.bad ? qsTr("Problem: ") : "") + FenceEditor.signingWords
                    }
                    ColumnLayout {
                        visible:    FenceEditor.phase === "waiting"
                        spacing:    root._pad / 2
                        QGCLabel {
                            text:               qsTr("Check that this code matches the one on the page in your browser.")
                            wrapMode:           Text.WordWrap
                            Layout.fillWidth:   true
                        }
                        QGCLabel {
                            text:               FenceEditor.code
                            font.pointSize:     ScreenTools.largeFontPointSize * 1.6
                            font.bold:          true
                            font.family:        ScreenTools.fixedFontFamily
                            Accessible.name:    qsTr("Code: %1").arg(FenceEditor.code.replace("-", " dash ").split("").join(" "))
                        }
                        QGCLabel { text: root._secondsText(FenceEditor.secondsLeft); Accessible.role: Accessible.StaticText }
                        Flow {
                            Layout.fillWidth: true
                            spacing: root._pad
                            QGCButton {
                                FocusRing {}
                                height: Math.max(implicitHeight, root._target)
                                text: qsTr("Open the page in my browser")
                                onClicked: FenceEditor.openPage()
                            }
                            QGCButton {
                                FocusRing {}
                                height: Math.max(implicitHeight, root._target)
                                text: qsTr("Cancel")
                                onClicked: FenceEditor.cancelSigning()
                            }
                        }
                    }
                }
            }
        }
    }
}
