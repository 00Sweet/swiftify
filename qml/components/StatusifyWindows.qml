// Statusify's miniplayer and desktop lyric overlay.
import QtQuick
import QtQuick.Window
import Swiftify

Item {
    id: root
    property string line: ""
    property string nextLine: ""
    readonly property string key: Player.hasSong ? Player.currentSong.uri : ""
    readonly property int offset: Settings.statusifyOffsetMs + (Settings.statusifyTrackOffsets[key] || 0)

    Timer {
        interval: 100
        repeat: true
        running: Settings.statusifyOverlay || Settings.statusifyMini
        onTriggered: {
            const pair = Player.lyricPair(root.offset)
            root.line = pair[0]
            root.nextLine = pair[1]
        }
    }

    Window {
        id: mini
        transientParent: null
        flags: Qt.FramelessWindowHint | Qt.WindowStaysOnTopHint | Qt.Tool
        color: "transparent"
        width: 440
        height: 68
        visible: Settings.statusifyMini && Player.hasSong
        Component.onCompleted: {
            x = Settings.statusifyMiniX > -100000 ? Settings.statusifyMiniX : (Screen.width - width) / 2
            y = Settings.statusifyMiniY > -100000 ? Settings.statusifyMiniY : 12
        }
        onXChanged: if (visible) saveMini.restart()
        onYChanged: if (visible) saveMini.restart()
        Timer {
            id: saveMini
            interval: 400
            onTriggered: { Settings.statusifyMiniX = mini.x; Settings.statusifyMiniY = mini.y }
        }

        Rectangle {
            anchors.fill: parent
            radius: height / 2
            color: "#ee101012"
            DragHandler { target: null; onActiveChanged: if (active) mini.startSystemMove() }
            Image {
                id: art
                x: 22
                anchors.verticalCenter: parent.verticalCenter
                width: 46
                height: 46
                source: Player.hasSong ? Player.currentSong.artworkUrl : ""
                fillMode: Image.PreserveAspectCrop
            }
            Column {
                anchors { left: art.right; right: button.left; margins: 12; verticalCenter: parent.verticalCenter }
                Text {
                    width: parent.width
                    elide: Text.ElideRight
                    color: "#bbbbbb"
                    font.pixelSize: 12
                    textFormat: Text.PlainText
                    text: Player.hasSong ? Player.currentSong.name + " · " + Player.currentSong.artists : ""
                }
                Text {
                    width: parent.width
                    wrapMode: Text.WordWrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                    color: "#3ddc6f"
                    font { pixelSize: 13; bold: true }
                    textFormat: Text.PlainText
                    text: root.line || "♪"
                }
            }
            Rectangle {
                id: button
                anchors { right: parent.right; rightMargin: 18; verticalCenter: parent.verticalCenter }
                width: 34
                height: 34
                radius: 17
                color: "#3ddc6f"
                Text { anchors.centerIn: parent; color: "black"; font.bold: true; text: Player.playing ? "❚❚" : "▶" }
                TapHandler {
                    gesturePolicy: TapHandler.ReleaseWithinBounds
                    onTapped: Player.togglePlayback()
                }
            }
        }
    }

    Window {
        id: overlay
        readonly property bool locked: Settings.statusifyOverlayLocked
        transientParent: null
        flags: Qt.FramelessWindowHint | Qt.WindowStaysOnTopHint | Qt.Tool
               | (locked ? Qt.WindowTransparentForInput : 0)
        color: "transparent"
        width: Math.min(1000, Screen.width)
        height: Settings.statusifyOverlaySize * 5
        visible: Settings.statusifyOverlay && Player.hasSong
        Component.onCompleted: {
            x = Settings.statusifyOverlayX > -100000 ? Settings.statusifyOverlayX : (Screen.width - width) / 2
            y = Settings.statusifyOverlayY > -100000 ? Settings.statusifyOverlayY : Screen.height - height - 80
        }
        onXChanged: if (visible && !locked) saveOverlay.restart()
        onYChanged: if (visible && !locked) saveOverlay.restart()
        Timer {
            id: saveOverlay
            interval: 400
            onTriggered: { Settings.statusifyOverlayX = overlay.x; Settings.statusifyOverlayY = overlay.y }
        }

        Rectangle {
            anchors.fill: parent
            radius: 14
            color: overlay.locked ? "transparent" : "#99000000"
            DragHandler { target: null; onActiveChanged: if (active) overlay.startSystemMove() }
            TapHandler { onDoubleTapped: Settings.statusifyOverlayLocked = true }
            Column {
                anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter }
                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    color: "#3ddc6f"
                    style: Text.Outline
                    styleColor: "black"
                    font { pixelSize: Settings.statusifyOverlaySize; bold: true }
                    textFormat: Text.PlainText
                    text: root.line || "♪"
                }
                Text {
                    width: parent.width
                    visible: Settings.statusifyOverlayNext
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    color: "#cccccc"
                    style: Text.Outline
                    styleColor: "black"
                    font { pixelSize: Settings.statusifyOverlaySize * 0.65; bold: true }
                    textFormat: Text.PlainText
                    text: root.nextLine
                }
            }
        }
    }
}
