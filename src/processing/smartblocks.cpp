#include "smartblocks.h"
#include "overlapreading.h"
#include "nestedformula.h"
#include "regiongeometry.h"
#include "mathsymbols.h"
#include "recognitionrecorder.h"
#include "formulagrowth.h"
#include "inlineexpression.h"
#include "inlinesymbols.h"
#include "pagesymbols.h"
#include "pageformulas.h"
#include "formulatext.h"
#include "compactassignment.h"
#include "mathocrengine.h"
#include "tesseractengine.h"

#include <QPainter>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QUuid>
#include <algorithm>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <set>

namespace yagf::processing {
namespace {
using core::OcrWord;

// Own the early formula work until it has been consumed or cancelled. In
// particular, a failed text read must not leave an inference running behind it.
class FormulaPrefetch {
    struct Result {
        std::expected<core::OcrPage, OcrError> reading;
        QStringList warnings;
    };
    std::stop_source stop;
    std::stop_callback<std::function<void()>> parentStop;
    std::future<Result> pending;
    QList<QRect> prefetched;
    std::optional<Result> cached;
    QHash<QRect,QRegion> masks;

    static std::expected<core::OcrPage,OcrError> read(IOcrEngine *provider,const QImage &image,
        const OcrOptions &options,std::stop_token stop,const QList<QRect> &boxes,QStringList *warnings,
        int budget,const QHash<QRect,QRegion> &masks)
    {
        if (std::ranges::none_of(boxes,[&](QRect b){return masks.contains(b);}))
            return recognizeFormulaBoxes(provider,image,options,stop,boxes,warnings,budget);
        const auto preserveShapes=[&](core::OcrPage &page) {
            for (auto &word : page.words) {
                if (!masks.contains(word.bounds)) continue;
                word.sourceBoxes.clear();
                for (QRect part : masks.value(word.bounds).intersected(word.bounds)) word.sourceBoxes.append(part);
            }
        };
        // Let the inline pass finish every crop before the optional display
        // decoder spends the shared time budget on a difficult first group.
        if (auto *local=dynamic_cast<MathOcrEngine *>(provider); local && local->supportsCropMasks()) {
            auto batch=local->recognizeBoxes(image,options,stop,boxes,warnings,budget,masks);
            if (batch) preserveShapes(*batch);
            return batch;
        }
        // A mask may erase ink owned by a neighboring crop. Start a new
        // batch only at that conflict, keeping the other crops in page order
        // and sharing the reader startup cost within each batch.
        QElapsedTimer timer; timer.start();
        core::OcrPage result;
        for (qsizetype first=0; first<boxes.size();) {
            if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
            QRegion excluded, owned;
            qsizetype end=first;
            for (;end<boxes.size();++end) {
                const auto box=boxes[end];
                const auto shape=masks.value(box,box) & box;
                const auto erase=QRegion(box)-shape;
                if (excluded.intersects(shape) || owned.intersects(erase)) break;
                owned |= shape;
                excluded |= erase;
            }
            QImage input=image;
            if (!excluded.isEmpty()) {
                input=image.convertToFormat(QImage::Format_RGB32);
                QPainter painter(&input);
                for (QRect part : excluded) painter.fillRect(part,Qt::white);
            }
            auto batch=recognizeFormulaBoxes(provider,input,options,stop,boxes.mid(first,end-first),warnings,
                                             std::max(0,budget-int(timer.elapsed())));
            if (!batch) return std::unexpected(batch.error());
            preserveShapes(*batch);
            if (first==0 && end==boxes.size()) return batch;
            result.words+=batch->words;
            appendRecognitionEvidence(result,*batch);
            first=end;
        }
        return result;
    }
public:
    explicit FormulaPrefetch(std::stop_token parent)
        : parentStop(parent, [this] { stop.request_stop(); }) {}
    ~FormulaPrefetch() {
        stop.request_stop();
        if (pending.valid()) pending.wait();
    }
    void setMask(QRect box,const QRegion &shape) {
        if (masks.contains(box)) masks[box] &= shape;
        else masks.insert(box,shape);
    }
    QRegion shape(QRect box) const { return masks.value(box,box) & box; }
    bool owns(QRect box,QPoint point) const { return !masks.contains(box) || masks.value(box).contains(point); }
    void start(IOcrEngine *provider, const QImage &image, const OcrOptions &options,
               const QList<QRect> &boxes, int budget) {
        if (boxes.isEmpty()) return;
        prefetched = boxes;
        pending = std::async(std::launch::async, [=, masks=masks, token=stop.get_token()] {
            Result result;
            result.reading = read(provider, image, options, token, boxes, &result.warnings, budget,masks);
            return result;
        });
    }
    // Display scanning is local and speculative. The confirmed readings
    // can be used again when the page finally dispatches its formula crops.
    void rememberDisplays(core::OcrPage displays)
    {
        if (pending.valid()) cached=pending.get();
        for (const auto &word : displays.words) prefetched.append(word.bounds);
        if (!cached) {
            cached=Result{std::move(displays),{}};
            return;
        }
        if (!cached->reading) {
            if (cached->reading.error().cancelled) return;
            cached->warnings.append(cached->reading.error().message);
            cached->reading=std::move(displays);
            return;
        }
        auto &page=*cached->reading;
        page.words+=displays.words;
        appendRecognitionEvidence(page,displays);
    }
    // Only standalone crops are prefetched when the readers differ. Never
    // send a mixed-line crop to the standalone endpoint, even speculatively.
    std::expected<core::OcrPage, OcrError> recognizeRouted(
        IOcrEngine *standalone, IOcrEngine *inText, const QImage &image, const OcrOptions &options,
        std::stop_token token, const QList<QRect> &boxes, const QVector<bool> &isInline,
        QStringList *warnings, int budget)
    {
        if (!inText || !isInline.contains(true))
            return recognize(standalone,image,options,token,boxes,warnings,budget);
        QList<QRect> displayBoxes, inlineBoxes;
        for (int i=0; i<boxes.size(); ++i)
            (isInline[i] ? inlineBoxes : displayBoxes).append(boxes[i]);
        if (displayBoxes.isEmpty()) return read(inText,image,options,token,inlineBoxes,warnings,budget,masks);
        QElapsedTimer timer;
        timer.start();
        core::OcrPage page;
        auto display = recognize(standalone,image,options,token,displayBoxes,warnings,budget);
        if (!display && (!warnings || display.error().cancelled)) return std::unexpected(display.error());
        if (display) page = std::move(*display);
        else warnings->append(display.error().message);
        // A slow display pass can consume the whole automatic-page budget.
        // Give the independent inline reader its own bounded opportunity.
        const int remaining = std::max(0,budget-int(timer.elapsed()));
        auto lines = read(inText,image,options,token,inlineBoxes,warnings,
                          std::max(remaining,std::min(budget,30000)),masks);
        if (!lines) {
            if (!warnings || lines.error().cancelled) return std::unexpected(lines.error());
            warnings->append(lines.error().message);
        } else {
            page.words += lines->words;
            appendRecognitionEvidence(page,*lines);
        }
        std::ranges::stable_sort(page.words,{},[&](const auto &word){return boxes.indexOf(word.bounds);});
        return page;
    }
    std::expected<core::OcrPage, OcrError> recognize(IOcrEngine *provider, const QImage &image,
        const OcrOptions &options, std::stop_token token, const QList<QRect> &boxes,
        QStringList *warnings, int budget) {
        if (!pending.valid() && !cached)
            return read(provider, image, options, token, boxes, warnings, budget,masks);
        if (pending.valid()) cached = pending.get();
        if (token.stop_requested()) return std::unexpected(OcrError{{}, true});
        if (!cached->reading) return std::unexpected(cached->reading.error());
        if (!cached->warnings.isEmpty()) {
            if (!warnings) return std::unexpected(OcrError{cached->warnings.join('\n')});
            *warnings += cached->warnings;
        }
        auto result = *cached->reading;
        QList<QRect> remaining;
        for (const auto &box : boxes) if (!prefetched.contains(box)) remaining.append(box);
        if (!remaining.isEmpty()) {
            auto later = read(provider, image, options, token, remaining, warnings, budget,masks);
            if (!later) {
                if (!warnings || later.error().cancelled) return std::unexpected(later.error());
                warnings->append(later.error().message);
            } else {
                result.words += later->words;
                appendRecognitionEvidence(result, *later);
            }
        }
        // Preserve crop order even when early and text-dependent crops interleave.
        const auto words = std::move(result.words);
        result.words.clear();
        for (const auto &box : boxes) for (const auto &word : words)
            if (word.bounds == box) { result.words.append(word); break; }
        result.regions.clear();
        result.rebuildHierarchy();
        return result;
    }
};

// A shorter line in a masked crop can lose the context for script detection.
// For identical ink extents, compare the ordinary characters before retaining
// the reading with measured scripts. OCR can also drop a separator between them.
bool keepPageScripts(const OcrWord &page, const OcrWord &crop)
{
    if (crop.reviewed || crop.text != crop.originalText || !crop.scripts.isEmpty() ||
        crop.layoutBlock || !crop.latexText.isEmpty() || crop.confidence > page.confidence) return false;
    if (page.text == crop.text) return true;
    if (page.inlineScripts().size() < 2) return false;
    int j = 0, matched = 0;
    for (int i = 0; i < page.text.size(); ++i) {
        if (page.text[i] == ',' && (j == crop.text.size() || crop.text[j] != ',')) continue;
        if (j == crop.text.size()) return false;
        const bool script = std::ranges::any_of(page.inlineScripts(), [i](const auto &glyph) {
            return glyph.start <= i && i < glyph.start + glyph.length;
        });
        if (script) {
            if (!crop.text[j].isLetterOrNumber()) return false;
        } else {
            if (page.text[i] != crop.text[j]) return false;
            if (page.text[i].isLetterOrNumber()) ++matched;
        }
        ++j;
    }
    return matched >= 2 && j == crop.text.size();
}

struct Row {
    QRect box;
    QString content;
    QVector<OcrWord> words;
    bool recovered = false;
    int sourceRegion = -1;
};

int median(QVector<int> values)
{
    auto middle = values.begin() + values.size()/2;
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

void restoreRecoveredText(core::OcrPage &page, const QVector<Row> &rows, const QRegion &shared = {})
{
    int nextLine = 0;
    for (const auto &word : page.words) nextLine = std::max(nextLine, word.line);
    for (const auto &row : rows) {
        if (!row.recovered || row.words.isEmpty()) continue;
        if (shared.intersects(row.box)) {
            auto candidates = row.words;
            core::reconcileOverlap(page.words,candidates,shared,{},{});
            for (auto &word : candidates) {
                if (word.id.isEmpty()) word.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
                core::insertOverlapWord(page.words,std::move(word));
            }
            continue;
        }
        struct Line {
            int first, end;
            QRect box;
            QVector<int> centers, heights;
        };
        QVector<Line> lines;
        for (int i = 0; i < page.words.size(); ++i) {
            const auto &word = page.words[i];
            if (i == 0 || word.block != page.words[i-1].block ||
                word.paragraph != page.words[i-1].paragraph || word.line != page.words[i-1].line)
                lines.append({i, i, {}, {}, {}});
            auto &line = lines.last();
            line.end = i+1;
            line.box |= word.bounds;
            line.centers.append(word.bounds.center().y());
            line.heights.append(word.bounds.height());
        }
        const Line *nearest = nullptr;
        qint64 best = std::numeric_limits<qint64>::max();
        for (const auto &line : lines) {
            const qint64 dx = std::max({0, line.box.left()-row.box.right(), row.box.left()-line.box.right()});
            const qint64 dy = median(line.centers)-row.box.center().y();
            const qint64 distance = dx*dx + 4*dy*dy;
            if (distance < best) { best = distance; nearest = &line; }
        }
        int insertion = page.words.size(), block = 1, paragraph = 1, lineNumber = ++nextLine;
        if (nearest) {
            const auto &anchor = page.words[nearest->first];
            block = anchor.block;
            paragraph = anchor.paragraph;
            const int center = median(nearest->centers);
            if (std::abs(center-row.box.center().y()) <= std::max(2, median(nearest->heights)/2)) {
                lineNumber = anchor.line;
                insertion = nearest->first;
                while (insertion < nearest->end && page.words[insertion].bounds.center().x() < row.box.center().x())
                    ++insertion;
            } else insertion = row.box.center().y() < center ? nearest->first : nearest->end;
        }
        for (auto word : row.words) {
            if (!word.layoutBlock || word.id.isEmpty()) {
                word.id = page.id + "/recovered-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
                word.sourceWordIds.clear();
            }
            word.block = block; word.paragraph = paragraph; word.line = lineNumber;
            page.words.insert(insertion++, std::move(word));
        }
    }
}

QVector<core::ImageRegion> textBlocksFromReading(const core::OcrPage &page,
    const QVector<core::ImageRegion> &explicitRegions, const QVector<core::ImageRegion> &detected, const core::RegionInk &ink)
{
    QVector<core::ImageRegion> result = explicitRegions;
    QVector<QRect> paragraphs;
    QHash<QString, bool> formulas;
    for (const auto &word : page.words) formulas.insert(word.id, word.layoutBlock);
    for (const auto &region : page.regions) for (const auto &paragraph : region.paragraphs) {
        if (std::ranges::any_of(explicitRegions, [&](const auto &r) { return ink.shapeConflicts(r.shape(), paragraph.bounds); }))
            continue;
        paragraphs.append(paragraph.bounds);
        bool math = false, text = false;
        for (const auto &line : paragraph.lines) for (const auto &id : line.wordIds) {
            if (formulas.value(id)) math = true;
            else text = true;
        }
        result.append({QUuid::createUuid().toString(QUuid::WithoutBraces), paragraph.bounds, {}, false,
            math ? (text ? "mixed" : "math") : "text", true});
    }
    // Keep proposals beside manually drawn blocks where a raw paragraph crosses
    // an explicit boundary. Other prose outlines follow the raw paragraphs.
    for (int i = explicitRegions.size(); i < detected.size(); ++i) {
        if (!std::ranges::any_of(paragraphs, [&](const auto &box) { return ink.shapeConflicts(box, detected[i].shape()); }))
            result.append(detected[i]);
    }
    return result;
}

bool hasMathOperator(const QString &text)
{
    // Index page ranges and footnote markers are ordinary text. In particular,
    // a dash between two page numbers alone is not evidence of an equation.
    static const QRegularExpression operators(QStringLiteral(
        "[=+*/^<>×÷±∓∑∏∫√≤≥≠≈≡∞∂∇→²³₀-₉−]|_(?=[\\p{L}\\d{])"));
    return text.contains(operators);
}

bool referenceText(const QString &text)
{
    static const QRegularExpression reference(QStringLiteral(
        "^\\s*(?:\\d+[.,;]?\\s*(?:[-–—]\\s*\\d+[.,;]?\\s*)?)+[*)]?\\s*$|"
        "^\\s*\\(?\\d+\\s*[*†‡]+\\s*\\)?[.,;:]?\\s*$|^\\s*[*†‡]+\\s*$"));
    return reference.match(text).hasMatch();
}

bool proseWord(const QString &text)
{
    if (compactAssignment(text)) return false;
    static const QRegularExpression letters(QStringLiteral("\\p{L}{2,}"));
    static const QRegularExpression cyrillicWord(QStringLiteral("[А-Яа-яЁё]{2,}"));
    static const QRegularExpression functions(QStringLiteral("^(sin|cos|tan|log|ln|lim|exp|max|min)$"));
    // OCR often joins a Russian word to a footnote star or an inline operator.
    // That punctuation must not turn the whole word into a formula candidate.
    static const QRegularExpression initials(QStringLiteral("^(?:[А-Яа-яЁё]\\.){2,}$"));
    if (text.contains(cyrillicWord) || initials.match(text).hasMatch()) return true;
    if (hasMathOperator(text)) return false;
    static const QStringList shortWords{"и", "в", "с", "к", "у", "а", "о", "я"};
    return (text.contains(letters) && !functions.match(text).hasMatch()) || shortWords.contains(text.toLower());
}

bool fractionBar(const QImage &gray, const QRect &box, int left, int right, int y)
{
    const auto hasInk = [&](int row) {
        const auto *pixels = gray.constScanLine(row);
        return std::any_of(pixels + left, pixels + right, [](uchar p) { return p < 175; });
    };
    if (hasInk(y - 1)) return false;
    int end = y + 1;
    while (end < box.bottom() && hasInk(end) && end - y <= (right - left) / 3) ++end;
    if (hasInk(end)) return false;
    bool above = false, below = false;
    for (int row = y - 2; !above && row >= box.top(); --row) above = hasInk(row);
    for (int row = end + 1; !below && row <= box.bottom(); ++row) below = hasInk(row);
    return above && below;
}

bool mathInk(const QImage &gray, const QRect &box)
{
    // A fraction bar has ink above and below, with white space between
    // the bar and the numerator and denominator.
    const int length = std::max(6, box.height() / 5);
    for (int y = box.top() + 1; y < box.bottom(); ++y) {
        const auto *line = gray.constScanLine(y);
        int x = box.left();
        while (x <= box.right()) {
            while (x <= box.right() && line[x] >= 175) ++x;
            const int start = x;
            while (x <= box.right() && line[x] < 175) ++x;
            if (x - start >= length && fractionBar(gray, box, start, x, y)) return true;
        }
    }
    return false;
}

bool ruledDiagram(const QImage &gray, const QRect &box)
{
    // Axis fragments can look like equations to the model. A rule spanning
    // almost the whole crop needs a numerator and denominator to be math.
    const int length = std::max(box.height()*6, box.width()*4/5);
    for (int y = box.top()+1; y < box.bottom(); ++y) {
        const auto *pixels = gray.constScanLine(y);
        int x = box.left();
        while (x <= box.right()) {
            while (x <= box.right() && pixels[x] >= 175) ++x;
            const int start = x;
            while (x <= box.right() && pixels[x] < 175) ++x;
            if (x-start >= length && !fractionBar(gray, box, start, x, y)) return true;
        }
    }
    return false;
}

QRect formulaFromHint(const QImage &gray, const QRect &hint, const QRect &area,
                      const QVector<OcrWord> &words, int glyphHeight)
{
    const QRect bandArea = QRect(area.left(), hint.top()-2, area.width(), hint.height()+4).intersected(area);
    QImage band = gray.copy(bandArea);
    using LineKey = std::tuple<int, int, int>;
    std::set<LineKey> proseLines;
    for (const auto &word : words)
        if (proseWord(word.text)) proseLines.insert({word.block, word.paragraph, word.line});
    {
        QPainter mask(&band);
        for (const auto &word : words)
            if (proseLines.contains({word.block, word.paragraph, word.line}))
                mask.fillRect(word.bounds.translated(-bandArea.topLeft()), Qt::white);
    }
    const auto columnHasInk = [&](int x) {
        for (int y = 0; y < band.height(); ++y) if (band.constScanLine(y)[x] < 175) return true;
        return false;
    };
    int left = hint.left()-bandArea.left(), right = hint.right()-bandArea.left();
    // Recover adjacent symbols such as "w =" that lie outside the image hint,
    // stopping at the gutter before an equation number or another column.
    const int gap = std::max(32, glyphHeight*3);
    for (int x = left-1; x >= 0 && left-x <= gap; --x)
        if (columnHasInk(x)) left = x;
    for (int x = right+1; x < band.width() && x-right <= gap; ++x)
        if (columnHasInk(x)) right = x;
    const QRect box = inkBox(band, {left, 0, right-left+1, band.height()});
    return box.isEmpty() ? QRect{} : box.translated(bandArea.topLeft());
}

QSet<int> formulaWords(const QVector<OcrWord> &words)
{
    auto result=compactAssignmentWords(words);
    for (const auto [first,last] : inlineExpressions(words))
        for (int i=first; i<=last; ++i) result.insert(i);
    return result;
}

void classify(Row &row, const QImage &gray, const QString &mode)
{
    if (mode == "text") { row.content = mode; return; }
    QString nativeText;
    for (const auto &word : row.words) nativeText += word.text + ' ';
    if (mode != "math" && ((!row.words.isEmpty() && referenceText(nativeText)) || ruledDiagram(gray, row.box))) {
        row.content = "text";
        return;
    }
    const auto makeFormula = [](QRect box) {
        OcrWord word;
        word.layoutBlock = true;
        word.bounds = box;
        return word;
    };
    const auto mathWords = formulaWords(row.words);
    const auto prose = [&](int i) { return !mathWords.contains(i) && proseWord(row.words[i].text); };
    bool hasProse = false;
    for (int i = 0; i < row.words.size(); ++i) hasProse |= prose(i);
    if (mode == "math" || (!hasProse && (mathInk(gray, row.box) ||
        std::ranges::any_of(row.words, [&](const auto &word) { return hasMathOperator(word.text); })))) {
        row.content = "math";
        row.words = {makeFormula(row.box)};
        return;
    }
    row.content = "text";
    if (!hasProse) return;
    QVector<OcrWord> result;
    int left = row.box.left(), first = 0;
    for (int i = 0; i <= row.words.size(); ++i) {
        if (i < row.words.size() && !prose(i)) continue;
        const int right = i == row.words.size() ? row.box.right() : row.words[i].bounds.left() - 1;
        const QRect gap = inkBox(gray, QRect(QPoint(left, row.box.top()), QPoint(right, row.box.bottom())));
        QString tokens;
        for (int j = first; j < i; ++j) tokens += row.words[j].text;
        if (!gap.isEmpty() && !referenceText(tokens) && (hasMathOperator(tokens) ||
            (gap.width() >= gap.height() && mathInk(gray, gap) && (tokens.isEmpty() || i-first > 1)))) {
            result.append(makeFormula(gap));
            row.content = "mixed";
        } else {
            for (int j = first; j < i; ++j) result.append(row.words[j]);
        }
        if (i < row.words.size()) {
            result.append(row.words[i]);
            left = row.words[i].bounds.right() + 1;
            first = i + 1;
        }
    }
    row.words = std::move(result);
}

QVector<Row> rowsIn(const QImage &gray, QRect area, const QVector<OcrWord> &words,
                    const QString &mode, int glyphHeight, std::stop_token stop, const QVector<core::ImageRegion> &excluded)
{
    QVector<Row> rows;
    // Partition on white gutters in both axes. A short vertical gap can be
    // internal to a fraction or a superscript and belongs to the same row.
    const int maxGap = std::max(3, glyphHeight * 3 / 5);
    // Closely spaced prose lines may have a smaller gap than a fraction bar.
    // Preserve native boundaries between prose and equations as well. Otherwise
    // a descender or scan speck can join a display equation to the next paragraph.
    using LineKey = std::tuple<int, int, int>;
    struct TextLine {
        QRect box;
        QVector<int> centers;
        QVector<int> heights;
        QVector<int> proseCenters;
        QVector<int> proseHeights;
    };
    std::map<LineKey, TextLine> textLines;
    for (const auto &word : words) {
        if (area.contains(word.bounds.center())) {
            auto &line = textLines[{word.block, word.paragraph, word.line}];
            line.box |= word.bounds;
            line.centers.append(word.bounds.center().y());
            line.heights.append(word.bounds.height());
            if (proseWord(word.text)) {
                line.proseCenters.append(word.bounds.center().y());
                line.proseHeights.append(word.bounds.height());
            }
        }
    }
    QSet<int> breaks;
    QRect previous;
    int previousCenter = 0, previousHeight = 0;
    bool previousProse = false;
    for (const auto &[key, line] : textLines) {
        const bool prose = !line.proseCenters.isEmpty();
        const int center = median(prose ? line.proseCenters : line.centers);
        const int height = median(prose ? line.proseHeights : line.heights);
        // Tall OCR boxes and scan speckles can bridge adjacent prose lines.
        // Their typical word centers still identify separate baselines.
        const int distance = center - previousCenter;
        const int typicalHeight = std::max(previousHeight, height);
        if (!previous.isEmpty() && (prose || previousProse) && distance > typicalHeight/2 && distance <= 2*typicalHeight &&
            previous.left() <= line.box.right() && line.box.left() <= previous.right())
            breaks.insert((previousCenter + center + 1) / 2);
        previous = line.box;
        previousCenter = center;
        previousHeight = height;
        previousProse = prose;
    }
    int top = -1, bottom = -1;
    auto finish = [&] {
        QVector<bool> columns(area.width());
        for (int y = top; y <= bottom; ++y) {
            const auto *line = gray.constScanLine(y) + area.left();
            for (int x = 0; x < columns.size(); ++x) if (line[x] < 175) columns[x] = true;
        }
        QSet<int> edges;
        for (const auto &region : excluded) {
            if (region.bounds.bottom() < top || region.bounds.top() > bottom) continue;
            for (QRect part : region.shape().intersected(QRect(area.left(),top,area.width(),bottom-top+1))) {
                edges.insert(part.left()-area.left());
                edges.insert(part.right()+1-area.left());
            }
        }
        int start = -1, last = -1;
        for (int x = 0; x <= columns.size(); ++x) {
            if (start >= 0 && (x == columns.size() || edges.contains(x) || x-last > std::max(32, glyphHeight*3))) {
                auto box = inkBox(gray, QRect(area.left()+start, top, last-start+1, bottom-top+1));
                if (box.width() >= 2 && box.height() >= 2) {
                    Row row{box, {}, {}};
                    for (const auto &word : words) if (box.contains(word.bounds.center())) row.words.append(word);
                    std::ranges::stable_sort(row.words, {}, [](const auto &word) { return word.bounds.left(); });
                    if (!row.words.isEmpty() || (box.width() >= std::max(4, glyphHeight/3) &&
                        box.height() >= std::max(3, glyphHeight/4))) {
                        classify(row, gray, mode);
                        rows.append(std::move(row));
                    }
                }
                start = -1;
            }
            if (x < columns.size() && columns[x]) {
                if (start < 0) start = x;
                last = x;
            }
        }
    };
    for (int y = area.top(); y <= area.bottom() && !stop.stop_requested(); ++y) {
        if (top >= 0 && breaks.contains(y)) { finish(); top = -1; }
        const auto *line = gray.constScanLine(y);
        const bool ink = std::any_of(line + area.left(), line + area.right() + 1,
                                     [](uchar pixel) { return pixel < 175; });
        if (ink) {
            if (top < 0) top = y;
            bottom = y;
        } else if (top >= 0 && y-bottom > maxGap) {
            finish(); top = -1;
        }
    }
    if (top >= 0 && !stop.stop_requested()) finish();
    return rows;
}

struct SymbolEvidence {
    QSet<QRect> crops;
    QSet<QRect> nativeSymbols;
    QHash<QRect,MathSymbol> isolated;
};

void routeMathSymbols(QVector<Row> &rows, const QImage &gray, QRect area, const QString &mode,
    const QVector<OcrWord> &words, const QVector<core::ImageRegion> &regions, bool fullPage,
    SymbolEvidence &evidence, std::stop_token stop)
{
    const auto symbols = findMathSymbols(gray,area,words,mode == "math",stop);
    if (symbols.isEmpty()) return;
    QSet<QRect> anchors;
    for (const auto &symbol : symbols) anchors.insert(symbol.bounds);
    QVector<QRect> protectedBoxes;
    const auto owner = std::ranges::find_if(regions,[&](const auto &r) {
        return r.bounds.intersected(gray.rect()) == area;
    });
    for (const auto &region : regions) {
        if (owner != regions.end() && &region == &*owner) continue;
        // Compare competing automatic windows after the parent has proposed
        // complete expressions. Otherwise even blank padding can stop growth.
        if (isScannedFormula(region) && owner!=regions.end() && core::containsFormula(*owner,region)) continue;
        const bool neighboringText = fullPage && mode == "mixed" && owner != regions.end() &&
            !region.notText && region.content == "text" && region.language == owner->language;
        if (!neighboringText) for (QRect part : region.shape()) protectedBoxes.append(part);
    }
    for (const auto &word : words) {
        if (anchors.contains(word.bounds) || (mode == "math" && area.contains(word.bounds))) continue;
        if (word.reviewed || word.geometryInferred || word.layoutBlock || proseWord(word.text) ||
            QStringLiteral(".,;:!?").contains(word.text)) protectedBoxes.append(word.bounds);
    }

    // Existing equation spans and visually anchored crops describe the same
    // ink. Coalesce them before dispatch so a limit or operand is read once.
    QVector<QRect> formulas, display;
    for (const auto &row : rows) for (const auto &word : row.words) {
        if (!word.layoutBlock) continue;
        formulas.append(word.bounds);
        if (row.content == "math") display.append(word.bounds);
    }
    QVector<QRect> proposals;
    for (const auto &symbol : symbols) {
        if (stop.stop_requested()) return;
        auto box = growSymbolCrop(gray,symbol.bounds,fullPage ? gray.rect() : area,
                                  protectedBoxes,symbol.largeOperator,stop);
        bool changed;
        do {
            const QRect before = box;
            for (const auto &other : formulas) if (box.intersects(other)) box |= other;
            for (const auto &other : proposals) if (box.intersects(other)) box |= other;
            changed = box != before;
        } while (changed);
        if (std::ranges::any_of(protectedBoxes,[&](QRect b){return b.intersects(box);})) continue;
        // Partial native words could be swallowed during replacement by center.
        if (std::ranges::any_of(words,[&](const auto &w) {
                return w.bounds.intersects(box) && !box.contains(w.bounds);
            })) continue;
        proposals.removeIf([&](QRect b){return box.contains(b);});
        proposals.append(box);
        evidence.nativeSymbols.insert(symbol.bounds);
        if (box == symbol.bounds && !symbol.latex.isEmpty()) evidence.isolated.insert(box,symbol);
    }
    if (proposals.isEmpty()) return;
    for (auto &row : rows) {
        const bool hadWords = !row.words.isEmpty();
        row.words.removeIf([&](const auto &word) {
            return std::ranges::any_of(proposals,[&](QRect box){return box.contains(word.bounds);});
        });
        if (row.words.isEmpty() && (hadWords || std::ranges::any_of(proposals,
                [&](QRect box){return box.contains(row.box);}))) row.box = {};
    }
    rows.removeIf([](const auto &row){return row.box.isEmpty();});
    for (const auto &box : proposals) {
        OcrWord formula;
        formula.bounds = box;
        formula.layoutBlock = true;
        const bool besideProse = std::ranges::any_of(words,[&](const OcrWord &w) {
            const auto center = w.bounds.center();
            const int gap = std::max(w.bounds.left()-box.right(), box.left()-w.bounds.right());
            return gap >= 0 && gap <= 4*w.bounds.height() && area.contains(center) &&
                center.y() >= box.top() && center.y() <= box.bottom() && proseWord(w.text);
        });
        const bool displayMath = mode == "math" || (!besideProse && std::ranges::any_of(display,
            [&](QRect previous){return box.contains(previous);}));
        const auto line = std::ranges::find_if(rows,[&](const Row &row) {
            return !displayMath && !row.words.isEmpty() && row.box.intersects(box) &&
                std::ranges::any_of(row.words,[](const auto &w){return !w.layoutBlock;});
        });
        if (line == rows.end()) rows.append({box,displayMath ? "math" : "mixed",{formula}});
        else {
            line->content = "mixed";
            line->box |= box;
            line->words.append(formula);
            std::ranges::stable_sort(line->words,{},[](const auto &w){return w.bounds.left();});
        }
        evidence.crops.insert(box);
    }
}
}

static void readIsolatedSymbol(OcrWord &word, const SymbolEvidence &evidence,
    const QImage &image, const OcrOptions &options, bool inlineMath, core::RecognitionHistory &history)
{
    const auto symbol = evidence.isolated.constFind(word.bounds);
    if (symbol == evidence.isolated.cend() || !evidence.crops.contains(word.bounds)) return;
    const QString text = inlineMath ? QStringLiteral("\\(%1\\)").arg(symbol->latex) : symbol->latex;
    if (word.text == text) return;
    const auto previous = word.text;
    const auto provider = word.readingEngine;
    word.scripts.clear();
    word.originalText = word.text = text;
    QStringList historyIds;
    const auto pageCrop = word.bounds.translated(options.historyOffset);
    for (const auto &run : history.runs) {
        if (run.engine != provider || run.status != "succeeded") continue;
        if (run.processedCrop == pageCrop) historyIds.append(run.id);
        else for (const auto &v : run.output["requested_crops"].toArray()) {
            const auto rect = v.toArray();
            if (rect.size() != 4) continue;
            const QRect crop(rect[0].toInt(),rect[1].toInt(),rect[2].toInt(),rect[3].toInt());
            if (crop.translated(run.processedCrop.topLeft()) == pageCrop) {
                historyIds.append(run.id);
                break;
            }
        }
    }
    word.alternative = {provider,previous,{text},true,historyIds};
    word.readingEngine = QStringLiteral("math-glyph-matcher");
    if (options.history) {
        auto settings = croppedOcrOptions(options,word.bounds);
        settings.historyRole = "formula";
        settings.formula = true;
        auto run = options.history->begin(word.readingEngine,"font-templates",image.copy(word.bounds),settings);
        history.runs.append(options.history->finish(std::move(run),symbol->elapsedMs,"succeeded",{},
            {{"model_version","1"},{"latex",symbol->latex},{"error_fraction",symbol->error},
             {"match_margin",symbol->margin},{"model_sha256",symbol->bankHash},
             {"formula_engine",provider},{"formula_reading",previous}}));
    }
}

// Layout models can return a multiline expression and a second block for
// just one row of it. Compare the actual masks before scheduling either OCR
// pass. Keep the editable outlines even when only one crop needs reading.
static QSet<int> coveredFormulas(const QImage &gray, const QVector<core::ImageRegion> &regions)
{
    QVector<int> order;
    for (int i=0; i<regions.size(); ++i)
        if (!regions[i].notText && regions[i].content == "math") order.append(i);
    std::ranges::stable_sort(order,std::greater{},[&](int i) {
        const auto box = regions[i].bounds;
        return qint64(box.width())*box.height();
    });
    QSet<int> covered;
    for (int j=1; j<order.size(); ++j) {
        const auto &child = regions[order[j]];
        for (int i=0; i<j; ++i) {
            const auto &other = regions[order[i]];
            if (covered.contains(order[i]) || !other.bounds.intersects(child.bounds)) continue;
            const auto outside = child.shape() - other.shape();
            if (outside.isEmpty() || (other.bounds.contains(child.bounds.center()) &&
                std::ranges::none_of(outside,[&](QRect piece){return !inkBox(gray,piece).isEmpty();}))) {
                covered.insert(order[j]);
                break;
            }
        }
    }
    return covered;
}

// Old projects can already have an automatically proposed strip. On a
// full-page retry, reconsider it only when the detected frame crosses it
// and the remaining ink is sparse. The row pass still sees all that ink.
bool automaticFrameStrip(const core::ImageRegion &region, const QImage &gray, const QImage &clean)
{
    const auto &b=region.bounds;
    if (!region.autoDetected || region.notText || !region.detectedLabel.isEmpty() ||
        !region.language.isEmpty() || !region.roleOverride.isEmpty() || !region.parts.isEmpty() ||
        !gray.rect().contains(b)) return false;
    const bool tall=b.height()>3*b.width() && b.height()>.10*gray.height();
    const bool edge=b.width()>10*b.height() && (b.top()<.03*gray.height() || b.bottom()>.97*gray.height());
    if (!tall && !edge) return false;
    int remaining=0;
    bool touched=false;
    for (int y=b.top();y<=b.bottom();++y) {
        const auto *before=gray.constScanLine(y);
        const auto *after=clean.constScanLine(y);
        for (int x=b.left();x<=b.right();++x) {
            if (before[x]>=175) continue;
            if (after[x]>=175) touched=true;
            else if (++remaining>.01*b.width()*b.height()) return false;
        }
    }
    return touched;
}

static std::expected<core::OcrPage, OcrError> recognizeBlocks(const QImage &image, const QImage &gray,
    QImage uncovered, const OcrOptions &options,
    QVector<core::ImageRegion> regions, bool splitOnly, std::stop_token stop, bool includeUnmarked,
    const core::OcrPage *initialReading, QStringList *warnings, IOcrEngine *textProvider, IOcrEngine *formulaProvider,
    bool readBaseline, bool parallelFormulas, const core::OcrPage *detectedFormulas, const QRegion *scanExclusions,
    IOcrEngine *inlineProvider)
{
    // Existing callbacks need not be thread safe. Deliver progress from the two
    // engines one callback at a time, without sharing mutable OCR results.
    auto settings = options;
    std::mutex progressMutex;
    if (options.progress) settings.progress = [&](const QString &stage, int done, int total) {
        std::lock_guard lock(progressMutex);
        options.progress(stage, done, total);
    };
    FormulaPrefetch formulaReadings(stop);
    const core::RegionInk ink(gray);
    const auto redundant = coveredFormulas(gray, regions);
    QRegion seen, sharedAreas;
    for (const auto &region : regions) if (!region.notText && !core::nestedFormula(region, regions)) {
        const auto shape = region.shape();
        sharedAreas |= seen & shape;
        seen |= shape;
    }
    if (includeUnmarked && !regions.isEmpty()) {
        QPainter mask(&uncovered);
        for (const auto &region : regions) for (QRect part : region.shape()) mask.fillRect(part, Qt::white);
    }
    core::OcrPage page;
    page.number = options.pageNumber;
    page.id = QStringLiteral("page-%1").arg(page.number);
    page.width = page.sourceWidth = gray.width();
    page.height = page.sourceHeight = gray.height();
    page.engineId = QStringLiteral("local-mixed");
    const bool localText = !textProvider || textProvider->id() == "tesseract";
    const bool needsText = includeUnmarked || readBaseline || std::ranges::any_of(regions,[](const auto &block) {
        return !block.notText && block.content != "math" && block.content != "picture";
    });
    page.language = localText && needsText ? TesseractEngine::resolveLanguage(image,options.language,stop) : options.language;
    settings.language = page.language;
    page.imageRegions = regions;
    const bool explicitMath = std::ranges::any_of(regions,[](const auto &r) {
        return !r.notText && !r.autoDetected && r.content == "math";
    });
    const int formulaBudget = explicitMath || (!formulaProvider && MathOcrEngine::useUniMERNet()) ? 300000 : 30000;
    QVector<Row> rows;
    SymbolEvidence symbolEvidence;
    std::map<QString, core::OcrPage> baselines;
    if (initialReading) baselines.emplace(page.language, *initialReading);
    TesseractEngine tesseract;
    IOcrEngine &prose = textProvider ? *textProvider : tesseract;
    QSet<QRect> inlineCrops;
    QSet<QRect> scannedCrops;
    QSet<QRect> scannedDisplays;
    QVector<SharedScripts> sharedScripts;
    QHash<QRect,QRect> fractionRules;
    QHash<QRect,QRegion> extensions;
    const auto analyze = [&](const QImage &pixels, QRect area, const QString &mode, QString language,
                             const QVector<core::ImageRegion> &excluded, const QRegion *owner=nullptr, const QRegion &shared={})
            -> std::expected<QVector<Row>, OcrError> {
        if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
        if (area.isEmpty()) return QVector<Row>{};
        QVector<OcrWord> local;
        QVector<int> heights;
        QRegion coveredText;
        if (mode != "math") {
            language = language.isEmpty() ? page.language : language;
            if (localText) {
                language = TesseractEngine::modelLanguage(language);
                if (language == "auto")
                    language = TesseractEngine::resolveLanguage(pixels.copy(area),language,stop);
            }
            if (!baselines.contains(language)) {
                if (initialReading && inkBox(pixels, area).isEmpty()) return QVector<Row>{};
                auto textSettings = settings;
                textSettings.language = language;
                auto result = prose.recognize(image, textSettings, stop);
                if (!result) return std::unexpected(result.error());
                baselines.emplace(language, std::move(*result));
            }
            if ((owner || !shared.isEmpty()) && !splitOnly) {
                auto cropOptions = croppedOcrOptions(settings,area);
                cropOptions.language = language;
                auto reading = prose.recognize(pixels.copy(area),cropOptions,stop);
                if (!reading) {
                    if (shared.isEmpty() || reading.error().cancelled || stop.stop_requested())
                        return std::unexpected(reading.error());
                    if (warnings) warnings->append(reading.error().message + QStringLiteral(" Kept the page reading for this overlap."));
                } else {
                    auto &baseline = baselines.at(language);
                    const QRegion crop = owner ? *owner : QRegion(area);
                    QHash<QRect, const OcrWord *> scripted;
                    for (const auto &prior : std::as_const(baseline.words)) {
                        if (!prior.inlineScripts().empty() && !prior.layoutBlock && prior.latexText.isEmpty() &&
                            (QRegion(prior.bounds) - crop).isEmpty()) scripted.insert(prior.bounds, &prior);
                    }
                    QVector<OcrWord> candidates;
                    for (auto word : reading->words) {
                        word.bounds.translate(area.topLeft());
                        for (auto &fragment : word.sourceBoxes) fragment.translate(area.topLeft());
                        if (!crop.intersects(word.bounds)) continue;
                        if (const auto *prior = scripted.value(word.bounds); prior && keepPageScripts(*prior, word)) {
                            word.text = word.originalText = prior->text;
                            word.scripts = prior->scripts;
                            word.confidence = prior->confidence;
                            word.formulaConfidence = prior->formulaConfidence;
                        }
                        word.atOcrCropEdge = core::touchesOcrCropEdge(word,crop);
                        word.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
                        word.sourceWordIds.clear();
                        candidates.append(std::move(word));
                    }
                    if (!candidates.isEmpty()) {
                        if (shared.isEmpty()) baseline.words.removeIf([&](const auto &word) {
                            return crop.contains(word.bounds.center());
                        });
                        core::reconcileOverlap(baseline.words,candidates,shared.isEmpty() ? QRegion{} : crop,image.rect(),crop);
                        QVector<Row> lines;
                        std::optional<std::tuple<int,int,int>> previous;
                        for (auto &word : candidates) {
                            const auto key = std::tuple(word.block,word.paragraph,word.line);
                            // Unmatched words in shared lines can fall on either side
                            // of an existing word. Insert each at its own position.
                            if (!shared.isEmpty() || key != previous) lines.append(Row{{},"text",{},true});
                            previous = key;
                            lines.last().box |= word.bounds;
                            lines.last().words.append(std::move(word));
                        }
                        restoreRecoveredText(baseline,lines);
                    }
                    appendRecognitionEvidence(baseline,*reading,area.topLeft());
                    baseline.rebuildHierarchy();
                }
            }
            for (const auto &word : baselines.at(language).words) {
                if (!area.contains(word.bounds.center()) || (owner && !owner->contains(word.bounds.center()))) continue;
                const auto region=std::ranges::find_if(excluded,[&](const auto &r) {
                    return r.shape().contains(word.bounds.center());
                });
                if (region!=excluded.cend()) {
                    if (isScannedFormula(*region) && !region->bounds.contains(word.bounds))
                        coveredText |= word.bounds;
                    continue;
                }
                local.append(word);
                heights.append(word.bounds.height());
            }
        }
        int height = std::clamp(qRound(image.dotsPerMeterY() * 0.0254 * 0.12), 12, 128);
        if (!heights.isEmpty()) {
            auto median = heights.begin() + heights.size()/2;
            std::nth_element(heights.begin(), median, heights.end());
            height = *median;
        }
        QImage analysis = pixels;
        QVector<Row> hinted;
        if (mode.isEmpty() && baselines.contains(language)) {
            for (const auto &hint : baselines.at(language).imageRegions) {
                if (!hint.autoDetected || !hint.content.isEmpty() || !area.contains(hint.bounds) ||
                    std::ranges::any_of(excluded, [&](const auto &r) { return r.shape().intersects(hint.bounds); }) ||
                    !mathInk(pixels, hint.bounds)) continue;
                const QRect box = formulaFromHint(pixels, hint.bounds, area, local, height);
                if (box.isEmpty() || std::ranges::any_of(excluded, [&](const auto &r) { return r.shape().intersects(box); }))
                    continue;
                Row row{box, {}, {}};
                classify(row, pixels, "math");
                hinted.append(std::move(row));
                QPainter mask(&analysis);
                mask.fillRect(box, Qt::white);
            }
        }
        auto found = rowsIn(analysis, area, local, mode, height, stop, excluded);
        found += hinted;
        if (!splitOnly && mode != "text") {
            // Use the page reading for prose guards just beyond a block's edge.
            // Formula prefetch can start before text OCR has supplied any words.
            const auto native = baselines.find(language.isEmpty() ? page.language : language);
            const auto &context = native == baselines.end() ? local : native->second.words;
            routeMathSymbols(found,pixels,area,mode,context,regions,includeUnmarked && !owner,symbolEvidence,stop);
            // Native OCR can read the integral as a brace and each limit as
            // a separate word. Repair its formula proposal before dispatch.
            for (auto &row : found) for (auto &word : row.words) {
                if (!word.layoutBlock) continue;
                if (row.content == "mixed" && mode != "math") {
                    const QRect seed = word.bounds;
                    auto shape = inlineFormulaShape(pixels, seed, area, local);
                    if (owner) shape &= *owner;
                    const auto extra = shape - seed;
                    const bool blocked = std::ranges::any_of(regions, [&](const auto &other) {
                        if ((other.detectedLabel == "inline_formula_geometry" || isScannedFormula(other)) &&
                            other.bounds.intersects(seed) && area.contains(other.bounds)) return false;
                        return (other.notText || other.content == "math") && other.shape().intersects(extra);
                    }) || std::ranges::any_of(context,[&](const auto &w) {
                        return w.reviewed && extra.intersects(w.bounds);
                    });
                    if (!shape.isEmpty() && shape != QRegion(seed) && !blocked) {
                        // Give the model white space at tight ink edges. The
                        // padding never owns words from the neighboring line.
                        const int pad = std::clamp(shape.boundingRect().height()/12,1,3);
                        word.bounds = shape.boundingRect().adjusted(-pad,-pad,pad,pad) & area;
                        row.box |= word.bounds;
                        inlineCrops.insert(word.bounds);
                        extensions.insert(word.bounds,extra);
                        formulaReadings.setMask(word.bounds,shape);
                    }
                }
                const QRect before = word.bounds;
                for (const QRect &sign : boundedIntegralSigns(pixels, before)) {
                    const auto shape = formulaReadings.shape(word.bounds) | sign;
                    const QRect grown = shape.boundingRect();
                    if (grown == word.bounds || ((!includeUnmarked || owner) && !area.contains(grown))) continue;
                    if (std::ranges::any_of(regions, [&](const auto &other) {
                            return other.bounds != area && (other.notText || other.content == "math") &&
                                   ink.shapeConflicts(shape,other.shape());
                        })) continue;
                    if (std::ranges::any_of(context, [&](const auto &other) {
                            return shape.contains(other.bounds.center()) && !before.contains(other.bounds.center()) &&
                                   (other.reviewed || (!sign.contains(other.bounds) && proseWord(other.text)));
                        })) continue;
                    if (shape.rectCount() > 1) formulaReadings.setMask(grown,shape);
                    word.bounds = grown;
                    row.box |= grown;
                    symbolEvidence.crops.insert(grown);
                    if (row.content == "mixed") inlineCrops.insert(grown);
                }
            }
        }
        std::ranges::stable_sort(found, {}, [](const Row &row) { return std::pair(row.box.top(), row.box.left()); });
        if (!splitOnly) for (auto &row : found) {
            if (!row.words.isEmpty()) continue;
            // The edge of a word cut by an inline window can become a
            // separate line. It already belongs to the native fallback
            // and its prefix or suffix survives a successful replacement.
            if (!coveredText.isEmpty() && (QRegion(row.box)-coveredText).isEmpty()) continue;
            // Page segmentation can skip a short line altogether. Retry only
            // that text line with an explicit baseline and a white margin.
            const int pad = std::max(8, height/2);
            QImage line(row.box.size() + QSize(2*pad, 2*pad), QImage::Format_Grayscale8);
            line.fill(Qt::white);
            {
                QPainter painter(&line);
                painter.drawImage(QPoint(pad, pad), pixels, row.box);
            }
            auto textSettings = croppedOcrOptions(settings,row.box,pad);
            textSettings.language = language;
            textSettings.singleTextLine = true;
            auto retry = prose.recognize(line, textSettings, stop);
            if (!retry) return std::unexpected(retry.error());
            for (auto word : retry->words) {
                word.bounds.translate(row.box.topLeft()-QPoint(pad, pad));
                word.bounds = word.bounds.intersected(row.box);
                if (word.bounds.isEmpty()) continue;
                // Each line retry numbers its words from the start. Give them
                // page-unique identities before reconciling overlapping crops.
                word.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
                word.sourceWordIds.clear();
                word.sourceBoxes.clear();
                row.words.append(std::move(word));
                row.recovered = true;
            }
            classify(row, pixels, mode);
        }
        return found;
    };
    const auto analyzeRegion = [&](const core::ImageRegion &region) -> std::expected<QVector<Row>, OcrError> {
        const QRect box = region.bounds.intersected(gray.rect());
        const bool inlineFormula = core::nestedFormula(region, regions) || region.detectedLabel == "inline_formula" || region.detectedLabel == "inline_formula_geometry" ||
                                   region.detectedLabel == "inline_formula_scan" || region.detectedLabel == "embedding";
        if (!box.isEmpty() && region.content == "math" && (inlineFormula || region.detectedLabel == "display_formula" || region.detectedLabel == "isolated" || !region.parts.isEmpty())) {
            // The accepted crop is one expression, even if native OCR gives
            // the numerator and denominator different lines.
            if (inlineFormula) inlineCrops.insert(box);
            if (isScannedFormula(region)) scannedCrops.insert(box);
            if (!region.parts.isEmpty()) formulaReadings.setMask(box,region.shape());
            OcrWord formula;
            formula.bounds = box;
            formula.layoutBlock = true;
            return QVector<Row>{{box, inlineFormula ? "mixed" : "math", {formula}}};
        }
        const QRegion shared = splitOnly ? QRegion{} : sharedAreas & region.shape();
        if (region.parts.isEmpty()) return analyze(gray,box,region.content,region.language,{},nullptr,shared);
        const QRegion owner = region.shape();
        QImage pixels = gray;
        {
            QPainter mask(&pixels);
            mask.setClipRegion(QRegion(box)-owner);
            mask.fillRect(box,Qt::white);
        }
        auto rows = analyze(pixels,box,region.content,region.language,{},&owner,shared);
        if (rows) for (const auto &row : *rows) for (const auto &word : row.words)
            if (word.layoutBlock) formulaReadings.setMask(word.bounds,owner);
        return rows;
    };
    // Generated nested crops can be incomplete until the parent's text
    // reading is available. Resolve those before dispatch, in either order.
    QSet<int> generated;
    for (int i=0; i<regions.size(); ++i)
        if ((regions[i].detectedLabel == "inline_formula_geometry" || isScannedFormula(regions[i])) &&
            core::nestedFormula(regions[i],regions))
            generated.insert(i);
    std::map<int, QVector<Row>> earlyRows;
    if (!splitOnly && parallelFormulas && !detectedFormulas && formulaProvider != &prose) {
        QList<QRect> boxes;
        for (int i = 0; i < page.imageRegions.size(); ++i) {
            const auto &region = page.imageRegions[i];
            if (region.notText || region.content != "math" || redundant.contains(i) || generated.contains(i)) continue;
            auto found = analyzeRegion(region);
            if (!found) return std::unexpected(found.error());
            for (const auto &row : *found) for (const auto &word : row.words)
                if (word.layoutBlock && (!inlineProvider || row.content != "mixed") && !boxes.contains(word.bounds))
                    boxes.append(word.bounds);
            earlyRows.emplace(i, std::move(*found));
        }
        formulaReadings.start(formulaProvider, image, settings, boxes, formulaBudget);
    }
    std::optional<core::OcrPage> baseline;
    if ((readBaseline || scanExclusions) && !initialReading) {
        auto reading = prose.recognize(image, settings, stop);
        if (!reading) return std::unexpected(reading.error());
        baseline = std::move(*reading);
        initialReading = &*baseline;
        baselines.emplace(page.language, *baseline);
    }
    // Get whole stacked equations before the inline scan can claim only
    // the numerator, denominator or the words along the fraction bar.
    // Do not probe a remote service or an inline-only configuration.
    const auto *localMath=dynamic_cast<const MathOcrEngine *>(formulaProvider);
    const auto *localInline=dynamic_cast<const MathOcrEngine *>(inlineProvider ? inlineProvider : formulaProvider);
    PageEquations equations;
    if (initialReading && !splitOnly && !detectedFormulas && regions.size()<1000) {
        const bool displays=includeUnmarked && localText && (scanExclusions || readBaseline) &&
                            localMath && localMath->supportsDisplayScan();
        const bool fractions=scanExclusions && localInline && localInline->supportsCropMasks();
        equations=pageEquations(gray,initialReading->words,settings,displays,fractions,stop);
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    }
    if (!equations.displays.isEmpty()) {
        QRegion reserved=seen;
        for (const auto &region : regions) if (region.notText) reserved|=region.shape();
        if (scanExclusions) reserved|=*scanExclusions;
        QList<QRect> boxes;
        for (const auto &box : equations.displays) {
            if (reserved.intersects(box) || regions.size()+boxes.size()>=1000) continue;
            boxes.append(box);
            reserved|=box;
        }
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        if (!boxes.isEmpty()) {
            // The configured instance may still be reading existing blocks.
            MathOcrEngine probe(MathOcrEngine::Backend::FastIMR);
            auto scan=settings;
            scan.historyRole=QStringLiteral("display-scan");
            if (equations.detail.isNull()) scan.inlineDetail={};
            auto displayed=probe.recognizeBoxes(image,scan,stop,boxes,warnings,std::min(formulaBudget,12000),
                                                {},MathOcrEngine::Pass::DisplayScan);
            if (!displayed) {
                if (displayed.error().cancelled) return std::unexpected(displayed.error());
                if (warnings) warnings->append(displayed.error().message);
            } else if (!displayed->words.isEmpty()) {
                QPainter mask(&uncovered);
                for (const auto &word : displayed->words) {
                    core::ImageRegion region;
                    region.id=QUuid::createUuid().toString(QUuid::WithoutBraces);
                    region.bounds=word.bounds;
                    region.content="math";
                    region.autoDetected=true;
                    region.detectedLabel="display_formula";
                    scannedDisplays.insert(word.bounds);
                    regions.append(region);
                    mask.fillRect(word.bounds,Qt::white);
                }
                page.imageRegions=regions;
                formulaReadings.rememberDisplays(std::move(*displayed));
            }
        }
    }
    if (scanExclusions && initialReading) {
        // Known equations are already in flight. Discover additional windows
        // from the same native reading used for text and failed formula crops.
        if (settings.progress) settings.progress(QStringLiteral("Locating inline formulas before splitting"),0,0);
        QVector<QRegion> windows;
        // A fraction embedded in prose belongs to the inline reader.
        // Request the whole span in the same batch as the other windows.
        for (const auto &candidate : equations.fractions) {
            windows.append(candidate.bounds);
            fractionRules.insert(candidate.bounds,candidate.rule);
        }
        const auto primary=pageFormulaWindows(image,initialReading->words,stop,&sharedScripts);
        windows+=equations.inlineWindows(primary);
        windows.removeIf([&](const auto &w){return scanExclusions->intersects(w);});
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        const auto reserved=reservePageFormulas(regions,windows,gray);
        if (!reserved.isEmpty()) {
            page.imageRegions=regions;
            QPainter mask(&uncovered);
            for (int i : reserved) {
                if (core::nestedFormula(regions[i],regions)) generated.insert(i);
                for (auto part : regions[i].shape()) mask.fillRect(part,Qt::white);
            }
        }
    }
    auto suppressed = redundant;
    for (int i = 0; i < page.imageRegions.size(); ++i) {
        auto &region = page.imageRegions[i];
        if (region.notText || suppressed.contains(i) || generated.contains(i)) continue;
        std::expected<QVector<Row>, OcrError> found = earlyRows.contains(i) ? std::move(earlyRows.at(i)) :
            analyzeRegion(region);
        if (!found) return std::unexpected(found.error());
        // An accepted inner crop takes priority over overlapping guesses in
        // the parent. Keep the unmodified baseline for failed formula reads.
        if (core::hasNestedFormulas(region, regions)) {
            for (int j=0; j<regions.size(); ++j) {
                const auto &child = regions[j];
                if (!core::containsFormula(region,child) || suppressed.contains(j)) continue;
                const auto shape = child.shape();
                // Reanalysis may have started with half an equation or
                // included a conjunction from a previous failed reading.
                // Prefer a complete ink-supported proposal for that same span.
                if (generated.contains(j) && std::ranges::any_of(*found,[&](const Row &row) {
                    return row.content == "mixed" && std::ranges::any_of(row.words,[&](const OcrWord &w) {
                        if (!w.layoutBlock || !w.bounds.contains(child.bounds.center())) return false;
                        const auto overlap = (formulaReadings.shape(w.bounds) & shape).boundingRect();
                        // Keep a complete row proposal if the early scan
                        // found only a fragment within that expression.
                        if (isScannedFormula(child)) {
                            // For identical ink prefer the established tight
                            // crop. Extra whitespace can change short indices.
                            if (std::abs(w.bounds.width()-child.bounds.width())<=6 &&
                                std::abs(w.bounds.height()-child.bounds.height())<=6 &&
                                inkBox(gray,w.bounds)==inkBox(gray,child.bounds)) return true;
                            return w.bounds.width()>child.bounds.width()+child.bounds.height()/2 &&
                                overlap.width()>=child.bounds.width()-4 && overlap.height()*2>=child.bounds.height();
                        }
                        if (!extensions.contains(w.bounds)) return false;
                        return overlap.width()*5 >= child.bounds.width()*4 && overlap.height()*2 >= child.bounds.height();
                    });
                })) {
                    suppressed.insert(j);
                    continue;
                }
                for (auto &row : *found) row.words.removeIf([&](const auto &w) {
                    if (w.layoutBlock && isScannedFormula(child))
                        return ink.shapeConflicts(shape,formulaReadings.shape(w.bounds));
                    return w.layoutBlock ? shape.intersects(formulaReadings.shape(w.bounds)) : shape.contains(w.bounds.center());
                });
            }
        }
        if (region.content.isEmpty() && !found->isEmpty()) {
            region.content = found->first().content;
            for (const auto &row : *found) if (row.content != region.content) region.content = "mixed";
        }
        for (auto &row : *found) row.sourceRegion = i;
        rows += *found;
    }
    for (int i=0; i<regions.size(); ++i) {
        if (!generated.contains(i) || suppressed.contains(i)) continue;
        auto found = analyzeRegion(regions[i]);
        if (!found) return std::unexpected(found.error());
        for (auto &row : *found) row.sourceRegion = i;
        rows += *found;
    }
    auto occupied = regions;
    if (includeUnmarked && !symbolEvidence.crops.isEmpty()) {
        QPainter mask(&uncovered);
        for (const auto &box : symbolEvidence.crops) {
            mask.fillRect(box,Qt::white);
            occupied.append({{},box});
        }
    }
    const QRect remaining = includeUnmarked ? inkBox(uncovered, uncovered.rect()) : QRect{};
    auto detected = analyze(uncovered, remaining, detectedFormulas ? QStringLiteral("text") : QString{}, page.language, occupied);
    if (!detected) return std::unexpected(detected.error());
    int lastText = -1;
    for (const auto &row : *detected) {
        // A rectangular proposal can still span an excluded hole in the mask.
        const auto overlaps = [&](const QRect &box) {
            return std::ranges::any_of(regions, [&](const auto &r) { return ink.shapeConflicts(box,r.shape()); });
        };
        if (overlaps(row.box)) { lastText = -1; continue; }
        if (lastText >= 0 && row.content == "text") {
            auto &bounds = page.imageRegions[lastText].bounds;
            const int gap = row.box.top() - bounds.bottom();
            if (gap > 0 && gap <= row.box.height() && std::abs(bounds.left()-row.box.left()) <= row.box.height()
                && !overlaps(bounds.united(row.box))) {
                bounds |= row.box;
                continue;
            }
        }
        lastText = row.content == "text" ? page.imageRegions.size() : -1;
        page.imageRegions.append({QUuid::createUuid().toString(QUuid::WithoutBraces), row.box, {}, false, row.content, true});
    }
    const auto limitBlocks = [&](QVector<core::ImageRegion> &blocks) {
        if (blocks.size() <= 1000) return true;
        if (!initialReading) return false;
        blocks.resize(1000);
        if (warnings) warnings->append(QStringLiteral("Only the first 1000 block outlines are shown."));
        return true;
    };
    if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
    rows += *detected;
    // Another block may have produced a native row for a borrowed limit.
    // Keep that baseline available for fallback; emit the ink only once.
    if (baselines.size() != 1) {
        QRegion formulaInk;
        for (const auto &row : rows) for (const auto &w : row.words)
            if (w.layoutBlock && (inlineCrops.contains(w.bounds) || symbolEvidence.crops.contains(w.bounds)))
                formulaInk |= formulaReadings.shape(w.bounds);
        for (auto &row : rows) row.words.removeIf([&](const OcrWord &w) {
            return !w.layoutBlock && !w.reviewed && formulaInk.contains(w.bounds.center());
        });
    }
    // A normal prose page keeps Tesseract's paragraphs, columns, IDs and reading order.
    const auto withDetectedBlocks = [&] {
        auto original = *initialReading;
        original.imageRegions = page.imageRegions;
        original.words.removeIf([&](const auto &word) {
            return std::ranges::any_of(regions, [&](const auto &r) {
                return r.notText && r.shape().contains(word.bounds.center());
            });
        });
        original.rebuildHierarchy();
        return original;
    };
    if (baselines.size() == 1 && std::ranges::all_of(rows, [](const auto &row) { return row.content == "text"; })) {
        auto original = baselines.begin()->second;
        original.words.removeIf([&](const auto &word) {
            const auto contains = [&](const auto &r) { return r.shape().contains(word.bounds.center()); };
            return (!includeUnmarked && !std::ranges::any_of(regions, contains)) ||
                std::ranges::any_of(regions, [&](const auto &r) { return r.notText && contains(r); });
        });
        if (!splitOnly) restoreRecoveredText(original, rows, sharedAreas);
        original.rebuildHierarchy();
        original.imageRegions = textBlocksFromReading(original, regions, page.imageRegions, ink);
        if (!limitBlocks(original.imageRegions))
            return std::unexpected(OcrError{QStringLiteral("More than 1000 blocks detected. Select a smaller area.")});
        if (splitOnly) {
            page.imageRegions = original.imageRegions;
            return page;
        }
        return original;
    }
    if (!limitBlocks(page.imageRegions))
        return std::unexpected(OcrError{QStringLiteral("More than 1000 blocks detected. Select a smaller area.")});
    if (splitOnly) return page;
    if (baselines.size() == 1) {
        // Detection may combine several baselines or interleave columns. It can
        // propose replacements, but cannot reorder the native reading.
        auto original = baselines.begin()->second;
        original.words.removeIf([&](const auto &word) {
            const auto contains = [&](const auto &r) { return r.shape().contains(word.bounds.center()); };
            return (!includeUnmarked && !std::ranges::any_of(regions, contains)) ||
                std::ranges::any_of(regions, [&](const auto &r) { return r.notText && contains(r); });
        });
        QVector<Row> recovered;
        for (auto row : rows) if (row.recovered) {
            row.words.removeIf([&](const auto &word) {
                if (word.layoutBlock) return true;
                // Masking a formula can expose the text at the beginning
                // of a joined token. It is already present in the native
                // word and will be split off if the reading is accepted.
                if (word.text.size()<2) return false;
                return std::ranges::any_of(original.words,[&](const auto &source) {
                    if (!source.bounds.contains(word.bounds.center()) || source.text.size()<=word.text.size() ||
                        !source.text.startsWith(word.text)) return false;
                    const auto split=attachedProse(gray,source);
                    return split && split->prefix.text==word.text &&
                        word.bounds.contains(split->prefix.bounds.center()) &&
                        split->prefix.bounds.contains(word.bounds.center());
                });
            });
            recovered.append(std::move(row));
        }
        restoreRecoveredText(original, recovered, sharedAreas);
        QHash<int,SharedScripts> upperWords;
        if (!sharedScripts.isEmpty()) {
            for (int i=0;i<original.words.size();++i)
                for (const auto &group : sharedScripts)
                    if (original.words[i].bounds==group.word) upperWords.insert(i,group);
        }
        QList<QRect> boxes;
        QVector<bool> inlineMath;
        QVector<QVector<int>> covered;
        QHash<QRect,FormulaBoundary> prefixes;
        QHash<QRect,core::OcrWord> suffixes;
        QSet<QRect> tentative;
        QSet<int> claimed;
        const auto mathWords = formulaWords(original.words);
        for (const auto &row : rows) for (const auto &proposal : row.words) {
            if (!proposal.layoutBlock || boxes.contains(proposal.bounds)) continue;
            const bool forced = std::ranges::any_of(regions, [&](const auto &r) {
                // Applied model classifications keep autoDetected so layout can
                // be refreshed. Honor their Math type even when text OCR reads
                // formula symbols as Cyrillic prose.
                return (!r.autoDetected || !r.detectedLabel.isEmpty()) && r.content == "math" &&
                    r.shape().contains(proposal.bounds.center());
            });
            if (!forced && ruledDiagram(gray, proposal.bounds)) continue;
            QVector<int> span;
            QString tokens;
            bool unsafe = false;
            for (int i = 0; i < original.words.size(); ++i) {
                const auto &word = original.words[i];
                // One native box can cover two detached marks. It must
                // never be the anchor of just one of their replacements.
                // Attribute each mark by its ink after verification.
                if (upperWords.contains(i) && scannedCrops.contains(proposal.bounds)) continue;
                auto point=word.bounds.center();
                if ((span.isEmpty() || fractionRules.contains(proposal.bounds)) &&
                    (scannedCrops.contains(proposal.bounds) || scannedDisplays.contains(proposal.bounds)) &&
                    word.bounds.left()<proposal.bounds.left() && word.bounds.intersects(proposal.bounds)) {
                    if (const auto split=attachedProse(gray,word); split &&
                        !proposal.bounds.intersects(split->prefix.bounds) &&
                        proposal.bounds.contains(split->variable.center()) &&
                        formulaReadings.owns(proposal.bounds,split->variable.center())) {
                        point=split->variable.center();
                        prefixes.insert(proposal.bounds,*split);
                    }
                }
                if (scannedCrops.contains(proposal.bounds) && proposal.bounds.intersects(word.bounds) &&
                    proposal.bounds.right()<word.bounds.right() && proposal.bounds.left()<=word.bounds.left()) {
                    auto tail=trailingDelimiter(gray,word);
                    if (!tail && proposal.bounds.top()<word.bounds.top()) tail=trailingConjunction(gray,word);
                    if (tail && proposal.bounds.right()<tail->bounds.left()) {
                        point=proposal.bounds.intersected(word.bounds).center();
                        suffixes.insert(proposal.bounds,*tail);
                    }
                }
                if (!proposal.bounds.contains(point) || !formulaReadings.owns(proposal.bounds,point)) continue;
                span.append(i);
                tokens += word.text;
                if (!forced && !mathWords.contains(i) && !symbolEvidence.nativeSymbols.contains(word.bounds) &&
                    !extensions.value(proposal.bounds).contains(word.bounds.center()) && proseWord(word.text)) unsafe = true;
            }
            if (!forced) {
                static const QRegularExpression operand(QStringLiteral("[\\p{L}\\p{N}]"));
                const bool fraction = mathInk(gray, proposal.bounds);
                if (span.isEmpty()) {
                    // A few strokes cut from a skipped glyph are not a formula.
                    // Unread display fractions still have a complete, wide crop.
                    if (!symbolEvidence.crops.contains(proposal.bounds) &&
                        (!fraction || proposal.bounds.width()*5 < proposal.bounds.height()*3)) unsafe = true;
                } else if (!tokens.contains(operand) && !fraction && !symbolEvidence.crops.contains(proposal.bounds)) unsafe = true;
            }
            // Heuristic crops cannot cross unrelated native reading spans.
            // An explicit/model Formula block has stronger geometry: replace
            // only its covered words even when Tesseract interleaves another
            // row's tokens. Words outside the accepted block stay in place.
            if (!forced && !symbolEvidence.crops.contains(proposal.bounds) && !extensions.contains(proposal.bounds) && !span.isEmpty() &&
                span.last()-span.first()+1 != span.size()) unsafe = true;
            if (std::ranges::any_of(span,[&](int i){return claimed.contains(i);}) &&
                !sharedAreas.intersects(proposal.bounds)) unsafe = true;
            if (unsafe) continue;
            if (!forced || scannedCrops.contains(proposal.bounds)) tentative.insert(proposal.bounds);
            boxes.append(proposal.bounds);
            inlineMath.append(row.content == "mixed");
            covered.append(span);
            for (int i : span) claimed.insert(i);
        }
        QStringList failures;
        core::OcrPage formulas;
        if (detectedFormulas) {
            formulas = *detectedFormulas;
        } else if (!boxes.isEmpty()) {
            auto result = formulaReadings.recognizeRouted(formulaProvider,inlineProvider,image,settings,stop,
                                                          boxes,inlineMath,&failures,formulaBudget);
            if (!result) {
                if (result.error().cancelled || stop.stop_requested()) return std::unexpected(result.error());
                failures.append(result.error().message);
            } else formulas = std::move(*result);
        }
        // Compare successful equation crops before consuming their native
        // tokens. A failed first crop leaves its neighbor eligible.
        struct FormulaReading {
            int wordIndex, crop;
            bool padded;
        };
        QVector<FormulaReading> ranked;
        for (int i=0; i<formulas.words.size(); ++i) {
            const auto &word=formulas.words[i];
            const auto box = word.bounds;
            const int crop = boxes.indexOf(box);
            if (crop < 0) continue;
            // A speculative local retry must not hide a better adjacent
            // result or override native text with an incomplete crop.
            if (word.geometryInferred && word.readingEngine=="rapid-latex-ocr" &&
                tentative.contains(box) && !plausiblePageFallback(gray,word,covered[crop].size())) continue;
            const QRect inkBounds = sharedAreas.intersects(box) ? inkBox(gray,box) : QRect{};
            ranked.append({i,crop,!inkBounds.isEmpty() && box.adjusted(1,1,-1,-1).contains(inkBounds)});
        }
        std::ranges::stable_sort(ranked,std::greater{},[&](const FormulaReading &r) {
            return std::tuple(r.padded,formulas.words[r.wordIndex].confidence,covered[r.crop].size());
        });
        QVector<FormulaReading> accepted;
        for (const auto &reading : ranked) {
            const auto &candidate = covered[reading.crop];
            const auto &box = boxes[reading.crop];
            if (!candidate.isEmpty() && sharedAreas.intersects(box) &&
                std::ranges::any_of(accepted,[&](const FormulaReading &prior) {
                    if (!sharedAreas.intersects(box & boxes[prior.crop])) return false;
                    const auto &other = covered[prior.crop];
                    const auto common = std::ranges::count_if(candidate,[&](int token){return other.contains(token);});
                    // A token at the edge can be shared by distinct expressions.
                    return common && common*3 >= 2*std::max(candidate.size(),other.size());
                })) continue;
            accepted.append(reading);
        }
        std::ranges::sort(accepted,{},&FormulaReading::wordIndex);
        QHash<int, QVector<OcrWord>> replacements;
        QRegion verifiedScripts;
        QSet<int> removed;
        QVector<Row> insertions;
        for (const auto &reading : accepted) {
            auto formula = formulas.words[reading.wordIndex];
            const int crop = reading.crop;
            for (const auto &row : formulas.recognitionEvidence) {
                if (row.provenance.inputArea == formula.bounds && !row.text.isEmpty() &&
                    row.structuredOutput.contains("formula_row_sections")) {
                    formula.text = formulaRowLatex(row, original.words);
                    break;
                }
            }
            const auto &span = covered[crop];
            const auto prefix=prefixes.constFind(formula.bounds);
            if (prefix!=prefixes.cend() && (span.isEmpty() || !formula.text.startsWith(prefix->letter) ||
                (prefix->printedAssignment && (!formula.text.startsWith(QString(prefix->letter)+'=') ||
                                               !formula.readingEngine.startsWith("fastimr") || formula.confidence<90)) ||
                (prefix->indexed && (formula.readingEngine!="fastimr-book" || formula.confidence<93 ||
                                     !formula.text.mid(1).startsWith("_{"))))) continue;
            const auto suffix=suffixes.constFind(formula.bounds);
            if (suffix!=suffixes.cend()) {
                if (formula.confidence<93 || !formula.readingEngine.startsWith("fastimr")) continue;
                if (suffix->text=="]" || suffix->text==")") {
                    if (!formula.text.endsWith('.') || !formula.text.contains('=')) continue;
                    QString native;
                    for (int j : span) native+=original.words[j].text;
                    if (!native.endsWith(suffix->text) ||
                        !preservesInlineStructure(native.chopped(1),formula.text)) continue;
                } else if (!formula.text.contains("_{") || !formula.text.contains("^{")) continue;
            }
            if (scannedCrops.contains(formula.bounds)) {
                // A shared native token can have its centre in the prose
                // between two formulae. Check each upper mark separately.
                QVector<int> context=span;
                int stars=0;
                for (auto it=upperWords.cbegin();it!=upperWords.cend();++it) {
                    if (!formula.bounds.intersects(it->word)) continue;
                    const auto shape=formulaReadings.shape(formula.bounds);
                    const int coveredMarks=int(shape.contains(it->left))+int(shape.contains(it->right));
                    if (!coveredMarks) continue;
                    stars+=coveredMarks;
                    context.append(it.key());
                }
                if (stars && (!formula.readingEngine.startsWith("fastimr") || formula.confidence<93 ||
                    formula.text.count("^{\\ast}")+formula.text.count("^{*}")<stars)) continue;
                if (!plausiblePageFormula(original.words,context,formula,gray,fractionRules.value(formula.bounds),
                                          equations.detail))
                    continue;
            } else if (inlineMath[crop] && !span.isEmpty() && inlineExpressionEnd(original.words,span.first())==span.last()) {
                QString native;
                for (int j : span) native+=original.words[j].text;
                if (!preservesInlineStructure(native,formula.text)) continue;
            }
            if (inlineMath[crop]) formula.text = "\\(" + formula.text + "\\)";
            formula.scripts.clear();
            formula.originalText = formula.text;
            readIsolatedSymbol(formula,symbolEvidence,image,settings,inlineMath[crop],formulas.recognitionHistory);
            formula.id = original.id + "/math-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
            formula.sourceWordIds.clear();
            if (span.isEmpty()) {
                insertions.append({formula.bounds, "math", {formula}, true});
                continue;
            }
            // A numerator can occur several tokens before its denominator.
            // Anchor to the native line crossing the body of the expression,
            // even if the remaining prose ends far to its left.
            const bool inlineCrop = inlineCrops.contains(formula.bounds);
            int position = span.first();
            if (prefix!=prefixes.cend()) {
                // Text OCR can report a numerator on an earlier line,
                // before the word that shares ink with the first variable.
                for (int i : span)
                    if (original.words[i].bounds.contains(prefix->variable.center())) {
                        position=i;
                        break;
                    }
            } else if (inlineCrop) {
                const auto center = formula.bounds.center().y();
                for (int i : span) {
                    const auto &b = original.words[i].bounds;
                    if (std::abs(b.center().y()-center) <= std::max(2,b.height()/2)) {
                        position = i;
                        break;
                    }
                }
            }
            const auto &anchor = original.words[position];
            if (settings.refineInlineScripts && inlineMath[crop] && span.size()==1 &&
                keepNativePower(gray,anchor,formula)) continue;
            formula.block = anchor.block;
            formula.paragraph = anchor.paragraph;
            formula.line = anchor.line;
            if (!upperWords.isEmpty() && scannedCrops.contains(formula.bounds)) {
                const auto shape=formulaReadings.shape(formula.bounds);
                for (auto it=upperWords.cbegin();it!=upperWords.cend();++it)
                    if (shape.contains(it->left) || shape.contains(it->right))
                        formula.sourceWordIds+=original.words[it.key()].sourceWordIds;
                verifiedScripts|=shape;
            }
            for (int i : span) {
                formula.sourceWordIds += original.words[i].sourceWordIds;
                removed.insert(i);
            }
            QVector<OcrWord> replacement{formula};
            if (prefix!=prefixes.cend()) replacement.prepend(prefix->prefix);
            if (suffix!=suffixes.cend()) replacement.append(*suffix);
            // A final prose dash can share a native token with an operand.
            // Separate it only after the formula was read successfully.
            if (inlineCrop) for (int i : span) {
                const auto &native = original.words[i];
                if (!native.text.endsWith(QChar(0x2014)) || native.bounds.right() <= formula.bounds.right()) continue;
                QRect tail = native.bounds;
                tail.setLeft(formula.bounds.right()+1);
                const auto dash = inkBox(gray,tail);
                if (dash.width() < 3*dash.height() || dash.isEmpty()) continue;
                OcrWord mark;
                mark.bounds = dash;
                mark.block = anchor.block;
                mark.paragraph = anchor.paragraph;
                mark.line = anchor.line;
                mark.text = mark.originalText = QChar(0x2014);
                replacement.append(mark);
                break;
            }
            if (inlineCrop && std::abs(anchor.bounds.center().y()-formula.bounds.center().y()) >
                    std::max(2,anchor.bounds.height()/2))
                insertions.append({formula.bounds,"mixed",replacement,true});
            else replacements[position] += replacement;
        }
        for (auto it=upperWords.cbegin();it!=upperWords.cend();++it)
            if (verifiedScripts.contains(it->left) && verifiedScripts.contains(it->right))
                removed.insert(it.key());
        QVector<OcrWord> words;
        for (int i = 0; i < original.words.size(); ++i) {
            if (replacements.contains(i)) words += replacements.value(i);
            else if (!removed.contains(i)) words.append(original.words[i]);
        }
        original.words = std::move(words);
        restoreRecoveredText(original, insertions, sharedAreas);
        // Display equations need their own export/editing regions. Split only
        // at those boundaries; retain native paragraphs and lines within prose.
        int nextBlock = 0;
        for (const auto &word : original.words) nextBlock = std::max(nextBlock, word.block);
        int previousSourceBlock = -1, proseBlock = -1;
        QSet<int> usedBlocks;
        bool afterDisplay = false;
        for (auto &word : original.words) {
            const int sourceBlock = word.block;
            if (word.layoutBlock && !word.text.startsWith("\\(")) {
                word.block = ++nextBlock;
                afterDisplay = true;
            } else {
                if (afterDisplay || sourceBlock != previousSourceBlock) {
                    proseBlock = usedBlocks.contains(sourceBlock) ? ++nextBlock : sourceBlock;
                    usedBlocks.insert(sourceBlock);
                }
                word.block = proseBlock;
                afterDisplay = false;
            }
            previousSourceBlock = sourceBlock;
        }
        original.regions.clear();
        original.rebuildHierarchy();
        if (!formulas.words.isEmpty()) original.engineId = page.engineId;
        QSet<QString> formulaIds;
        for (const auto &word : original.words) if (word.layoutBlock) formulaIds.insert(word.id);
        for (auto &region : original.regions) {
            bool allMath = true;
            for (const auto &paragraph : region.paragraphs) for (const auto &line : paragraph.lines)
                for (const auto &id : line.wordIds) if (!formulaIds.contains(id)) allMath = false;
            if (allMath) region.type = "equation";
        }
        original.imageRegions = textBlocksFromReading(original, regions, page.imageRegions, ink);
        if (!limitBlocks(original.imageRegions))
            return std::unexpected(OcrError{QStringLiteral("More than 1000 blocks detected. Select a smaller area.")});
        if (warnings && !failures.isEmpty())
            warnings->append(failures.join('\n') + QStringLiteral(" Kept native OCR for failed equation crops."));
        appendRecognitionEvidence(original, formulas);
        return original;
    }
    // With multiple text languages there is no single page baseline. Insert
    // each nested formula in its parent's line before emitting the rows.
    for (auto &child : rows) {
        if (child.sourceRegion < 0 || !core::nestedFormula(regions[child.sourceRegion], regions) ||
            child.words.isEmpty()) continue;
        auto line = std::ranges::find_if(rows, [&](const Row &row) {
            return row.sourceRegion >= 0 && !row.words.isEmpty() &&
                core::containsFormula(regions[row.sourceRegion], regions[child.sourceRegion]) &&
                child.box.top() <= row.box.center().y() && row.box.center().y() <= child.box.bottom();
        });
        if (line == rows.end()) continue;
        line->content = "mixed";
        line->words += child.words;
        std::ranges::stable_sort(line->words, {}, [](const auto &w){return w.bounds.left();});
        child.words.clear();
    }
    std::ranges::stable_sort(rows, {}, [](const Row &row) { return std::pair(row.box.top(), row.box.left()); });
    for (const auto &[language, baseline] : baselines) appendRecognitionEvidence(page, baseline);
    QList<QRect> boxes;
    QList<int> indices;
    QVector<bool> inlineBoxes;
    QStringList types;
    QVector<int> owners;
    for (const auto &row : rows) {
        if (row.words.isEmpty()) continue;
        types.append(row.content);
        owners.append(row.sourceRegion);
        for (auto word : row.words) {
            if (word.layoutBlock) {
                boxes.append(word.bounds);
                indices.append(page.words.size());
                inlineBoxes.append(row.content == "mixed");
            }
            word.id.clear(); word.sourceWordIds.clear();
            word.block = types.size(); word.line = word.paragraph = 1;
            page.words.append(std::move(word));
        }
    }
    if (!boxes.isEmpty()) {
        auto formulas = formulaReadings.recognizeRouted(formulaProvider,inlineProvider,image,settings,stop,
                                                        boxes,inlineBoxes,nullptr,formulaBudget);
        if (formulas && formulas->words.size() != boxes.size())
            formulas = std::unexpected(OcrError{QStringLiteral("Local math OCR returned an incomplete set of crops.")});
        if (!formulas) {
            if (!initialReading || formulas.error().cancelled || stop.stop_requested()) return std::unexpected(formulas.error());
            if (warnings) warnings->append(formulas.error().message + QStringLiteral(" Kept the Tesseract reading and block labels."));
            return withDetectedBlocks();
        }
        for (int i = 0; i < indices.size(); ++i) {
            auto &word = page.words[indices[i]];
            word.text = formulas->words[i].text;
            if (types[word.block-1] == "mixed") word.text = "\\(" + word.text + "\\)";
            word.scripts.clear();
            word.originalText = word.text;
            word.readingEngine = formulas->words[i].readingEngine;
            word.confidence = formulas->words[i].confidence;
            word.formulaConfidence = formulas->words[i].formulaConfidence;
            word.geometryInferred = formulas->words[i].geometryInferred;
            word.sourceBoxes = formulas->words[i].sourceBoxes;
            readIsolatedSymbol(word,symbolEvidence,image,settings,types[word.block-1] == "mixed",formulas->recognitionHistory);
        }
        appendRecognitionEvidence(page, *formulas);
    }
    // Different language baselines (and math-only blocks) produce independent
    // readings. Reconcile across their source crops before building the hierarchy.
    if (!sharedAreas.isEmpty()) {
        QVector<QVector<OcrWord>> blockWords(regions.size());
        QVector<OcrWord> unmarked;
        for (auto &word : page.words) {
            const int owner = owners[word.block-1];
            (owner < 0 ? unmarked : blockWords[owner]).append(std::move(word));
        }
        for (int i=0; i<regions.size(); ++i) {
            if (blockWords[i].isEmpty() || !sharedAreas.intersects(regions[i].bounds)) continue;
            for (int j=i+1; j<regions.size(); ++j) {
                if (blockWords[j].isEmpty() || !regions[i].bounds.intersects(regions[j].bounds)) continue;
                const auto first = regions[i].shape(), second = regions[j].shape();
                core::reconcileOverlap(blockWords[i],blockWords[j],first & second,first,second);
            }
        }
        page.words = std::move(unmarked);
        for (auto &words : blockWords) page.words += std::move(words);
        std::ranges::stable_sort(page.words, {}, &OcrWord::block);
    }
    page.rebuildHierarchy();
    int regionIndex = 0, previousBlock = -1;
    for (const auto &word : page.words) {
        if (word.block == previousBlock) continue;
        previousBlock = word.block;
        page.regions[regionIndex++].type = types[word.block-1] == "math" ? QStringLiteral("equation") : QStringLiteral("text");
    }
    return page;
}

// Compare candidates only after all the crops have returned. Repeated
// readings of one crop are not independent dictionary examples.
static std::optional<OcrWord> choosePattern(const core::OcrPage &page, const SymbolCrop &crop,
    const QVector<OcrWord> &variants, const QImage &gray, const BookSubscripts &dictionary,
    bool &ambiguous)
{
    std::optional<OcrWord> best;
    int bestSupport=-1;
    QString bestKey;
    const auto &native=page.words[crop.words.first()];
    ambiguous=false;
    for (auto reading : variants) {
        // The surrounding inline expression already determines the size.
        static const QRegularExpression sizeCommand(R"(^\s*\\scriptstyle\b\s*)");
        reading.text.remove(sizeCommand);
        if (!preferSymbolReading(crop,page,reading)) continue;
        reading.bounds=crop.shape.boundingRect();
        reading.fontFamily=native.fontFamily;
        reading.italic=native.italic;
        reading.bold=native.bold;
        const int support=formulaIndexSupport(reading,gray,dictionary);
        if (support<0 || support<bestSupport) continue;
        auto key=core::unicodeMath(reading.text).value_or(reading.text).simplified().remove(' ');
        if (!crop.symbol.suffix.isEmpty() && key.endsWith(crop.symbol.suffix)) key.chop(1);
        if (support==bestSupport && key!=bestKey) {
            ambiguous=true;
            continue;
        }
        if (support>bestSupport) ambiguous=false;
        // With identical evidence prefer the simpler equivalent markup.
        if (support==bestSupport && best && (best->confidence>reading.confidence ||
            (best->confidence==reading.confidence && best->text.size()<=reading.text.size()))) continue;
        best=std::move(reading);
        bestKey=key;
        bestSupport=support;
    }
    return ambiguous ? std::nullopt : best;
}

static QVector<QPair<QString,QString>> patternWords(const core::OcrPage &page, const SymbolCrop &crop)
{
    QVector<QPair<QString,QString>> words;
    for (int i : crop.words) words.append({page.words[i].id,page.words[i].text});
    return words;
}

bool revisitInlinePatterns(core::OcrPage &page, const QImage &image, const BookSubscripts &book,
                           bool unicode, std::stop_token stop)
{
    if (book.examples.isEmpty() || page.imageRegions.size()>=1000 ||
        std::ranges::none_of(book.pending,[&](const auto &p){return p.page==page.number;})) return false;
    const auto gray=image.convertToFormat(QImage::Format_Grayscale8);
    const auto crops=inlinePatternCrops(gray,page,stop);
    bool changed=false;
    QSet<int> removed;
    for (const auto &crop : crops) {
        if (stop.stop_requested() || page.imageRegions.size()>=1000) break;
        const auto words=patternWords(page,crop);
        for (const auto &p : book.pending) {
            if (p.page!=page.number || p.words!=words ||
                p.bounds!=crop.shape.boundingRect()) continue;
            bool ambiguous;
            auto best=choosePattern(page,crop,p.readings,gray,book,ambiguous);
            if (!best || formulaIndexSupport(*best,gray,book)<=0) continue;
            acceptInlineReading(page,crop,std::move(*best),{},removed,unicode);
            changed=true;
            break;
        }
    }
    if (changed) {
        for (int j=page.words.size()-1; j>=0; --j)
            if (removed.contains(j)) page.words.removeAt(j);
        page.rebuildHierarchy();
    }
    return changed;
}

static void refineInlineSymbols(core::OcrPage &page, const QImage &image, IOcrEngine *provider,
    const OcrOptions &options, std::stop_token stop, QStringList *warnings,
    const QVector<core::ImageRegion> &previous, BookSubscripts *dictionary=nullptr)
{
    if (page.imageRegions.size() >= 1000 || std::ranges::none_of(page.imageRegions, [](const auto &r) {
            return r.content == "mixed" && !r.notText;
        })) return;
    auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    auto crops = dictionary ? inlinePatternCrops(gray,page,stop) : inlineSymbolCrops(gray,page,stop);
    if (crops.isEmpty() || stop.stop_requested()) return;

    // Mask all disjoint crops together so local formula OCR can batch them.
    QList<QRect> boxes;
    QRegion occupied;
    {
        QPainter mask(&gray);
        for (const auto &crop : crops) {
            const auto box = crop.shape.boundingRect();
            if (occupied.intersects(box) || !gray.rect().contains(box)) continue;
            occupied |= box;
            boxes.append(box);
            for (QRect part : QRegion(box)-crop.shape) mask.fillRect(part,Qt::white);
            if (boxes.size()+page.imageRegions.size() >= 1000) break;
        }
    }
    if (boxes.isEmpty()) return;
    // Request a second reading of the same pixels with the white margins
    // removed. Put variants last so every original gets the first chance
    // within the existing time budget. Keep the original ownership mask.
    QHash<QRect,QRect> owners;
    if (dictionary) {
        const auto originals=boxes;
        for (const auto &box : originals) {
            if (stop.stop_requested()) return;
            const auto tight=inkBox(gray,box);
            if (tight.isEmpty() || tight==box || boxes.contains(tight)) continue;
            owners.insert(tight,box);
            boxes.append(tight);
        }
    }
    QStringList failures;
    auto alternatives = recognizeFormulaBoxes(provider,gray,options,stop,boxes,&failures,
                                               std::min(options.timeoutMs,30000));
    if (warnings) *warnings += failures;
    if (!alternatives) {
        if (warnings && !stop.stop_requested()) warnings->append(alternatives.error().message);
        return;
    }
    appendRecognitionEvidence(page,*alternatives);
    QHash<QRect,QVector<OcrWord>> readings;
    for (const auto &word : std::as_const(alternatives->words))
        readings[owners.value(word.bounds,word.bounds)].append(word);
    QSet<int> removed;
    for (const auto &crop : crops) {
        if (stop.stop_requested()) return;
        const auto box=crop.shape.boundingRect();
        const auto variants=readings.value(box);
        if (variants.isEmpty()) continue;
        if (!dictionary) {
            if (preferSymbolReading(crop,page,variants.first()))
                acceptInlineReading(page,crop,variants.first(),previous,removed);
            continue;
        }
        bool ambiguous;
        auto best=choosePattern(page,crop,variants,gray,*dictionary,ambiguous);
        if (best) acceptInlineReading(page,crop,std::move(*best),previous,removed);
        else if (ambiguous && dictionary->pending.size()<256)
            dictionary->pending.append({page.number,patternWords(page,crop),box,variants});
    }
    for (int j=page.words.size()-1; j>=0; --j)
        if (removed.contains(j)) page.words.removeAt(j);
    page.rebuildHierarchy();
}

std::expected<core::OcrPage, OcrError> recognizeSmartBlocks(const QImage &image, const OcrOptions &options,
    const QVector<core::ImageRegion> &savedRegions, bool splitOnly, std::stop_token stop, bool includeUnmarked,
    const core::OcrPage *initialReading, QStringList *warnings, IOcrEngine *textProvider, IOcrEngine *formulaProvider,
    bool readBaseline, bool parallelFormulas, BookSubscripts *book, const QRegion *scanExclusions,
    IOcrEngine *inlineProvider)
{
    // Page OCR may borrow ink from adjacent text or unmarked margins. Selected
    // block OCR has a fixed output coordinate frame and stays within that block.
    auto regions = savedRegions;
    QImage gray(image.size(), QImage::Format_Grayscale8);
    gray.fill(Qt::white);
    {
        QPainter painter(&gray);
        painter.drawImage(0, 0, image);
    }
    QImage uncovered=gray;
    if (includeUnmarked && maskScanFrame(uncovered))
        regions.removeIf([&](const auto &r){return automaticFrameStrip(r,gray,uncovered);});
    auto *inlineReader = inlineProvider ? inlineProvider : formulaProvider;
    const bool refine = !splitOnly && options.refineInlineScripts &&
        (inlineReader || !MathOcrEngine::pythonPath().isEmpty());
    // Revalidate automatic children against the native line on each run.
    // Edited outlines and explicitly selected children remain authoritative.
    if (refine) regions.removeIf([&](const auto &r) {
        return r.autoDetected && r.detectedLabel=="inline_script" && core::nestedFormula(r,savedRegions);
    });
    auto crops = regions;
    bool adjusted = false;
    const bool detectFormulas = includeUnmarked && !splitOnly && !formulaProvider && MathOcrEngine::useUniMERNet() &&
        std::ranges::all_of(regions, [](const auto &r) {
            return r.autoDetected && !r.notText && r.language.isEmpty() && r.parts.isEmpty() &&
                (r.detectedLabel.isEmpty() || r.detectedLabel == "embedding" || r.detectedLabel == "isolated");
        });
    if (!detectFormulas && !splitOnly && std::ranges::any_of(regions,[&](const auto &r) {
            return !r.notText && r.content == "math" && (!r.autoDetected || !r.detectedLabel.isEmpty()) &&
                (includeUnmarked || core::nestedFormula(r,regions));
        })) {
        crops = growFormulaBlocks(image,regions,stop,!includeUnmarked);
        adjusted = crops.size() != regions.size();
        // The refinement command marks edited blocks as manual. During OCR
        // these are temporary input bounds; retain each original classification.
        for (auto &crop : crops) {
            const auto original = std::ranges::find(regions,crop.id,&core::ImageRegion::id);
            if (original == regions.end()) continue;
            const auto shape = crop.shape();
            adjusted |= shape != original->shape();
            crop = *original;
            crop.setShape(shape);
        }
    }
    std::optional<core::OcrPage> detectedFormulas;
    if (detectFormulas) {
        MathOcrEngine local;
        QStringList failures;
        auto reading = local.recognizeBoxes(image, options, stop, {}, &failures, 300000);
        if (!reading) {
            if (reading.error().cancelled || stop.stop_requested()) return std::unexpected(reading.error());
            failures.append(reading.error().message);
        } else {
            crops.clear();
            detectedFormulas = std::move(*reading);
            QSet<QRect> inlineBoxes;
            for (const auto &item : local.lastStructuredOutput()["results"].toArray()) {
                const auto entry = item.toObject();
                const auto b = entry["box"].toArray();
                if (entry["label"] == "embedding" && b.size() == 4)
                    inlineBoxes.insert(QRect(b[0].toInt(), b[1].toInt(), b[2].toInt(), b[3].toInt()));
            }
            for (const auto &word : detectedFormulas->words) {
                core::ImageRegion region{QUuid::createUuid().toString(QUuid::WithoutBraces), word.bounds, {}, false, "math", true};
                region.detectedLabel = inlineBoxes.contains(word.bounds) ? "embedding" : "isolated";
                crops.append(std::move(region));
            }
        }
        if (warnings) *warnings += failures;
    }
    auto result = recognizeBlocks(image,gray,std::move(uncovered),options,crops,splitOnly,stop,includeUnmarked,initialReading,
                                  warnings,textProvider,formulaProvider,readBaseline,parallelFormulas,
                                  detectedFormulas ? &*detectedFormulas : nullptr,scanExclusions,inlineProvider);
    if (result && adjusted) {
        const core::RegionInk ink(image);
        auto outlines = regions;
        for (const auto &r : result->imageRegions) {
            auto saved = std::ranges::find(outlines,r.id,&core::ImageRegion::id);
            if (saved != outlines.end()) {
                if (isScannedFormula(r) && saved->autoDetected && saved->detectedLabel=="inline_formula" &&
                    saved->content=="mixed") *saved=r;
                else saved->content = r.content;
            }
            else if (outlines.size() < 1000 && !std::ranges::any_of(regions,[&](const auto &old){
                if (isScannedFormula(r) && core::containsFormula(old,r)) return false;
                return ink.shapeConflicts(old.shape(),r.shape());
            }))
                outlines.append(r);
        }
        result->imageRegions = std::move(outlines);
    }
    if (result && splitOnly) refineLineShapes(image,result->imageRegions,stop);
    if (result && !splitOnly && options.refineInlineScripts) {
        if (refine) refineInlineSymbols(*result,image,inlineReader,options,stop,warnings,savedRegions);
        BookSubscripts local;
        auto *dictionary=book ? book : &local;
        refinePageSymbols(*result,image,stop,dictionary);
        // Check the remaining text after the page dictionary has corrected
        // scripts. Speculative readings must not train that dictionary.
        if (refine && !stop.stop_requested())
            refineInlineSymbols(*result,image,inlineReader,options,stop,warnings,savedRegions,dictionary);
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    }
    return result;
}
}
