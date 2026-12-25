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

#include "playback/LyricsFormats.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QXmlStreamReader>

#include <algorithm>
#include <cmath>

namespace swiftify::lyricsformats {

namespace {

/// a silence this long gets an empty line, so the last words don't stay up
/// through an instrumental
constexpr quint32 kBreakMs = 8000;

/// puts timed lines in order, takes each line's words from its syllables and
/// marks the long silences
std::optional<Lyrics> timed(QList<LyricLine> lines, const QString &provider = {})
{
    for (LyricLine &line : lines) {
        if (!line.syllables.isEmpty()) {
            QString words;
            for (const LyricSyllable &syllable : std::as_const(line.syllables)) {
                words += syllable.text;
            }
            line.words = words.simplified();
        }
    }
    lines.removeIf([](const LyricLine &line) { return line.words.isEmpty(); });
    if (lines.isEmpty()) {
        return std::nullopt;
    }
    std::stable_sort(lines.begin(), lines.end(), [](const LyricLine &a, const LyricLine &b) {
        return a.startTimeMs < b.startTimeMs;
    });
    Lyrics lyrics;
    lyrics.provider = provider;
    lyrics.synchronized = true;
    for (qsizetype index = 0; index < lines.size(); ++index) {
        LyricLine line = lines.at(index);
        const bool last = index + 1 == lines.size();
        if (line.endTimeMs <= line.startTimeMs) {
            line.endTimeMs = last ? line.startTimeMs + 5000 : lines.at(index + 1).startTimeMs;
            lyrics.lines.append(line);
            continue;
        }
        lyrics.lines.append(line);
        if (!last && lines.at(index + 1).startTimeMs >= line.endTimeMs + kBreakMs) {
            lyrics.lines.append({line.endTimeMs, lines.at(index + 1).startTimeMs, QString()});
        }
    }
    return lyrics;
}

/// "12.3s", "1234ms", "01:02.500" or "1:01:02.500"
quint32 clockMs(QStringView value)
{
    double scale = 1000;
    if (value.endsWith(u"ms")) {
        value.chop(2);
        scale = 1;
    } else if (value.endsWith(u's')) {
        value.chop(1);
    }
    double total = 0;
    for (const QStringView part : value.split(u':')) {
        total = total * 60 + part.toDouble();
    }
    return quint32(std::llround(std::max(0.0, total * scale)));
}

void addSpace(QList<LyricSyllable> &syllables)
{
    if (!syllables.isEmpty() && !syllables.last().text.endsWith(u' ')) {
        syllables.last().text += u' ';
    }
}

/// reads to the end of the element the reader is in
void readSpans(QXmlStreamReader &xml, QList<LyricSyllable> &syllables, QString &loose)
{
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement()) {
            return;
        }
        if (xml.isCharacters()) {
            const QStringView text = xml.text();
            loose += text;
            if (!text.isEmpty() && text.front().isSpace()) {
                addSpace(syllables);
            }
        } else if (xml.isStartElement()) {
            const auto attributes = xml.attributes();
            QStringView role;
            for (const QXmlStreamAttribute &attribute : attributes) {
                if (attribute.name() == u"role") {
                    role = attribute.value();
                }
            }
            if (role == u"x-translation" || role == u"x-roman") {
                xml.skipCurrentElement();
            } else if (xml.name() == u"span" && attributes.hasAttribute(u"begin")) {
                const quint32 start = clockMs(attributes.value(u"begin"));
                const quint32 end = clockMs(attributes.value(u"end"));
                const QString text = xml.readElementText(QXmlStreamReader::IncludeChildElements);
                loose += text;
                if (!text.trimmed().isEmpty()) {
                    syllables.append({start, std::max(end, start + 1), text});
                } else {
                    addSpace(syllables);
                }
            } else {
                // a wrapper, such as the background voices'
                addSpace(syllables);
                readSpans(xml, syllables, loose);
            }
        }
    }
}

QString jsonString(const QJsonValue &value) { return value.toString(); }

} // namespace

std::optional<Lyrics> ttml(const QByteArray &document)
{
    QXmlStreamReader xml(document);
    QList<LyricLine> lines;
    QList<LyricLine> plain;
    bool body = false;
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement()) {
            continue;
        }
        if (xml.name() == u"body") {
            body = true;
        } else if (body && xml.name() == u"p") {
            const auto attributes = xml.attributes();
            const bool hasTime = attributes.hasAttribute(u"begin");
            LyricLine line;
            line.startTimeMs = clockMs(attributes.value(u"begin"));
            line.endTimeMs = clockMs(attributes.value(u"end"));
            QString loose;
            readSpans(xml, line.syllables, loose);
            line.words = loose.simplified();
            (hasTime ? lines : plain).append(line);
        }
    }
    if (xml.hasError()) {
        return std::nullopt;
    }
    if (!lines.isEmpty()) {
        return timed(std::move(lines));
    }
    plain.removeIf([](const LyricLine &line) { return line.words.isEmpty(); });
    if (plain.isEmpty()) {
        return std::nullopt;
    }
    Lyrics lyrics;
    lyrics.lines = plain;
    return lyrics;
}

