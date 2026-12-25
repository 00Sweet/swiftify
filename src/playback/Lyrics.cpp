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

#include "playback/Lyrics.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

#include <algorithm>

namespace swiftify {

namespace {

quint32 stampMs(const QRegularExpressionMatch &match)
{
    const QString fraction = match.captured(3);
    const quint32 milliseconds = fraction.isEmpty() ? 0
        : quint32(fraction.toUInt() * (fraction.size() == 1 ? 100 : fraction.size() == 2 ? 10 : 1));
    return quint32(match.captured(1).toUInt() * 60'000 + match.captured(2).toUInt() * 1000) + milliseconds;
}

/// "enhanced" lrc times words inside the line: "<00:01.00>one <00:01.50>two".
/// takes the tags out of `line` and returns what they timed
QList<LyricSyllable> takeWordStamps(QString &line)
{
    static const QRegularExpression stamp(QStringLiteral(R"(<(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?>)"));
    QList<LyricSyllable> syllables;
    QString plain;
    qsizetype from = 0;
    quint32 start = 0;
    bool timed = false;
    const auto close = [&](qsizetype to, quint32 end) {
        const QString piece = line.mid(from, to - from);
        plain += piece;
        if (timed && !piece.trimmed().isEmpty()) {
            syllables.append({start, end, piece});
        } else if (!syllables.isEmpty() && piece.trimmed().isEmpty()) {
            syllables.last().text += piece;
        }
    };
    for (auto matches = stamp.globalMatch(line); matches.hasNext();) {
        const auto match = matches.next();
        const quint32 at = stampMs(match);
        close(match.capturedStart(), at);
        from = match.capturedEnd();
        start = at;
        timed = true;
    }
    if (!timed) {
        return {};
    }
    close(line.size(), 0); // the last one ends with the line
    line = plain.simplified();
    return syllables;
}

} // namespace

Lyrics::Quality Lyrics::quality() const
{
    if (lines.isEmpty()) {
        return None;
    }
    if (!synchronized) {
        return Plain;
    }
    // a source that times whole lines as one "word" is not word synced
    qsizetype sung = 0;
    qsizetype split = 0;
    for (const LyricLine &line : lines) {
        sung += line.words.isEmpty() ? 0 : 1;
        split += line.syllables.size() > 1 ? 1 : 0;
    }
    return split > 0 && split * 3 >= sung ? WordSynced : LineSynced;
}

std::optional<Lyrics> Lyrics::fromLrc(const QString &text)
{
    // [mm:ss], [mm:ss.xx] or [mm:ss.xxx], one or more ahead of the words
    static const QRegularExpression stamp(QStringLiteral(R"(^\[(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?\])"));
    // [ar:...], [ti:...] and the like say who and what, and are not sung
    static const QRegularExpression tag(QStringLiteral(R"(^\[[a-zA-Z#]+:.*\]\s*$)"));

    Lyrics lyrics;
    lyrics.provider = QStringLiteral("LRC file");
    QList<LyricLine> timed;
    QList<LyricLine> plain;
    for (QString line : text.split(u'\n')) {
        line = line.trimmed();
        QList<quint32> starts;
        for (auto match = stamp.match(line); match.hasMatch(); match = stamp.match(line)) {
            starts.append(stampMs(match));
            line = line.mid(match.capturedLength()).trimmed();
        }
        const QList<LyricSyllable> syllables = takeWordStamps(line);
        if (!starts.isEmpty()) {
            for (const quint32 start : starts) {
                // a repeated line's word times are only right the first time
                timed.append({start, 0, line, starts.size() == 1 ? syllables : QList<LyricSyllable>{}});
            }
        } else if (!line.isEmpty() && !tag.match(line).hasMatch()) {
            plain.append({0, 0, line});
        }
    }
    if (!timed.isEmpty()) {
        std::stable_sort(timed.begin(), timed.end(),
                         [](const LyricLine &a, const LyricLine &b) { return a.startTimeMs < b.startTimeMs; });
        for (qsizetype index = 0; index + 1 < timed.size(); ++index) {
            timed[index].endTimeMs = timed[index + 1].startTimeMs;
        }
        timed.last().endTimeMs = timed.last().startTimeMs + 5000;
        for (LyricLine &line : timed) {
            if (!line.syllables.isEmpty() && line.syllables.last().endTimeMs <= line.syllables.last().startTimeMs) {
                LyricSyllable &last = line.syllables.last();
                last.endTimeMs = std::max(last.startTimeMs + 1, std::min(line.endTimeMs, last.startTimeMs + 1500));
            }
        }
        lyrics.synchronized = true;
        lyrics.lines = timed;
    } else {
        lyrics.lines = plain;
    }
    if (lyrics.lines.isEmpty()) {
        return std::nullopt;
    }
    return lyrics;
}

std::optional<Lyrics> Lyrics::besideFile(const QString &musicPath)
{
    const QFileInfo music(musicPath);
    // "song.mp3" goes with "song.lrc". named outright rather than matched by
    // a pattern: a name like "Injury [HQ]" is a pattern of its own
    for (const char *suffix : {".lrc", ".LRC", ".Lrc"}) {
        QFile file(music.dir().filePath(music.completeBaseName() + QLatin1StringView(suffix)));
        if (file.exists() && file.size() < 512 * 1024 && file.open(QIODevice::ReadOnly)) {
            return fromLrc(QString::fromUtf8(file.readAll()));
        }
    }
    return std::nullopt;
}

std::optional<Lyrics> Lyrics::fromJson(const QByteArray &json)
{
    QJsonParseError error;
    const QJsonObject object = QJsonDocument::fromJson(json, &error).object();
    if (error.error != QJsonParseError::NoError || !object.contains(QStringLiteral("lines"))) {
        return std::nullopt;
    }
    Lyrics lyrics;
    lyrics.language = object.value(QStringLiteral("language")).toString();
    lyrics.provider = object.value(QStringLiteral("provider")).toString();
    lyrics.synchronized = object.value(QStringLiteral("syncType")).toString() == QLatin1StringView("lineSynced");
    for (const QJsonValue &value : object.value(QStringLiteral("lines")).toArray()) {
        const QJsonObject line = value.toObject();
        lyrics.lines.append({
            quint32(line.value(QStringLiteral("startTimeMs")).toDouble()),
            quint32(line.value(QStringLiteral("endTimeMs")).toDouble()),
            line.value(QStringLiteral("words")).toString(),
        });
    }
    // spotify gives synced lines no end, so each lasts until the next one
    // starts and the last for a few seconds
    for (qsizetype index = 0; index < lyrics.lines.size(); ++index) {
        LyricLine &line = lyrics.lines[index];
        if (line.endTimeMs <= line.startTimeMs) {
            line.endTimeMs = index + 1 < lyrics.lines.size() ? lyrics.lines.at(index + 1).startTimeMs
                                                             : line.startTimeMs + 5000;
        }
    }
    return lyrics;
}

int Lyrics::lineIndex(quint32 positionMs) const
{
    if (!synchronized || lines.isEmpty()) {
        return -1;
    }
    qsizetype lower = 0;
    qsizetype upper = lines.size();
    while (lower < upper) {
        const qsizetype middle = lower + (upper - lower) / 2;
        if (lines.at(middle).startTimeMs <= positionMs) {
            lower = middle + 1;
        } else {
            upper = middle;
        }
    }
    return int(lower) - 1;
}

namespace {

bool breaksAnywhere(const QString &text)
{
    // chinese and japanese have no spaces to wrap at
    return std::any_of(text.cbegin(), text.cend(), [](QChar character) {
        const QChar::Script script = character.script();
        return script == QChar::Script_Han || script == QChar::Script_Hiragana
            || script == QChar::Script_Katakana;
    });
}

/// syllables gathered into the words a line may wrap between
QVariantList wordGroups(const QList<LyricSyllable> &syllables)
{
    QVariantList groups;
    QVariantList parts;
    for (const LyricSyllable &syllable : syllables) {
        const QString text = syllable.text.trimmed();
        const bool spaceBefore = !syllable.text.isEmpty() && syllable.text.front().isSpace();
        const bool spaceAfter = !syllable.text.isEmpty() && syllable.text.back().isSpace();
        if (spaceBefore && !parts.isEmpty()) {
            groups.append(QVariantMap {{QStringLiteral("gap"), true}, {QStringLiteral("parts"), parts}});
            parts.clear();
        } else if (spaceBefore && !groups.isEmpty()) {
            QVariantMap last = groups.last().toMap();
            last.insert(QStringLiteral("gap"), true);
            groups.last() = last;
        }
        if (!text.isEmpty()) {
            parts.append(QVariantMap {{QStringLiteral("start"), syllable.startTimeMs},
                                      {QStringLiteral("end"), syllable.endTimeMs},
                                      {QStringLiteral("text"), text}});
        }
        if (!parts.isEmpty() && (spaceAfter || breaksAnywhere(text))) {
            groups.append(QVariantMap {{QStringLiteral("gap"), spaceAfter}, {QStringLiteral("parts"), parts}});
            parts.clear();
        }
    }
    if (!parts.isEmpty()) {
        groups.append(QVariantMap {{QStringLiteral("gap"), false}, {QStringLiteral("parts"), parts}});
    }
    return groups;
}

} // namespace

LyricsModel::LyricsModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int LyricsModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_lines.size());
}

QVariant LyricsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_lines.size()) {
        return {};
    }
    const LyricLine &line = m_lines.at(index.row());
    switch (role) {
    case WordsRole: return line.words;
    case StartTimeMsRole: return line.startTimeMs;
    case EndTimeMsRole: return line.endTimeMs;
    case WordGroupsRole: return wordGroups(line.syllables);
    case RightToLeftRole: return line.words.isRightToLeft();
    default: return {};
    }
}

QHash<int, QByteArray> LyricsModel::roleNames() const
{
    return {{WordsRole, "words"}, {StartTimeMsRole, "startTimeMs"}, {EndTimeMsRole, "endTimeMs"},
            {WordGroupsRole, "wordGroups"}, {RightToLeftRole, "rightToLeft"}};
}

void LyricsModel::setLines(const QList<LyricLine> &lines)
{
    beginResetModel();
    m_lines = lines;
    endResetModel();
    emit countChanged();
}

} // namespace swiftify
