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

#include "playback/LyricsSearch.h"

#include "playback/LyricsFormats.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrlQuery>

#include <algorithm>

namespace swiftify {

namespace {

/// sent with every request. lrc.red asks for an app name, a link and a way to
/// reach whoever runs it: put a fork's own here
constexpr auto kContact = "https://github.com/swiftify-org/swiftify";

constexpr qint64 kMaximumReply = 3 * 1024 * 1024;
constexpr int kRequestTimeoutMs = 8000;
/// when the first sources are slow and nothing synced is in, ask the rest too
constexpr int kRestAfterMs = 3000;
constexpr int kDeadlineMs = 20000;

const QStringList kLyricsPlusMirrors = {
    QStringLiteral("https://lyricsplus.prjktla.workers.dev"),
    QStringLiteral("https://lyricsplus.binimum.org"),
    QStringLiteral("https://lyricsplus.prjktla.my.id"),
};

QUrl address(const QString &base, const QList<std::pair<QString, QString>> &items)
{
    QUrl url(base);
    QUrlQuery query;
    for (const auto &[key, value] : items) {
        if (!value.isEmpty()) {
            // encoded here: QUrlQuery leaves a '+' as it is, which reads as a space
            query.addQueryItem(key, QString::fromLatin1(QUrl::toPercentEncoding(value)));
        }
    }
    url.setQuery(query);
    return url;
}

QString primaryArtist(const QString &artists)
{
    return artists.section(QStringLiteral(", "), 0, 0).trimmed();
}

QString seconds(int durationMs)
{
    return durationMs > 0 ? QString::number((durationMs + 500) / 1000) : QString();
}

/// letters and digits only, without accents, brackets, "feat." or a
/// " - Remastered" tail
QString plainTitle(const QString &title)
{
    static const QRegularExpression brackets(QStringLiteral(R"(\s*[\(\[\{（【][^\)\]\}）】]*[\)\]\}）】])"));
    static const QRegularExpression featuring(QStringLiteral(R"(\s+(feat\.?|ft\.|featuring)\s.*$)"),
                                              QRegularExpression::CaseInsensitiveOption);
    QString text = title;
    text.remove(brackets);
    text.remove(featuring);
    if (const qsizetype dash = text.indexOf(u" - "); dash > 0) {
        text.truncate(dash);
    }
    return text;
}

QString normalized(const QString &value)
{
    QString result;
    for (const QChar character : value.normalized(QString::NormalizationForm_KD).toCaseFolded()) {
        if (character.isLetterOrNumber() || character.isSurrogate()) {
            result += character;
        }
    }
    return result;
}

QString titleKey(const QString &title)
{
    const QString key = normalized(plainTitle(title));
    return key.isEmpty() ? normalized(title) : key;
}

/// the words in a title that make it a different recording
QStringList versions(const QString &title)
{
    static const QRegularExpression word(
        QStringLiteral(R"(\b(remix|live|acoustic|instrumental|karaoke|sped up|slowed|nightcore|demo)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    QStringList found;
    for (auto matches = word.globalMatch(title); matches.hasNext();) {
        found.append(matches.next().captured(1).toLower());
    }
    found.sort();
    found.removeDuplicates();
    return found;
}

QStringList artistKeys(const QString &artists)
{
    static const QRegularExpression separator(
        QStringLiteral(R"(\s*(,|&|;|/|、|\bfeat\.?|\bft\.|\bwith\b|\band\b|\bx\b)\s*)"),
        QRegularExpression::CaseInsensitiveOption);
    QStringList keys;
    for (const QString &artist : artists.split(separator, Qt::SkipEmptyParts)) {
        if (const QString key = normalized(artist); !key.isEmpty()) {
            keys.append(key);
        }
    }
    return keys;
}

/// chinese services head a sheet with who wrote and made the song
void removeCredits(Lyrics &lyrics)
{
    static const QRegularExpression credit(QStringLiteral(
        R"(^\s*(作词|作詞|作曲|编曲|編曲|制作|製作|混音|母带|和声|录音|吉他|监制|发行|出品|OP|SP|Lyrics?( by)?|Composed( by)?|Composer|Produced( by)?|Producer|Written( by)?)[^:：]{0,12}[:：])"),
        QRegularExpression::CaseInsensitiveOption);
    lyrics.lines.removeIf([](const LyricLine &line) { return credit.match(line.words).hasMatch(); });
}

/// the candidates of a search, best first
struct Candidate {
    int score = 0;
    QJsonObject object;
};

void sortCandidates(QList<Candidate> &candidates)
{
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate &a, const Candidate &b) { return a.score > b.score; });
}

// musixmatch hands every client a token and limits how often one is asked for
QString s_musixmatchToken;
qint64 s_musixmatchBackOffUntil = 0;

const QList<std::pair<QByteArray, QByteArray>> kMusixmatchHeaders = {{"Cookie", "AWSELB=0; AWSELBCORS=0"}};
const QList<std::pair<QByteArray, QByteArray>> kNetEaseHeaders = {{"Referer", "https://music.163.com/"}};

} // namespace

namespace lyricsmatch {

std::optional<int> score(const LyricsQuery &query, const QString &title, const QString &artists, int durationMs)
{
    const bool timed = query.durationMs > 0 && durationMs > 0;
    const int apart = timed ? std::abs(query.durationMs - durationMs) : 0;
    if (apart > 4000 || versions(query.title) != versions(title)) {
        return std::nullopt;
    }
    int result = 0;
    const QString wanted = titleKey(query.title);
    const QString offered = titleKey(title);
    if (wanted.isEmpty() || offered.isEmpty()) {
        return std::nullopt;
    }
    if (wanted == offered) {
        result = 100;
    } else {
        const auto [shorter, longer] = std::minmax(wanted, offered, [](const QString &a, const QString &b) {
            return a.size() < b.size();
        });
        // part of a title only counts when most of it is there and the length agrees
        if (!timed || apart > 2000 || !longer.startsWith(shorter) || shorter.size() * 10 < longer.size() * 7) {
            return std::nullopt;
        }
        result = 50;
    }
    const QString whole = normalized(artists);
    const QStringList theirs = artistKeys(artists);
    const QStringList ours = artistKeys(query.artists);
    const bool sameArtist = std::any_of(ours.cbegin(), ours.cend(), [&](const QString &artist) {
        return theirs.contains(artist) || (artist.size() >= 4 && whole.contains(artist));
    });
    if (!sameArtist) {
        return std::nullopt;
    }
    return result + (timed ? 10 - std::min(apart / 400, 10) : 0);
}

bool agree(const Lyrics &reference, const Lyrics &candidate)
{
    const auto words = [](const Lyrics &lyrics) {
        QSet<QString> set;
        for (const LyricLine &line : lyrics.lines) {
            QString word;
            for (const QChar character : line.words.toCaseFolded() + u' ') {
                const QChar::Script script = character.script();
                if (script == QChar::Script_Han || script == QChar::Script_Hiragana
                    || script == QChar::Script_Katakana) {
                    set.insert(QString(character));
                } else if (character.isLetterOrNumber()) {
                    word += character;
                } else if (character != u'\'' && character != u'’' && !word.isEmpty()) {
                    set.insert(std::exchange(word, QString()));
                }
            }
        }
        return set;
    };
    const QSet<QString> known = words(reference);
    const QSet<QString> offered = words(candidate);
    if (known.size() < 8 || offered.isEmpty()) {
        return true; // too little to judge by
    }
    qsizetype shared = 0;
    for (const QString &word : offered) {
        shared += known.contains(word) ? 1 : 0;
    }
    return shared * 2 >= offered.size();
}

} // namespace lyricsmatch

LyricsFetch networkLyricsFetch(QNetworkAccessManager *network)
{
    return [network](const QNetworkRequest &request, QObject *context, LyricsReply done) {
        QNetworkReply *reply = network->get(request);
        QObject::connect(context, &QObject::destroyed, reply, &QNetworkReply::abort);
        QObject::connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
        QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 received) {
            if (received > kMaximumReply) {
                reply->abort();
            }
        });
        // a context that is going is already null here, however late abort lands
        QObject::connect(reply, &QNetworkReply::finished, reply,
                         [reply, done = std::move(done), guard = QPointer<QObject>(context)] {
            if (!guard) {
                return;
            }
            const bool failed = reply->error() == QNetworkReply::OperationCanceledError;
            done(failed ? 0 : reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
                 failed ? QByteArray() : reply->readAll());
        });
    };
}

