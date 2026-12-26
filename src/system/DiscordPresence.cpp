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

#include <QtGlobal>
#include <QJsonArray>
#include <QNetworkReply>
#include <QUrlQuery>
#ifdef Q_OS_WIN
#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QPointer>
#include <qt_windows.h>
#endif
#include "system/DiscordPresence.h"
#include "app/Settings.h"
#include "playback/PlaybackController.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJSEngine>
#include <QLoggingCategory>
#include <QSignalBlocker>
#include <QUuid>
#include <QtEndian>
#include <algorithm>
#include <utility>
#ifdef Q_OS_LINUX
#include <unistd.h>
#endif

namespace swiftify {
Q_LOGGING_CATEGORY(lcDiscord, "swiftify.discord", QtInfoMsg)
namespace {
DiscordPresence *s_instance = nullptr;

QStringList endpoints()
{
    QStringList result;
#ifdef Q_OS_WIN
    for (int i = 0; i < 10; ++i) result << QStringLiteral("discord-ipc-%1").arg(i);
#else
    QStringList directories {qEnvironmentVariable("XDG_RUNTIME_DIR"), qEnvironmentVariable("TMPDIR"),
                             qEnvironmentVariable("TMP"), qEnvironmentVariable("TEMP"),
                             QDir::tempPath(), QStringLiteral("/tmp")};
#ifdef Q_OS_LINUX
    // Launchers need not inherit Discord's runtime/TMP environment.
    directories << QStringLiteral("/run/user/%1").arg(getuid());
#endif
    result = discord::socketCandidates(directories);
#endif
    return result;
}

QJsonObject command(const QJsonValue &activity)
{
    return {{QStringLiteral("cmd"), QStringLiteral("SET_ACTIVITY")},
            {QStringLiteral("args"), QJsonObject {{QStringLiteral("pid"), QCoreApplication::applicationPid()},
                                                {QStringLiteral("activity"), activity}}},
            {QStringLiteral("nonce"), QUuid::createUuid().toString(QUuid::WithoutBraces)}};
}

QString fitText(const QString &value)
{
    QString result = value.trimmed().left(128);
    if (!result.isEmpty() && result.at(result.size() - 1).isHighSurrogate()) result.chop(1);
    result = result.trimmed();
    // Discord refuses a whole activity over one field under 2 characters, and
    // trims spaces, a no-break one included, before counting. A braille blank
    // looks empty and isn't a space.
    if (result.size() == 1) result += QChar(0x2800);
    return result;
}

// Discord's newer desktop client and its phone apps cut each row off rather
// than wrap it, at about this many latin letters.
constexpr int kRowWidth = 40;
// Discord takes 5 activities in 20 s. Lyrics every 4 s use all of them; at 5 s
// or more one stays free, so a new song, a pause or a seek needn't wait.
constexpr int kSends = 5;
constexpr qint64 kSendWindowMs = 20000;
constexpr int kMinimumLyricGapSeconds = 4;

int glyphWidth(QChar c)
{
    const char16_t u = c.unicode();
    if (c.isLowSurrogate()) return 0;
    const bool wide = c.isHighSurrogate() || (u >= 0x1100 && u <= 0x115F) || (u >= 0x2E80 && u <= 0xA4CF)
        || (u >= 0xAC00 && u <= 0xD7A3) || (u >= 0xF900 && u <= 0xFAFF) || (u >= 0xFF00 && u <= 0xFF60);
    return wide ? 2 : 1;
}

int textWidth(const QString &text)
{
    int width = 0;
    for (const QChar c : text) width += glyphWidth(c);
    return width;
}

// The lyric over two rows: between two lines where that fits, else between words.
std::pair<QString, QString> lyricRows(const QString &text)
{
    if (textWidth(text) <= kRowWidth) return {text, QString()};
    qsizetype end = 0;
    for (int width = 0; end < text.size() && width + glyphWidth(text.at(end)) <= kRowWidth; ++end)
        width += glyphWidth(text.at(end));
    const qsizetype slash = text.lastIndexOf(QStringLiteral(" / "), end);
    if (slash > 0 && textWidth(text.mid(slash + 3)) <= kRowWidth) return {text.left(slash), text.mid(slash + 3)};
    const qsizetype space = text.lastIndexOf(u' ', end);
    if (space > 0) return {text.left(space), text.mid(space + 1).trimmed()};
    if (end > 0 && text.at(end - 1).isHighSurrogate()) --end;
    return {text.left(end), text.mid(end)};
}

QString clockText(qint64 ms)
{
    return QStringLiteral("%1:%2").arg(ms / 60000).arg(ms / 1000 % 60, 2, 10, QLatin1Char('0'));
}
}

QByteArray discord::frame(quint32 opcode, const QByteArray &payload)
{
    QByteArray result(8, '\0');
    qToLittleEndian(opcode, result.data());
    qToLittleEndian(quint32(payload.size()), result.data() + 4);
    result += payload;
    return result;
}

QStringList discord::socketCandidates(const QStringList &roots)
{
    // Apply sandbox layouts to every root, not only XDG_RUNTIME_DIR: Discord
    // and wrappers may choose different runtime/TMP variables than Swiftify.
    static const QStringList suffixes {QString(),
        QStringLiteral("app/com.discordapp.Discord"),
        QStringLiteral("app/com.discordapp.DiscordCanary"),
        QStringLiteral("app/com.discordapp.DiscordPTB"),
        QStringLiteral("app/dev.vencord.Vesktop"),
        QStringLiteral(".flatpak/com.discordapp.Discord/xdg-run"),
        QStringLiteral(".flatpak/com.discordapp.DiscordCanary/xdg-run"),
        QStringLiteral(".flatpak/dev.vencord.Vesktop/xdg-run"),
        QStringLiteral("snap.discord"), QStringLiteral("snap.discord-canary")};
    QStringList directories;
    for (const QString &root : roots) {
        if (root.isEmpty() || !QDir::isAbsolutePath(root)) continue;
        for (const QString &suffix : suffixes) directories << QDir::cleanPath(QDir(root).filePath(suffix));
    }
    directories.removeDuplicates();
    QStringList result;
    for (int slot = 0; slot < 10; ++slot) {
        for (const auto &directory : directories) {
            const QString path = QDir(directory).filePath(QStringLiteral("discord-ipc-%1").arg(slot));
            if (QFileInfo::exists(path)) result << path;
        }
    }
    return result;
}

discord::FrameResult discord::takeFrame(QByteArray &buffer, quint32 &opcode, QByteArray &payload)
{
    if (buffer.size() < 8) return FrameResult::Incomplete;
    const quint32 size = qFromLittleEndian<quint32>(buffer.constData() + 4);
    if (size > maxFrameSize) return FrameResult::Invalid;
    if (buffer.size() < qsizetype(size) + 8) return FrameResult::Incomplete;
    opcode = qFromLittleEndian<quint32>(buffer.constData());
    payload = buffer.mid(8, size);
    buffer.remove(0, size + 8);
    return FrameResult::Complete;
}

#ifdef Q_OS_WIN
namespace {
// Ctrl+Alt+O shows or hides the lyric overlay from any app.
class OverlayHotkey : public QAbstractNativeEventFilter {
public:
    explicit OverlayHotkey(QObject *settings) : m_settings(settings)
    {
        RegisterHotKey(nullptr, 0x5F0, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'O');
    }
    bool nativeEventFilter(const QByteArray &, void *message, qintptr *) override
    {
        const MSG *msg = static_cast<MSG *>(message);
        if (msg->message != WM_HOTKEY || msg->wParam != 0x5F0 || !m_settings) return false;
        m_settings->setProperty("statusifyOverlay", !m_settings->property("statusifyOverlay").toBool());
        return true;
    }
private:
    QPointer<QObject> m_settings;
};
}
#endif

DiscordPresence::DiscordPresence(PlaybackController *player, Settings *settings, QObject *parent,
                                 std::function<QStringList()> socketLocator,
                                 int inactivityTimeoutMs)
    : QObject(parent), m_player(player), m_settings(settings),
      m_socketLocator(socketLocator ? std::move(socketLocator) : endpoints)
{
    s_instance = this;
    m_retry.setInterval(15000);
    m_deadline.setSingleShot(true);
    m_deadline.setInterval(5000);
    m_update.setSingleShot(true);
    m_update.setInterval(250);
    m_inactivity.setSingleShot(true);
    m_inactivity.setInterval(inactivityTimeoutMs);
    m_socket.setReadBufferSize(discord::maxFrameSize + 8);
    connect(&m_retry, &QTimer::timeout, this, [this] {
        m_endpoints = m_socketLocator();
        m_endpoint = 0;
        if (m_endpoints.isEmpty()) fail(Failure::Unavailable);
        connectNext();
    });
    connect(&m_deadline, &QTimer::timeout, this, [this] {
        fail(Failure::TimedOut);
    });
    connect(&m_update, &QTimer::timeout, this, &DiscordPresence::update);
    connect(&m_inactivity, &QTimer::timeout, this, &DiscordPresence::onInactivityTimeout);
    connect(&m_socket, &QLocalSocket::connected, this, [this] {
        send(0, QJsonDocument(QJsonObject {{QStringLiteral("v"), 1},
            {QStringLiteral("client_id"), m_settings->discordApplicationId()}}).toJson(QJsonDocument::Compact));
    });
    connect(&m_socket, &QLocalSocket::readyRead, this, &DiscordPresence::readFrames);
    connect(&m_socket, &QLocalSocket::disconnected, this, &DiscordPresence::disconnected);
    connect(&m_socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError error) {
        qCDebug(lcDiscord) << "IPC socket error" << int(error);
        fail(error == QLocalSocket::SocketAccessError ? Failure::AccessDenied : Failure::Unavailable);
    });
    connect(settings, &Settings::discordEnabledChanged, this, &DiscordPresence::configure);
    connect(settings, &Settings::discordApplicationIdChanged, this, &DiscordPresence::configure);
    connect(settings, &Settings::languageChanged, this, [this] {
        emit statusChanged();
        scheduleUpdate();
    });
    connect(player, &PlaybackController::mediaStateChanged, this, &DiscordPresence::scheduleUpdate);
    connect(player, &PlaybackController::currentSongChanged, this, &DiscordPresence::handlePlaybackStateChanged);
    connect(player, &PlaybackController::playingChanged, this, &DiscordPresence::handlePlaybackStateChanged);
    connect(player, &PlaybackController::loadingChanged, this, &DiscordPresence::handlePlaybackStateChanged);
    connect(player, &PlaybackController::positionChanged, this, &DiscordPresence::scheduleUpdate);
    connect(player, &PlaybackController::durationChanged, this, &DiscordPresence::scheduleUpdate);
    connect(player, &PlaybackController::activeLyricIndexChanged, this, &DiscordPresence::scheduleUpdate);
#ifdef Q_OS_WIN
    static OverlayHotkey hotkey(settings);
    QCoreApplication::instance()->installNativeEventFilter(&hotkey);
#endif
    connect(player, &PlaybackController::livePositionChanged, this, &DiscordPresence::scheduleUpdate);
    connect(settings, &Settings::statusifyChanged, this, [this] {
        m_blockTrack = 0;
        m_lastMetadata = {};
        scheduleUpdate();
    });
    connect(player, &PlaybackController::lyricsChanged, this, [this] {
        m_blockTrack = 0;
        scheduleUpdate();
    });
    configure();
}

