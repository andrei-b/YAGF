#pragma once

#include "ocrdocument.h"
#include <QImage>
#include <QRegion>

// Internal measurements shared by page segmentation and verification.
// All rectangles are in coordinates of the supplied grayscale image.
namespace yagf::processing::pageink {

struct Line {
    int height, baseline, width;
    QVector<QRect> glyphs;
};

QChar latinCapital(QChar letter);
bool simpleDifferential(const QString &text);
bool dottedOperands(const Line &line, QRect left, QRect right, QRegion *detached=nullptr);
bool joinedComparison(const core::OcrWord &word);
bool dottedList(const Line &line, const core::OcrWord &left, const core::OcrWord &right, const core::OcrWord &sign);
bool displacedNeighbor(const Line &line, QRect base, QRect mark);
QRect clippedIndex(const Line &line, const core::OcrWord &word, int next);
int indexedRun(const QVector<QRect> &ink, QRect word);
bool embeddedScript(const Line &line, const core::OcrWord &token, bool besideOperator=false);
bool completeIndexedTerm(const Line &line, const core::OcrWord &word, bool inList);
bool equalsSign(const Line &line, QRect area, const QImage &gray={});
bool slashedEquals(const QImage &gray, const core::OcrWord &word);
bool membershipInk(const QImage &gray, QRect box, bool requireArc = true);
bool isSetEnumeration(const QString &text);
int setEnumerationEnd(const QVector<core::OcrWord> &words, int first);
bool rightArrowInk(const QImage &gray, QRect component);
bool possibleMathSymbol(const QVector<core::OcrWord> &words, int index, bool checkRound = false);
bool possibleSigmaFactor(const QVector<core::OcrWord> &words, int index);
bool possiblePrimedSymbol(const core::OcrWord &word);
QString damagedTrigFunction(const QString &text);
bool greekTrigProduct(const QString &name, const QString &product);
bool thetaProductInk(const QImage &gray, const Line &line, const QRect &box);
QRect suspectGlyph(const QImage &gray, const core::OcrWord &word, bool sigmaFactor = false);
QRect printedPlus(const QImage &gray, const Line &line, QRect gap);
QRect overlappingSum(const QImage &gray, const Line &line, const core::OcrWord &left, const core::OcrWord &right);
bool printedEllipsis(const Line &line, QRect gap);
QVector<QRect> normBars(const Line &line);
QChar obscuredPair(const QImage &gray, const core::OcrWord &word);
bool raisedPair(const QImage &gray, const core::OcrWord &word);
bool leadingFunction(const QImage &gray, const core::OcrWord &word);

} // namespace yagf::processing::pageink
