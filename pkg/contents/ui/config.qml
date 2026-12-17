import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Window
import org.kde.kirigami as Kirigami

Kirigami.FormLayout {
    id: root

    property alias cfg_VideoUrl: videoUrlField.text
    property alias cfg_FillMode: fillModeCombo.currentIndex
    property alias cfg_PauseMode: pauseModeCombo.currentIndex
    property alias cfg_ActiveScreenOnly: activeScreenCheck.checked
    property int cfg_SyncDivisor: 1

    readonly property int refreshHz: Math.max(15, Math.round(Screen.refreshRate) || 60)
    readonly property var syncDivisorModel: {
        const items = [];
        let hasCurrent = false;
        for (let d = 1; d <= refreshHz; d++) {
            if (refreshHz % d === 0 && (refreshHz / d) >= 15) {
                const fps = refreshHz / d;
                items.push({
                    value: d,
                    text: fps + " fps (1:" + d + " — " + refreshHz + " Hz ÷ " + d + ")"
                });
                if (d === cfg_SyncDivisor) {
                    hasCurrent = true;
                }
            }
        }
        if (!hasCurrent && cfg_SyncDivisor > 0) {
            items.push({
                value: cfg_SyncDivisor,
                text: (refreshHz / cfg_SyncDivisor).toFixed(1) + " fps (1:" + cfg_SyncDivisor + ")"
            });
        }
        return items;
    }

    onCfg_SyncDivisorChanged: syncComboSelection()

    function syncComboSelection() {
        const idx = syncCombo.indexOfValue(cfg_SyncDivisor);
        if (idx >= 0 && syncCombo.currentIndex !== idx) {
            syncCombo.currentIndex = idx;
        }
    }

    RowLayout {
        Kirigami.FormData.label: "Video file:"
        Layout.fillWidth: true

        TextField {
            id: videoUrlField
            Layout.fillWidth: true
            placeholderText: "file:///path/to/video.mp4"
        }

        Button {
            text: "Browse..."
            icon.name: "document-open"
            onClicked: fileDialog.open()
        }
    }

    ComboBox {
        id: fillModeCombo
        Kirigami.FormData.label: "Fill mode:"
        model: ["Crop (Preserve Aspect)", "Fit (Preserve Aspect)", "Stretch"]
    }

    ComboBox {
        id: syncCombo
        Kirigami.FormData.label: "Framerate sync:"
        model: root.syncDivisorModel
        textRole: "text"
        valueRole: "value"
        Component.onCompleted: root.syncComboSelection()
        onModelChanged: root.syncComboSelection()
        onActivated: root.cfg_SyncDivisor = currentValue
    }

    ComboBox {
        id: pauseModeCombo
        Kirigami.FormData.label: "Pause playback:"
        model: ["When a window is maximized or fullscreen", "Never"]
    }

    CheckBox {
        id: activeScreenCheck
        Kirigami.FormData.label: "Multi-screen:"
        text: "Only check windows on each screen independently"
    }

    FileDialog {
        id: fileDialog
        title: "Select video wallpaper"
        nameFilters: ["Video files (*.mp4 *.mkv *.webm *.mov)", "All files (*)"]
        onAccepted: {
            videoUrlField.text = selectedFile.toString();
        }
    }
}
