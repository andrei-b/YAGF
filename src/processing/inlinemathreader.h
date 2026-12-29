#pragma once

#include "iocrengine.h"
#include "inlinesymbols.h"
#include <QRegion>

namespace yagf::processing {
struct BookSubscripts;
struct PendingInlinePair;
inline constexpr auto inlineMathEngine = "inline-math-onnx";
QString inlineMathModelPath();

struct InlineMathCrop {
    QVector<int> words;
    QRegion shape;
    QRect originalBox{}; // Available when connected ink extended the crop.
    InlineSymbol measured{}; // Required evidence for a word admitted on layout alone.
    // For an ambiguous index inside a formula, check just the ink of the
    // pair. Return any change as a reading of the entire original formula.
    int formulaIndex = -1;
    core::SpecialistReading standardReading{};
};

// Only independently verified scripts can change the OCR text.
// Keep ambiguous readings as alternatives and the book dictionary read-only.
std::expected<void, OcrError> suggestInlineMath(
    const QString &model, core::OcrPage &page, const QImage &image, const QVector<InlineMathCrop> &crops,
    const BookSubscripts *book, std::stop_token stop, QVector<PendingInlinePair> *pending = nullptr);
}
