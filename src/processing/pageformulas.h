#pragma once

#include "ocrdocument.h"
#include <QImage>
#include <QRegion>
#include <stop_token>

namespace yagf::processing {
inline bool isScannedFormula(const core::ImageRegion &block)
{
    return block.autoDetected && block.content=="math" && block.detectedLabel=="inline_formula_scan";
}

// The first text reading supplies positions and punctuation, before any
// paragraph or block boundaries are imposed on the image.
bool hasMathContent(const core::OcrDocument &book);
QVector<QRegion> pageFormulaWindows(const QImage &image, const QVector<core::OcrWord> &words,
                                   std::stop_token stop = {});
void reservePageFormulas(QVector<core::ImageRegion> &blocks, const QVector<QRegion> &windows);
bool plausiblePageFormula(const QVector<core::OcrWord> &words, const QVector<int> &span,
                          const core::OcrWord &reading);
}