DiscordPresence::~DiscordPresence()
{
    clear();
    if (m_socket.bytesToWrite() > 0) m_socket.waitForBytesWritten(100);
    m_socket.abort();
    s_instance = nullptr;
}

DiscordPresence *DiscordPresence::create(QQmlEngine *, QJSEngine *)
{
    QJSEngine::setObjectOwnership(s_instance, QJSEngine::CppOwnership);
    return s_instance;
}

void DiscordPresence::setReady(bool ready)
{
    if (m_ready == ready) return;
    m_ready = ready;
    emit connectedChanged();
    emit statusChanged();
}

void DiscordPresence::setInactivityTimeout(int ms)
{
    const bool active = m_inactivity.isActive();
    m_inactivity.setInterval(ms);
    if (active) m_inactivity.start();
}

QString DiscordPresence::status() const
{
    if (!m_settings->discordEnabled()) return tr("Listening activity is private. Enable to share track, artist and progress with Discord.");
    if (m_settings->discordApplicationId().isEmpty()) return tr("Enter your Discord Application ID to connect.");
    if (m_ready && m_failure != Failure::RejectedActivity) return tr("Connected to Discord");
    switch (m_failure) {
    case Failure::Unavailable: return tr("No reachable Discord IPC socket. Start Discord and enable its RPC integration.");
    case Failure::AccessDenied: return tr("Discord IPC access denied. Check sandbox permissions.");
    case Failure::TimedOut: return tr("Discord IPC handshake timed out.");
    case Failure::InvalidFrame: return tr("Discord returned an invalid IPC frame.");
    case Failure::RejectedConnection: return tr("Discord rejected the connection (code %1).").arg(m_failureCode);
    case Failure::RejectedActivity: return tr("Discord rejected the activity (code %1).").arg(m_failureCode);
    case Failure::None: return tr("Waiting for the Discord desktop app…");
    }
    return {};
}

