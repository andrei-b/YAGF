#include "tesseractscripts.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QXmlStreamReader>
#include <algorithm>

namespace yagf::processing {
namespace {

using core::ScriptPosition;

struct Glyph {
    QRect box;
    int start;
    int length;
    std::optional<ScriptPosition> position;
    int word = -1;
};

double median(QVector<int> &values)
{
    std::ranges::sort(values);
    const auto mid = values.size() / 2;
    return (double(values[mid]) + values[(values.size() - 1) / 2]) / 2;
}

// Any three consecutive letters covering the candidate count as part of a word.
bool inLetterRun(QStringView word, int index)
{
    if (!word[index].isLetter()) return false;
    int first = index, last = index;
    while (first > 0 && index - first < 2 && word[first - 1].isLetter()) --first;
    while (last + 1 < word.size() && last - first < 2 && word[last + 1].isLetter()) ++last;
    return last - first >= 2;
}

std::optional<ScriptPosition> inferPosition(const QVector<Glyph> &line, int i, const core::OcrPage &page)
{
    const auto &glyph = line[i];
    if (!i || glyph.length != 1) return {};
    const auto &word = page.words[glyph.word].text;
    const auto ch = word[glyph.start];
    if (ch == '.' || ch.isSurrogate()) return {};

    // Use local medians so skew, tall capitals and a few scripts don't move the whole line.
    QVector<int> heights, bottoms;
    for (int j = std::max(0, i - 12); j <= std::min(int(line.size()) - 1, i + 12); ++j) {
        const auto &other = line[j];
        if (j == i || other.length != 1 || !page.words[other.word].text[other.start].isLetterOrNumber()) continue;
        heights.append(other.box.height());
        bottoms.append(other.box.bottom() + 1);
    }
    if (heights.isEmpty()) return {};
    const double height = median(heights);
    const double baseline = median(bottoms);
    const auto &box = glyph.box;
    const auto &previous = line[i - 1].box;
    const double gap = (box.left() - previous.right() - 1) / height;
    const double size = box.height() / height;
    if (gap < -0.25 || gap > 0.45 || size < 0.35) return {};
    const double top = (box.top() - baseline) / height;
    const double bottom = (box.bottom() + 1 - baseline) / height;
    const bool lowered = size <= 0.95 && bottom >= 0.20 && top >= -0.60;

    // Tesseract often reads a lowered letter as a wide comma or a dotted i as
    // a semicolon. Leave punctuation following an exponent on the baseline.
    if (ch == ',' || ch == ';') {
        if (previous.bottom() + 1 <= baseline - 0.45 * height) return {};
        const double width = box.width() / height;
        if (ch == ',' && (!lowered || width < 0.42 || box.width() < 0.65 * box.height())) return {};
        if (ch == ';' && gap <= 0.22 && width >= 0.30 && size <= 1.05 &&
            top >= -0.75 && bottom >= 0.20) return ScriptPosition::Subscript;
    }
    if (lowered) return ScriptPosition::Subscript;
    if (size <= 0.95 && bottom <= -0.45 && top <= -1.10 && !inLetterRun(word, glyph.start))
        return ScriptPosition::Superscript;
    return {};
}

void markLine(core::OcrPage &page, const QVector<Glyph> &line, bool infer)
{
    for (int i = 0; i < line.size(); ++i) {
        const auto &glyph = line[i];
        auto position = glyph.position;
        if (!position && infer) position = inferPosition(line, i, page);
        if (!position) continue;
        auto &word = page.words[glyph.word];
        const auto &box = glyph.box;
        const double w = word.bounds.width(), h = word.bounds.height();
        word.scripts.append({glyph.start, glyph.length,
                             {(box.x() - word.bounds.x()) / w, (box.y() - word.bounds.y()) / h,
                              box.width() / w, box.height() / h}, *position});
    }
}

QRect hocrBox(QStringView title, QStringView name)
{
    if (!title.startsWith(name)) return {};
    const auto values = title.sliced(name.size()).toString().section(';', 0, 0).split(' ', Qt::SkipEmptyParts);
    if (values.size() != 4) return {};
    int edges[4];
    for (int i = 0; i < 4; ++i) {
        bool ok = false;
        edges[i] = values[i].toInt(&ok);
        if (!ok || edges[i] < 0) return {};
    }
    return {edges[0], edges[1], edges[2] - edges[0], edges[3] - edges[1]};
}

} // namespace

// Join by bounds and full transcription. Both renderers use the same recognition run.
bool applyHocrScripts(core::OcrPage &page, QIODevice &input, bool infer)
{
    QMultiHash<QPoint, int> byOrigin;
    for (int i = 0; i < page.words.size(); ++i) byOrigin.insert(page.words[i].bounds.topLeft(), i);
    QXmlStreamReader xml(&input);
    int depth = 0, wordDepth = -1, glyphDepth = -1;
    QRect wordBox, glyphBox;
    QString text, glyphText;
    std::optional<core::ScriptPosition> position;
    QVector<Glyph> glyphs;
    QVector<QVector<Glyph>> found(page.words.size());
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement()) {
            ++depth;
            const auto attrs = xml.attributes();
            const auto cls = attrs.value("class");
            if (cls == u"ocrx_word") {
                wordDepth = depth;
                wordBox = hocrBox(attrs.value("title"), u"bbox ");
                text.clear();
                glyphs.clear();
            } else if (wordDepth >= 0 && cls == u"ocrx_cinfo" &&
                       attrs.value("title").startsWith(u"x_bboxes ")) {
                glyphDepth = depth;
                glyphBox = hocrBox(attrs.value("title"), u"x_bboxes ");
                glyphText.clear();
                position.reset();
            } else if (glyphDepth >= 0 && xml.name() == u"sub") {
                position = core::ScriptPosition::Subscript;
            } else if (glyphDepth >= 0 && xml.name() == u"sup") {
                position = core::ScriptPosition::Superscript;
            }
        } else if (xml.isCharacters() && glyphDepth >= 0) {
            glyphText.append(xml.text());
        } else if (xml.isEndElement()) {
            if (depth == glyphDepth) {
                if (!glyphText.isEmpty() && !glyphBox.isEmpty() && wordBox.contains(glyphBox))
                    glyphs.append({glyphBox, int(text.size()), int(glyphText.size()), position});
                text += glyphText;
                glyphDepth = -1;
            }
            if (depth == wordDepth) {
                if (!glyphs.isEmpty()) {
                    for (int i : byOrigin.values(wordBox.topLeft())) {
                        if (page.words[i].bounds == wordBox && page.words[i].originalText == text) {
                            for (auto &glyph : glyphs) glyph.word = i;
                            found[i] = glyphs;
                            break;
                        }
                    }
                }
                wordDepth = -1;
            }
            --depth;
        }
    }
    if (xml.hasError()) return false;
    QVector<Glyph> line;
    for (int i = 0; i < page.words.size(); ++i) {
        const auto &word = page.words.at(i);
        if (i > 0) {
            const auto &previous = page.words.at(i - 1);
            if (previous.block != word.block || previous.paragraph != word.paragraph || previous.line != word.line) {
                markLine(page, line, infer);
                line.clear();
            }
        }
        line += found[i];
    }
    markLine(page, line, infer);
    return true;
}

