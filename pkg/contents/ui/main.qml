import QtQuick
import org.kde.plasma.plasmoid
import org.kde.taskmanager 0.1 as TaskManager
import "native"

WallpaperItem {
    id: main
    anchors.fill: parent

    property bool maximizedExists: false
    readonly property int pauseMode: main.configuration.PauseMode
    readonly property bool activeScreenOnly: main.configuration.ActiveScreenOnly
    readonly property bool shouldPlay: {
        if (pauseMode === 1) {
            return true;
        }
        return !maximizedExists;
    }

    Rectangle {
        anchors.fill: parent
        color: main.configuration.BackgroundColor || "#000000"
    }

    TaskManager.VirtualDesktopInfo {
        id: virtualDesktopInfo
    }

    TaskManager.ActivityInfo {
        id: activityInfo
    }

    TaskManager.TasksModel {
        id: tasksModel
        sortMode: TaskManager.TasksModel.SortVirtualDesktop
        groupMode: TaskManager.TasksModel.GroupDisabled
        virtualDesktop: virtualDesktopInfo.currentDesktop
        activity: activityInfo.currentActivity
        screenGeometry: main.parent ? main.parent.screenGeometry : Qt.rect(0, 0, 0, 0)
        filterByVirtualDesktop: true
        filterByScreen: main.activeScreenOnly
        filterByActivity: true
        filterMinimized: true

        onDataChanged: Qt.callLater(main.updateWindowState)
        onCountChanged: Qt.callLater(main.updateWindowState)
        Component.onCompleted: Qt.callLater(main.updateWindowState)
    }

    Connections {
        target: main.configuration
        function onValueChanged() {
            Qt.callLater(main.updateWindowState);
        }
    }

    function updateWindowState() {
        let found = false;
        const isWinRole = TaskManager.AbstractTasksModel.IsWindow;
        const isMinRole = TaskManager.AbstractTasksModel.IsMinimized;
        const isMaxRole = TaskManager.AbstractTasksModel.IsMaximized;
        const isFsRole = TaskManager.AbstractTasksModel.IsFullScreen;

        for (let i = 0; i < tasksModel.count; i++) {
            const idx = tasksModel.index(i, 0);
            if (!idx.valid)
                continue;
            if (tasksModel.data(idx, isWinRole) && !tasksModel.data(idx, isMinRole)) {
                if (tasksModel.data(idx, isMaxRole) || tasksModel.data(idx, isFsRole)) {
                    found = true;
                    break;
                }
            }
        }
        maximizedExists = found;
    }

    LowRamVideoItem {
        anchors.fill: parent
        source: main.configuration.VideoUrl
        fillMode: main.configuration.FillMode
        playing: main.shouldPlay
        syncDivisor: main.configuration.SyncDivisor || 1
    }
}
