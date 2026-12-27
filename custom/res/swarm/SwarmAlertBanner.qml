/****************************************************************************
 *
 * RotorLab GC (G116): per-aircraft alerts with two or more aircraft connected.
 *
 * One plain banner per alert, each naming its aircraft, newest at the top.
 * Raised by SwarmControl with a sound. Informs only: it never changes the
 * active vehicle and never changes a failsafe. The operator dismisses each
 * one. "Alert:" leads every line, so the meaning never rests on color.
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
    id: banner

    readonly property var  _alerts: SwarmControl.alerts
    readonly property real _pad:    ScreenTools.defaultFontPixelWidth
    readonly property real _maxW:   ScreenTools.defaultFontPixelWidth * 56
    // r14: the box stays inside the window. Room below where the cards start, minus the telemetry readout at the bottom;
    // when not every alert fits, the newest show and the first line says how many more wait (Dismiss shows the next).
    readonly property real _rowH:   ScreenTools.defaultFontPixelHeight * 3
    readonly property real _room:   mainWindow.height - ScreenTools.toolbarHeight - mainWindow._cardsTop
                                    - ScreenTools.defaultFontPixelHeight * 6 - _pad * 2
    readonly property int  _fit:    Math.max(1, Math.floor(_room / _rowH))
    readonly property int  _shown:  Math.min(_alerts.length, _fit)
    readonly property int  _hidden: _alerts.length - _shown

    visible:        _alerts.length > 0
    width:          Math.min(_maxW, col.implicitWidth + _pad * 4)
    height:         col.implicitHeight + _pad * 2
    radius:         ScreenTools.defaultFontPixelHeight / 3
    color:          qgcPal.windowShade
    border.color:   qgcPal.colorOrange
    border.width:   2

    Accessible.role:    Accessible.Grouping
    Accessible.name:    qsTr("Aircraft alerts")

    QGCPalette { id: qgcPal; colorGroupEnabled: true }

    ColumnLayout {
        id:         col
        x:          _pad * 2
        y:          _pad
        width:      banner.width - _pad * 4
        spacing:    ScreenTools.defaultFontPixelHeight / 4

        Repeater {
            // Newest first.
            model: _alerts.slice().reverse().slice(0, banner._shown)

            delegate: RowLayout {
                Layout.fillWidth:   true
                spacing:            _pad

                required property var modelData
                required property int index

                QGCLabel {
                    Layout.fillWidth:   true
                    font.bold:          true
                    wrapMode:           Text.WordWrap
                    textFormat:         Text.PlainText
                    text:               index === 0 && banner._hidden > 0
                                            ? qsTr("Alert: %1 (%2 more)").arg(modelData.text).arg(banner._hidden)
                                            : qsTr("Alert: %1").arg(modelData.text)
                    Accessible.role:    Accessible.AlertMessage
                    Accessible.name:    text
                }
                // A removal moved the active vehicle: joystick and RC override
                // output stay held until the operator confirms the new one.
                QGCButton {
                    text:               qsTr("Confirm")
                    visible:            modelData.confirmActive === true
                    activeFocusOnTab:   visible
                    Accessible.name:    qsTr("Confirm the new active aircraft and release joystick output")
                    onClicked:          SwarmControl.confirmActiveVehicle()
                }
                QGCButton {
                    text:               qsTr("Dismiss")
                    // While joystick output is held, its banner stays until Confirm (R3).
                    visible:            !(modelData.confirmActive === true && SwarmControl.manualControlHeld)
                    activeFocusOnTab:   visible
                    Accessible.name:    qsTr("Dismiss alert: %1").arg(modelData.text)
                    onClicked:          SwarmControl.dismissAlert(modelData.id)
                }
            }
        }
    }
}
