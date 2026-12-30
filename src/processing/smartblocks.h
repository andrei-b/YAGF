#pragma once

#include "iocrengine.h"

namespace yagf::processing {
struct BookSubscripts;
bool revisitInlinePatterns(core::OcrPage &page, const QImage &image, const BookSubscripts &book,
                           bool unicode, std::stop_token stop = {});

// A split-only pass returns editable image regions. Recognition also returns the
// words, running formula inference once for all isolated math spans on the page.
// readBaseline obtains the native page reading inside this pass. With independent
// providers, parallelFormulas starts known Math blocks before that text reading;
// crops discovered from its words are recognized afterward. Passing a scan
// exclusion mask requests inline windows from the intact baseline before
// splitting text, leaving the indicated corrections untouched.
std::expected<core::OcrPage, OcrError> recognizeSmartBlocks(
    const QImage &image, const OcrOptions &options, const QVector<core::ImageRegion> &regions,
    bool splitOnly, std::stop_token stop, bool includeUnmarked = true,
    const core::OcrPage *initialReading = nullptr, QStringList *warnings = nullptr, IOcrEngine *textProvider = nullptr,
    IOcrEngine *formulaProvider = nullptr, bool readBaseline = false, bool parallelFormulas = false,
    BookSubscripts *book = nullptr, const QRegion *scanExclusions = nullptr,
    IOcrEngine *inlineProvider = nullptr);

}
