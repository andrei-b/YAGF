#include "tesseractscripts.h"
#include "formulagrowth.h"
#include "inlinesymbols.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QXmlStreamReader>
#include <algorithm>
#include <utility>

namespace yagf::processing {
namespace {

using core::ScriptPosition;

struct Glyph {
    QRect box;
    int start;
    int length;
    std::optional<ScriptPosition> position;
    int word = -1;
    bool alphanumeric = false;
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

struct LineScale {
    double height, baseline, midline;
    int count;
};

// Use nearby letters and digits so headings, skew and isolated descenders do
// not set the scale for the entire paragraph.
LineScale lineScale(const QVector<Glyph> &line, int i, bool excludeWord)
{
    QVector<int> heights, bottoms, centers;
    for (int j = std::max(0, i - 12); j <= std::min(int(line.size()) - 1, i + 12); ++j) {
        const auto &other = line[j];
        if (j == i || (excludeWord && other.word == line[i].word) || other.position || !other.alphanumeric) continue;
        heights.append(other.box.height());
        bottoms.append(other.box.bottom() + 1);
        // Twice the center preserves half-pixel offsets in small type.
        centers.append(other.box.top() + other.box.bottom() + 1);
    }
    if (heights.isEmpty()) return {};
    return {median(heights), median(bottoms), median(centers) / 2, int(heights.size())};
}

core::ScriptGlyph scriptBox(int start, int length, QRect box, QRect word, ScriptPosition position)
{
    return {start, length, {(box.x() - word.x()) / double(word.width()), (box.y() - word.y()) / double(word.height()),
                            box.width() / double(word.width()), box.height() / double(word.height())}, position};
}

// A short mathematical token can have overlapping hOCR boxes. Measure the
// printed base and its neighbor independently, using prose for the baseline.
void refinePair(core::OcrPage &page, const QVector<Glyph> &line, int first, int end, const QImage &gray)
{
    auto &word = page.words[line[first].word];
    const auto &text = word.text;
    if (word.reviewed || word.layoutBlock || text != word.originalText || text.size() < 2 ||
        text.size() > 6 || end-first != text.size()) return;
    for (int i = first; i < end; ++i)
        if (line[i].position || line[i].length != 1) return;
    const int baseIndex = QStringLiteral("|([").contains(text.front()) ? 1 : 0;
    const int index = baseIndex + 1;
    if (index >= text.size() || !text[baseIndex].isLetter() || QStringLiteral(".,:|)]").contains(text[index])) return;
    // A single index between two vertical bars can have two overlapping OCR boxes.
    const bool doubled = text.size() == 5 && text.front() == '|' && text.back() == '|' &&
        text[2].isLetterOrNumber() && text[3].isLetterOrNumber() &&
        line[first+2].box.intersects(line[first+3].box);
    for (int i = index + 1 + int(doubled); i < text.size(); ++i)
        if (!QStringLiteral("|,.;:)]").contains(text[i])) return;
    const auto [em, baseline, midline, count] = lineScale(line, first+index, true);
    if (count < 3 || em < 6 || em > 180 || word.bounds.width() > 6*em || word.bounds.height() > 3*em) return;
    const int pad = qRound(.7*em);
    const auto area = word.bounds.adjusted(-pad,-2,pad,2) & gray.rect();
    const auto boxes = inkComponents(gray, area);
    const auto expected = line[first+baseIndex].box;
    QRect base;
    for (const auto &box : boxes) {
        if (box.height() < .78*em || box.height() > 1.7*em || box.width() < .3*box.height() ||
            std::abs(box.bottom()+1-baseline) > .18*em || !box.intersects(expected) ||
            box.top() >= midline || box.bottom()+1 <= midline ||
            std::abs(box.left()-expected.left()) > .65*em) continue;
        if (base.isEmpty() || (box & expected).width() > (base & expected).width()) base = box;
    }
    if (base.isEmpty()) return;
    const double h = base.height();
    QRect lower, upper;
    for (const auto &box : boxes) {
        const double gap = box.left() - base.right() - 1;
        if (gap < -.12*h || gap > .32*h || box.height() < .37*h || box.height() > .81*h ||
            box.width() < .18*h || box.width() > .94*h || box.width() > 1.6*box.height() ||
            box.right() == area.right()) continue;
        const double centerOffset = (box.y() + box.height() / 2. - midline) / em;
        const double shift = (box.bottom() - base.bottom()) / h;
        if (centerOffset >= .20 && shift >= .12 && shift <= .49 && box.top() >= base.top()+.35*h &&
            box.bottom()+1 >= baseline+.12*em) {
            if (!lower.isEmpty()) return;
            lower = box;
        }
        if (centerOffset <= -.20 && shift <= -.38 && shift >= -.85 && box.bottom()+1 <= baseline-.36*em &&
            box.top() <= base.top()+.06*h) {
            if (!upper.isEmpty()) return;
            upper = box;
        }
    }
    if (lower.isEmpty() && upper.isEmpty()) return;
    const bool paired = !lower.isEmpty() && !upper.isEmpty();
    // A prime and a subscript often occupy one OCR character slot.
    if (paired) {
        if (upper.width() > .36*h || upper.height() > .63*h ||
            upper.right() < lower.left() || upper.left() > lower.right()) return;
        // Require a stroke slanting up to the right, so a stacked digit
        // or a vertical stroke is not silently converted to a prime.
        const int trim = upper.height() * 2 / 3;
        const QRect tip = inkBox(gray, upper.adjusted(0, 0, 0, -trim));
        const QRect foot = inkBox(gray, upper.adjusted(0, trim, 0, 0));
        if (tip.isEmpty() || foot.isEmpty() || tip.center().x() <= foot.center().x()) return;
    }
    if (lower.isEmpty() && upper.top() > base.top()-.08*h) return;
    QRect script = lower.isEmpty() ? upper : lower;
    if (doubled && (paired || !lower.contains(line[first+3].box.center()) ||
        std::ranges::any_of(boxes, [&](QRect b) {
            return b.left() > base.right() && b.right() < line[end-1].box.left() && b != script && b.height() >= .35*h;
        }))) return;
    // The dot on an italic i may occupy just one row in a low-DPI scan.
    if (!paired && !lower.isEmpty() && lower.height() <= .55*h && QStringLiteral("ij;").contains(text[index])) {
        for (const auto &dot : boxes) {
            if (dot.height() <= .21*h && dot.width() <= .25*h && dot.bottom() < lower.top()-1 &&
                lower.top()-dot.bottom() <= .26*h && dot.center().x() >= lower.left() &&
                dot.center().x() <= lower.right()) {
                script |= dot;
                break;
            }
        }
    }
    if (script.width() < .26*h && script.height() < .52*h && !paired &&
        !QStringLiteral("ij;").contains(text[index])) return;
    // Do not extend into a separate word, even if its first letter is small.
    if (!word.bounds.contains(script) && end < line.size() && line[end].box.left() <= script.right()) return;
    const QRect bounds = word.bounds | base | script | upper;
    if (bounds != word.bounds && word.sourceBoxes.size() > 1) return;
    if (word.bounds != bounds) {
        word.bounds = bounds;
        if (!word.sourceBoxes.isEmpty()) word.sourceBoxes = {bounds};
    }
    if (doubled) {
        word.text.remove(index,1);
        word.originalText = word.text;
    }
    if (script != lower && !lower.isEmpty()) {
        word.text[index] = 'i';
        word.originalText = word.text;
    }
    if (paired) {
        word.text.insert(index,QChar(0x2032));
        word.originalText = word.text;
    }
    word.scripts = {scriptBox(index + int(paired), 1, script, bounds,
                              lower.isEmpty() ? ScriptPosition::Superscript : ScriptPosition::Subscript)};
}

std::optional<ScriptPosition> inferPosition(const QVector<Glyph> &line, int i, const core::OcrPage &page)
{
    const auto &glyph = line[i];
    if (!i || glyph.length != 1) return {};
    const auto &word = page.words[glyph.word].text;
    const auto ch = word[glyph.start];
    if (ch == '.' || ch.isSurrogate()) return {};
    // The final OCR box in an abbreviation such as "Math.," can span both
    // punctuation marks. Its width alone then looks like a lowered letter.
    if (ch == ',' && glyph.start > 0 && word[glyph.start - 1] == '.') return {};
    // Apostrophes in prose are naturally raised. Keep a possible prime
    // after a single variable eligible for the geometry checks below.
    if (ch == QChar(0x2019) || ch == QChar(0x27) || ch == QChar(0x201d)) {
        const int start = glyph.start;
        if (start >= 2 && word[start - 1].isLetter() && word[start - 2].isLetter()) return {};
        if (start > 0 && start + 1 < word.size() && word[start - 1].isLetter() &&
            word[start + 1].isLetter()) return {};
    }

    const auto [height, baseline, midline, count] = lineScale(line, i, false);
    if (!count) return {};
    const auto &box = glyph.box;
    const auto &previous = line[i - 1].box;
    const double gap = (box.left() - previous.right() - 1) / height;
    const double size = box.height() / height;
    if (gap < -0.25 || gap > 0.45) return {};
    const double top = (box.top() - baseline) / height;
    const double bottom = (box.bottom() + 1 - baseline) / height;
    const double centerOffset = (box.y() + box.height() / 2. - midline) / height;
    if (ch=='*' && glyph.start==1 && word.front().isLetter() && size>=.20 && size<=.75 &&
        box.width()>=.24*height && box.width()<=1.65*box.height() &&
        centerOffset<=-.25 && bottom<=-.45 && box.left()>=previous.right()-.15*height)
        return ScriptPosition::Superscript;
    if (size < .35) return {};
    const bool lowered = centerOffset >= .20 && size <= 0.95 && bottom >= 0.20 && top >= -0.60;

    // Tesseract often reads a lowered letter as a wide comma or a dotted i as
    // a semicolon. Leave punctuation following an exponent on the baseline.
    if (ch == ',' || ch == ';') {
        if (previous.bottom() + 1 <= baseline - 0.45 * height) return {};
        const double width = box.width() / height;
        if (ch == ',' && (!lowered || width < 0.42 || box.width() < 0.65 * box.height())) return {};
        if (ch == ';' && centerOffset >= .20 && gap <= 0.22 && width >= 0.30 && size <= 1.05 &&
            top >= -0.75 && bottom >= 0.20) return ScriptPosition::Subscript;
    }
    // A normal-sized descender inside a word should not be reread in isolation.
    if (lowered && !(size > .82 && inLetterRun(word, glyph.start))) return ScriptPosition::Subscript;
    if (centerOffset <= -.20 && size <= 0.95 && bottom <= -0.45 && top <= -1.10 && !inLetterRun(word, glyph.start))
        return ScriptPosition::Superscript;
    return {};
}

// A script expression can include a thin sign and touching characters.
// Group its entire transcription before the isolated-glyph reread stage.
void refineRun(core::OcrPage &page, const QVector<Glyph> &line, int first, int end, const QImage &gray)
{
    auto &word = page.words[line[first].word];
    if (word.text.size()<2 || word.text.size()>8 || end-first!=word.text.size() || !word.text.front().isLetter() ||
        word.sourceBoxes.size()>1) return;
    for (int j=first; j<end; ++j) if (line[j].position || line[j].length!=1) return;
    const auto scale = lineScale(line,first,true);
    if (scale.count<3) return;
    const auto symbol = measureInlineSymbol(gray,word,scale.height,scale.baseline,scale.midline);
    const int count = symbol.run.size();
    const bool stacked = !symbol.stackedLower.isEmpty();
    const int start = stacked ? 2 : 1;
    const int length = word.text.size()-start-symbol.suffix.size();
    const bool star = length==1 && word.text[start]=='*' && symbol.position==ScriptPosition::Superscript;
    if (!count || length<count || length>count+1 || (count==1 && symbol.dotted<0 && !star && !stacked) ||
        (count==1 && length!=1)) return;
    QRect ink;
    for (auto part : symbol.run) ink |= part;
    if (!word.bounds.contains(ink) || !word.bounds.intersects(symbol.base)) return;
    for (int j=start; j<start+length; ++j)
        if (!star && !word.text[j].isLetterOrNumber() && !QStringLiteral(";,−-+").contains(word.text[j])) return;
    if (stacked && (!word.bounds.contains(symbol.stackedLower) || !word.text[1].isLetterOrNumber() ||
        !line[first+1].box.intersects(symbol.stackedLower) || !line[first+2].box.intersects(ink))) return;
    if (symbol.position==ScriptPosition::Superscript && symbol.minus) {
        const auto sign = std::ranges::find_if(symbol.run,[](QRect b){return b.width()>=3*b.height();});
        if (sign==symbol.run.end() || count!=length) return;
        const auto signIndex = start + (sign-symbol.run.begin());
        if (!QStringLiteral("-−").contains(word.text[signIndex])) return;
    }
    if (!stacked && symbol.dotted>=0 && count==length &&
        QStringLiteral(";,it").contains(word.text[symbol.dotted+1])) {
        word.text[symbol.dotted+1] = 'i';
        word.originalText = word.text;
    }
    word.scripts.clear();
    if (stacked) word.scripts.append(scriptBox(1,1,symbol.stackedLower,word.bounds,ScriptPosition::Subscript));
    word.scripts.append(scriptBox(start,length,ink,word.bounds,symbol.position));
}

void markLine(core::OcrPage &page, const QVector<Glyph> &line, bool infer, const QImage &gray)
{
    for (int i = 0; i < line.size(); ++i) {
        const auto &glyph = line[i];
        auto position = glyph.position;
        auto &word = page.words[glyph.word];
        if (word.reviewed || word.text != word.originalText) continue;
        if (!position && infer) position = inferPosition(line, i, page);
        if (!position) continue;
        word.scripts.append(scriptBox(glyph.start, glyph.length, glyph.box, word.bounds, *position));
    }
    if (!infer || gray.isNull()) return;
    // Keep an elevated minus with its exponent, even if OCR called it a dash.
    for (int i = 1; i < line.size(); ++i) {
        const auto &sign = line[i-1];
        const auto &digit = line[i];
        if (digit.word != sign.word || sign.length != 1 || sign.position || digit.start != sign.start+1) continue;
        auto &word = page.words[digit.word];
        if (word.reviewed || word.text != word.originalText || !QStringLiteral("-−—–").contains(word.text[sign.start]) ||
            std::ranges::find(word.scripts, sign.start, &core::ScriptGlyph::start) != word.scripts.end()) continue;
        const auto raised = std::ranges::find(word.scripts, digit.start, &core::ScriptGlyph::start);
        if (raised == word.scripts.end() || raised->position != ScriptPosition::Superscript ||
            sign.box.width() < 3*sign.box.height() || sign.box.width() < .45*digit.box.height() ||
            std::abs(sign.box.center().y()-digit.box.center().y()) > .25*digit.box.height()) continue;
        word.text[sign.start] = word.originalText[sign.start] = QChar(0x2212);
        word.scripts.insert(raised, scriptBox(sign.start, 1, sign.box, word.bounds, ScriptPosition::Superscript));
    }
    for (int first = 0; first < line.size();) {
        int end = first + 1;
        while (end < line.size() && line[end].word == line[first].word) ++end;
        refinePair(page, line, first, end, gray);
        refineRun(page, line, first, end, gray);
        first = end;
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
bool applyHocrScripts(core::OcrPage &page, QIODevice &input, bool infer, const QImage *image)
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
                            for (auto &glyph : glyphs) {
                                glyph.word = i;
                                glyph.alphanumeric = glyph.length == 1 && text[glyph.start].isLetterOrNumber();
                            }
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
    const QImage gray = infer && image ? image->convertToFormat(QImage::Format_Grayscale8) : QImage{};
    QVector<Glyph> line;
    for (int i = 0; i < page.words.size(); ++i) {
        const auto &word = page.words.at(i);
        if (i > 0) {
            const auto &previous = page.words.at(i - 1);
            if (previous.block != word.block || previous.paragraph != word.paragraph || previous.line != word.line) {
                markLine(page, line, infer, gray);
                line.clear();
            }
        }
        line += found[i];
    }
    markLine(page, line, infer, gray);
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
    // Excessive magnification can turn a narrow digit into a vertical bar.
    const int height = box.height() <= 10 && box.width() * 2 < box.height() ? 32 : 42;
    const auto scaled = crop.scaledToHeight(height, Qt::SmoothTransformation).convertToFormat(QImage::Format_Grayscale8);
    if (scaled.isNull()) return {};
    constexpr int pad = 18;
    QImage padded(scaled.size() + QSize(2 * pad, 2 * pad), QImage::Format_Grayscale8);
    padded.fill(Qt::white);
    for (int y = 0; y < scaled.height(); ++y)
        std::copy_n(scaled.constScanLine(y), scaled.width(), padded.scanLine(pad + y) + pad);
    return padded;
}

// Look for a minus and a raised digit above the same base's lower index.
// Tesseract can omit the pair entirely or put the digit on the next word.
struct Exponent {
    QRect minus, digit;
    bool shared = false;
};

Exponent negativeExponent(const core::OcrWord &word, const core::OcrWord &next, const QImage &gray)
{
    if (word.scripts.size() != 1 || word.scripts.first().position != ScriptPosition::Subscript ||
        word.scripts.first().start != word.text.size()-1 || word.sourceBoxes.size() > 1 ||
        next.reviewed || next.layoutBlock || next.line != word.line || next.paragraph != word.paragraph ||
        next.block != word.block || next.text != next.originalText || next.bounds.left() <= word.bounds.right()) return {};
    const auto index = word.scripts.first().imageBox(word.bounds).toRect();
    const int h = index.height();
    if (h < 5 || h > 100) return {};
    const QRect search(index.x()-h/2, index.y()-2*h, 3*h, 2*h);
    const auto boxes = inkComponents(gray, search);
    QRect minus, digit;
    for (const auto &box : boxes) {
        if (box.width() >= .65*h && box.width() <= 1.4*h && box.width() >= 4*box.height() &&
            box.left() <= index.center().x() && box.left() >= index.left()-.2*h &&
            box.bottom() < index.top()-.35*h && box.top() >= index.top()-1.25*h)
            minus = box;
    }
    if (minus.isEmpty()) return {};
    for (const auto &box : boxes) {
        const int gap = box.left()-minus.right()-1;
        if (gap < 0 || gap > .45*h || box.height() < .72*h || box.height() > 1.25*h ||
            box.width() > .85*h || std::abs(box.center().y()-minus.center().y()) > .25*h ||
            box.right() == search.right() || box.top() == search.top() || box.bottom() == search.bottom()) continue;
        if (!digit.isEmpty()) return {};
        digit = box;
    }
    if (digit.isEmpty()) return {};
    const bool shared = next.bounds.intersects(digit);
    if (shared && (next.text.size() < 2 || next.scripts.size() != 1 || next.scripts[0].start != 0 ||
        next.scripts[0].length != 1 || next.scripts[0].position != ScriptPosition::Superscript ||
        !next.scripts[0].imageBox(next.bounds).contains(digit.center()) || next.sourceBoxes.size() > 1)) return {};
    return {minus, digit, shared};
}

// In small print a raised digit can touch a slanted capital. Split only
// at a thin bridge above the body midline. A real question mark has ink
// down to the baseline on the right, usually a separate dot.
QRect touchingPower(const QImage &gray, QRect bounds)
{
    const auto parts = inkComponents(gray,bounds);
    if (parts.isEmpty() || parts.size()>2) return {};
    const QRect body = *std::ranges::max_element(parts,{},&QRect::height);
    const int h = body.height();
    if (h<12 || h>180 || body.width()<.85*h || body.width()>1.75*h ||
        body.left()!=bounds.left() || body.height()<.85*bounds.height()) return {};
    for (QRect other : parts)
        if (other!=body && (other.left()<=body.right() || other.width()>.28*h || other.height()>.3*h)) return {};
    for (int x=body.right()-qRound(.28*h); x>=body.left()+qRound(.48*h); --x) {
        const auto bridge = inkBox(gray,{x,body.top(),1,h});
        if (bridge.isEmpty() || bridge.height()>.12*h || bridge.bottom()>body.top()+.38*h) continue;
        const auto left = inkBox(gray,{body.left(),body.top(),x-body.left(),h});
        const auto right = inkBox(gray,{x,body.top(),body.right()-x+1,h});
        if (left.height()<.69*h || left.top()<right.top()+.10*h || right.height()<.40*h ||
            right.height()>.67*h || right.width()>.65*h || right.bottom()>body.bottom()-.32*h) continue;
        return right;
    }
    return {};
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
    struct Target { int word, start; Exponent exponent; QRect touching = {}; };
    QVector<Target> targets;
    const QDir dir(directory);
    QByteArray files;
    const auto queue = [&](QRect box, Target target) {
        const auto crop = paddedGlyph(image, box);
        if (crop.isNull()) return true;
        const auto name = QStringLiteral("script-%1.png").arg(targets.size());
        if (!crop.save(dir.filePath(name))) return false;
        files += name.toLatin1() + '\n';
        targets.append(target);
        return true;
    };
    QImage gray;
    for (int i = 0; i < page.words.size(); ++i) {
        const auto &word = page.words.at(i);
        if (word.reviewed || word.text != word.originalText) continue;
        if (word.scripts.isEmpty() && !word.layoutBlock && word.text.size()>=2 && word.text.size()<=3 &&
            word.text[0].isUpper() && word.text[1]=='?' &&
            (word.text.size()==2 || QStringLiteral(".,").contains(word.text[2])) &&
            word.bounds.width()<=360 && word.bounds.height()<=200) {
            if (gray.isNull()) gray = image.convertToFormat(QImage::Format_Grayscale8);
            const auto ink = touchingPower(gray,word.bounds);
            if (!ink.isEmpty() && !queue(ink,{i,1,{},ink})) return false;
        }
        for (const auto &glyph : word.scripts) {
            if (interrupted()) return false;
            if (glyph.length != 1 || word.text[glyph.start].isSurrogate()) continue;
            const auto box = glyph.imageBox(word.bounds).toRect();
            if (word.text[glyph.start] == 'i' && glyph.position == ScriptPosition::Subscript) {
                const auto parts = inkComponents(image.copy(box).convertToFormat(QImage::Format_Grayscale8),
                                                 QRect(QPoint(),box.size()));
                if (parts.size() == 2 && !parts[0].intersects(parts[1]) &&
                    std::min(parts[0].height(), parts[1].height()) <= .3*box.height()) continue;
            }
            // Tesseract also uses '*' for damaged digits. Only protect
            // compact stars high above the body of a single variable.
            if (word.text[glyph.start]=='*' && glyph.position==ScriptPosition::Superscript &&
                glyph.start==1 && word.text.front().isLetter() && box.width()<=1.25*box.height() &&
                box.height()<=.42*word.bounds.height() && box.top()<=word.bounds.top()+.1*word.bounds.height()) continue;
            if (word.text[glyph.start] != QChar(0x2212) && !queue(box, {i, glyph.start, {}})) return false;
        }
        if (!word.scripts.isEmpty() && i+1 < page.words.size()) {
            if (gray.isNull()) gray = image.convertToFormat(QImage::Format_Grayscale8);
            const auto exponent = negativeExponent(word, page.words.at(i+1), gray);
            if (!exponent.digit.isEmpty() && !queue(exponent.digit, {i, -1, exponent})) return false;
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
        const auto &[index, start, exponent, touching] = targets[i];
        auto &word = page.words[index];
        if (!touching.isEmpty()) {
            if (!text[0].isDigit() || !word.scripts.isEmpty()) continue;
            word.scripts.append(scriptBox(start,1,touching,word.bounds,ScriptPosition::Superscript));
        }
        if (start < 0) {
            if (!text[0].isDigit()) continue;
            const auto sub = word.scripts.first().imageBox(word.bounds).toRect();
            const auto raised = exponent.minus | exponent.digit;
            if (exponent.shared) {
                auto &next = page.words[index+1];
                QRect rest = next.bounds;
                rest.setLeft(exponent.digit.right()+1);
                const auto remaining = inkBox(gray, rest);
                if (remaining.isEmpty()) continue;
                next.bounds = remaining;
                if (!next.sourceBoxes.isEmpty()) next.sourceBoxes = {remaining};
                next.text.remove(0,1);
                next.originalText = next.text;
                next.scripts.clear();
            }
            word.bounds |= raised;
            if (!word.sourceBoxes.isEmpty()) word.sourceBoxes = {word.bounds};
            word.scripts[0] = scriptBox(word.scripts[0].start, 1, sub, word.bounds, ScriptPosition::Subscript);
            word.scripts.append(scriptBox(int(word.text.size()), 2, raised, word.bounds, ScriptPosition::Superscript));
            word.text += QChar(0x2212) + text;
            word.originalText = word.text;
            continue;
        }
        if (word.scripts.isEmpty()) continue;
        // A single enlarged crop loses the size cue for c/C and
        // similar pairs. Keep a confident lowercase reading when the
        // neighboring subscript letter has the same height.
        if (word.confidence>=85 && word.text[start].isLower() && word.text[start].toUpper()==text[0]) {
            const auto &scripts=std::as_const(word.scripts);
            const auto current=std::ranges::find(scripts,start,&core::ScriptGlyph::start);
            if (current!=scripts.end() && current->position==ScriptPosition::Subscript &&
                std::ranges::any_of(scripts,[&](const auto &other) {
                    return other.position==current->position && other.length==1 &&
                        std::abs(other.start-start)==1 && word.text[other.start].isLower() &&
                        std::abs(other.relativeBox.height()-current->relativeBox.height())<=
                            .17*current->relativeBox.height();
                })) continue;
        }
        word.originalText[start] = text[0];
        word.text[start] = text[0];
    }
    return true;
}

} // namespace yagf::processing