LyricsSearch::LyricsSearch(LyricsQuery query, LyricsFetch fetch, std::optional<Lyrics> reference, QObject *parent)
    : QObject(parent)
    , m_query(std::move(query))
    , m_fetch(std::move(fetch))
    , m_reference(std::move(reference))
    , m_best(m_reference ? m_reference->quality() : Lyrics::None)
{
}

void LyricsSearch::start()
{
    QTimer::singleShot(kDeadlineMs, this, &LyricsSearch::finish);
    QTimer::singleShot(kRestAfterMs, this, [this] {
        if (m_best < Lyrics::LineSynced) {
            startRest();
        }
    });
    m_pending = 3;
    lyricsPlus();
    lrcRed();
    lrcLib();
}

void LyricsSearch::startRest()
{
    if (m_restStarted || m_finished) {
        return;
    }
    m_restStarted = true;
    m_pending += 5;
    betterLyrics();
    unison();
    netEase();
    kuGou();
    musixmatch();
}

void LyricsSearch::done(std::optional<Lyrics> lyrics, const QString &provider, const QString &page)
{
    if (m_finished) {
        return;
    }
    --m_pending;
    if (lyrics && lyrics->quality() > m_best
        && (!m_reference || lyricsmatch::agree(*m_reference, *lyrics))) {
        m_best = lyrics->quality();
        lyrics->provider = provider;
        lyrics->providerUrl = page;
        emit found(*lyrics);
    }
    if (m_best == Lyrics::WordSynced) {
        finish();
    } else if (m_pending == 0) {
        m_restStarted ? finish() : startRest();
    }
}

