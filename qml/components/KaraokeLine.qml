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

// a lyrics line filled as it is sung, a word or syllable at a time. while it is
// the sung line the words not reached yet stay dim; otherwise it reads plain.
Flow {
    id: root

    /// the model's wordGroups: a line wraps between these, never inside one
    property var groups: []
    property bool rightToLeft: false
    property bool singing: false
    /// ms into the song (LyricsClock)
    property real position: 0
    property color color: Appearance.colors.onSurface
    property int pixelSize: 22
    property real unsungOpacity: 0.36

    layoutDirection: rightToLeft ? Qt.RightToLeft : Qt.LeftToRight

    // a positioner lays out again at the next frame, but the view scrolls to
    // the sung line before then, and needs the line's real height
    Component.onCompleted: forceLayout()
    onWidthChanged: forceLayout()

    FontMetrics {
        id: metrics
        font.family: Appearance.fontFamily
        font.pixelSize: root.pixelSize
        font.weight: Font.Bold
    }

    Repeater {
        model: root.groups

        Item {
            id: word

            required property var modelData

            implicitWidth: parts.implicitWidth + (modelData.gap ? metrics.advanceWidth(" ") : 0)
            implicitHeight: parts.implicitHeight

            Row {
                id: parts
                x: root.rightToLeft ? word.width - width : 0
                layoutDirection: root.layoutDirection
                Component.onCompleted: forceLayout()

                Repeater {
                    model: word.modelData.parts

                    Item {
                        id: part

                        required property var modelData
                        /// how much of it has been sung, 0 to 1
                        readonly property real progress: !root.singing ? 0
                            : Math.max(0, Math.min(1, (root.position - modelData.start)
                                                      / Math.max(1, modelData.end - modelData.start)))

                        objectName: "karaokeWord"
                        implicitWidth: unsung.implicitWidth
                        implicitHeight: unsung.implicitHeight

                        StyledText {
                            id: unsung
                            text: part.modelData.text
                            font.pixelSize: root.pixelSize
                            font.weight: Font.Bold
                            color: root.color
                            opacity: root.singing ? root.unsungOpacity : 1
                        }

                        Item {
                            visible: part.progress > 0
                            x: root.rightToLeft ? unsung.width - width : 0
                            width: unsung.width * part.progress
                            height: unsung.height
                            clip: true

                            StyledText {
                                x: -parent.x
                                text: unsung.text
                                font: unsung.font
                                color: root.color
                            }
                        }
                    }
                }
            }
        }
    }
}
