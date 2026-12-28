#pragma once
#include "pagesymbols.h"

namespace yagf::processing {
void collectScriptRuns(const core::OcrPage &page, const QImage &gray, BookSubscripts &book, std::stop_token stop);
void checkScriptLayout(core::OcrPage &page, const QImage &gray, const BookSubscripts &book, std::stop_token stop);
}
