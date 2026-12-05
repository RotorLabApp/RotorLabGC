/****************************************************************************
 *
 * RotorLab GC (G118): "Per-aircraft video" settings section.
 *
 * Off by default. A list binding one video source to one aircraft: the
 * aircraft's hardware ID when it reports one, else its system ID. The decode
 * cap says how many feeds are decoded at once; the rest are placeholders.
 *
 ****************************************************************************/

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import QGroundControl
import QGroundControl.Controls
import QGroundControl.Palette
import QGroundControl.ScreenTools

ColumnLayout {
    id:         section
    spacing:    ScreenTools.defaultFontPixelHeight / 3

    property color noteColor:  qgcPal.text
    property color warnColor:  qgcPal.warningText

    property var    _aircraft:  []
    property string _error:     ""

    readonly property real _labelWidth: ScreenTools.defaultFontPixelWidth * 22

    QGCPalette { id: qgcPal; colorGroupEnabled: true }

    function _refreshAircraft() {
        _aircraft = SwarmVideo.connectedAircraft()
    }

    Component.onCompleted: _refreshAircraft()

    Connections {
        target: QGroundControl.multiVehicleManager.vehicles
        function onCountChanged() { section._refreshAircraft() }
    }

    QGCLabel {
        Layout.fillWidth:   true
        text:               qsTr("Per-aircraft video")
        font.bold:          true
        font.pointSize:     ScreenTools.defaultFontPointSize + 1
    }

    // Tiles decode with GC's own FFmpeg receiver (the release builds) only
    QGCLabel {
        Layout.fillWidth:   true
        visible:            !QGroundControl.videoManager.ffmpegEnabled
        wrapMode:           Text.WordWrap
        color:              section.warnColor
        text:               qsTr("Per-aircraft video needs GC's own video receiver, which this build does not use. It works in the release builds.")
    }

    QGCCheckBox {
        text:       qsTr("Show a video feed for each aircraft")
        checked:    SwarmVideo.enabled
        onClicked:  SwarmVideo.enabled = checked
    }

    QGCLabel {
        Layout.fillWidth:   true
        wrapMode:           Text.WordWrap
        color:              section.noteColor
        text:               qsTr("Off by default. With it off, or with one aircraft connected, video works as before. With it on and two or more aircraft connected, the main video shows the active aircraft's own feed and the Fly view can show a grid with one tile per aircraft.")
    }

    RowLayout {
        Layout.fillWidth:   true
        QGCLabel { text: qsTr("Decoded feeds at most"); Layout.preferredWidth: section._labelWidth }
        QGCComboBox {
            id:                 capCombo
            Accessible.name:    qsTr("Decoded feeds at most")
            model: {
                var values = []
                for (var i = SwarmVideo.minCap; i <= SwarmVideo.maxCap; i++) {
                    values.push(i.toString())
                }
                return values
            }
            currentIndex:   SwarmVideo.decodeCap - SwarmVideo.minCap
            onActivated:    (index) => { SwarmVideo.decodeCap = index + SwarmVideo.minCap }
        }
    }

    QGCLabel {
        Layout.fillWidth:   true
        wrapMode:           Text.WordWrap
        color:              section.noteColor
        text:               qsTr("The main video counts as one. Feeds over this number show as named placeholders and are not decoded. The default is 4 until it is measured on a field laptop.")
    }

    QGCLabel {
        Layout.fillWidth:   true
        text:               qsTr("Feeds")
        font.bold:          true
    }

    QGCLabel {
        Layout.fillWidth:   true
        visible:            SwarmVideo.bindings.length === 0
        color:              section.noteColor
        text:               qsTr("No feeds bound yet.")
    }

    Repeater {
        model: SwarmVideo.bindings

        delegate: ColumnLayout {
            Layout.fillWidth:   true
            spacing:            0

            required property var modelData
            required property int index

            RowLayout {
                Layout.fillWidth:   true
                QGCLabel {
                    Layout.fillWidth:   true
                    wrapMode:           Text.WrapAnywhere
                    textFormat:         Text.PlainText
                    text:               qsTr("%1 (%2): %3, %4").arg(modelData.name).arg(modelData.idText).arg(modelData.source).arg(modelData.url)
                }
                QGCButton {
                    text:               qsTr("Remove")
                    Accessible.name:    qsTr("Remove the feed of %1").arg(modelData.name)
                    onClicked:          SwarmVideo.removeBinding(index)
                }
            }
            // M1: a saved feed on another feed's address is not decoded
            QGCLabel {
                Layout.fillWidth:   true
                visible:            modelData.conflict !== ""
                wrapMode:           Text.WordWrap
                color:              section.warnColor
                textFormat:         Text.PlainText
                text:               modelData.conflict
            }
        }
    }

    QGCLabel {
        Layout.fillWidth:   true
        text:               qsTr("Add a feed")
        font.bold:          true
    }

    RowLayout {
        Layout.fillWidth: true
        QGCLabel { text: qsTr("Aircraft"); Layout.preferredWidth: section._labelWidth }
        QGCComboBox {
            id:                 aircraftCombo
            Layout.fillWidth:   true
            Accessible.name:    qsTr("Aircraft")
            model: {
                var names = []
                for (var i = 0; i < section._aircraft.length; i++) {
                    var a = section._aircraft[i]
                    names.push(a.idText !== "" ? qsTr("%1 (system ID %2, %3)").arg(a.name).arg(a.sysid).arg(a.idText)
                                               : qsTr("%1 (system ID %2)").arg(a.name).arg(a.sysid))
                }
                names.push(qsTr("Another system ID"))
                return names
            }
        }
    }

    RowLayout {
        Layout.fillWidth:   true
        visible:            aircraftCombo.currentIndex >= section._aircraft.length
        QGCLabel { text: qsTr("System ID"); Layout.preferredWidth: section._labelWidth }
        QGCTextField {
            id:                 sysidField
            Layout.fillWidth:   true
            Accessible.name:    qsTr("System ID")
            inputMethodHints:   Qt.ImhDigitsOnly
            placeholderText:    qsTr("1 to 255")
        }
    }

    RowLayout {
        Layout.fillWidth: true
        QGCLabel { text: qsTr("Source"); Layout.preferredWidth: section._labelWidth }
        QGCComboBox {
            id:                 sourceCombo
            Layout.fillWidth:   true
            Accessible.name:    qsTr("Source")
            model:              SwarmVideo.sources
        }
    }

    RowLayout {
        Layout.fillWidth: true
        QGCLabel { text: qsTr("Address"); Layout.preferredWidth: section._labelWidth }
        QGCTextField {
            id:                 urlField
            Layout.fillWidth:   true
            Accessible.name:    qsTr("Address")
            placeholderText:    sourceCombo.currentIndex === 2 ? qsTr("rtsp://host:port/path") : qsTr("0.0.0.0:5601")
        }
        QGCButton {
            text:       qsTr("Add")
            onClicked: {
                var picked = aircraftCombo.currentIndex < section._aircraft.length
                var sysid = picked ? section._aircraft[aircraftCombo.currentIndex].sysid : parseInt(sysidField.text)
                // The hardware ID shown in the list; refused if the aircraft changed since
                var hwId = picked ? section._aircraft[aircraftCombo.currentIndex].hwId : ""
                section._error = SwarmVideo.addBinding(isNaN(sysid) ? 0 : sysid, sourceCombo.currentText, urlField.text, hwId)
                section._refreshAircraft()
                if (section._error === "") {
                    urlField.text = ""
                    sysidField.text = ""
                }
            }
        }
    }

    QGCLabel {
        Layout.fillWidth:   true
        visible:            section._error !== ""
        wrapMode:           Text.WordWrap
        color:              section.warnColor
        text:               section._error
    }

    QGCLabel {
        Layout.fillWidth:   true
        wrapMode:           Text.WordWrap
        color:              section.noteColor
        text:               qsTr("A feed is bound to the aircraft's hardware ID when it reports one, so another aircraft on the same system ID does not get it. A feed bound by system ID alone takes the aircraft's hardware ID the first time it reports one.")
    }
}
