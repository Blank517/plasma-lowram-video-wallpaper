import QtQuick
import QtQuick.Window
import native

Window {
    id: win
    width: 1200
    height: 700
    visible: true
    title: "LowRamVideo Vulkan Zero-Copy Dual Test"
    color: "#111111"

    property bool paused: false
    property int divA: 1
    property int divB: 2

    Row {
        anchors.fill: parent
        spacing: 8

        LowRamVideoItem {
            width: 800
            height: 450
            anchors.verticalCenter: parent.verticalCenter
            source: "file:///path/to/your/video.mp4"
            fillMode: 0
            playing: !win.paused
            syncDivisor: win.divA
        }

        LowRamVideoItem {
            width: 380
            height: 675
            anchors.verticalCenter: parent.verticalCenter
            source: "file:///path/to/your/video.mp4"
            fillMode: 0
            playing: !win.paused
            syncDivisor: win.divB
        }
    }

    Timer {
        interval: 4000
        running: true
        repeat: false
        onTriggered: {
            console.log("[TEST] Switching divA to 2 (90fps) at 4.0s");
            win.divA = 2;
        }
    }
    Timer {
        interval: 7500
        running: true
        repeat: false
        onTriggered: {
            console.log("[TEST] Pausing playback at 7.5s (after 6s loop)");
            win.paused = true;
        }
    }
    Timer {
        interval: 8500
        running: true
        repeat: false
        onTriggered: {
            console.log("[TEST] Resuming playback at 8.5s");
            win.paused = false;
        }
    }
    Timer {
        interval: 9500
        running: true
        repeat: false
        onTriggered: {
            console.log("[TEST] Test complete, exiting cleanly");
            Qt.quit();
        }
    }
}