void LyricsSearch::finish()
{
    if (!std::exchange(m_finished, true)) {
        emit finished();
    }
}

void LyricsSearch::get(const QUrl &url, LyricsReply reply, const QList<std::pair<QByteArray, QByteArray>> &headers)
{
    if (m_finished) {
        return;
    }
    QNetworkRequest request(url);
    request.setTransferTimeout(kRequestTimeoutMs);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("Swiftify/%1 (+%2)")
                          .arg(QCoreApplication::applicationVersion(), QString::fromLatin1(kContact)));
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    for (const auto &[name, value] : headers) {
        request.setRawHeader(name, value);
    }
    m_fetch(request, this, [this, reply = std::move(reply)](int status, const QByteArray &body) {
        if (!m_finished) {
            reply(status, body);
        }
    });
}

void LyricsSearch::getJson(const QUrl &url, Json reply, const QList<std::pair<QByteArray, QByteArray>> &headers)
{
    get(url, [reply = std::move(reply)](int status, const QByteArray &body) {
        reply(status, status == 200 ? QJsonDocument::fromJson(body).object() : QJsonObject());
    }, headers);
}

// --- the first three ----------------------------------------------------------

void LyricsSearch::lyricsPlus(int mirror)
{
    const QUrl url = address(kLyricsPlusMirrors.at(mirror) + QStringLiteral("/v2/lyrics/get"), {
        {QStringLiteral("title"), m_query.title},
        {QStringLiteral("artist"), primaryArtist(m_query.artists)},
        {QStringLiteral("album"), m_query.album},
        {QStringLiteral("duration"), seconds(m_query.durationMs)},
    });
    get(url, [this, mirror](int status, const QByteArray &body) {
        // a mirror that is down or full passes to the next; not found is final
        if (status != 200 && status != 404 && mirror + 1 < kLyricsPlusMirrors.size()) {
            lyricsPlus(mirror + 1);
            return;
        }
        done(status == 200 ? lyricsformats::lyricsPlus(body) : std::nullopt, QStringLiteral("LyricsPlus"),
             QStringLiteral("https://github.com/ibratabian17/lyricsplus"));
    });
}

