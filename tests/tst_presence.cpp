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
#include "playback/PlaybackController.h"
#include "spotify/CredentialStore.h"
#include "spotify/SpotifySession.h"
#include "system/DiscordPresence.h"

#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QNetworkAccessManager>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

using namespace swiftify;
using swiftify::testing::FakeCore;

namespace {

/// the player, the presence and a pretend discord. every lyric is made up
struct Rig {
#ifdef Q_OS_WIN
    QTemporaryDir directory;
    QString pipe = QStringLiteral("swiftify-presence-test");
#else
    QTemporaryDir directory {QStringLiteral("/tmp/swiftify-pr-XXXXXX")};
    QString pipe = directory.filePath(QStringLiteral("discord-ipc-0"));
#endif
    QLocalServer server;
    Settings settings {directory.filePath(QStringLiteral("swiftify.conf"))};
    ErrorCenter errors {nullptr};
    MemoryCredentialStore credentials;
    QNetworkAccessManager network;
    FakeCore core;
    SpotifySession session {&core, &credentials, &network, &errors};
    PlaybackController player {&core, &session, &settings, &errors};
    std::unique_ptr<DiscordPresence> presence;
    std::unique_ptr<QLocalSocket> peer;
    QByteArray buffer;
    QList<QJsonObject> activities;

    bool connect()
    {
        if (!server.listen(pipe)) return false;
        presence = std::make_unique<DiscordPresence>(&player, &settings, nullptr,
                                                     [this] { return QStringList {server.fullServerName()}; });
        settings.setDiscordApplicationId(QStringLiteral("123456789012345678"));
        settings.setDiscordEnabled(true);
        if (!QTest::qWaitFor([this] { return server.hasPendingConnections(); })) return false;
        peer.reset(server.nextPendingConnection());
        QObject::connect(peer.get(), &QLocalSocket::readyRead, peer.get(), [this] { read(); });
        peer->write(discord::frame(1, QByteArrayLiteral("{\"evt\":\"READY\"}")));
        return QTest::qWaitFor([this] { return presence->connected(); });
    }

    void read()
    {
        buffer += peer->readAll();
        quint32 opcode;
        QByteArray payload;
        while (discord::takeFrame(buffer, opcode, payload) == discord::FrameResult::Complete) {
            const auto message = QJsonDocument::fromJson(payload).object();
            if (message.value("cmd").toString() == "SET_ACTIVITY") {
                activities.append(message.value("args").toObject().value("activity").toObject());
            }
        }
    }

    /// plays a local file with these words beside it
    void play(const QString &name, const QByteArray &lrc)
    {
        QFile file(directory.filePath(name + ".lrc"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(lrc);
        file.close();
        Song song;
        song.name = name;
        song.artists = QStringLiteral("The Testers");
        song.albumName = QStringLiteral("Fixtures");
        song.durationMs = 200'000;
        song.uri = QUrl::fromLocalFile(directory.filePath(name + ".flac")).toString();
        // a web cover, so none is looked for online
        song.artworkUrl = QUrl(QStringLiteral("https://example.invalid/cover.png"));
        core.position = 0;
        core.duration = song.durationMs;
        player.play(song, {song});
        QTRY_VERIFY(!core.pending.isEmpty());
        core.take(QStringLiteral("playFile"))->succeed();
        QTRY_VERIFY(player.isPlaying());
    }

    QJsonObject last() const { return activities.isEmpty() ? QJsonObject() : activities.last(); }
    QString state() const { return last().value("state").toString(); }
    QString secondRow() const { return last().value("assets").toObject().value("large_text").toString(); }
};

} // namespace

class PresenceTest : public QObject {
    Q_OBJECT

private slots:
    void anInstrumentalOpeningIsSentAsDiscordAccepts()
    {
        Rig rig;
        QVERIFY(rig.connect());
        rig.play("Intro", "[00:30.00]paper lantern\n");
        QTRY_COMPARE(rig.state(), QStringLiteral("♪") + QChar(0x2800));
    }

    void aLongLyricRunsOntoASecondRow()
    {
        Rig rig;
        QVERIFY(rig.connect());
        rig.play("Long", "[00:00.00]paper lanterns drift across the quiet harbour water tonight\n");
        QTRY_VERIFY(!rig.secondRow().isEmpty());
        QCOMPARE(rig.state(), QStringLiteral("paper lanterns drift across the quiet"));
        QCOMPARE(rig.secondRow(), QStringLiteral("harbour water tonight"));
    }

