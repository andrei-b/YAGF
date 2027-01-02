#pragma once

#include "ocrdocument.h"

#include <QImage>
#include <QSet>
#include <stop_token>

namespace yagf::processing {

// Give crossing strokes to one line while keeping both blocks editable.
void refineLineShapes(const QImage &gray, QVector<core::ImageRegion> &blocks, std::stop_token stop = {});

// Selected-block OCR can grow a child within its parent only.
QVector<core::ImageRegion> growFormulaBlocks(const QImage &image,
    const QVector<core::ImageRegion> &blocks, std::stop_token stop = {}, bool nestedOnly = false);

// Connected foreground components in page coordinates. Negative selects local Otsu.
QVector<QRect> inkComponents(const QImage &gray, QRect area, int threshold = -1);

// Follow clipped strokes. For a known pair also look for a detached index.
QRegion completeInlineStrokes(const QImage &gray, QRect box, bool expectScript = false);

// Suppress the scanned frame in the grayscale image used to find unmarked rows.
bool maskScanFrame(QImage &uncovered);

// Bounding box of dark ink in a grayscale image, clipped to the image frame.
QRect inkBox(const QImage &gray, QRect area);

// A negative formula index identifies prose. The index otherwise refers to the
// input hint, so a caller can retain the model's classification and score.
struct InlinePart {
    QRect bounds;
    int formula = -1;
    bool containsUnsplitFormula = false;
    QString content() const {
        if (formula >= 0) return QStringLiteral("math");
        return containsUnsplitFormula ? QStringLiteral("mixed") : QStringLiteral("text");
    }
};
QVector<InlinePart> partitionInlineFormulas(const QImage &gray, QRect parent,
                                          const QVector<QRect> &hints);
QVector<QRect> paragraphFormulaWindows(const QImage &gray, QRect paragraph, std::stop_token stop = {});
QVector<QRect> findInlineFormulaHints(const QImage &gray, QRect parent, std::stop_token stop = {});
// Include stacked operands and adjacent damaged OCR tokens in a mixed line.
QRegion inlineFormulaShape(const QImage &gray, QRect seed, QRect window,
                           const QVector<core::OcrWord> &words = {});
// Inclusive end of a plausible expression in native text, or -1.
int inlinePatternEnd(const QVector<core::OcrWord> &words, int first);
// Add editable formula crops without partitioning the enclosing mixed blocks.
QVector<core::ImageRegion> reanalyzeMixedBlocks(const QImage &image,
    const QVector<core::ImageRegion> &regions, const QVector<core::OcrWord> &words = {},
    const QSet<QString> &selected = {}, std::stop_token stop = {});
QVector<core::ImageRegion> refineFormulaRegions(const QImage &image,
    const QVector<core::ImageRegion> &regions, const QVector<core::OcrWord> &words = {}, std::stop_token stop = {});

// Measure a double-bounded integral whose central stroke is inside the candidate.
// The returned box covers the operator and its printed upper and lower limits.
QVector<QRect> boundedIntegralSigns(const QImage &gray, QRect candidate);

// Grow one recognition crop within a caller-supplied search window. Protected
// boxes are prose or other content that the formula engine must not consume.
QRect growSymbolCrop(const QImage &gray, QRect seed, QRect window,
    const QVector<QRect> &protectedBoxes, bool largeOperator, std::stop_token stop);

} // namespace yagf::processing