void LyricsSearch::lrcRed()
{
    const QUrl url = address(QStringLiteral("https://lrc.red/search.json"), {
        {QStringLiteral("q"), plainTitle(m_query.title).trimmed() + u' ' + primaryArtist(m_query.artists)},
    });
    getJson(url, [this](int, const QJsonObject &object) {
        QList<Candidate> candidates;
        for (const QJsonValue &value : object.value(u"hits").toArray()) {
            const QJsonObject hit = value.toObject();
            if (const auto score = lyricsmatch::score(m_query, hit.value(u"title").toString(),
                    hit.value(u"artist").toString(), int(hit.value(u"duration").toDouble() * 1000))) {
                // timing made by a model ranks below timing made by a person
                candidates.append({*score * 2 - (hit.value(u"byModel").toBool() ? 1 : 0), hit});
            }
        }
        sortCandidates(candidates);
        static const QRegularExpression isrc(QStringLiteral("^[A-Z0-9]{12}$"));
        const QString id = candidates.isEmpty() ? QString()
                                                : candidates.first().object.value(u"isrc").toString();
        if (!isrc.match(id).hasMatch()) {
            done(std::nullopt);
            return;
        }
        const QString page = QStringLiteral("https://lrc.red/s/") + id;
        get(QUrl(page + QStringLiteral(".ttml")), [this, page](int status, const QByteArray &body) {
            done(status == 200 ? lyricsformats::ttml(body) : std::nullopt, QStringLiteral("lrc.red"), page);
        });
    });
}

namespace {

std::optional<Lyrics> fromLrcLib(const QJsonObject &record)
{
    const QString synced = record.value(u"syncedLyrics").toString();
    return Lyrics::fromLrc(synced.isEmpty() ? record.value(u"plainLyrics").toString() : synced);
}

const QString kLrcLibPage = QStringLiteral("https://lrclib.net");

} // namespace

void LyricsSearch::lrcLib()
{
    const QUrl url = address(QStringLiteral("https://lrclib.net/api/get"), {
        {QStringLiteral("track_name"), m_query.title},
        {QStringLiteral("artist_name"), primaryArtist(m_query.artists)},
        {QStringLiteral("album_name"), m_query.album},
        {QStringLiteral("duration"), seconds(m_query.durationMs)},
    });
    getJson(url, [this](int status, const QJsonObject &record) {
        const bool synced = !record.value(u"syncedLyrics").toString().isEmpty();
        if (status == 200 && (synced || record.value(u"instrumental").toBool())) {
            done(fromLrcLib(record), QStringLiteral("LRCLIB"), kLrcLibPage);
        } else {
            lrcLibSearch(); // the exact entry is missing, or only plain
        }
    });
}

void LyricsSearch::lrcLibSearch()
{
    const QUrl url = address(QStringLiteral("https://lrclib.net/api/search"), {
        {QStringLiteral("track_name"), plainTitle(m_query.title).trimmed()},
        {QStringLiteral("artist_name"), primaryArtist(m_query.artists)},
    });
    get(url, [this](int status, const QByteArray &body) {
        QList<Candidate> candidates;
        const QJsonArray records = status == 200 ? QJsonDocument::fromJson(body).array() : QJsonArray();
        for (const QJsonValue &value : records) {
            const QJsonObject record = value.toObject();
            if (const auto score = lyricsmatch::score(m_query, record.value(u"trackName").toString(),
                    record.value(u"artistName").toString(), int(record.value(u"duration").toDouble() * 1000))) {
                const bool synced = !record.value(u"syncedLyrics").toString().isEmpty();
                candidates.append({*score + (synced ? 1000 : 0), record});
            }
        }
        sortCandidates(candidates);
        done(candidates.isEmpty() ? std::nullopt : fromLrcLib(candidates.first().object),
             QStringLiteral("LRCLIB"), kLrcLibPage);
    });
}

