#pragma once

#include "ocrdocument.h"
#include "bookglyphmodel.h"
#include <QImage>
#include <stop_token>

namespace yagf::processing {
// A currency sign between mathematical operands merits a specialist reading.
bool suspiciousRelation(const core::OcrPage &page, int index);
// Only a standalone mark with nearby mathematical operands can be a set relation.
bool membershipContext(const core::OcrPage &page, int index);

// Check the native token and a competing inline formula against the same ink.
bool keepNativePower(const QImage &gray, const core::OcrWord &native, const core::OcrWord &formula);

// One value per open document. Workers get a snapshot and publish it only
// after successful full-page recognition. Never learn from inferred repairs.
struct BookSubscripts {
    struct Example {
        QChar base, index;
        QImage body, mark;
        QSize bodySize, markSize;
        double shift;
        int page;
        QString family;
        bool bold, italic, confirmed, hasArgument;
        QRect printedBox; // Distinguish repeated detections from independent ink.
        bool reviewed = false;
    };
    QVector<Example> examples;
    QVector<Example> powers; // Never use raised marks as subscript references.
    QVector<QVector<Example>> sequences;
    struct Run {
        QString text, family;
        int page;
        bool bold, italic;
        struct Letter {
            QImage shape;
            QSize size;
            bool dotted;
        };
        QVector<Letter> letters;
        QVector<core::ScriptGlyph> scripts;
    };
    QVector<Run> runs;
    // Keep only unresolved choices for the batch review. The
    // printed examples above remain independent of these hypotheses.
    struct PendingFormula {
        int page;
        QVector<QPair<QString,QString>> words; // stable word IDs and native text
        QRect bounds;
        QVector<core::OcrWord> readings;
    };
    QVector<PendingFormula> pending;
    BookGlyphModel glyphs;
};

bool matchesBookBase(const core::OcrWord &reading, const QImage &gray, const BookSubscripts &book);
// A compact Unicode pair (base, _ or ^, mark). When requested, a question
// mark denotes the unknown half of a single-glyph hint for review only.
QString bookPairCandidate(const QImage &gray, QRect box, const core::OcrWord &word,
                          int page, const BookSubscripts &book, bool allowSingleGlyph = false);
QRect shortDigitPair(const QImage &gray, QRect bounds);
bool confirmsMissingDot(const core::OcrPage &page, const core::OcrWord &word,
                        const QImage &gray, QRect crop, QChar base, const BookSubscripts &book);
// Require a unique match for the base, index and vertical role together.
bool applyBookScript(core::OcrWord &word, const QString &latex, const QImage &gray,
                     const BookSubscripts &book);
// Kept with the scan hash only until batch review. Never used as training examples.
struct PendingInlinePair {
    QString wordId, source, suggestion;
    QRect bounds;
    struct Choice {
        QString label, latex;
        bool unambiguous;
    };
    QVector<Choice> choices;
};
bool revisitInlinePairs(core::OcrPage &page, const QImage &image, const BookSubscripts &book,
                        const QVector<PendingInlinePair> &pending, std::stop_token stop = {});
int formulaIndexSupport(const core::OcrWord &reading, const QImage &gray, const BookSubscripts &book);

void refinePageSymbols(core::OcrPage &page, const QImage &image, std::stop_token stop = {},
                       BookSubscripts *book = nullptr);
// Reuse confirmed transcriptions in the current scan's coordinate system.
void learnReviewedPairs(BookSubscripts &book, int page, const QImage &image,
                        const QVector<core::OcrWord> &reviewed, std::stop_token stop = {});
// Reuse a frozen dictionary. Repaired text must never feed back into it.
bool revisitSubscripts(core::OcrPage &page, const QImage &image, const BookSubscripts &book,
                       std::stop_token stop = {});
}