void DiscordPresence::fail(Failure failure, int code)
{
    m_failure = failure;
    m_failureCode = code;
    // Never log Discord's raw error message or payload (it may echo track data).
    qCDebug(lcDiscord) << "IPC failure" << int(failure) << "code" << code;
    {
        const QSignalBlocker blocker(&m_socket);
        m_socket.abort();
    }
    disconnected();
    emit statusChanged();
}

void DiscordPresence::configure()
{
    m_inactivity.stop();
    m_idleTerminated = false;
    m_retry.stop();
    m_deadline.stop();
    m_update.stop();
    clear();
    // Disconnect our socket callbacks while replacing an old connection.
    m_socket.flush();
    const QSignalBlocker blocker(&m_socket);
    m_socket.abort();
    setReady(false);
    m_published = false;
    m_buffer.clear();
    m_endpoints.clear();
    m_failure = Failure::None;
    m_failureCode = -1;
    emit statusChanged();
    if (!m_settings->discordEnabled() || m_settings->discordApplicationId().isEmpty()) return;
    m_endpoints = m_socketLocator();
    m_endpoint = 0;
    m_retry.start();
    QTimer::singleShot(0, this, &DiscordPresence::connectNext);
    const bool hasListeningActivity = m_player->isPlaying()
        || (m_player->isLoading() && m_player->currentSong().uri != QLatin1StringView(PlaybackController::kLoadingTestUri));
    if (!hasListeningActivity && !m_player->hasSong()) {
        m_inactivity.start();
    }
}