// --- the rest -----------------------------------------------------------------

void LyricsSearch::betterLyrics()
{
    // without a key this answers only for songs someone has asked for before
    const QUrl url = address(QStringLiteral("https://lyrics-api.boidu.dev/getLyrics"), {
        {QStringLiteral("s"), m_query.title},
        {QStringLiteral("a"), primaryArtist(m_query.artists)},
        {QStringLiteral("al"), m_query.album},
        {QStringLiteral("d"), seconds(m_query.durationMs)},
    });
    getJson(url, [this](int, const QJsonObject &object) {
        const QString document = object.value(u"ttml").toString();
        done(lyricsformats::ttml(document.toUtf8()), QStringLiteral("Better Lyrics"),
             QStringLiteral("https://betterlyrics.org"));
    });
}

void LyricsSearch::unison()
{
    const QUrl url = address(QStringLiteral("https://unison.betterlyrics.org/lyrics"), {
        {QStringLiteral("song"), m_query.title},
        {QStringLiteral("artist"), primaryArtist(m_query.artists)},
        {QStringLiteral("album"), m_query.album},
        {QStringLiteral("duration"), seconds(m_query.durationMs)},
    });
    getJson(url, [this](int, const QJsonObject &object) {
        const QJsonObject data = object.value(u"data").toObject();
        const QString text = data.value(u"lyrics").toString();
        std::optional<Lyrics> lyrics;
        if (!data.value(u"hidden").toBool() && !text.isEmpty()) {
            lyrics = data.value(u"format").toString() == u"ttml" ? lyricsformats::ttml(text.toUtf8())
                                                                 : Lyrics::fromLrc(text);
        }
        done(lyrics, QStringLiteral("Unison"), QStringLiteral("https://unison.betterlyrics.org"));
    });
}

void LyricsSearch::netEase()
{
    const QUrl url = address(QStringLiteral("https://music.163.com/api/search/get"), {
        {QStringLiteral("s"), plainTitle(m_query.title).trimmed() + u' ' + primaryArtist(m_query.artists)},
        {QStringLiteral("type"), QStringLiteral("1")},
        {QStringLiteral("limit"), QStringLiteral("10")},
    });
    getJson(url, [this](int, const QJsonObject &object) {
        QList<Candidate> candidates;
        for (const QJsonValue &value : object.value(u"result").toObject().value(u"songs").toArray()) {
            const QJsonObject song = value.toObject();
            QStringList artists;
            for (const QJsonValue &artist : song.value(u"artists").toArray()) {
                artists.append(artist.toObject().value(u"name").toString());
            }
            if (const auto score = lyricsmatch::score(m_query, song.value(u"name").toString(),
                    artists.join(u", "), song.value(u"duration").toInt())) {
                candidates.append({*score, song});
            }
        }
        sortCandidates(candidates);
        if (candidates.isEmpty()) {
            done(std::nullopt);
            return;
        }
        const QString id = QString::number(candidates.first().object.value(u"id").toInteger());
        const QUrl sheet = address(QStringLiteral("https://music.163.com/api/song/lyric/v1"), {
            {QStringLiteral("id"), id}, {QStringLiteral("cp"), QStringLiteral("false")},
            {QStringLiteral("lv"), QStringLiteral("0")}, {QStringLiteral("yv"), QStringLiteral("0")},
        });
        getJson(sheet, [this, id](int, const QJsonObject &answer) {
            const auto part = [&answer](QStringView name) {
                return answer.value(name).toObject().value(u"lyric").toString();
            };
            auto lyrics = lyricsformats::yrc(part(u"yrc"));
            if (!lyrics) {
                const QString lrc = part(u"lrc");
                // "pure music, please enjoy": there is nothing to sing
                lyrics = lrc.contains(u"纯音乐") ? std::nullopt : Lyrics::fromLrc(lrc);
            }
            if (lyrics) {
                removeCredits(*lyrics);
            }
            done(lyrics, QStringLiteral("NetEase"), QStringLiteral("https://music.163.com/#/song?id=") + id);
        }, kNetEaseHeaders);
    }, kNetEaseHeaders);
}

