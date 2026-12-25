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

#include "FakeCore.h"

#include "app/ErrorCenter.h"
#include "app/Settings.h"
#include "playback/LyricsFormats.h"
#include "playback/LyricsSearch.h"
#include "playback/PlaybackController.h"
#include "spotify/CredentialStore.h"
#include "spotify/SpotifySession.h"
#include "system/DiscordPresence.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QNetworkAccessManager>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

using namespace swiftify;
using swiftify::testing::FakeCore;

namespace {

// every lyric here is made up for the tests

QByteArray json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

const QByteArray kTtml = R"(<tt xmlns="http://www.w3.org/ns/ttml" xmlns:ttm="http://www.w3.org/ns/ttml#metadata">)"
    R"(<body><div><p begin="1.0" end="3.0"><span begin="1.0" end="1.4">pa</span><span begin="1.4" end="1.8">per</span> )"
    R"(<span begin="1.8" end="3.0">lantern</span><span ttm:role="x-translation">ignored</span>)"
    R"( <span ttm:role="x-bg"><span begin="2.0" end="2.5">(glow)</span></span></p>)"
    R"(<p begin="0:20.000" end="0:22.000"><span begin="0:20.000" end="0:21.000">quiet</span> )"
    R"(<span begin="0:21.000" end="0:22.000">harbour</span></p></div></body></tt>)";

QByteArray lyricsPlusBody(const QString &first, const QString &second)
{
    const auto syllable = [](const QString &text, int time) {
        return QJsonObject {{"text", text}, {"time", time}, {"duration", 400}};
    };
    return json({{"type", "Word"}, {"lyrics", QJsonArray {QJsonObject {
        {"time", 1000}, {"duration", 900}, {"text", first + u' ' + second},
        {"syllabus", QJsonArray {syllable(first + u' ', 1000), syllable(second, 1500)}}}}}});
}

QByteArray encodedKrc(const QByteArray &text)
{
    static constexpr unsigned char key[] = {0x40, 0x47, 0x61, 0x77, 0x5e, 0x32, 0x74, 0x47,
                                            0x51, 0x36, 0x31, 0x2d, 0xce, 0xd2, 0x6e, 0x69};
    QByteArray data = qCompress(text).mid(4); // qCompress heads the stream with its length
    for (qsizetype index = 0; index < data.size(); ++index) {
        data[index] = char(data.at(index) ^ key[index % sizeof(key)]);
    }
    return ("krc1" + data).toBase64();
}

/// answers each request by the first part of its address that matches
struct FakeWeb {
    QList<std::pair<QString, QByteArray>> routes;
    QStringList asked;

    LyricsFetch fetch()
    {
        return [this](const QNetworkRequest &request, QObject *context, LyricsReply reply) {
            const QString url = request.url().toString();
            asked.append(url);
            QByteArray body;
            int status = 404;
            for (const auto &[part, answer] : std::as_const(routes)) {
                if (url.contains(part)) {
                    body = answer;
                    status = 200;
                    break;
                }
            }
            QTimer::singleShot(0, context, [reply, status, body] { reply(status, body); });
        };
    }

    bool askedFor(const QString &part) const
    {
        return std::any_of(asked.cbegin(), asked.cend(), [&](const QString &url) { return url.contains(part); });
    }
};

const LyricsQuery kQuery {QStringLiteral("Paper Lantern"), QStringLiteral("The Testers, Guest"),
                          QStringLiteral("Fixtures"), 180'000};

/// runs a search to its end and gives the last thing it found
std::optional<Lyrics> search(FakeWeb &web, std::optional<Lyrics> reference = std::nullopt)
{
    std::optional<Lyrics> best;
    LyricsSearch search(kQuery, web.fetch(), std::move(reference));
    QObject::connect(&search, &LyricsSearch::found, [&](const Lyrics &lyrics) { best = lyrics; });
    QSignalSpy finished(&search, &LyricsSearch::finished);
    search.start();
    if (finished.isEmpty()) {
        finished.wait(5000);
    }
    return finished.isEmpty() ? std::nullopt : best;
}

QStringList text(const Lyrics &lyrics)
{
    QStringList lines;
    for (const LyricLine &line : lyrics.lines) {
        lines.append(line.words);
    }
    return lines;
}

} // namespace

class LyricsTest : public QObject {
    Q_OBJECT

private:
    struct Rig {
        QTemporaryDir directory;
        Settings settings {directory.filePath(QStringLiteral("swiftify.conf"))};
        ErrorCenter errors {nullptr};
        MemoryCredentialStore credentials;
        QNetworkAccessManager network;
        FakeCore core;
        SpotifySession session {&core, &credentials, &network, &errors};
        FakeWeb web;
        PlaybackController player {&core, &session, &settings, &errors};

