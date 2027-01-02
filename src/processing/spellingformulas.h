#pragma once

#include "iocrengine.h"

namespace yagf::processing {
struct BookSubscripts;
struct PendingInlinePair;
struct SpellingCandidate {
    int index;
    QString language;
    bool misspelled;
    bool assignment;
    bool mathNotation;
    QRect ink;
    QRect symbol;
};
// Check every text element locally, even when no formula service is installed.
QVector<SpellingCandidate> spellingCandidates(const core::OcrPage &page, const QImage &image,
    const QString &fallbackLanguage, std::stop_token stop, bool checkSymbols=false);
// Retry suspicious text in context. Only structurally confirmed expressions
// can replace OCR automatically. Dictionary misses alone remain alternatives.
std::expected<QStringList, OcrError> collectSpellingFormulaReadings(
    core::OcrPage &page, const QImage &image, std::stop_token stop, OcrProgress progress = {},
    IOcrEngine *formulaProvider = nullptr, const OcrOptions &context = {},
    const BookSubscripts *dictionary = nullptr, const QRegion &protectedWords = {},
    QVector<PendingInlinePair> *pending = nullptr, bool useBundledReader = true);
// Retry unreviewed formula crops as prose. Only dictionary-supported text is
// offered; the formula remains intact until the alternative is accepted.
std::expected<QStringList, OcrError> collectFormulaTextReadings(
    core::OcrPage &page, const QImage &image, const QString &language, std::stop_token stop, OcrProgress progress = {}, const OcrOptions &context = {});
}