void LyricsSearch::kuGou()
{
    const QUrl url = address(QStringLiteral("https://mobileservice.kugou.com/api/v3/search/song"), {
        {QStringLiteral("keyword"), plainTitle(m_query.title).trimmed() + u' ' + primaryArtist(m_query.artists)},
        {QStringLiteral("page"), QStringLiteral("1")},
        {QStringLiteral("pagesize"), QStringLiteral("10")},
    });
    getJson(url, [this](int, const QJsonObject &object) {
        QList<Candidate> candidates;
        for (const QJsonValue &value : object.value(u"data").toObject().value(u"info").toArray()) {
            const QJsonObject song = value.toObject();
            if (const auto score = lyricsmatch::score(m_query, song.value(u"songname").toString(),
                    song.value(u"singername").toString(), int(song.value(u"duration").toDouble() * 1000))) {
                candidates.append({*score, song});
            }
        }
        sortCandidates(candidates);
        if (candidates.isEmpty()) {
            done(std::nullopt);
            return;
        }
        const QUrl sheets = address(QStringLiteral("https://lyrics.kugou.com/search"), {
            {QStringLiteral("ver"), QStringLiteral("1")}, {QStringLiteral("man"), QStringLiteral("yes")},
            {QStringLiteral("client"), QStringLiteral("pc")},
            {QStringLiteral("hash"), candidates.first().object.value(u"hash").toString()},
        });
        getJson(sheets, [this](int, const QJsonObject &found) {
            const QJsonObject sheet = found.value(u"candidates").toArray().first().toObject();
            const QString id = sheet.value(u"id").toVariant().toString();
            if (id.isEmpty()) {
                done(std::nullopt);
                return;
            }
            const QUrl download = address(QStringLiteral("https://lyrics.kugou.com/download"), {
                {QStringLiteral("ver"), QStringLiteral("1")}, {QStringLiteral("client"), QStringLiteral("pc")},
                {QStringLiteral("id"), id},
                {QStringLiteral("accesskey"), sheet.value(u"accesskey").toString()},
                {QStringLiteral("fmt"), QStringLiteral("krc")},
                {QStringLiteral("charset"), QStringLiteral("utf8")},
            });
            getJson(download, [this](int, const QJsonObject &answer) {
                auto lyrics = lyricsformats::krc(answer.value(u"content").toString().toLatin1());
                if (lyrics) {
                    removeCredits(*lyrics);
                    // and a first line naming the song and who sings it
                    if (!lyrics->lines.isEmpty() && lyrics->lines.first().words.contains(u" - ")
                        && normalized(lyrics->lines.first().words).contains(titleKey(m_query.title))) {
                        lyrics->lines.removeFirst();
                    }
                }
                done(lyrics, QStringLiteral("KuGou"), QStringLiteral("https://www.kugou.com"));
            });
        });
    });
}

