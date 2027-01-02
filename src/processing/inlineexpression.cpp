#include "inlineexpression.h"
#include "compactassignment.h"

#include <QMap>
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
const QString binary = QStringLiteral("−±×·≠≤≥∈∉⊂⊆∪∩→↦≈≅≡<>");
const QString operators = binary + QStringLiteral("+-*/=_^");

QString visibleOperators(QString text)
{
    static const QMap<QString,QString> signs{
        {"to","→"},{"rightarrow","→"},{"longrightarrow","→"},{"mapsto","↦"},
        {"in","∈"},{"notin","∉"},{"subset","⊂"},{"subseteq","⊆"},{"cup","∪"},{"cap","∩"},
        {"cdot","·"},{"times","×"},{"pm","±"},{"le","≤"},{"leq","≤"},{"ge","≥"},{"geq","≥"},
        {"leqslant","≤"},{"geqslant","≥"},
        {"ne","≠"},{"neq","≠"},{"approx","≈"},{"cong","≅"},{"equiv","≡"},{"lt","<"},{"gt",">"},
        {"sim","∼"},{"simeq","≃"},{"doteq","≐"}};
    static const QRegularExpression command(R"(\\([a-zA-Z]+))");
    auto matches=command.globalMatch(text);
    QString result;
    qsizetype start=0;
    while (matches.hasNext()) {
        const auto m=matches.next();
        result+=text.mid(start,m.capturedStart()-start)+signs.value(m.captured(1),m.captured());
        start=m.capturedEnd();
    }
    return inlineMathSurface(result+text.mid(start));
}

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
    static const QRegularExpression splitCall(R"(^(?![aIи]$)\p{L}\d*$)");
    const auto &seed=words[first];
    QString expected;
    QChar previous;
    int best=-1, size=0;
    bool plus=false, group=false, evidence=false, letter=false, relation=false, joined=false;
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
                const bool operand=previous.isLetterOrNumber() || closing.contains(previous) ||
                    QStringLiteral("’′'").contains(previous);
                plus |= c=='+' && operand;
                // A separated minus can connect two terms. A hyphen
                // internal to an OCR word is often ordinary prose.
                joined |= operand && (binary.contains(c) || c=='=' || (c=='-' && s.size()==1));
                evidence=true;
            } else if (c.isLetterOrNumber()) {
                letter |= c.isLetter();
                evidence |= c.isNumber() && previous.isLetter();
            } else if (c==',' || c==';') evidence=true;
            else if (!closing.contains(c) && !QStringLiteral("’′'…∞∂∑∫√|.").contains(c)) return best;
            previous=c;
        }
        if (expected.isEmpty() && !operators.contains(previous) &&
            (plus || (letter && (joined || (group && evidence))))) best=j;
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
    static const QRegularExpression term(R"([^()[\]{}+=,;:−±×·≠≤≥∈∉⊂⊆∪∩→↦≈≅≡<>]+)");
    const auto math=visibleOperators(latex).replace(term,"X");
    for (int first=std::max(0,anchor-maxWords+1); first<=anchor; ++first) {
        if (words[first].line!=words[anchor].line) continue;
        const int last=expressionEnd(words,first,anchor,math);
        if (last>=anchor && last>first) return {first,last};
    }
    return {anchor,anchor};
}

