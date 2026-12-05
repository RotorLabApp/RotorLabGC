/****************************************************************************
 *
 * RotorLab GC, G119: export the plan for DJI's flight apps or Litchi, a
 * preview (DjiRouteExportController.h). GC never controls DJI aircraft: this
 * writes a file for the pilot's own app, and lists first what the file
 * cannot carry.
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

QGCPopupDialog {
    id:         root
    title:      qsTr("Export for DJI or Litchi (preview)")
    buttons:    Dialog.Close

    property var planMasterController

    property var    _formats:       DjiRouteExport.formats
    property var    _models:        DjiRouteExport.models
    property var    _pal:           QGroundControl.globalPalette
    property var    _result:        ({})
    property string _savedTo:       ""
    property string _saveError:     ""
    property real   _width:         ScreenTools.defaultFontPixelWidth * 70
    property var    _format:        _formats[formatCombo.currentIndex]
    property bool   _isKmz:         _format.key === "kmz"

    function _labels(list) {
        var out = []
        for (var i = 0; i < list.length; i++) {
            out.push(list[i].label)
        }
        return out
    }

    function refresh() {
        _savedTo = ""
        _saveError = ""
        _result = DjiRouteExport.prepare(planMasterController, _format.key,
                                         _models[modelCombo.currentIndex].key,
                                         _isKmz && mappingCheck.checked)
    }

    Component.onCompleted: refresh()

    ColumnLayout {
        width:      _width
        spacing:    ScreenTools.defaultFontPixelHeight / 2

        QGCLabel {
            Layout.fillWidth:   true
            wrapMode:           Text.WordWrap
            text:               qsTr("A preview, untested with a DJI controller. GC never flies DJI aircraft: this writes a file " +
                                     "for the pilot's own app. Check the route there before flight.")
        }

        QGCLabel { text: qsTr("Format") }
        QGCComboBox {
            id:                 formatCombo
            Layout.fillWidth:   true
            model:              _labels(_formats)
            onActivated:        refresh()
        }
        QGCLabel {
            Layout.fillWidth:   true
            wrapMode:           Text.WordWrap
            font.pointSize:     ScreenTools.smallFontPointSize
            text:               _format.about
        }

        QGCLabel {
            text:       qsTr("Aircraft and camera the file names")
            visible:    _isKmz
        }
        QGCComboBox {
            id:                 modelCombo
            Layout.fillWidth:   true
            visible:            _isKmz
            model:              _labels(_models)
            onActivated:        refresh()
        }
        QGCLabel {
            Layout.fillWidth:   true
            wrapMode:           Text.WordWrap
            font.pointSize:     ScreenTools.smallFontPointSize
            visible:            _isKmz
            text:               qsTr("This list is the models DJI's route file format names. A model in it has not been tested with GC.")
        }
        QGCCheckBox {
            id:         mappingCheck
            visible:    _isKmz
            text:       qsTr("Write the survey as DJI's area route (mapping2d)")
            onClicked:  refresh()
        }

        QGCLabel {
            Layout.fillWidth:   true
            wrapMode:           Text.WordWrap
            font.pointSize:     ScreenTools.smallFontPointSize
            visible:            _result.launchKnown === false
            text:               qsTr("GC does not know the ground height at the launch point yet (from the terrain service or a " +
                                     "connected aircraft's home). A height typed for the planned home is not used.")
        }

        QGCLabel {
            Layout.fillWidth:   true
            wrapMode:           Text.WordWrap
            visible:            !_result.ok && _result.error !== undefined && _result.error !== ""
            color:              _pal.warningText
            text:               qsTr("No file: %1").arg(_result.error ? _result.error : "")
        }

        QGCLabel {
            font.bold:  true
            visible:    _result.refused !== undefined && _result.refused.length > 0
            text:       _result.ok ? qsTr("Left out of the file") : qsTr("Not carried")
        }
        Repeater {
            model: _result.refused ? _result.refused : []
            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                text:               "- " + modelData
            }
        }
        QGCLabel {
            font.bold:  true
            visible:    _result.ok && _result.notes !== undefined && _result.notes.length > 0
            text:       qsTr("Notes")
        }
        Repeater {
            model: _result.ok && _result.notes ? _result.notes : []
            QGCLabel {
                Layout.fillWidth:   true
                wrapMode:           Text.WordWrap
                text:               "- " + modelData
            }
        }

        QGCLabel {
            Layout.fillWidth:   true
            wrapMode:           Text.WordWrap
            visible:            _savedTo !== "" || _saveError !== ""
            color:              _saveError !== "" ? _pal.warningText : _pal.text
            text:               _saveError !== "" ? _saveError : qsTr("Saved %1").arg(_savedTo)
        }

        RowLayout {
            Layout.fillWidth: true

            QGCButton {
                text:       _result.refused && _result.refused.length > 0 ? qsTr("Save without those...") : qsTr("Save...")
                enabled:    _result.ok === true
                onClicked: {
                    exportFileDialog.title =         qsTr("Save %1").arg(_format.label)
                    exportFileDialog.nameFilters =   [ _format.nameFilter ]
                    exportFileDialog.defaultSuffix = _format.suffix
                    exportFileDialog.openForSave()
                }
            }
            QGCLabel {
                Layout.fillWidth:   true
                elide:              Text.ElideRight
                visible:            _result.ok === true
                text:               qsTr("Suggested name: %1").arg(_result.filename ? _result.filename : "")
            }
        }
    }

    QGCFileDialog {
        id:     exportFileDialog
        folder: QGroundControl.settingsManager.appSettings.missionSavePath

        onAcceptedForSave: (file) => {
            var err = DjiRouteExport.save(file)
            if (err === "") {
                _savedTo = file
                _saveError = ""
            } else {
                _savedTo = ""
                _saveError = err
            }
            close()
        }
    }
}
