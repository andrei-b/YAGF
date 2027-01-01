#pragma once

#include "ocrdocument.h"

namespace yagf::processing {

// Inclusive word indices. A negative end means there is no complete match.
struct InlineExpression {
    int first, last;
};

int inlineExpressionEnd(const QVector<core::OcrWord> &words, int first);
QVector<InlineExpression> inlineExpressions(const QVector<core::OcrWord> &words);
InlineExpression surroundingExpression(const QVector<core::OcrWord> &words, int anchor, const QString &latex);
QString inlineMathSurface(QString latex);
bool completeFallbackExpression(const QString &latex, int components = -1, int words = 0);
bool preservesInlineStructure(const QString &native, const QString &latex);

} // namespace yagf::processing
