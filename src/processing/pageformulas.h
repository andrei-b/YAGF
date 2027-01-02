#pragma once

#include "ocrdocument.h"
#include <QImage>
#include <QRegion>
#include <optional>
#include <stop_token>

namespace yagf::processing {
inline bool isScannedFormula(const core::ImageRegion &block)
{
    return block.autoDetected && block.content=="math" && block.detectedLabel=="inline_formula_scan";
}

// The first text reading supplies positions and punctuation, before any
// paragraph or block boundaries are imposed on the image.
bool hasMathContent(const core::OcrDocument &book);
// Text OCR can join a short word to the first variable of a relation.
// Both pieces keep page coordinates until the candidate is verified.
struct FormulaBoundary {
    core::OcrWord prefix;
    QRect variable;
    QChar letter;
    bool indexed = false;
    bool printedAssignment = false;
};
std::optional<FormulaBoundary> attachedProse(const QImage &gray, const core::OcrWord &word);
// A raised mark may be boxed separately, while the base token
// also contains the one-letter conjunction following the expression.
std::optional<core::OcrWord> trailingConjunction(const QImage &gray, const core::OcrWord &word);
// A condition at the end of a sentence can share its last word box
// with the bracket that closes a surrounding remark.
std::optional<core::OcrWord> trailingDelimiter(const QImage &gray, const core::OcrWord &word);
// Tentative regions only. Do not mask the text or create a block until
// the local display reader has verified a complete equation.
QList<QRect> pageDisplayCandidates(const QImage &gray, const QVector<core::OcrWord> &words,
                                   std::stop_token stop = {});
// A stacked fraction embedded in prose can occupy several OCR lines.
// The rule locates its column even if an OCR word includes other symbols.
struct FractionWindow {
    QRect bounds;
    QRect rule;
};
QVector<FractionWindow> pageInlineFractions(const QImage &gray, const QVector<core::OcrWord> &words,
                                             std::stop_token stop = {});
struct OcrOptions;
struct PageEquations {
    QList<QRect> displays;
    QVector<FractionWindow> fractions;
    QVector<QRegion> fineWindows;
    QImage detail;
    QVector<QRegion> inlineWindows(const QVector<QRegion> &primary) const;
};
// Return boxes in page coordinates even when locating the fraction rules
// and limits on a finer rendering of the same source.
PageEquations pageEquations(const QImage &gray, const QVector<core::OcrWord> &words,
                            const OcrOptions &options, bool displays, bool fractions,
                            std::stop_token stop = {});
// One spurious text word may cover two separate raised asterisks.
// Keep it until both pieces have been accounted for by accepted crops.
struct SharedScripts {
    QRect word;
    QPoint left, right;
};
QVector<QRegion> pageFormulaWindows(const QImage &image, const QVector<core::OcrWord> &words,
                                   std::stop_token stop = {}, QVector<SharedScripts> *shared = nullptr);
// Return the new formula indices. The optional scan permits a complete
// expression to supersede a smaller automatic hint in the same paragraph.
QVector<int> reservePageFormulas(QVector<core::ImageRegion> &blocks, const QVector<QRegion> &windows,
                                 const QImage &gray = {});
// Locate the paired strokes within a row, including slight ink bleed.
QRect printedEquals(const QVector<QRect> &glyphs, QRect area, int height, const QImage &gray);
bool plausiblePageFallback(const QImage &gray, const core::OcrWord &reading, int words = 0);
bool plausiblePageFormula(const QVector<core::OcrWord> &words, const QVector<int> &span,
                          const core::OcrWord &reading, const QImage &gray = {}, QRect fractionRule = {},
                          const QImage &detail = {});
}