void DiscordPresence::connectNext()
{
    if (m_endpoints.isEmpty() && m_settings->discordEnabled() && !m_settings->discordApplicationId().isEmpty()) {
        m_failure = Failure::Unavailable;
        emit statusChanged();
    }
    if (!m_settings->discordEnabled() || m_settings->discordApplicationId().isEmpty()
        || m_socket.state() != QLocalSocket::UnconnectedState || m_endpoint >= m_endpoints.size()) return;
    m_buffer.clear();
    m_deadline.start();
    m_socket.connectToServer(m_endpoints.at(m_endpoint++));
}

void DiscordPresence::disconnected()
{
    m_deadline.stop();
    setReady(false);
    m_published = false;
    m_buffer.clear();
    if (!m_idleTerminated && m_settings->discordEnabled() && !m_settings->discordApplicationId().isEmpty() && !m_retry.isActive()) m_retry.start();
    if (!m_idleTerminated) QTimer::singleShot(0, this, &DiscordPresence::connectNext);
}

void DiscordPresence::handlePlaybackStateChanged()
{
    const bool hasListeningActivity = m_player->isPlaying()
        || (m_player->isLoading() && m_player->currentSong().uri != QLatin1StringView(PlaybackController::kLoadingTestUri));
    // A paused song stays up until Swiftify closes or something else plays; only
    // having no song at all lets the connection go.
    if (hasListeningActivity || m_player->hasSong()) {
        m_inactivity.stop();
        if (m_idleTerminated) {
            m_idleTerminated = false;
            if (m_settings->discordEnabled() && !m_settings->discordApplicationId().isEmpty()) {
                m_endpoints = m_socketLocator();
                m_endpoint = 0;
                if (m_endpoints.isEmpty()) {
                    fail(Failure::Unavailable);
                } else {
                    m_retry.start();
                    connectNext();
                }
            }
        }
    } else {
        if (m_settings->discordEnabled() && !m_settings->discordApplicationId().isEmpty()) {
            if (!m_idleTerminated && !m_inactivity.isActive()) {
                m_inactivity.start();
            }
        } else {
            m_inactivity.stop();
        }
    }
    scheduleUpdate();
}

