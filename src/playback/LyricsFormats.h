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

#pragma once

#include "playback/Lyrics.h"

#include <QByteArray>

/// the shapes lyrics arrive in from the sources LyricsSearch asks. each gives
/// nothing for what it can't read
namespace swiftify::lyricsformats {

/// apple music style ttml: a <p> a line, a timed <span> a syllable
std::optional<Lyrics> ttml(const QByteArray &document);
/// LyricsPlus /v2/lyrics/get
std::optional<Lyrics> lyricsPlus(const QByteArray &json);
/// netease: "[start,length](start,length,0)word", in ms from the song's start
std::optional<Lyrics> yrc(const QString &text);
/// kugou, as downloaded: base64 of "krc1" and the xored, deflated text
std::optional<Lyrics> krc(const QByteArray &base64);
/// kugou, once decoded: "[start,length]<offset,length,0>word", offsets from the line
std::optional<Lyrics> krcText(const QString &text);
/// musixmatch's richsync_body
std::optional<Lyrics> richsync(const QByteArray &json);

} // namespace swiftify::lyricsformats