bool completeFallbackExpression(const QString &latex, int components, int words)
{
    // The local fallback supplies no confidence. A cropped table, an
    // unfinished relation or an ordinary word in a math font is not
    // enough evidence to replace a page's existing text.
    static const QRegularExpression environment(R"(\\(?:begin|end|text)\s*\{|\\operatorname\*?\{[^{}]+\}\s*[.,;:]?$)");
    static const QRegularExpression style(
        R"(\\(?:mathrm|mathbf|mathcal|mathfrak|mathbb|mathsf|mathit|boldsymbol|textbf|textit|cal|bf|rm|it|operatorname|textstyle|scriptstyle|displaystyle|quad|qquad|big[lrm]?)\b\*?)");
    static const QRegularExpression reference(R"(^(?:\d+(?:\.\d+)*(?:\([a-z0-9]\))?|\(\d+\))$)");
    static const QRegularExpression unfinished(
        R"(\\(?:(?:cos|sin|tan|ln|log|lim|dim|exp|mid|sqrt|frac|sim)\b|(?:int|sum|prod)(?![a-zA-Z])(?:\s*[_^]\s*\{[^{}]*\}){0,2})[}.,;:\s~]*$)");
    static const QRegularExpression math(
        R"([=+*/_^'′<>()\[\]{}≠≤≥→↦≈≅≡∈∉⊂⊆∪∩·×±∼≃≐−-]|\d\\|\|.+\|)");
    static const QRegularExpression formulaCommand(
        R"(\\(?:frac|sqrt|sum|int|lim|infty|sin|cos|tan|exp|log|ln|prime|prod|partial|nabla|Delta)\b)");
    // On small fragments the unscored reader can invent stacked labels,
    // a row break or a change of type size to explain adjacent text.
    // Inline fractions often have a legitimate explicit size.
    static const QRegularExpression fragment(
        R"(\\(?:stackrel|overset|underset)\b|\\(?:scriptscriptstyle|scriptstyle|textstyle)\b(?!\s*\{?\s*\\(?:[td]?frac|binom)\b)|\\(?:[0-9\\]|$))");
    if (latex.isEmpty() || latex.contains(environment) || latex.contains(unfinished) || latex.contains(fragment))
        return false;
    const auto unstyled=QString(latex).remove(style);
    QString surface=visibleOperators(unstyled).remove('~');
    static const QRegularExpression prose(R"(^(?:\p{L}\.){2}(?=.)|·{4,}|(?:^|·)lim[.,;:]*$)");
    if (surface.contains(prose)) return false;
    // Text glued to variables can give the fallback two clauses in one
    // crop. A full stop and a new capital between two relations mark the
    // sentence boundary even when the words were wrapped in \mathrm.
    static const QRegularExpression sentence(R"([=<>][^=<>]*\.[A-Z][^=<>]*[=<>])");
    if (latex.contains("\\mathrm{") && surface.contains(sentence)) return false;
    while (!surface.isEmpty() && QStringLiteral(".,;:").contains(surface.back())) surface.chop(1);
    if (surface.isEmpty() || surface.contains(reference) || (!surface.contains(math) && !unstyled.contains(formulaCommand)) ||
        (binary+QStringLiteral("=+*/.,;:^_")).contains(surface.front()) ||
        (binary+QStringLiteral("=+-*/^_")).contains(surface.back())) return false;
    if (components>=0) {
        // Even cursive letters can only account for a few symbols per
        // connected component. Count TeX commands before joining groups.
        static const QRegularExpression commands(R"(\\[a-zA-Z]+)");
        static const QRegularExpression spacing(R"(\\(?:left|right)\b|\\[,;!: ])");
        static const QRegularExpression groups(R"([\s{}~_^])");
        static const QRegularExpression font(R"(\\(?:mathfrak|mathcal|mathbb|mathbf|boldsymbol|textbf|bf|cal)\b)");
        const auto symbols=QString(unstyled).remove(spacing).replace(commands,"X").remove(groups);
        if (symbols.size()>std::max(9,3*components) || (components==1 && symbols.size()>2) ||
            (components<=5 && symbols.size()<=3 && latex.contains(font)) ||
            (words>=3 && symbols.size()<words)) return false;
    }
    QString expected;
    for (QChar c : surface) {
        if (delimiter(c,expected)) continue;
        // Half-open intervals use a square bracket on only one side.
        if (expected.isEmpty() || !surface.contains(',') ||
            !((c==')' && expected.back()==']') || (c==']' && expected.back()==')'))) return false;
        expected.chop(1);
    }
    return expected.isEmpty() && surface.count('|')%2==0;
}

bool preservesInlineStructure(const QString &native, const QString &latex)
{
    const auto structure=[](const QString &text) {
        QString expected, marks;
        for (const auto c : text) {
            if (!delimiter(c,expected)) return QString{};
            if (opening.contains(c) || closing.contains(c)) marks+=c;
        }
        return expected.isEmpty() ? marks : QString{};
    };
    const auto visible=visibleOperators(latex);
    // Text OCR often flattens a relation such as \cong to an equals sign.
    // Require a relation with operands while allowing the specialist to
    // recover its actual shape.
    if (native.contains('=')) {
        static const QRegularExpression relation(R"((?<=[^=([{])[=≅≈≡≠≤≥→↦∼≃≐](?=[^=)\]}.,;:]))");
        if (visible.count(relation)<native.count('=')) return false;
    }
    for (const auto sign : binary) {
        if (!native.contains(sign)) continue;
        const auto rendered=sign==QChar(0x2212) ? QString(visible).replace('-',sign) : visible;
        if (rendered.count(sign)<native.count(sign) || rendered.startsWith(sign) || rendered.endsWith(sign))
            return false;
    }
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
