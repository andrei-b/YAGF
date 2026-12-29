#pragma once

#include "ocrdocument.h"
#include <QImage>
#include <QRegion>
#include <stop_token>

namespace yagf::processing {
struct InlineSymbol {
    QRect base, accent;
    // When both slots are occupied, run contains the exponent.
    QRect stackedLower;
    QVector<QRect> run;
    core::ScriptPosition position = core::ScriptPosition::Subscript;
    QString suffix;
    int dotted = -1;
    bool minus = false;
};

// Baseline and midline are in page coordinates. Ink measurements are
// independent of the character segmentation supplied by the OCR engine.
InlineSymbol measureInlineSymbol(const QImage &gray, const core::OcrWord &word,
                                 double height, double baseline, double midline,
                                 bool allowLetterRuns = false);
InlineSymbol measureLineSymbol(const QImage &gray, const QVector<core::OcrWord> &words, int index,
                               bool allowLetterRuns = false);

struct SymbolCrop {
    QVector<int> words;
    QRegion shape;
    InlineSymbol symbol;
    QVector<QChar> scriptMarks;
    QChar matchedLetter;
    int parent = -1;
    // A partial inline formula can supply the context for adjacent OCR words.
    int formula = -1;
    bool nativePattern = false;
    int child = -1;
};
QVector<SymbolCrop> inlineSymbolCrops(const QImage &gray, const core::OcrPage &page, std::stop_token stop);
QVector<SymbolCrop> inlinePatternCrops(const QImage &gray, const core::OcrPage &page, std::stop_token stop);
bool preferSymbolReading(const SymbolCrop &crop, const core::OcrPage &page, const core::OcrWord &reading);
// Preserve the anchor and source links. Remove the absorbed words only
// after all candidates from this reading have been evaluated.
void acceptInlineReading(core::OcrPage &page, const SymbolCrop &crop, core::OcrWord reading,
    const QVector<core::ImageRegion> &previous, QSet<int> &removed, bool unicode=false);
}