    void twoShortLinesTakeARowEach()
    {
        Rig rig;
        QVERIFY(rig.connect());
        rig.play("Pair", "[00:00.00]paper lanterns drift over\n[00:02.00]the quiet harbour water\n");
        QTRY_VERIFY(!rig.secondRow().isEmpty());
        QCOMPARE(rig.state(), QStringLiteral("paper lanterns drift over"));
        QCOMPARE(rig.secondRow(), QStringLiteral("the quiet harbour water"));
    }

    void aPausedSongStaysWithoutABar()
    {
        Rig rig;
        QVERIFY(rig.connect());
        rig.play("Still", "[00:30.00]paper lantern\n");
        QTRY_VERIFY(!rig.activities.isEmpty());
        rig.presence->setInactivityTimeout(100);
        rig.core.position = 65'000;
        QTest::qWait(400);
        rig.player.pause();
        QTRY_COMPARE(rig.state(), QStringLiteral("Paused · 1:05 / 3:20"));
        QVERIFY(!rig.last().contains("timestamps"));
        const qsizetype sent = rig.activities.size();
        QTest::qWait(1500);
        QCOMPARE(rig.activities.size(), sent);
        QVERIFY(rig.presence->connected());
        QVERIFY(!rig.last().isEmpty()); // never cleared
        rig.player.resume();
        QTRY_VERIFY(rig.last().contains("timestamps"));
    }

    void atFourSecondsLyricsUseAllFiveSends()
    {
        Rig rig;
        QVERIFY(rig.settings.setProperty("statusifyGapSeconds", 4));
        QVERIFY(rig.connect());
        QByteArray lrc;
        for (int second = 0; second < 40; second += 2) {
            lrc += QString::asprintf("[00:%02d.00]verse %d paper lanterns drift across the quiet harbour water tonight\n", second, second).toUtf8();
        }
        QElapsedTimer played;
        QList<qint64> at;
        qsizetype seen = 0;
        QTimer clock;
        rig.play("Fast", lrc);
        played.start();
        QObject::connect(&clock, &QTimer::timeout, [&] {
            rig.core.position = quint32(played.elapsed());
            for (; seen < rig.activities.size(); ++seen) at.append(played.elapsed());
        });
        clock.start(20);
        QTest::qWait(21'500);
        qInfo() << "sent at (ms)" << at;
        QCOMPARE(at.size(), 6); // 0, 4, 8, 12, 16 and 20 s
        for (qsizetype index = 1; index < at.size(); ++index) {
            const qint64 apart = at.at(index) - at.at(index - 1);
            QVERIFY2(apart >= 3900 && apart <= 4500, qPrintable(QString::number(apart)));
        }
    }

    /// above 4 s, lyrics leave one send for a song change
    void atFiveSecondsANewSongNeverWaits()
    {
        Rig rig;
        QVERIFY(rig.settings.setProperty("statusifyGapSeconds", 5));
        QVERIFY(rig.connect());
        QByteArray lrc;
        for (int second = 0; second < 40; second += 2) {
            // too long to share an update
            lrc += QString::asprintf("[00:%02d.00]verse %d paper lanterns drift across the quiet harbour water tonight\n", second, second).toUtf8();
        }
        rig.play("Busy", lrc);
        QElapsedTimer played;
        played.start();
        QTimer clock;
        QObject::connect(&clock, &QTimer::timeout, [&] { rig.core.position = quint32(played.elapsed()); });
        clock.start(100);
        QTest::qWait(17'000);
        clock.stop();
        QVERIFY2(rig.activities.size() <= 4, qPrintable(QString::number(rig.activities.size())));
        QElapsedTimer change;
        change.start();
        rig.play("Next", "[00:30.00]paper lantern\n");
        QTRY_COMPARE_WITH_TIMEOUT(rig.last().value("details").toString(), QStringLiteral("Next · Fixtures"), 2000);
        QVERIFY2(change.elapsed() < 1500, qPrintable(QString::number(change.elapsed())));
    }
};

QTEST_GUILESS_MAIN(PresenceTest)
#include "tst_presence.moc"
