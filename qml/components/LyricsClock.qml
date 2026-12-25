/*
 * Swiftify, a spotify player for desktop
 * Copyright (C) 2026  shred0s
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

import QtQuick
import Swiftify

// the position karaoke is filled by: read every frame while the song plays.
// performance mode reads it ten times a second instead.
Item {
    id: root

    property bool running: false
    property real position: 0

    function read() {
        root.position = Player.lyricsPositionMs()
    }

    onRunningChanged: read()
    Component.onCompleted: read()

    FrameAnimation {
        running: root.running && Player.playing && !Appearance.performanceMode
        onTriggered: root.read()
    }
    Timer {
        running: root.running && Player.playing && Appearance.performanceMode
        interval: 100
        repeat: true
        onTriggered: root.read()
    }
    // paused, it only moves on a seek
    Connections {
        target: Player
        function onLivePositionChanged() { if (!Player.playing) root.read() }
        function onActiveLyricIndexChanged() { root.read() }
    }
}