namespace {
QImage paddedGlyph(const QImage &image, const QRect &box)
{
    if (box.isEmpty() || box.width() > 5.0 * box.height()) return {};
    const auto crop = image.copy(box).convertToFormat(QImage::Format_Grayscale8);
    int ink = 0;
    for (int y = 0; y < crop.height(); ++y) {
        const auto *pixels = crop.constScanLine(y);
        ink += std::count_if(pixels, pixels + crop.width(), [](uchar v) { return v < 160; });
    }
    if (ink < 0.10 * crop.width() * crop.height()) return {};
    const auto scaled = crop.scaledToHeight(42, Qt::SmoothTransformation).convertToFormat(QImage::Format_Grayscale8);
    if (scaled.isNull()) return {};
    constexpr int pad = 18;
    QImage padded(scaled.size() + QSize(2 * pad, 2 * pad), QImage::Format_Grayscale8);
    padded.fill(Qt::white);
    for (int y = 0; y < scaled.height(); ++y)
        std::copy_n(scaled.constScanLine(y), scaled.width(), padded.scanLine(pad + y) + pad);
    return padded;
}

// Empty pages can disappear from text output. Require a numbered TSV page for every crop.
QStringList batchReadings(const QByteArray &tsv, int count)
{
    QStringList readings;
    for (const auto &row : QString::fromUtf8(tsv).split('\n')) {
        const auto fields = row.split('\t');
        if (fields.first() != "1" && fields.first() != "5") continue;
        if (fields.size() != 12) return {};
        const int page = fields[1].toInt();
        if (fields.first() == "1") {
            if (page != readings.size() + 1 || page > count) return {};
            readings.append(QString());
        } else {
            if (page <= 0 || page != readings.size()) return {};
            readings.last() += fields.last().trimmed();
        }
    }
    return readings;
}
} // namespace

bool rereadScripts(core::OcrPage &page, const QImage &image, const QString &executable,
                   const QString &directory, const QProcessEnvironment &environment,
                   const std::function<bool()> &interrupted)
{
    struct Target { int word, start; };
    QVector<Target> targets;
    const QDir dir(directory);
    QByteArray files;
    for (int i = 0; i < page.words.size(); ++i) {
        const auto &word = page.words.at(i);
        for (const auto &glyph : word.scripts) {
            if (interrupted()) return false;
            if (glyph.length != 1 || word.text[glyph.start].isSurrogate()) continue;
            const auto crop = paddedGlyph(image, glyph.imageBox(word.bounds).toRect());
            if (crop.isNull()) continue;
            const auto name = QStringLiteral("script-%1.png").arg(targets.size());
            if (!crop.save(dir.filePath(name))) return false;
            files += name.toLatin1() + '\n';
            targets.append({i, glyph.start});
        }
    }
    if (targets.isEmpty()) return true;
    QFile list(dir.filePath("scripts.txt"));
    if (!list.open(QIODevice::WriteOnly) || list.write(files) != files.size() || !list.flush()) return false;
    list.close();

    QProcess reader;
    reader.setWorkingDirectory(directory);
    reader.setProcessEnvironment(environment);
    reader.start(executable, {"scripts.txt", "stdout", "-l", page.language, "--psm", "10",
                              "-c", "tessedit_create_tsv=1"});
    QElapsedTimer timer;
    timer.start();
    while (!reader.waitForFinished(50) && reader.state() != QProcess::NotRunning) {
        if (interrupted() || timer.elapsed() >= 30000) {
            reader.kill();
            reader.waitForFinished();
            return false;
        }
    }
    if (reader.error() == QProcess::FailedToStart || reader.exitStatus() != QProcess::NormalExit ||
        reader.exitCode() != 0 || interrupted()) return false;
    const auto readings = batchReadings(reader.readAllStandardOutput(), targets.size());
    if (readings.size() != targets.size()) return false;
    for (int i = 0; i < targets.size(); ++i) {
        const auto &text = readings[i];
        if (text.size() != 1 || !text[0].isLetterOrNumber() || text[0].unicode() > 127) continue;
        const auto [index, start] = targets[i];
        auto &word = page.words[index];
        word.originalText[start] = text[0];
        word.text[start] = text[0];
    }
    return true;
}

} // namespace yagf::processing
