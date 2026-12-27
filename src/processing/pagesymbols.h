#pragma once

#include "ocrdocument.h"
#include <QImage>
#include <stop_token>

namespace yagf::processing {
// A currency sign between mathematical operands merits a specialist reading.
bool suspiciousRelation(const core::OcrPage &page, int index);

// Check the native token and a competing inline formula against the same ink.
bool keepNativePower(const QImage &gray, const core::OcrWord &native, const core::OcrWord &formula);

// Use only evidence on this page. Never learn from a repair made in this pass.
void refinePageSymbols(core::OcrPage &page, const QImage &image, std::stop_token stop = {});
}
