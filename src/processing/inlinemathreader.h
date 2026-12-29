#pragma once

#include "iocrengine.h"
#include "inlinesymbols.h"
#include <QRegion>

namespace yagf::processing {
struct BookSubscripts;
inline constexpr auto inlineMathEngine = "inline-math-onnx";
QString inlineMathModelPath();

struct InlineMathCrop {
    QVector<int> words;
    QRegion shape;
    QRect originalBox{}; // Available when connected ink extended the crop.
    InlineSymbol measured{}; // Required evidence for a word admitted on layout alone.
};

// Only isolated, independently verified scripts can change the OCR text.
// Keep ambiguous readings as alternatives and the book dictionary read-only.
std::expected<void, OcrError> suggestInlineMath(
    const QString &model, core::OcrPage &page, const QImage &image, const QVector<InlineMathCrop> &crops,
    const BookSubscripts *book, std::stop_token stop);
}