void DiscordPresence::onInactivityTimeout()
{
    m_inactivity.stop();
    m_idleTerminated = true;
    m_retry.stop();
    m_deadline.stop();
    m_update.stop();
    clear();
    if (m_socket.bytesToWrite() > 0) m_socket.waitForBytesWritten(100);
    const QSignalBlocker blocker(&m_socket);
    m_socket.abort();
    setReady(false);
    m_published = false;
    m_buffer.clear();
    m_endpoints.clear();
    emit statusChanged();
}

void DiscordPresence::send(quint32 opcode, const QByteArray &payload)
{
    if (m_socket.state() != QLocalSocket::ConnectedState) return;
    if (m_socket.bytesToWrite() > discord::maxFrameSize) {
        m_socket.abort();
        return;
    }
    if (opcode == 1) m_sent.append(QDateTime::currentMSecsSinceEpoch());
    m_socket.write(discord::frame(opcode, payload));
}

void DiscordPresence::readFrames()
{
    m_buffer += m_socket.readAll();
    quint32 opcode;
    QByteArray payload;
    while (true) {
        const auto result = discord::takeFrame(m_buffer, opcode, payload);
        if (result == discord::FrameResult::Incomplete) return;
        if (result == discord::FrameResult::Invalid) { fail(Failure::InvalidFrame); return; }
        if (opcode == 3) { send(4, payload); continue; } // ping / pong
        if (opcode == 4) continue;
        if (opcode == 2) {
            const auto error = QJsonDocument::fromJson(payload).object();
            fail(Failure::RejectedConnection, error.value(QStringLiteral("code")).toInt(-1));
            return;
        }
        if (opcode != 1) { fail(Failure::InvalidFrame); return; }
        QJsonParseError error;
        const auto document = QJsonDocument::fromJson(payload, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) { fail(Failure::InvalidFrame); return; }
        const QString event = document.object().value(QStringLiteral("evt")).toString();
        if (event == QLatin1StringView("ERROR")) {
            const int code = document.object().value(QStringLiteral("data")).toObject().value(QStringLiteral("code")).toInt(-1);
            if (!m_ready) {
                fail(Failure::RejectedConnection, code);
                return;
            }
            // One refused activity is no reason to hang up: the card would be
            // gone until the retry. The next change is sent as usual.
            qCDebug(lcDiscord) << "activity refused, code" << code;
            m_failure = Failure::RejectedActivity;
            m_failureCode = code;
            emit statusChanged();
            continue;
        }
        if (m_ready && m_failure == Failure::RejectedActivity
            && document.object().value(QStringLiteral("cmd")).toString() == QLatin1StringView("SET_ACTIVITY")) {
            m_failure = Failure::None;
            m_failureCode = -1;
            emit statusChanged();
        }
        if (event == QLatin1StringView("READY") && !m_ready) {
            m_deadline.stop();
            m_retry.stop();
            m_failure = Failure::None;
            m_failureCode = -1;
            setReady(true);
            update();
        }
    }
}