void LyricsSearch::musixmatch()
{
    if (QDateTime::currentMSecsSinceEpoch() < s_musixmatchBackOffUntil) {
        done(std::nullopt);
        return;
    }
    if (!s_musixmatchToken.isEmpty()) {
        musixmatchLyrics(s_musixmatchToken);
        return;
    }
    const QUrl url = address(QStringLiteral("https://apic-desktop.musixmatch.com/ws/1.1/token.get"), {
        {QStringLiteral("app_id"), QStringLiteral("web-desktop-app-v1.0")},
    });
    getJson(url, [this](int status, const QJsonObject &object) {
        if (status != 200) {
            done(std::nullopt); // unreachable, which the next song may not be
            return;
        }
        const QString token = object.value(u"message").toObject().value(u"body").toObject()
                                  .value(u"user_token").toString();
        // a refused client gets a placeholder rather than an error
        if (token.isEmpty() || token.startsWith(u"UpgradeOnly")) {
            s_musixmatchBackOffUntil = QDateTime::currentMSecsSinceEpoch() + 10 * 60 * 1000;
            done(std::nullopt);
            return;
        }
        s_musixmatchToken = token;
        musixmatchLyrics(token);
    }, kMusixmatchHeaders);
}

void LyricsSearch::musixmatchLyrics(const QString &token)
{
    const QUrl url = address(QStringLiteral("https://apic-desktop.musixmatch.com/ws/1.1/macro.subtitles.get"), {
        {QStringLiteral("q_track"), m_query.title},
        {QStringLiteral("q_artist"), primaryArtist(m_query.artists)},
        {QStringLiteral("q_duration"), seconds(m_query.durationMs)},
        {QStringLiteral("namespace"), QStringLiteral("lyrics_richsynched")},
        {QStringLiteral("subtitle_format"), QStringLiteral("lrc")},
        {QStringLiteral("app_id"), QStringLiteral("web-desktop-app-v1.0")},
        {QStringLiteral("usertoken"), token},
        {QStringLiteral("format"), QStringLiteral("json")},
    });
    getJson(url, [this, token](int, const QJsonObject &object) {
        const QJsonObject message = object.value(u"message").toObject();
        if (message.value(u"header").toObject().value(u"status_code").toInt() == 401) {
            s_musixmatchToken.clear();
            s_musixmatchBackOffUntil = QDateTime::currentMSecsSinceEpoch() + 10 * 60 * 1000;
            done(std::nullopt);
            return;
        }
        const QJsonObject calls = message.value(u"body").toObject().value(u"macro_calls").toObject();
        const auto body = [&calls](QStringView name) {
            return calls.value(name).toObject().value(u"message").toObject().value(u"body").toObject();
        };
        const QJsonObject track = body(u"matcher.track.get").value(u"track").toObject();
        if (!lyricsmatch::score(m_query, track.value(u"track_name").toString(),
                                track.value(u"artist_name").toString(),
                                int(track.value(u"track_length").toDouble() * 1000))) {
            done(std::nullopt);
            return;
        }
        const QString page = QStringLiteral("https://www.musixmatch.com");
        const QString lrc = body(u"track.subtitles.get").value(u"subtitle_list").toArray().first().toObject()
                                .value(u"subtitle").toObject().value(u"subtitle_body").toString();
        const auto lines = Lyrics::fromLrc(lrc);
        if (!track.value(u"has_richsync").toInt()) {
            done(lines, QStringLiteral("Musixmatch"), page);
            return;
        }
        const QUrl words = address(QStringLiteral("https://apic-desktop.musixmatch.com/ws/1.1/track.richsync.get"), {
            {QStringLiteral("track_id"), QString::number(track.value(u"track_id").toInteger())},
            {QStringLiteral("app_id"), QStringLiteral("web-desktop-app-v1.0")},
            {QStringLiteral("usertoken"), token},
            {QStringLiteral("format"), QStringLiteral("json")},
        });
        getJson(words, [this, lines, page](int, const QJsonObject &answer) {
            const QString sync = answer.value(u"message").toObject().value(u"body").toObject()
                                     .value(u"richsync").toObject().value(u"richsync_body").toString();
            const auto timed = lyricsformats::richsync(sync.toUtf8());
            done(timed ? timed : lines, QStringLiteral("Musixmatch"), page);
        }, kMusixmatchHeaders);
    }, kMusixmatchHeaders);
}

} // namespace swiftify