std::optional<Lyrics> lyricsPlus(const QByteArray &json)
{
    const QJsonObject object = QJsonDocument::fromJson(json).object();
    const bool synced = object.value(u"type").toString() != u"None";
    QList<LyricLine> lines;
    for (const QJsonValue &value : object.value(u"lyrics").toArray()) {
        const QJsonObject source = value.toObject();
        LyricLine line;
        line.startTimeMs = quint32(source.value(u"time").toDouble());
        line.endTimeMs = line.startTimeMs + quint32(source.value(u"duration").toDouble());
        line.words = jsonString(source.value(u"text")).simplified();
        for (const QJsonValue &part : source.value(u"syllabus").toArray()) {
            const QJsonObject syllable = part.toObject();
            const quint32 start = quint32(syllable.value(u"time").toDouble());
            const QString text = syllable.value(u"text").toString();
            if (!text.isEmpty()) {
                line.syllables.append({start, start + quint32(syllable.value(u"duration").toDouble()), text});
            }
        }
        lines.append(line);
    }
    if (synced) {
        return timed(std::move(lines));
    }
    lines.removeIf([](const LyricLine &line) { return line.words.isEmpty(); });
    if (lines.isEmpty()) {
        return std::nullopt;
    }
    for (LyricLine &line : lines) {
        line = {0, 0, line.words};
    }
    Lyrics lyrics;
    lyrics.lines = lines;
    return lyrics;
}

namespace {

/// yrc and krc differ only in the brackets round a word's time and in what it
/// is counted from
std::optional<Lyrics> bracketed(const QString &text, const QRegularExpression &stamp, bool fromLine)
{
    static const QRegularExpression head(QStringLiteral(R"(^\[(\d+),(\d+)\](.*)$)"));
    QList<LyricLine> lines;
    for (const QString &raw : text.split(u'\n')) {
        const auto match = head.match(raw.trimmed());
        if (!match.hasMatch()) {
            continue;
        }
        LyricLine line;
        line.startTimeMs = match.captured(1).toUInt();
        line.endTimeMs = line.startTimeMs + match.captured(2).toUInt();
        const QString body = match.captured(3);
        QList<QRegularExpressionMatch> stamps;
        for (auto matches = stamp.globalMatch(body); matches.hasNext();) {
            stamps.append(matches.next());
        }
        for (qsizetype index = 0; index < stamps.size(); ++index) {
            const qsizetype from = stamps.at(index).capturedEnd();
            const qsizetype to = index + 1 < stamps.size() ? stamps.at(index + 1).capturedStart() : body.size();
            const quint32 start = stamps.at(index).captured(1).toUInt() + (fromLine ? line.startTimeMs : 0);
            const QString word = body.mid(from, to - from);
            if (!word.trimmed().isEmpty()) {
                line.syllables.append({start, start + stamps.at(index).captured(2).toUInt(), word});
            } else if (!line.syllables.isEmpty()) {
                line.syllables.last().text += word;
            }
        }
        if (stamps.isEmpty()) {
            line.words = body.simplified();
        }
        lines.append(line);
    }
    return timed(std::move(lines));
}

} // namespace

std::optional<Lyrics> yrc(const QString &text)
{
    static const QRegularExpression stamp(QStringLiteral(R"(\((\d+),(\d+),-?\d+\))"));
    return bracketed(text, stamp, false);
}

std::optional<Lyrics> krcText(const QString &text)
{
    static const QRegularExpression stamp(QStringLiteral(R"(<(\d+),(\d+),-?\d+>)"));
    return bracketed(text, stamp, true);
}

std::optional<Lyrics> krc(const QByteArray &base64)
{
    // the key every krc file is xored with
    static constexpr unsigned char key[] = {0x40, 0x47, 0x61, 0x77, 0x5e, 0x32, 0x74, 0x47,
                                            0x51, 0x36, 0x31, 0x2d, 0xce, 0xd2, 0x6e, 0x69};
    QByteArray data = QByteArray::fromBase64(base64);
    if (data.size() < 8 || data.size() > 512 * 1024 || !data.startsWith("krc1")) {
        return std::nullopt;
    }
    data.remove(0, 4);
    for (qsizetype index = 0; index < data.size(); ++index) {
        data[index] = char(data.at(index) ^ key[index % sizeof(key)]);
    }
    // qUncompress wants a big endian guess at the size ahead of the zlib stream
    const quint32 guess = quint32(data.size()) * 4;
    QByteArray sized;
    for (int shift = 24; shift >= 0; shift -= 8) {
        sized.append(char((guess >> shift) & 0xff));
    }
    const QByteArray text = qUncompress(sized + data);
    return text.isEmpty() ? std::nullopt : krcText(QString::fromUtf8(text));
}

std::optional<Lyrics> richsync(const QByteArray &json)
{
    QList<LyricLine> lines;
    for (const QJsonValue &value : QJsonDocument::fromJson(json).array()) {
        const QJsonObject source = value.toObject();
        const double begin = source.value(u"ts").toDouble();
        LyricLine line;
        line.startTimeMs = quint32(std::llround(begin * 1000));
        line.endTimeMs = quint32(std::llround(source.value(u"te").toDouble() * 1000));
        line.words = source.value(u"x").toString().simplified();
        const QJsonArray parts = source.value(u"l").toArray();
        for (qsizetype index = 0; index < parts.size(); ++index) {
            const QJsonObject part = parts.at(index).toObject();
            const QString text = part.value(u"c").toString();
            if (text.trimmed().isEmpty()) {
                addSpace(line.syllables);
                continue;
            }
            const quint32 start = quint32(std::llround((begin + part.value(u"o").toDouble()) * 1000));
            const quint32 end = index + 1 < parts.size()
                ? quint32(std::llround((begin + parts.at(index + 1).toObject().value(u"o").toDouble()) * 1000))
                : line.endTimeMs;
            line.syllables.append({start, std::max(end, start + 1), text});
        }
        lines.append(line);
    }
    return timed(std::move(lines));
}

} // namespace swiftify::lyricsformats
