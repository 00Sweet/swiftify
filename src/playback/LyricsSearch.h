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

#include <QNetworkRequest>
#include <QObject>

#include <functional>

class QNetworkAccessManager;

namespace swiftify {

struct LyricsQuery {
    QString title;
    /// comma separated, as Song::artists has them
    QString artists;
    QString album;
    /// 0 when unknown
    int durationMs = 0;
};

/// status is 0 when nothing came back at all
using LyricsReply = std::function<void(int status, const QByteArray &body)>;
/// one GET. `context` dying abandons it, and `reply` is then never called
using LyricsFetch = std::function<void(const QNetworkRequest &request, QObject *context, LyricsReply reply)>;

LyricsFetch networkLyricsFetch(QNetworkAccessManager *network);

namespace lyricsmatch {
/// how well a source's track matches the one playing: nothing for another
/// song or another version of it, otherwise higher is better
std::optional<int> score(const LyricsQuery &query, const QString &title, const QString &artists, int durationMs);
/// whether two sets of lyrics are plausibly of the same song
bool agree(const Lyrics &reference, const Lyrics &candidate);
}

/// asks the sources other than spotify for one song's lyrics. LyricsPlus,
/// lrc.red and LRCLIB first; the rest only if those found no word timing.
/// found() is each result better than the last, finished() comes once
class LyricsSearch : public QObject {
    Q_OBJECT
public:
    /// `reference` is what is already showing, spotify's say: only something
    /// better that agrees with it is reported
    LyricsSearch(LyricsQuery query, LyricsFetch fetch, std::optional<Lyrics> reference, QObject *parent = nullptr);

    void start();

signals:
    void found(const swiftify::Lyrics &lyrics);
    void finished();

private:
    using Json = std::function<void(int status, const QJsonObject &object)>;

    void get(const QUrl &url, LyricsReply reply, const QList<std::pair<QByteArray, QByteArray>> &headers = {});
    void getJson(const QUrl &url, Json reply, const QList<std::pair<QByteArray, QByteArray>> &headers = {});
    /// a source is done, with what it found if anything
    void done(std::optional<Lyrics> lyrics, const QString &provider = {}, const QString &page = {});
    void startRest();
    void finish();

    void lyricsPlus(int mirror = 0);
    void lrcRed();
    void lrcLib();
    void lrcLibSearch();
    void betterLyrics();
    void unison();
    void netEase();
    void kuGou();
    void musixmatch();
    void musixmatchLyrics(const QString &token);

    LyricsQuery m_query;
    LyricsFetch m_fetch;
    std::optional<Lyrics> m_reference;
    Lyrics::Quality m_best = Lyrics::None;
    int m_pending = 0;
    bool m_restStarted = false;
    bool m_finished = false;
};

} // namespace swiftify