void DiscordPresence::scheduleUpdate()
{
    if (m_ready && (!m_update.isActive() || m_update.remainingTime() > 250)) m_update.start(250);
}

void DiscordPresence::clear()
{
    if (!m_ready || !m_published) return;
    send(1, QJsonDocument(command(QJsonValue::Null)).toJson(QJsonDocument::Compact));
    m_published = false;
}

void DiscordPresence::update()
{
    if (!m_ready) return;
    if (!m_player->hasSong()) { clear(); return; }
    // Keep the old status while loading: clearing it spends one of Discord's updates.
    if (m_player->isLoading()) return;
    const Song song = m_player->currentSong();
    if (song.uri == QLatin1StringView(PlaybackController::kLoadingTestUri)) { clear(); return; }
    const QString title = fitText(song.name);
    const bool playing = m_player->isPlaying();
    const qint64 position = m_player->livePositionMs();
    // The output's first duration arrives on the next player poll. Metadata
    // already has it, so the initial activity needn't lose its progress bar.
    const qint64 duration = m_player->durationMs() > 0 ? m_player->durationMs() : song.durationMs;
    const qint64 lyricGapMs = 1000 * std::max(m_settings->statusifyGapSeconds(), kMinimumLyricGapSeconds);
    QString lyric;
    QJsonObject activity {{QStringLiteral("type"), 2},
                          {QStringLiteral("name"), QStringLiteral("Swiftify")},
                          {QStringLiteral("details"), title.isEmpty() ? QStringLiteral("Listening to music") : title},
                          {QStringLiteral("instance"), false}};
    // Discord runs its progress bar by its own clock and can't hold one still, so
    // a paused song has no bar and says where it stopped instead.
    const QString state = fitText(playing ? song.artists
        : duration <= 0 ? tr("Paused")
        : tr("Paused") + QStringLiteral(" · ") + clockText(std::min(position, duration))
            + QStringLiteral(" / ") + clockText(duration));
    if (!state.isEmpty()) activity.insert(QStringLiteral("state"), state);
    const auto &lyrics = m_player->currentLyrics();
    if (playing && m_settings->statusifyLyrics() && lyrics && lyrics->synchronized) {
        const qint64 at = qint64(m_player->livePositionMs()) + m_settings->statusifyOffsetMs()
            + m_settings->statusifyTrackOffsets().value(song.uri).toInt();
        int index = -1;
        while (index + 1 < lyrics->lines.size() && lyrics->lines.at(index + 1).startTimeMs <= at) ++index;
        if (m_blockTrack != song.instanceId || index < m_blockFirst || index > m_blockLast) {
            m_block = index < 0 ? QString() : lyrics->lines.at(index).words.trimmed();
            m_blockTrack = song.instanceId;
            m_blockFirst = m_blockLast = index;
            // Include every line that starts before the next update may go out.
            for (int i = index + 1; m_settings->statusifyGroup() && index >= 0 && i < lyrics->lines.size()
                 && lyrics->lines.at(i).startTimeMs < at + lyricGapMs; ++i) {
                const QString next = lyrics->lines.at(i).words.trimmed();
                const QString joined = m_block.isEmpty() || next.isEmpty()
                    ? m_block + next : m_block + QStringLiteral(" / ") + next;
                if (joined.size() > 128 || textWidth(lyricRows(joined).second) > kRowWidth) break;
                m_block = joined;
                m_blockLast = i;
            }
        }
        const QString line = fitText(m_block.isEmpty() ? m_settings->statusifyFiller() : m_block);
        if (!line.isEmpty()) {
            lyric = line;
            activity.insert(QStringLiteral("state"), line);
            // Which text the member list shows.
            if (m_settings->statusifyLyricInList()) activity.insert(QStringLiteral("status_display_type"), 1);
        }
    }
    // Never expose local file paths, filenames, or private artwork URLs.
    // "Listening to <artist>", then "Song · Album", leaving the rest for lyrics.
    const QString artists = song.artists.trimmed();
    const QString album = song.albumName.trimmed();
    if (!artists.isEmpty()) activity.insert(QStringLiteral("name"), fitText(artists));
    activity.insert(QStringLiteral("details"), fitText(album.isEmpty() || album == song.name.trimmed()
        ? song.name : song.name + QStringLiteral(" · ") + album));
    if (activity.value(QStringLiteral("state")).toString() == fitText(artists)) activity.remove(QStringLiteral("state"));

    // Discord can only load web pictures, so other covers are looked up online.
    QString cover = song.artworkUrl.scheme() == QLatin1StringView("https") ? song.artworkUrl.toString() : QString();
    if (cover.isEmpty() && !artists.isEmpty()) {
        const QString title = song.name.trimmed();
        const QString key = artists + u'\n' + title + u'\n' + album;
        if (!m_covers.contains(key)) {
            m_covers.insert(key, QString());
            const auto request = [](const QString &base, const QList<std::pair<QString, QString>> &items) {
                QUrl url(base);
                QUrlQuery query;
                for (const auto &[name, value] : items)
                    query.addQueryItem(name, QString::fromLatin1(QUrl::toPercentEncoding(value)));
                url.setQuery(query);
                QNetworkRequest out(url);
                out.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Mozilla/5.0 Swiftify"));
                out.setTransferTimeout(8000);
                return out;
            };
            const auto found = [this, key](const QString &picture) {
                m_covers.insert(key, picture);
                scheduleUpdate();
            };
            const auto apple = [this, request, found, artists, title, album] {
                QNetworkReply *reply = m_net.get(request(QStringLiteral("https://itunes.apple.com/search"), {
                    {QStringLiteral("media"), QStringLiteral("music")},
                    {QStringLiteral("entity"), album.isEmpty() ? QStringLiteral("song") : QStringLiteral("album")},
                    {QStringLiteral("limit"), QStringLiteral("1")},
                    {QStringLiteral("term"), artists + u' ' + (album.isEmpty() ? title : album)}}));
                connect(reply, &QNetworkReply::finished, this, [reply, found] {
                    reply->deleteLater();
                    QString picture = QJsonDocument::fromJson(reply->readAll()).object()
                        .value(QStringLiteral("results")).toArray().at(0).toObject()
                        .value(QStringLiteral("artworkUrl100")).toString();
                    if (!picture.isEmpty())
                        found(picture.replace(QStringLiteral("100x100"), QStringLiteral("512x512")));
                });
            };
            // Genius first. A hit must match both artist and title.
            const QString plain = title.section(u'(', 0, 0).trimmed();
            QNetworkReply *reply = m_net.get(request(QStringLiteral("https://genius.com/api/search/multi"), {
                {QStringLiteral("per_page"), QStringLiteral("5")},
                {QStringLiteral("q"), artists.section(u',', 0, 0) + u' ' + plain}}));
            connect(reply, &QNetworkReply::finished, this, [reply, found, apple, artists, plain] {
                reply->deleteLater();
                const QJsonArray sections = QJsonDocument::fromJson(reply->readAll()).object()
                    .value(QStringLiteral("response")).toObject().value(QStringLiteral("sections")).toArray();
                for (const QJsonValue &section : sections) {
                    for (const QJsonValue &hit : section.toObject().value(QStringLiteral("hits")).toArray()) {
                        const QJsonObject result = hit.toObject().value(QStringLiteral("result")).toObject();
                        const QString by = result.value(QStringLiteral("primary_artist")).toObject()
                            .value(QStringLiteral("name")).toString();
                        const QString picture = result.value(QStringLiteral("song_art_image_url")).toString();
                        if (!by.isEmpty() && !plain.isEmpty() && artists.contains(by, Qt::CaseInsensitive)
                            && result.value(QStringLiteral("title")).toString().contains(plain, Qt::CaseInsensitive)
                            && picture.startsWith(QStringLiteral("https://"))
                            && !picture.contains(QStringLiteral("default_cover"))) {
                            found(picture);
                            return;
                        }
                    }
                }
                apple();
            });
        }
        cover = m_covers.value(key);
    }
    // Discord takes no picture address over 256 characters.
    if (!cover.isEmpty() && cover.size() <= 256) {
        QJsonObject assets {{QStringLiteral("large_image"), cover}};
        // A listening card shows the picture's text as a third row: a lyric too
        // long for one carries on there.
        const auto rows = lyricRows(lyric);
        if (!rows.second.isEmpty()) {
            activity.insert(QStringLiteral("state"), fitText(rows.first));
            assets.insert(QStringLiteral("large_text"), fitText(rows.second));
        }
        activity.insert(QStringLiteral("assets"), assets);
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Publish on metadata/track changes and seeks, not every progress tick.
    QJsonObject metadata = activity;
    metadata.insert(QStringLiteral("track"), QString::number(song.instanceId));
    metadata.insert(QStringLiteral("duration"), duration);
    metadata.insert(QStringLiteral("playing"), playing);
    if (m_published && metadata == m_lastMetadata
        && (!playing ? position == m_lastPosition : qAbs(position - (m_lastPosition + now - m_lastUpdate)) < 2000)) return;
    if (!playing && m_settings->statusifyHidePaused()) {
        clear();
        return;
    }
    while (!m_sent.isEmpty() && now - m_sent.first() >= kSendWindowMs) m_sent.removeFirst();
    // Words moving on (and a picture turning up) can wait. Anything else about
    // the song, a pause or a seek goes out as soon as Discord allows.
    const auto steady = [](QJsonObject object) {
        object.remove(QStringLiteral("state"));
        object.remove(QStringLiteral("status_display_type"));
        object.remove(QStringLiteral("assets"));
        return object;
    };
    const qint64 expected = m_lastPosition + (playing ? now - m_lastUpdate : 0);
    const bool wordsOnly = m_published && steady(m_lastMetadata) == steady(metadata)
        && qAbs(position - expected) < 2000;
    qint64 wait = m_sent.size() < kSends ? 0 : m_sent.at(m_sent.size() - kSends) + kSendWindowMs - now;
    // Spread lyric changes out, so a fast verse skips a line instead of using
    // every slot at once and then freezing.
    if (wordsOnly && m_lastWords > 0) wait = std::max(wait, m_lastWords + lyricGapMs - now);
    if (wait > 0) {
        // Send whatever is current by then.
        m_blockTrack = 0;
        m_update.start(int(wait));
        return;
    }
    // The gap counts from anything that carried words. A send made before the
    // lyrics arrived doesn't, so they needn't wait for it.
    m_lastWords = lyric.isEmpty() ? 0 : now;
    if (playing && duration > position) {
        activity.insert(QStringLiteral("timestamps"), QJsonObject {
            {QStringLiteral("start"), (now - position) / 1000},
            {QStringLiteral("end"), (now + duration - position) / 1000}});
    }
    send(1, QJsonDocument(command(activity)).toJson(QJsonDocument::Compact));
    m_lastMetadata = metadata;
    m_lastPosition = position;
    m_lastUpdate = now;
    m_published = true;
}

} // namespace swiftify
