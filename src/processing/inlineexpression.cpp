#include "inlineexpression.h"
#include "compactassignment.h"

#include <QRegularExpression>
#include <algorithm>

namespace yagf::processing {
// LaTeX grouping braces do not appear on the page. Escaped braces do.
QString inlineMathSurface(QString latex)
{
    static const QRegularExpression spacing(R"(\\(?:left|right)\b|\\[,;!: ]|\s+)");
    static const QRegularExpression scriptSign(R"([_^](?:\{[+-]\}|[+-]))");
    static const QRegularExpression group(R"((?<!\\)[{}])");
    return latex.remove(spacing).replace(scriptSign,"1").remove(group)
        .replace("\\{","{").replace("\\}","}").replace("\\lbrace","{").replace("\\rbrace","}");
}

namespace {
constexpr int maxWords = 20;
const QString opening = QStringLiteral("([{");
const QString closing = QStringLiteral(")]}");
const QString operators = QStringLiteral("+−-±×·*/=≠≤≥∈∉⊂⊆∪∩→↦<>_^");

bool delimiter(QChar c, QString &expected)
{
    const int open = opening.indexOf(c);
    if (open >= 0) expected += closing[open];
    else if (closing.contains(c)) {
        if (expected.isEmpty() || expected.back()!=c) return false;
        expected.chop(1);
    }
    return true;
}

// Walk adjacent OCR words, retaining the longest complete expression. Never
// accept an intermediate term inside a still-open pair of delimiters.
int expressionEnd(const QVector<core::OcrWord> &words, int first, int anchor, const QString &math)
{
    if (first<0 || first>=words.size()) return -1;
    static const QRegularExpression prose(
        R"(\p{Ll}{3,}|\p{Lu}\p{Ll}{2,}|\p{L}{5,}|^[([{]?(?:cf|pp?|fig|eq)\.)"
        R"(|^[([{]?(?i:an|as|of|by|to|in|or|is|at|we|be|on|if|it|no|so|do|he|up|am)[.,;:)\]}]?$)");
    static const QRegularExpression names(
        R"((?:Link|Hom|Ker|ker|dim|det|sin|cos|tan|log|exp|lim|rank|Int)(?=[(\[{A-Z]|$)|\b[xyzuvw][ijklmnpqr]{2}\b)");
    static const QRegularExpression splitCall(R"(^(?![aI]$)\p{L}\d*$)");
    const auto &seed=words[first];
    QString expected;
    QChar previous;
    int best=-1, size=0;
    bool plus=false, group=false, evidence=false, letter=false, relation=false;
    for (int j=first; j<words.size() && j<first+maxWords; ++j) {
        const auto &word=words[j];
        const auto &s=j==anchor ? math : word.text;
        size+=s.size();
        if (word.block!=seed.block || word.paragraph!=seed.paragraph || word.line!=seed.line ||
            (word.layoutBlock && j!=anchor) || word.reviewed || word.geometryInferred ||
            word.text!=word.originalText || !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
            s.isEmpty() || size>120 || word.bounds.isEmpty() || word.bounds.height()>180 ||
            ordinaryNumberedLabel(s) || QString(s).replace(names,"F").contains(prose)) break;
        if (j>first) {
            const auto &prev=words[j-1].bounds;
            const int h=std::max({seed.bounds.height(),prev.height(),word.bounds.height()});
            const int gap=word.bounds.left()-prev.right()-1;
            if (gap<-.2*h || gap>1.15*h || std::abs(word.bounds.center().y()-seed.bounds.center().y())>.6*h) break;
            if (!expected.isEmpty() && previous.isLetter() && s.front().isLetter() && gap<=.4*h)
                evidence=true;
            if (expected.isEmpty() && !operators.contains(previous) && !operators.contains(s.front())) {
                // A separate group after a number or a complete expression
                // is often a condition or citation, e.g. 2n + 1 (n > 1).
                if (!opening.contains(s.front()) || gap>.55*h ||
                    (j-1!=anchor && !splitCall.match(QString(words[j-1].text).replace(names,"F")).hasMatch())) break;
            }
        } else if (operators.contains(s.front()) || closing.contains(s.front())) break;
        evidence |= j==anchor || !word.inlineScripts().empty();
        bool stop=false;
        for (int k=0; k<s.size(); ++k) {
            const QChar c=s[k];
            if (expected.isEmpty() && QStringLiteral(".,;:").contains(c)) {
                if (k+1<s.size()) return best;
                stop=true;
                break;
            }
            if (!delimiter(c,expected)) return best;
            if (opening.contains(c)) {
                group=true;
                evidence |= previous.isLetter() && k>0;
            } else if (operators.contains(c)) {
                if (c=='=' && expected.isEmpty()) {
                    if (relation) return best;
                    relation=true;
                }
                plus |= c=='+' && (previous.isLetterOrNumber() || closing.contains(previous) ||
                    QStringLiteral("’′'").contains(previous));
                evidence=true;
            } else if (c.isLetterOrNumber()) {
                letter |= c.isLetter();
                evidence |= c.isNumber() && previous.isLetter();
            } else if (c==',' || c==';') evidence=true;
            else if (!closing.contains(c) && !QStringLiteral("’′'…∞∂∑∫√|.").contains(c)) return best;
            previous=c;
        }
        if (expected.isEmpty() && !operators.contains(previous) &&
            (plus || (letter && group && evidence))) best=j;
        if (stop) break;
    }
    return best;
}
}

int inlineExpressionEnd(const QVector<core::OcrWord> &words, int first)
{
    return expressionEnd(words,first,-1,{});
}

QVector<InlineExpression> inlineExpressions(const QVector<core::OcrWord> &words)
{
    QVector<InlineExpression> result;
    for (int first=0; first<words.size(); ++first) {
        const int last=inlineExpressionEnd(words,first);
        if (last<first) continue;
        result.append({first,last});
        first=last;
    }
    return result;
}

InlineExpression surroundingExpression(const QVector<core::OcrWord> &words, int anchor, const QString &latex)
{
    // Keep the seed's exposed operators and delimiters. Its internal
    // typesetting and command names are already recognized as math.
    static const QRegularExpression term(R"([^()[\]{}+=,;:]+)");
    const auto math=inlineMathSurface(latex).replace(term,"X");
    for (int first=std::max(0,anchor-maxWords+1); first<=anchor; ++first) {
        if (words[first].line!=words[anchor].line) continue;
        const int last=expressionEnd(words,first,anchor,math);
        if (last>=anchor && last>first) return {first,last};
    }
    return {anchor,anchor};
}

bool preservesInlineStructure(const QString &native, const QString &latex)
{
    if (!native.contains('+') && !native.contains('[') && !native.contains('{') && !native.contains('(')) return true;
    const auto structure=[](const QString &text) {
        QString expected, marks;
        for (const auto c : text) {
            if (!delimiter(c,expected)) return QString{};
            if (opening.contains(c) || closing.contains(c)) marks+=c;
        }
        return expected.isEmpty() ? marks : QString{};
    };
    const auto visible=inlineMathSurface(latex);
    const auto marks=structure(native);
    if (!marks.isEmpty() && structure(visible)!=marks) return false;
    if (native.contains('+')) {
        // Count binary additions only. A superscript + or a signed +1
        // cannot stand in for the missing right operand of a sum.
        static const QRegularExpression addition(R"((?<=[\p{L}\p{N})\]}’′'|])\+(?=[^)\]}+=.,;:]))");
        if (visible.count(addition)<native.count(addition)) return false;
    }
    return true;
}
} // namespace yagf::processing