        Song song() const
        {
            Song song;
            song.name = kQuery.title;
            song.artists = kQuery.artists;
            song.durationMs = kQuery.durationMs;
            song.uri = QUrl::fromLocalFile(directory.filePath(QStringLiteral("song.flac"))).toString();
            return song;
        }

        void play()
        {
            player.setLyricsFetch(web.fetch(), 0);
            player.play(song(), {song()});
        }
    };

private slots:
    void ttmlKeepsSyllablesAndSkipsTranslations()
    {
        const auto lyrics = lyricsformats::ttml(kTtml);
        QVERIFY(lyrics);
        QCOMPARE(lyrics->quality(), Lyrics::WordSynced);
        // the long gap between the two lines is marked with an empty one
        QCOMPARE(text(*lyrics), (QStringList {"paper lantern (glow)", "", "quiet harbour"}));
        QCOMPARE(lyrics->lines.first().syllables.size(), 4);
        QCOMPARE(lyrics->lines.at(2).startTimeMs, 20'000u);
        QVERIFY(!lyricsformats::ttml("<tt><body><p begin="));
    }

    void wordGroupsNeverSplitAWord()
    {
        LyricsModel model;
        model.setLines(lyricsformats::ttml(kTtml)->lines);
        const QVariantList groups = model.data(model.index(0), LyricsModel::WordGroupsRole).toList();
        QCOMPARE(groups.size(), 3); // "pa|per", "lantern", "(glow)"
        QCOMPARE(groups.first().toMap().value("parts").toList().size(), 2);
        QVERIFY(groups.first().toMap().value("gap").toBool());
        QVERIFY(!groups.last().toMap().value("gap").toBool());
    }

    void lrcWithWordTimes()
    {
        const auto lyrics = Lyrics::fromLrc("[00:01.00]<00:01.00>paper <00:01.50>lantern <00:02.00>\n"
                                            "[00:03.00]<00:03.00>quiet <00:03.40>harbour\n");
        QVERIFY(lyrics);
        QCOMPARE(text(*lyrics), (QStringList {"paper lantern", "quiet harbour"}));
        QCOMPARE(lyrics->quality(), Lyrics::WordSynced);
        QCOMPARE(lyrics->lines.first().syllables.last().endTimeMs, 2000u);
        const auto plain = Lyrics::fromLrc("[00:01.00]paper lantern\n");
        QCOMPARE(plain->quality(), Lyrics::LineSynced);
        QVERIFY(plain->lines.first().syllables.isEmpty());
    }

    void yrcKrcRichsyncAndLyricsPlus()
    {
        const auto netease = lyricsformats::yrc("{\"t\":0}\n[1000,900](1000,400,0)paper (1400,500,0)lantern\n");
        QCOMPARE(text(*netease), QStringList {"paper lantern"});
        QCOMPARE(netease->lines.first().syllables.last().startTimeMs, 1400u);

        const auto kugou = lyricsformats::krc(encodedKrc("[ar:x]\n[1000,900]<0,400,0>paper <400,500,0>lantern\n"));
        QVERIFY(kugou);
        QCOMPARE(kugou->lines.first().syllables.last().startTimeMs, 1400u);
        QVERIFY(!lyricsformats::krc("bm90IGtyYw=="));

        const auto richsync = lyricsformats::richsync(
            R"([{"ts":1,"te":2,"x":"paper lantern","l":[{"c":"paper","o":0},{"c":" ","o":0.4},{"c":"lantern","o":0.5}]}])");
        QCOMPARE(text(*richsync), QStringList {"paper lantern"});
        QCOMPARE(richsync->lines.first().syllables.last().startTimeMs, 1500u);

        const auto plus = lyricsformats::lyricsPlus(lyricsPlusBody("paper", "lantern"));
        QCOMPARE(plus->quality(), Lyrics::WordSynced);
    }

    void matchingRefusesOtherSongsAndVersions()
    {
        using lyricsmatch::score;
        QVERIFY(score(kQuery, "Paper Lantern - Remastered 2011", "the testers", 181'000));
        QVERIFY(score(kQuery, "Paper Lantern (feat. Guest)", "The Testers", 0));
        QVERIFY(!score(kQuery, "Paper Lantern (Remix)", "The Testers", 180'000));
        QVERIFY(!score(kQuery, "Paper Lantern", "The Testers", 200'000));
        QVERIFY(!score(kQuery, "Paper Lantern", "Somebody Else", 180'000));
        QVERIFY(!score(kQuery, "Paper", "The Testers", 180'000));
    }

    void wordTimingFromTheFirstSourcesSparesTheRest()
    {
        FakeWeb web;
        web.routes = {{"/v2/lyrics/get", lyricsPlusBody("paper", "lantern")}};
        const auto lyrics = search(web);
        QVERIFY(lyrics);
        QCOMPARE(lyrics->provider, QStringLiteral("LyricsPlus"));
        QVERIFY(!web.askedFor("163.com"));
        QVERIFY(!web.askedFor("musixmatch"));
    }

    void eachSourceAlone_data()
    {
        QTest::addColumn<QString>("provider");
        QTest::addColumn<QStringList>("parts");
        QTest::addColumn<QList<QByteArray>>("bodies");

        const QJsonObject track {{"trackName", "Paper Lantern"}, {"artistName", "The Testers"}, {"duration", 180},
                                 {"syncedLyrics", "[00:01.00]paper lantern"}};
        QTest::newRow("lrclib") << "LRCLIB" << QStringList {"lrclib.net/api/search"}
            << QList<QByteArray> {QJsonDocument(QJsonArray {track}).toJson()};
        QTest::newRow("lrc.red") << "lrc.red" << QStringList {"lrc.red/search.json", "lrc.red/s/AAAAA0000001.ttml"}
            << QList<QByteArray> {json({{"hits", QJsonArray {QJsonObject {{"isrc", "AAAAA0000001"},
                   {"title", "Paper Lantern"}, {"artist", "The Testers"}, {"duration", 180}}}}}), kTtml};
        QTest::newRow("better lyrics") << "Better Lyrics" << QStringList {"boidu.dev/getLyrics"}
            << QList<QByteArray> {json({{"ttml", QString::fromUtf8(kTtml)}})};
        QTest::newRow("unison") << "Unison" << QStringList {"unison.betterlyrics.org/lyrics"}
            << QList<QByteArray> {json({{"data", QJsonObject {{"format", "lrc"}, {"lyrics", "[00:01.00]paper"}}}})};
        const QJsonObject netease {{"id", 7}, {"name", "Paper Lantern"}, {"duration", 180'000},
                                   {"artists", QJsonArray {QJsonObject {{"name", "The Testers"}}}}};
        QTest::newRow("netease") << "NetEase" << QStringList {"163.com/api/search", "163.com/api/song/lyric"}
            << QList<QByteArray> {json({{"result", QJsonObject {{"songs", QJsonArray {netease}}}}}),
                                  json({{"yrc", QJsonObject {{"lyric",
                                      "[1000,900](1000,400,0)paper (1400,500,0)lantern"}}}})};
        QTest::newRow("kugou") << "KuGou"
            << QStringList {"mobileservice.kugou.com", "lyrics.kugou.com/search", "lyrics.kugou.com/download"}
            << QList<QByteArray> {
                   json({{"data", QJsonObject {{"info", QJsonArray {QJsonObject {{"songname", "Paper Lantern"},
                       {"singername", "The Testers"}, {"duration", 180}, {"hash", "abc"}}}}}}}),
                   json({{"candidates", QJsonArray {QJsonObject {{"id", "1"}, {"accesskey", "k"}}}}}),
                   json({{"content", QString::fromLatin1(encodedKrc(
                       "[0,500]<0,500,0>The Testers - Paper Lantern\n[1000,900]<0,400,0>paper <400,500,0>lantern\n"))}})};
        const auto message = [](const QJsonObject &body) {
            return QJsonObject {{"message", QJsonObject {{"header", QJsonObject {{"status_code", 200}}}, {"body", body}}}};
        };
        const QJsonObject matched {{"track_name", "Paper Lantern"}, {"artist_name", "The Testers"},
                                   {"track_length", 180}, {"has_richsync", 1}, {"track_id", 5}};
        QTest::newRow("musixmatch") << "Musixmatch"
            << QStringList {"token.get", "macro.subtitles.get", "track.richsync.get"}
            << QList<QByteArray> {
                   json(message({{"user_token", "t"}})),
                   json(message({{"macro_calls", QJsonObject {{"matcher.track.get", message({{"track", matched}})}}}})),
                   json(message({{"richsync", QJsonObject {{"richsync_body",
                       R"([{"ts":1,"te":2,"x":"paper lantern","l":[{"c":"paper","o":0},{"c":" ","o":0},{"c":"lantern","o":0.5}]}])"}}}}))};
    }

    void eachSourceAlone()
    {
        QFETCH(QString, provider);
        QFETCH(QStringList, parts);
        QFETCH(QList<QByteArray>, bodies);
        FakeWeb web;
        for (qsizetype index = 0; index < parts.size(); ++index) {
            web.routes.append({parts.at(index), bodies.at(index)});
        }
        const auto lyrics = search(web);
        QVERIFY(lyrics);
        QCOMPARE(lyrics->provider, provider);
        QVERIFY(lyrics->synchronized);
        QVERIFY(!text(*lyrics).join(u' ').contains("Testers")); // credit lines are dropped
    }

    void onlyWordTimingReplacesLineTimedLyrics()
    {
        const auto spotify = Lyrics::fromLrc("[00:01.00]paper lantern over the quiet harbour tonight we go\n");
        FakeWeb web;
        web.routes = {{"lrclib.net/api/get", json({{"syncedLyrics", "[00:01.00]paper lantern"}})}};
        QVERIFY(!search(web, spotify));
        web.routes = {{"/v2/lyrics/get", lyricsPlusBody("paper", "lantern")}};
        QVERIFY(search(web, spotify));
    }

    void anotherSongsWordsAreRefused()
    {
        const auto spotify = Lyrics::fromLrc("[00:01.00]paper lantern over the quiet harbour tonight we go\n");
        FakeWeb web;
        web.routes = {{"/v2/lyrics/get", lyricsPlusBody("completely", "unrelated")}};
        QVERIFY(!search(web, spotify));
    }

    void thePlayerFallsBackWhenItHasNone()
    {
        Rig rig;
        rig.web.routes = {{"/v2/lyrics/get", lyricsPlusBody("paper", "lantern")}};
        rig.play();
        QTRY_VERIFY(rig.player.hasLyrics());
        QVERIFY(!rig.player.isLoadingLyrics());
        QVERIFY(rig.player.lyricsWordSynchronized());
        QCOMPARE(rig.player.lyricsProvider(), QStringLiteral("LyricsPlus"));
        QVERIFY(!rig.player.lyricsProviderUrl().isEmpty());
        QCOMPARE(rig.player.lyrics()->rowCount(), 1);
    }

    void nothingAnywhereShowsThePhrase()
    {
        Rig rig;
        rig.play();
        QTRY_COMPARE_WITH_TIMEOUT(rig.player.lyricsMessage(), QStringLiteral("i mean i guess bro"), 10'000);
        QVERIFY(!rig.player.isLoadingLyrics());
        QVERIFY(rig.web.askedFor("musixmatch") || rig.web.askedFor("163.com"));
    }

    void switchedOffNothingIsAsked()
    {
        Rig rig;
        rig.settings.setLyricsOnlineSources(false);
        rig.play();
        QTest::qWait(100);
        QVERIFY(rig.web.asked.isEmpty());
        QVERIFY(!rig.player.isLoadingLyrics());
    }

    /// statusify reads the player's lyrics, so a fallback source reaches discord
    void discordShowsAFallbackLine()
    {
#ifdef Q_OS_WIN
        const QString name = QStringLiteral("swiftify-lyrics-test");
        QTemporaryDir sockets;
#else
        QTemporaryDir sockets(QStringLiteral("/tmp/swiftify-ly-XXXXXX"));
        const QString name = sockets.filePath(QStringLiteral("discord-ipc-0"));
#endif
        QLocalServer server;
        QVERIFY(server.listen(name));
        Rig rig;
        rig.web.routes = {{"/v2/lyrics/get", lyricsPlusBody("paper", "lantern")}};
        DiscordPresence presence(&rig.player, &rig.settings, nullptr, [&] { return QStringList {server.fullServerName()}; });
        rig.settings.setDiscordApplicationId(QStringLiteral("123456789012345678"));
        rig.settings.setDiscordEnabled(true);
        QTRY_VERIFY(server.hasPendingConnections());
        std::unique_ptr<QLocalSocket> peer(server.nextPendingConnection());
        QByteArray received;
        QTRY_VERIFY((received += peer->readAll()).size() > 8);
        peer->write(discord::frame(1, QByteArrayLiteral("{\"evt\":\"READY\"}")));
        QTRY_VERIFY(presence.connected());

        rig.play();
        rig.core.position = 1200;
        QTRY_VERIFY(rig.player.hasLyrics());
        rig.core.take(QStringLiteral("playFile"))->succeed();
        rig.core.duration = 180'000;
        QTRY_VERIFY_WITH_TIMEOUT((received += peer->readAll()).contains("\"state\":\"paper lantern\""), 8000);
        // the whole line, never a word at a time, however often the words change
        const qsizetype sent = received.count("SET_ACTIVITY");
        for (quint32 position = 1200; position < 2000; position += 100) {
            rig.core.position = position;
            QTest::qWait(100);
        }
        received += peer->readAll();
        QCOMPARE(received.count("SET_ACTIVITY"), sent);
    }
};

QTEST_GUILESS_MAIN(LyricsTest)
#include "tst_lyrics.moc"
