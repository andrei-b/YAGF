#include "pageformulas.h"

#include "compactassignment.h"
#include "formulagrowth.h"
#include "inlineexpression.h"
#include "inlinesymbols.h"
#include "pageformulaink.h"

#include <QRegularExpression>
#include <QUuid>
#include <algorithm>
#include <map>
#include <tuple>

namespace yagf::processing {
using core::ImageRegion;
using core::OcrWord;
using namespace pageink;

bool hasMathContent(const core::OcrDocument &book)
{
    if (book.mathOcr) return true;
    for (const auto &page : book.pages)
        for (const auto &r : page.imageRegions)
            if (!r.notText && (r.content=="math" || r.content=="mixed")) return true;
    for (const auto &page : book.pages) {
        for (const auto &r : page.regions)
            if (r.type=="equation" || r.type=="formula") return true;
        for (const auto &w : page.words)
            if (!w.latexText.isEmpty() || (w.layoutBlock && w.text.startsWith("\\("))) return true;
    }
    return false;
}

std::optional<FormulaBoundary> attachedProse(const QImage &gray, const OcrWord &word)
{
    const auto &s=word.text;
    const auto &box=word.bounds;
    if (word.reviewed || word.layoutBlock || word.geometryInferred || s!=word.originalText ||
        !word.scripts.isEmpty() || !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
        s.size()<3 || s.size()>24 || box.height()<10 || box.height()>180 ||
        box.width()>30*box.height() || !gray.rect().contains(box)) return {};
    static const QRegularExpression pattern(R"(^(if|for|and|or|then)[ijktuvxyz][’′']?(?:[=<>≤≥].*)?$)");
    static const QRegularExpression indexed(R"(^(\p{Ll}{3,})(\p{Lu})[,;]{1,2}$)");
    const auto match=pattern.match(s);
    const auto pair=indexed.match(s);
    // A dotted index and an equals sign can look like one letter to
    // text OCR. Check the actual strokes before proposing a boundary.
    static const QRegularExpression merged(R"(^(?:if|for|and|or|then)[a-z]$)");
    const bool joined=!match.hasMatch() && word.confidence>=0 && word.confidence<65 && merged.match(s).hasMatch();
    if (!match.hasMatch() && !pair.hasMatch() && !joined) return {};
    const auto prefix=joined ? s.chopped(1) : match.hasMatch() ? match.captured(1) : pair.captured(1);
    const int h=box.height();
    auto bodies=inkComponents(gray,box);
    QRect dot;
    if (joined) {
        const auto sign=printedEquals(bodies,box,h,gray);
        if (sign.isEmpty() || box.right()-sign.right()>.12*h) return {};
        for (const auto &mark : bodies)
            if (mark.bottom()<box.top()+.33*h && mark.height()>=.10*h && mark.width()<=.30*h &&
                sign.left()-mark.right()>.14*h && sign.left()-mark.right()<1.25*h)
                dot|=mark;
        if (dot.isEmpty()) return {};
    }
    bodies.removeIf([&](QRect b){return b.height()<(pair.hasMatch() ? .28 : .4)*h || b.width()<.08*h;});
    std::ranges::sort(bodies,{},&QRect::left);
    // 'an' can touch. For an operator inside the word, the two letters
    // of 'if' must each be present before the variable.
    int i=s.size()==prefix.size()+1 || QStringLiteral("’′'").contains(s.back())
        ? int(bodies.size())-1 : int(prefix.size());
    if (pair.hasMatch()) {
        // The text reader included an indexed capital in a preceding
        // word. Require both ink components, separated from the prose.
        i=int(bodies.size())-2;
        if (i<2 || bodies[i].height()<.62*h || bodies[i+1].height()>.75*bodies[i].height() ||
            bodies[i+1].top()<bodies[i].top()+.42*h ||
            bodies[i+1].bottom()<bodies[i].bottom()+.13*h ||
            bodies[i].left()-bodies[i-1].right()<.16*h) return {};
    }
    if (i<2 || i>=bodies.size() || i>prefix.size()) return {};
    QRect variable=bodies[i];
    if (variable.width()<.23*h || variable.width()>1.05*h ||
        variable.left()-bodies[i-1].right()<2 || variable.left()-box.left()<.62*h) return {};
    if (joined) {
        if (i!=prefix.size() || i+1!=bodies.size() || variable.width()>.55*h ||
            variable.top()-dot.bottom()<1 || variable.top()-dot.bottom()>.35*h ||
            std::abs(variable.center().x()-dot.center().x())>.20*h ||
            variable.left()-bodies[i-1].right()<.30*h) return {};
        variable|=dot;
    }
    auto text=word;
    // Use the last component of the prefix. On a grey scan the faint
    // edges of two separate strokes can occupy every intervening column.
    text.bounds.setRight(bodies[i-1].right());
    text.bounds=inkBox(gray,text.bounds);
    if (text.bounds.isEmpty()) return {};
    text.text=text.originalText=prefix;
    text.sourceBoxes={text.bounds};
    text.symbolShape.clear();
    return FormulaBoundary{text,variable,joined ? QChar('i') : latinCapital(s[prefix.size()]),pair.hasMatch(),joined};
}

std::optional<OcrWord> trailingConjunction(const QImage &gray, const OcrWord &word)
{
    const auto &s=word.text;
    const auto &b=word.bounds;
    const int h=b.height();
    if (word.reviewed || word.layoutBlock || word.geometryInferred || s!=word.originalText ||
        !word.scripts.isEmpty() || !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
        s.size()!=3 || !s.front().isUpper() || !s.endsWith(u'и') || h<12 || h>180 ||
        b.width()<1.6*h || b.width()>3.5*h || !gray.rect().contains(b)) return {};
    auto parts=inkComponents(gray,b);
    parts.removeIf([&](QRect r){return r.height()<.18*h;});
    if (parts.size()!=3) return {};
    std::ranges::sort(parts,{},&QRect::left);
    const auto &last=parts[2];
    if (last.height()<.50*h || last.width()<.28*h || last.left()-parts[1].right()<.40*h ||
        parts[0].height()<.65*h || std::abs(last.bottom()-parts[0].bottom())>.15*h ||
        parts[1].height()>.68*parts[0].height() || parts[1].bottom()<parts[0].bottom()+.13*h)
        return {};
    auto text=word;
    text.bounds=last;
    text.text=text.originalText=s.right(1);
    text.sourceBoxes={last};
    text.symbolShape.clear();
    return text;
}

std::optional<OcrWord> trailingDelimiter(const QImage &gray, const OcrWord &word)
{
    const auto &s=word.text;
    const auto &b=word.bounds;
    const int h=b.height();
    if (word.reviewed || word.layoutBlock || word.geometryInferred || s!=word.originalText ||
        !word.scripts.isEmpty() || !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
        s.size()<3 || s.size()>12 || !(s.endsWith(".]") || s.endsWith(".)")) ||
        word.confidence<65 || h<12 || h>180 || b.width()>10*h || !gray.rect().contains(b)) return {};
    auto parts=inkComponents(gray,b);
    if (parts.size()<3) return {};
    std::ranges::sort(parts,{},&QRect::left);
    const auto last=parts.takeLast();
    const auto dot=parts.takeLast();
    if (last.height()<.80*h || last.width()>.55*h || last.left()-dot.right()<.08*h ||
        dot.height()>.28*h || dot.width()>.28*h || dot.top()<b.top()+.52*h ||
        std::ranges::any_of(parts,[&](QRect r){return r.right()>=dot.left();})) return {};
    auto text=word;
    text.bounds=last;
    text.text=text.originalText=s.right(1);
    text.sourceBoxes={last};
    text.symbolShape.clear();
    return text;
}

namespace {
int median(QVector<int> values, int fallback)
{
    if (values.isEmpty()) return fallback;
    auto mid=values.begin()+values.size()/2;
    std::nth_element(values.begin(),mid,values.end());
    return *mid;
}

// Use body letters for the baseline, not the bottom of a box that may
// already contain a fraction or descender. Work in strips on large scans.
Line measureLine(const QImage &gray, const QVector<OcrWord> &words, int pageHeight)
{
    QVector<int> heights, bottoms, centers;
    QRect span;
    for (const auto &word : words) {
        const auto b=word.bounds;
        span |= b;
        centers.append(b.center().y());
        if (word.text.size()<2 || !word.inlineScripts().empty() || b.height()<.55*pageHeight ||
            b.height()>1.4*pageHeight) continue;
        heights.append(b.height());
        bottoms.append(b.bottom()+1);
    }
    const int h=median(heights,pageHeight);
    const int middle=median(centers,span.center().y());
    const int bottom=median(bottoms,middle+h/2);
    const QRect band(span.left(),middle-h,span.width()+h,2*h+1);
    if (qint64(band.width())*band.height()>8000000) return {};
    auto glyphs=inkComponents(gray,band);
    QVector<int> widths, feet;
    for (const auto &b : glyphs) {
        if (b.height()<.5*h || b.height()>1.3*h || b.width()<.13*h || b.width()>1.4*h ||
            std::abs(b.bottom()+1-bottom)>.34*h) continue;
        widths.append(b.width());
        feet.append(b.bottom()+1);
    }
    return {h,median(feet,bottom),median(widths,h/2),std::move(glyphs)};
}

struct Token {
    bool operand=false, op=false, startsOp=false, endsOp=false;
    bool linked=false, raised=false;
    bool seed=false, dots=false, call=false, script=false, function=false, norm=false;
    int depth=0;
};

Token classify(const QImage &gray, const OcrWord &word, const Line &line, bool repeatedCall,
               bool operatorBefore=false, bool operatorAfter=false, bool beforeGroup=false,
               bool norm=false)
{
    const auto &b=word.bounds;
    const auto &s=word.text;
    if (s.isEmpty() || s.size()>80 || word.reviewed || word.geometryInferred || word.layoutBlock ||
        s!=word.originalText || !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
        b.height()>2.5*line.height || b.width()>40*line.height || ordinaryNumberedLabel(s)) return {};
    static const QRegularExpression names(R"(^\(?(?:Link|Ker|ker|Hom|Im|(?:arc)?(?:sin|cos|tan|tg|ctg)|ln|log|exp|lim|min|max|det|dim|rank|int)(?=[(\[A-Z]|$))");
    static const QRegularExpression prose(
        R"(\p{Ll}{3,}|\p{L}{4,}|^[([]?\p{Lu}\p{Ll}{2,}|^\((?:cf|pp?|fig|eq)\.|^(?:\p{L}\.){2,})"
        R"(|^(?:an|as|of|by|to|in|or|is|at|we|be|on|if|it|no)[,;:.]?$)");
    static const QRegularExpression pair(R"(^\p{Ll}{2}[,;:.]?$)");
    static const QRegularExpression number(R"(^\(?\d+(?:[.-]\d+)*\)?[.,;:]?$)");
    static const QRegularExpression ellipsis(R"(…|⋯|[.·]{2,}|[-.][.·:-][.-])");
    static const QRegularExpression indexed(R"(\p{L}[\d₀-₉²³]|[\p{L}\d][_^]|[₀-₉])");
    static const QString signs=QStringLiteral("=+−±×÷*/≅≈≡≠<>≤≥∈∉⊂⊆∪∩→↦∞∫∑√∂∇");
    const bool adjacent=operatorBefore || operatorAfter;
    static const QRegularExpression withArgument(R"(^(?:arc)?(?:sin|cos|tan|cot|ln|log|exp)([tuvxyz])[.,;:]?$)");
    const auto attached=withArgument.match(s);
    // A product containing Greek letters can be joined to the function
    // name, e.g. sin nθπ. A lowercase word beginning in "sin" or "cos"
    // alone is insufficient evidence.
    static const QRegularExpression attachedProduct(
        R"(^(?:arc)?(?:sin|cos|tan|cot)(?=[\p{L}\d]{2,5}(?:[+=−-]|[.,;:]?$))[\p{L}\d]*[A-Zα-ω\d+=−-])");
    const bool functionArg=(attached.hasMatch() && (adjacent || s.startsWith("arc") || attached.captured(1)=="x")) ||
        (word.confidence>=0 && word.confidence<65 && s.size()<=16 &&
         (attachedProduct.match(s).hasMatch() || (!damagedTrigFunction(s).isEmpty() && thetaProductInk(gray,line,b))));
    // In a Cyrillic line the lowercase italic m in max can look like т.
    const bool named=names.match(s).hasMatch() || functionArg ||
        (beforeGroup && word.confidence<60 && (s=="тах" || s=="мах"));
    // A crushed product of indexed variables can look like a long word.
    // Accept it as an operand only with both an index and internal punctuation.
    // In a differential the raised digit can be joined to the stem.
    // A degraded second or third derivative can look like d®y or d°x.
    static const QRegularExpression differential(R"(^d[®°²³][a-zA-Z]$)");
    const bool hasIndex=indexed.match(s).hasMatch() ||
        (word.confidence>=0 && word.confidence<55 && differential.match(s).hasMatch());
    const bool uncertainProduct=word.confidence>=0 && word.confidence<35 && hasIndex &&
        s.size()<16 && (s.indexOf(';')>0 || s.indexOf(',')>0) && s.back().isLetter();
    static const QRegularExpression formulaName(
        R"((?:^|[=+−—(\-])(?:arc)?(?:sin|cos|tan|cot|tg|ctg|ln|log|exp|lim|const)[a-zA-Z]?(?:[.,;:]?$|[=(\[]))");
    static const QRegularExpression assignedCall(R"(^[a-zA-Z]=[a-z]{2,8}$)");
    static const QRegularExpression lostEquals(R"(^[a-zA-Z]\p{L}(?:sin|cos|tan|ln|log)[tuvxyz][.,;]?$)");
    const bool equation=s.size()<=16 && ((s.contains('=') &&
        (formulaName.match(s).hasMatch() || (beforeGroup && assignedCall.match(s).hasMatch()))) ||
        (word.confidence>=0 && word.confidence<55 && lostEquals.match(s).hasMatch())) &&
        equalsSign(line,b,gray);
    const int h=line.height;
    const bool dots=ellipsis.match(s).hasMatch();
    const bool shortWord=s.size()<=5 && b.width()<=3*h;
    // Both signs of a sum provide context for a short product that
    // otherwise looks like a word. Avoid promoting surrounding prose.
    static const QRegularExpression factors(R"(^[a-z]?[tuvxyz][tuvxyz]$)");
    const bool product=operatorBefore && operatorAfter && factors.match(s).hasMatch();
    const bool damaged=word.confidence>=0 && word.confidence<75 &&
        (QStringLiteral("¢№^").contains(s.front()) || s.count('.')+s.count(',')+s.count(';')>=2 ||
         (s=="," && b.width()>=.8*h && b.height()>=1.15*h));
    const bool increment=simpleDifferential(s) && b.width()>=.85*h && b.height()>=.68*h;
    const bool indices=word.confidence>=0 && word.confidence<80 && s.size()<=9 &&
        s.front().isUpper() && indexedRun(line.glyphs,b)>=2;
    const bool embedded=indices || raisedPair(gray,word) || (s.size()<=6 && (adjacent || damaged || (s.startsWith('(') && s.contains(')')) ||
        (shortWord && (s.front().isLetter() || (s.front().isDigit() && s.endsWith('?'))))) &&
        embeddedScript(line,word,adjacent));
    if (!norm && !named && !equation && !uncertainProduct && !repeatedCall && !product &&
        !indices && !(embedded && (adjacent || damaged)) && prose.match(s).hasMatch()) return {};
    bool displaced=embedded || !word.inlineScripts().empty();
    if (!displaced && shortWord && (s.size()==1 || s.front().isLetter())) {
        const auto measured=measureInlineSymbol(gray,word,h,line.baseline,line.baseline-.5*h);
        displaced=!measured.run.isEmpty() || !measured.accent.isEmpty();
    }
    if (!norm && !named && !displaced && !product && !increment && pair.match(s).hasMatch()) return {};
    Token t;
    if (!adjacent && !obscuredPair(gray,word).isNull()) {
        t.operand=t.seed=t.script=true;
        return t;
    }
    t.script=embedded;
    t.norm=norm;
    if (!norm) t.depth=s.count('(')+s.count('[')+s.count('{')-s.count(')')-s.count(']')-s.count('}');
    t.operand=true;
    if (slashedEquals(gray,word)) {
        t.startsOp=t.endsOp=t.op=t.seed=true;
        return t;
    }
    if (number.match(s).hasMatch()) return t;
    const bool hasOp=std::ranges::any_of(s,[](QChar c){return signs.contains(c);}) ||
                     (shortWord && equalsSign(line,b));
    const bool call=(s.indexOf('(')>0 && !s.startsWith("Fig")) || leadingFunction(gray,word);
    const bool variable=shortWord && (s.size()==1 || s.front().isUpper() || s.contains(')') ||
                        (s.startsWith('@') && word.confidence<30) ||
                        (s.size()==2 && s.front().isLetter() && QStringLiteral(".;").contains(s.back())) ||
                        s.contains(u'™') || s.endsWith(':') || s.startsWith(u'—') ||
                        s.contains('(') || s.contains(']') || s.contains('[') || s.contains('\'') ||
                        s.contains("’") || s.contains("′") || s.contains(','));
    if (!norm && !equation && !named && !hasOp && !dots && !displaced && !call && !hasIndex &&
        !variable && !product && !increment) return {};
    t.call=call || named;
    static const QRegularExpression function(R"((?:^|[=+\-(])(?:arc)?(?:sin|cos|tan|cot|tg|ctg|ln|log|exp)$)");
    t.function=(named || equation) && function.match(s).hasMatch();
    t.dots=dots;
    static const QRegularExpression derivative(R"(^[a-zA-Z][’′']{1,3}[,.;:]?$)");
    t.seed=norm || equation || increment || call || functionArg || derivative.match(s).hasMatch() ||
           (hasIndex && !uncertainProduct) || displaced || dots || hasOp;
    t.op=hasOp || s=="—" || s=="-" || s=="|" || s==":" || s=="¥" || s=="€" || s=="U" || s=="&";
    t.startsOp=signs.contains(s.front()) || s.front()==u'—' || s.front()=='-';
    t.endsOp=signs.contains(s.back()) || s.back()==u'—' || s.back()=='-' ||
             (!embedded && (s.back()==':' || s.back()==u'®'));
    // Infinity can end a limit. A differential or integral can begin
    // an expression without an operand to its left.
    if (s.startsWith(u'∞')) t.startsOp=false;
    if (s.endsWith(u'∞')) t.endsOp=false;
    if (s.startsWith(u'∂') || s.startsWith(u'∫')) t.startsOp=false;
    if (s=="∞" || s=="∂" || s=="∫") t.op=false;
    return t;
}

// Keep the centre of the expression connected, but extend above and
// below it only in the columns of the displaced ink.
QRegion outline(const QImage &gray, const QVector<OcrWord> &words, int first, int last,
                const Line &line)
{
    const int h=line.height;
    QRect body;
    for (int i=first;i<=last;++i) body |= words[i].bounds;
    if (body.width()>48*h || body.height()>2.6*h) return {};
    const int pad=std::clamp(h/9,1,4);
    QRegion shape;
    const int mid=line.baseline-h/2;
    for (const auto &g : line.glyphs) {
        if (g.right()<body.left() || g.left()>body.right() ||
            g.width()>body.width()+h || g.height()>1.8*h ||
            g.left()<body.left()-.6*h || g.right()>body.right()+.6*h) continue;
        if (!body.intersects(g) && (g.height()<.26*h || g.height()>.75*h ||
            std::abs(g.center().y()-mid)>.84*h)) continue;
        shape |= g;
    }
    if (shape.isEmpty()) return {};
    // Narrow native boxes sometimes cover only one edge of a letter.
    // Keep every operand's centre inside the crop for replacement.
    for (int i=first;i<=last;++i) {
        auto b=words[i].bounds;
        // A stacked upper/lower pair can be taller than the measured
        // band. Keep the original bounds when its base and one of the
        // two scripts can be identified, including a top cut by the band.
        if (b.height()>1.6*h && (b.height()>2*h || !embeddedScript(line,words[i])))
            b &= QRect(b.left(),line.baseline-h,b.width(),h);
        shape |= b;
    }
    const auto span=shape.boundingRect();
    const auto band=QRect(span.left(),line.baseline-h,span.width(),h);
    shape |= span & band;
    shape |= inlineFormulaShape(gray,span & band,gray.rect());
    QRegion padded;
    for (const auto &part : shape) padded |= part.adjusted(-pad,-pad,pad,pad);
    padded &= gray.rect();
    // A rectangular crop is cheaper to batch when its corners are blank.
    const auto box=padded.boundingRect();
    for (QRect part : QRegion(box)-padded)
        if (!inkBox(gray,part).isEmpty()) return padded;
    return box;
}

// A row made entirely of small upper marks can get its own OCR line.
// Reassociate it only if each mark lies directly above a short operand
// in the same other row. Retain the original words for failure recovery.
using LineKey = std::tuple<int,int,int>;
using PageLines = std::map<LineKey,QVector<OcrWord>>;

struct RaisedMarks {
    QHash<QRect,LineKey> owners;
    QHash<QRect,QRect> boxes;
};

QVector<QRect> separateMarks(const QImage &gray, QRect box, int h)
{
    if (box.width()<1.25*h || box.width()>5*h || box.height()>.72*h) return {};
    auto parts=inkComponents(gray,box);
    // The lower edge can clip the tops of capitals in the body row.
    parts.removeIf([&](QRect r){
        return r.bottom()==box.bottom() && (r.height()<=.24*h ||
               (r.height()<=.32*h && r.width()>=2*r.height()));
    });
    if (parts.size()!=2) return {};
    if (parts[0].left()>parts[1].left()) std::swap(parts[0],parts[1]);
    const auto &a=parts[0], &b=parts[1];
    for (auto part : parts)
        if (part.height()<.28*h || part.height()>.65*h || part.width()<.68*part.height() ||
            part.width()>1.4*part.height()) return {};
    if (std::abs(a.height()-b.height())>.14*h || std::abs(a.top()-b.top())>.14*h ||
        a.left()-box.left()>.15*h || box.right()-b.right()>.15*h || b.left()-a.right()<.48*h) return {};
    return parts;
}

RaisedMarks raisedMarks(const QImage &gray, const PageLines &lines, int h, std::stop_token stop,
                        QVector<SharedScripts> *shared)
{
    RaisedMarks result;
    // Text OCR may place the marks and the base in unrelated blocks.
    // Index possible bases by their top so an isolated mark needs only
    // a narrow strip of the page, and reject competing rows in that strip.
    std::multimap<int,const OcrWord *> bases;
    for (const auto &[row,words] : lines) {
        if (stop.stop_requested()) return {};
        for (const auto &w : words) {
            const auto b=w.bounds;
            if (w.reviewed || w.text!=w.originalText || w.layoutBlock || w.text.isEmpty() ||
                w.text.size()>7 || w.confidence<0 || w.confidence>80 ||
                b.height()<.74*h || b.height()>2*h || b.width()<.78*h || b.width()>5*h) continue;
            bases.emplace(b.top(),&w);
        }
    }
    if (bases.empty()) return result;
    for (const auto &[row,marks] : lines) {
        if (stop.stop_requested()) return {};
        if (marks.isEmpty() || marks.size()>6 || std::ranges::any_of(marks,[&](const OcrWord &m){
            return m.reviewed || m.text!=m.originalText || m.layoutBlock || m.text.isEmpty() ||
                   m.text.size()>2 || m.confidence<0 || m.confidence>=60 ||
                   m.bounds.height()<.18*h || m.bounds.height()>.72*h ||
                   m.bounds.width()>(marks.size()==1 ? 5 : 2.4)*h;
        })) continue;
        QVector<QRect> pieces;
        if (marks.size()==1 && marks[0].confidence<45)
            pieces=separateMarks(gray,marks[0].bounds,h);
        const bool split=!pieces.isEmpty();
        const bool stars=split || std::ranges::all_of(marks,[](const auto &m){return m.text=="*" || m.text=="%";});
        if (!stars && marks.size()<2) continue;
        if (!split) for (const auto &m : marks) pieces.append(m.bounds);
        std::optional<LineKey> target;
        QHash<QRect,QRect> joins;
        bool valid=true;
        for (const auto upper : pieces) {
            QRect base;
            auto it=bases.lower_bound(upper.bottom()-int(.45*h));
            for (; it!=bases.end() && it->first<=upper.bottom()+.30*h; ++it) {
                const auto &w=*it->second;
                const LineKey key{w.block,w.paragraph,w.line};
                const auto b=w.bounds;
                if (key==row || upper.center().x()<b.left()+.24*h || upper.center().x()>b.right() ||
                    upper.left()<b.left()-.1*h || upper.right()>b.right()+.18*h ||
                    upper.center().y()>b.top()+(stars ? .10 : .28)*h) continue;
                // A detached asterisk sits beside the capital.
                if (stars && (!w.text.front().isUpper() || upper.width()>.70*h ||
                              upper.left()<b.left()+.45*h || (upper.left()>b.left()+1.4*h &&
                              !(split && joins.contains(b) && b.width()<=3.5*h)))) continue;
                if (!base.isEmpty() || (target && *target!=key)) { valid=false; break; }
                base=b;
                target=key;
            }
            if (base.isEmpty() || !valid) { valid=false; break; }
            joins[base]|=upper;
        }
        if (!valid || !target || (!stars && joins.size()<2)) continue;
        if (split && shared)
            shared->append({marks[0].bounds,pieces[0].center(),pieces[1].center()});
        for (const auto &m : marks) result.owners.insert(m.bounds,*target);
        for (auto i=joins.cbegin(); i!=joins.cend(); ++i) result.boxes[i.key()]|=i.value();
    }
    return result;
}

// On a degraded line the text reader can offset an entire operand,
// or put a tiny token across the equals sign. Use the two outer word
// boxes as a search area, and require a second independent structure
// in the ink before proposing a full equation.
QVector<QRegion> damagedEquations(const QImage &gray, const Line &line, const QVector<OcrWord> &words)
{
    QVector<QRegion> result;
    const int h=line.height;
    const int pad=std::clamp(h/9,1,4);
    for (int i=1;i+1<words.size();++i) {
        const auto &left=words[i-1], &middle=words[i], &right=words[i+1];
        const auto weak=[](const OcrWord &w) {
            return w.confidence>=0 && w.confidence<65 && !w.reviewed && !w.geometryInferred &&
                !w.layoutBlock && w.text==w.originalText && !w.text.isEmpty() && w.text.size()<=7 &&
                w.alternative.text.isEmpty() && w.latexText.isEmpty();
        };
        if (!weak(left) || !weak(right) || !left.text.front().isUpper() ||
            middle.reviewed || middle.layoutBlock || middle.text!=middle.originalText ||
            middle.text.size()>2 || middle.bounds.width()>1.8*h ||
            left.bounds.height()>1.75*h || right.bounds.height()>1.75*h ||
            std::abs(left.bounds.center().y()-right.bounds.center().y())>.45*h) continue;
        const auto area=(left.bounds|right.bounds).adjusted(-pad,-pad,pad,pad)&gray.rect();
        if (area.width()<4*h || area.width()>12*h || area.height()>2*h ||
            !area.contains(middle.bounds.center())) continue;
        auto ink=inkComponents(gray,area,175);
        const auto sign=printedEquals(ink,area,h,gray);
        if (sign.isEmpty() || std::abs(sign.center().y()-line.baseline+h/2)>.28*h ||
            sign.left()-area.left()<2*h || area.right()-sign.right()<.5*h) continue;
        auto lhs=area, rhs=area;
        lhs.setRight(sign.left()-1);
        rhs.setLeft(sign.right()+1);
        const int pairs=indexedRun(ink,inkBox(gray,lhs));
        if (pairs>=2 && indexedRun(ink,inkBox(gray,rhs))==pairs) {
            result.append(area);
            continue;
        }
        if (left.bounds.contains(middle.bounds.center()) && right.text.size()<=2 &&
            left.text.size()<=4 && left.text.contains('-')) {
            for (const auto &part : ink) {
                if (!lhs.contains(part) || part.width()<.67*h || part.height()<.67*h ||
                    part.left()-lhs.left()<.45*h || lhs.right()-part.right()<.45*h) continue;
                if (!printedPlus(gray,line,part.adjusted(-pad,-pad,pad,pad)).isEmpty()) {
                    result.append(area);
                    break;
                }
            }
        }
    }
    return result;
}

// Text OCR can join a set relation into one word ("ze" for z ∈),
// or stop before a right arrow. Locate the sign and both operands in
// the original line. Never substitute characters in the text reading.
QVector<QRegion> relationWindows(const QImage &gray, const Line &line, const QVector<OcrWord> &words)
{
    const int h=line.height;
    QVector<QRegion> result;
    auto parts=line.glyphs;
    std::ranges::sort(parts,{},&QRect::left);
    for (int i=1;i+1<parts.size();++i) {
        const auto sign=parts[i];
        const bool arrow=sign.width()>=.8*h && sign.width()<=2.2*h &&
            std::abs(sign.center().y()-line.baseline+.35*h)<.28*h && rightArrowInk(gray,sign);
        if (!arrow && (sign.height()<.48*h || sign.height()>1.2*h || sign.width()<.62*sign.height() ||
                       sign.width()>1.18*sign.height() || std::abs(sign.bottom()+1-line.baseline)>.3*h ||
                       sign.left()-parts[i-1].right()<.20*sign.height() ||
                       !membershipInk(gray,sign))) continue;
        const auto operand=[&](int direction) {
            QRect box;
            for (int j=i+direction;j>=0 && j<parts.size();j+=direction) {
                const auto p=parts[j];
                if (p.bottom()<sign.top()-(arrow ? .6 : .3)*h || p.top()>sign.bottom()+.3*h) continue;
                if (sign.contains(p)) continue; // detached piece of the centre bar
                const auto edge=box.isEmpty() ? sign : box;
                const int gap=direction<0 ? edge.left()-p.right()-1 : p.left()-edge.right()-1;
                if (box.isEmpty() && gap<.20*sign.height()) return QRect{};
                if (gap>(box.isEmpty() ? 1.1*h : (arrow ? .40 : .34)*h)) break;
                // A short space before the variable can bring the last
                // letter of a prose word into the crop. Stop at that word
                // boundary without clipping the variable to its OCR box.
                if (!arrow && direction<0 && !box.isEmpty() && gap>0 &&
                    std::ranges::any_of(words,[&](const auto &w) {
                        return w.bounds.contains(p.center()) && w.bounds.right()<box.left() &&
                            w.confidence>=85 && w.text.size()>=3 && w.text.back().isLetter();
                    })) break;
                box |= p;
                if (box.width()>4*h || box.height()>2*h) return QRect{};
            }
            if (box.height()<.48*h || !box.intersects(QRect(box.left(),sign.top(),box.width(),sign.height())))
                return QRect{};
            return box;
        };
        const auto left=operand(-1);
        if (left.isEmpty()) continue;
        auto right=operand(1);
        // The gap after a comma can be wider than the gap between
        // operands. Keep the closing brace and any attached punctuation
        // with the set, even when the ink walk stopped at the comma.
        if (!arrow) {
            for (int j=0;j+1<words.size();++j) {
                // In "z ∈ G, {f_n(z)}" the word containing the sign
                // may already include G. The next brace is unrelated.
                if (!words[j].bounds.contains(sign.center()) || words[j].bounds.right()>sign.right()+.25*h ||
                    !words[j+1].text.startsWith('{')) continue;
                const int end=setEnumerationEnd(words,j+1);
                if (end>=0 && words[j+1].bounds.left()-sign.right()<=1.1*h) {
                    right={};
                    for (int k=j+1;k<=end;++k) right|=words[k].bounds;
                } else if (words[j+1].text.contains(',')) {
                    right={};
                }
                break;
            }
        }
        if (right.isEmpty()) continue;
        const auto box=left|sign|right;
        // A lowercase e can pass the shape test in some typefaces. Never
        // carve a relation out of a clear word, a price or a reference.
        static const QRegularExpression prose(R"(\p{L}\p{Ll}{2})");
        static const QRegularExpression currency(R"([§@€£$])");
        bool covered=false, blocked=false;
        for (int j=0;j<words.size();++j) {
            const auto &w=words[j];
            if (!w.bounds.intersects(box)) continue;
            covered=true;
            if (w.reviewed || w.geometryInferred || w.layoutBlock || w.text!=w.originalText ||
                !w.latexText.isEmpty() || !w.alternative.text.isEmpty() ||
                (w.confidence>=85 && prose.match(w.text).hasMatch()) ||
                (!arrow && w.bounds.intersects(sign) && w.text.contains(currency) && !possibleMathSymbol(words,j)) ||
                w.bounds.left()<box.left()-.25*h || w.bounds.right()>box.right()+.25*h) {
                blocked=true;
                break;
            }
        }
        if (!covered || blocked) continue;
        const int pad=std::clamp(h/9,1,4);
        result.append(box.adjusted(-pad,-pad,pad,pad)&gray.rect());
    }
    return result;
}

// Only the candidate geometry uses the split words and inserted plus
// signs. The original page words remain unchanged during recognition.
QSet<int> prepareOperands(const QImage &gray, const Line &line, QVector<OcrWord> &words)
{
    QSet<int> afterPrefix;
    for (int i=words.size()-1;i>=0;--i) {
        auto &word=words[i];
        const auto boundary=attachedProse(gray,word);
        if (!boundary) continue;
        const int n=boundary->prefix.text.size();
        if (!boundary->printedAssignment && word.text.size()==n+1 && (i+1==words.size() || words[i+1].text.isEmpty() ||
            !QStringLiteral("=<>≤≥").contains(words[i+1].text.front()) ||
            words[i+1].bounds.left()-word.bounds.right()>line.height)) continue;
        word.text=word.originalText=boundary->printedAssignment ? QString(boundary->letter)+'=' : word.text.mid(n);
        word.bounds.setLeft(boundary->variable.left());
        word.bounds=inkBox(gray,word.bounds);
        afterPrefix.insert(word.bounds.left());
        words.insert(i,boundary->prefix);
    }
    // This temporary word is only used for deciding the crop. Only the
    // formula reader can supply the actual character in the document.
    for (int i=words.size()-1; i>0; --i) {
        auto &left=words[i-1];
        const auto &right=words[i];
        if (left.text.endsWith('+') || right.text.startsWith('+')) continue;
        if (const auto cross=overlappingSum(gray,line,left,right); !cross.isEmpty()) {
            left.bounds.setRight(cross.right());
            left.text=left.originalText=left.text+'+';
            continue;
        }
        const QRect gap(left.bounds.right()+1,line.baseline-line.height,
                        right.bounds.left()-left.bounds.right()-1,line.height);
        const auto plus=printedPlus(gray,line,gap);
        if (plus.isEmpty()) continue;
        OcrWord mark;
        mark.block=left.block;
        mark.paragraph=left.paragraph;
        mark.line=left.line;
        mark.bounds=plus;
        mark.text=mark.originalText="+";
        words.insert(i,mark);
    }
    return afterPrefix;
}

QVector<Token> classifyOperands(const QImage &gray, const Line &line, QVector<OcrWord> &words,
                                const QHash<QRect,QRect> &raised)
{
    const auto bars=normBars(line);
    QVector<Token> tokens;
    tokens.reserve(words.size());
    for (int i=0;i<words.size();++i) {
        auto &w=words[i];
        // A damaged argument can look like prose (e.g. "g(Lifte)").
        // The same function on both sides of '=' provides context.
        static const QRegularExpression call(R"(^\p{L}\([\p{L}\d]{2,6}\)$)");
        const bool repeatedCall=w.confidence>=0 && w.confidence<35 && i+2<words.size() &&
            words[i+1].text=="=" && call.match(w.text).hasMatch() && words[i+2].text.startsWith(w.text.left(2));
        static const QString operators=QStringLiteral("+=−±<>≤≥≠∈∉→∂∫");
        const bool before=i>0 && !words[i-1].text.isEmpty() && operators.contains(words[i-1].text.back()) &&
            w.bounds.left()-words[i-1].bounds.right()-1<=1.25*line.height;
        const bool after=i+1<words.size() && !words[i+1].text.isEmpty() && operators.contains(words[i+1].text.front()) &&
            words[i+1].bounds.left()-w.bounds.right()-1<=1.5*line.height;
        const bool beforeGroup=i+1<words.size() && words[i+1].text.startsWith('(') &&
            words[i+1].bounds.left()-w.bounds.right()<=.85*line.height;
        // A short row of dots and its terminal comma sometimes receives
        // a single word box. Check the horizontal spacing of the ink.
        if (w.confidence>=0 && w.confidence<55 && w.bounds.height()<.42*line.height &&
            w.bounds.width()>line.height && w.bounds.width()<3*line.height && i && i+1<words.size() &&
            (words[i-1].text.endsWith(';') || words[i-1].text.endsWith(',')) &&
            words[i+1].text.endsWith(')') && printedEllipsis(line,w.bounds.adjusted(0,0,-line.height/3,0)))
            w.text=w.originalText="...,";
        bool norm=false;
        if (!bars.isEmpty() && w.text.size()<=7 && w.bounds.width()<=3.5*line.height) {
            norm=std::ranges::any_of(bars,[&](QRect b){return w.bounds.contains(b.center());});
            // Sometimes only the final stop has a box. Require a pair
            // of bars between this stop and the preceding operator.
            if (!norm && i>0 && tokens.back().endsOp && w.text.endsWith('.') &&
                w.bounds.height()<.35*line.height && w.bounds.left()-words[i-1].bounds.right()<=2.5*line.height) {
                for (const auto &bar : bars)
                    if (bar.left()>words[i-1].bounds.right() && bar.right()<w.bounds.left() &&
                        w.bounds.left()-bar.right()<.8*line.height) {
                        w.bounds |= bar;
                        for (const auto &g : line.glyphs)
                            if (g.left()>words[i-1].bounds.right() && g.right()<bar.left() &&
                                g.height()>=.45*line.height && std::abs(g.center().y()-bar.center().y())<.4*line.height)
                                w.bounds |= g;
                        norm=true;
                        break;
                    }
            }
        }
        auto token=classify(gray,w,line,repeatedCall,before,after,beforeGroup,norm);
        // A phi often appears as a cent sign in a separate word box.
        // Only consider it as the head of a nearby function call.
        const bool suspect=possibleMathSymbol(words,i);
        if (!suspect && w.text.size()==1 && QStringLiteral("§@£€$").contains(w.text)) {
            tokens.append(Token{});
            continue;
        }
        if (suspect || (w.text==u'¢' && beforeGroup && !w.reviewed &&
                w.text==w.originalText && !w.geometryInferred && w.alternative.text.isEmpty())) {
            // Inside a sum, a call or a delimited group the damaged mark
            // can be an operand. Between two variables it can be a sign.
            if (w.text.size()<=7 && w.bounds.width()<=5*line.height) {
                token.operand=true;
                // The function name can have its own word box, e.g.
                // a capital phi transcribed as @ just before "(x)".
                static const QRegularExpression argument(R"(^\([\p{L}§@£€$][₀-₉\d]*\))");
                static const QRegularExpression multiple(R"(^\(\d[\p{L}\d]\))");
                const bool function=beforeGroup && w.text.size()==1 && w.confidence>=0 && w.confidence<85 &&
                    words[i+1].bounds.left()-w.bounds.right()<=.6*line.height &&
                    (argument.match(words[i+1].text).hasMatch() ||
                     (w.text==u'¢' && multiple.match(words[i+1].text).hasMatch()));
                if (function) token.call=true;
                if (before || after || function) token.op=false;
                if (w.text.size()==1 && !before && !after && !function && i && i+1<words.size()) {
                    static const QRegularExpression term(R"(^\p{L}[\d,;₀-₉]*[.,]?$)");
                    if (term.match(words[i-1].text).hasMatch() && term.match(words[i+1].text).hasMatch())
                        token.op=true;
                }
                if (before || after || function || w.text.contains('(') || w.text.contains('='))
                    token.seed=true;
            }
        }
        if (!token.operand && before && w.text.endsWith('+') && w.text.size()<=5 &&
            w.confidence>=0 && w.confidence<75 && i+1<words.size() && words[i+1].text.contains('='))
            token.operand=token.seed=token.op=token.endsOp=true;
        if (raised.contains(w.bounds)) {
            const auto upper=raised.value(w.bounds);
            if (const auto tail=trailingConjunction(gray,w))
                w.bounds=inkBox(gray,w.bounds.adjusted(0,0,tail->bounds.left()-w.bounds.right()-1,0));
            w.bounds|=upper;
            token.operand=token.seed=token.script=token.raised=true;
            if (i && tokens.back().raised && words[i-1].confidence<50 && w.confidence<50 &&
                w.bounds.left()-words[i-1].bounds.right()<=line.height)
                tokens.back().linked=true;
        }
        if (token.operand && w.text.size()<=2) {
            const int next=i+1<words.size() ? words[i+1].bounds.left() : gray.width();
            if (const auto extra=clippedIndex(line,w,next); !extra.isEmpty()) {
                w.bounds|=extra;
                token.seed=token.script=true;
            } else if (w.text.size()==1 && w.text.front().isLetter()) for (const auto &mark : line.glyphs) {
                if (mark.right()>=next || !displacedNeighbor(line,w.bounds,mark)) continue;
                w.bounds |= mark;
                token.seed=true;
                break;
            }
        }
        tokens.append(token);
    }
    return tokens;
}

void linkExpressions(const QImage &gray, const Line &line, QVector<OcrWord> &words, QVector<Token> &tokens)
{
    // The text reader may split a product into a function name, a
    // parenthesized factor and a short run of garbled Greek letters.
    // Keep the run only when the spacing and OCR evidence both agree.
    static const QRegularExpression trig(R"(^[+−—-]?(?:arc)?(?:sin|cos|tan|cot)[?²³]?$)");
    static const QRegularExpression factor(R"(^\([\p{L}\d]+[+−-][\p{L}\d]+\)$)");
    static const QRegularExpression product(R"(^(?=[\p{L}\d]*[A-Zα-ω\d])[\p{L}\d]{2,4}[,.;:]?$)");
    for (int i=0;i+1<words.size();++i) {
        if (!trig.match(words[i].text).hasMatch()) continue;
        // A text model that knows Greek can be very sure of θπ while
        // missing the fraction immediately before it. It may also put
        // the whole argument inside the box for the function name.
        const auto &name=words[i];
        const auto &next=words[i+1];
        const bool nested=i+2<words.size() && next.text.size()==1 && next.text[0].isDigit() &&
            next.bounds.height()>1.5*next.bounds.width() && next.bounds.left()>name.bounds.left()+line.height &&
            next.bounds.right()<words[i+2].bounds.left() && name.bounds.contains(next.bounds.center()) &&
            name.bounds.contains(words[i+2].bounds.center()) && greekTrigProduct(name.text,words[i+2].text);
        const int end=i+1+int(nested || (i+2<words.size() && factor.match(next.text).hasMatch()));
        const auto &tail=words[end];
        const bool greek=nested || (end==i+1 && greekTrigProduct(name.text,tail.text));
        if (tail.confidence<0 || (tail.confidence>=70 && !greek) || tail.bounds.width()>3.5*line.height) continue;
        if (!product.match(tail.text).hasMatch() &&
            (end!=i+1 || damagedTrigFunction(words[i].text+tail.text).isEmpty() ||
             !thetaProductInk(gray,line,tail.bounds))) continue;
        bool valid=true;
        for (int j=i;j<=end;++j) {
            const auto &word=words[j];
            if (word.reviewed || word.geometryInferred || word.layoutBlock || word.text!=word.originalText ||
                !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
                (j>i && word.bounds.left()-words[j-1].bounds.right()>.85*line.height)) valid=false;
        }
        if (!valid) continue;
        if (nested) {
            // Separate the boxes on this line's working copy only.
            // Keep the entire argument's ink, including the fraction.
            words[i+1].bounds&=name.bounds;
            words[i].bounds.setRight(next.bounds.left()-1);
        }
        for (int j=i;j<=end;++j) {
            tokens[j].operand=true;
            tokens[j].linked |= j<end;
        }
        tokens[i].seed=true;
    }
    // An isolated lower-case pair is often prose. An operand in a complete
    // sum or delimited expression has stronger evidence from its neighbors.
    for (const auto [first,last] : inlineExpressions(words)) {
        for (int i=first; i<=last; ++i) {
            auto &t=tokens[i];
            const auto &s=words[i].text;
            t.operand=true;
            t.seed |= i==first;
            t.linked |= i<last;
            if (!t.norm) t.depth=s.count('(')+s.count('[')+s.count('{')-s.count(')')-s.count(']')-s.count('}');
        }
    }
    for (int i=0;i<tokens.size();++i) {
        auto &t=tokens[i];
        if (!t.operand || t.depth!=1) continue;
        const bool list=i && i+1<tokens.size() && words[i-1].text.endsWith(',') &&
                        tokens[i-1].seed && tokens[i+1].dots;
        if (completeIndexedTerm(line,words[i],list)) {
            t.depth=0;
            t.seed=t.script=true;
        }
    }
}

// All windows on the line share the same baseline, neighboring ink and
// protected prose boundaries. Only the candidate's endpoints change.
struct FormulaLine {
    const QImage &gray;
    const Line &line;
    const QVector<OcrWord> &words;
    const QVector<Token> &tokens;
    const QSet<int> &afterPrefix;

    bool includeNext(int first, int last, int depth, bool &seed) const;
    QRegion cropFor(int first, int last, int depth, const QString &text) const;
};

bool FormulaLine::includeNext(int first, int last, int depth, bool &seed) const
{
    const auto &a=tokens[last], &b=tokens[last+1];
    if (!b.operand) return false;
    const auto &left=words[last], &right=words[last+1];
    const int gap=right.bounds.left()-left.bounds.right()-1;
    const int h=line.height;
    // Text OCR sometimes extends a box past the comma into the
    // next indexed operand. Keep the two inside their open group.
    static const QRegularExpression argument(R"(^[uvtxyzα-ω][.,;:]?$)");
    const bool functionArg=a.function && gap<=.85*h &&
        (argument.match(right.text).hasMatch() ||
         (last>first && tokens[last-1].norm && right.text.startsWith('@') && right.text.size()<=2));
    const bool overrun=left.text.size()==2 && (left.text==">." || left.text=="<.") &&
        left.bounds.width()>=2*line.height && right.text.size()==1 && gap<0;
    const bool overlapsOperand=(a.endsOp || overrun) && left.text.size()>1 && left.confidence>=0 &&
        left.confidence<65 && right.bounds.left()>left.bounds.left()+h &&
        (overrun || left.text.endsWith('>') || left.text.endsWith('<') || (depth>0 && b.depth<0));
    const bool overlap=((depth>0 && left.text.endsWith(',')) || functionArg || overlapsOperand) &&
        right.bounds.right()>left.bounds.right() && gap>=-(overlapsOperand ? 2.2 : 1.5)*h;
    // A native call can own the full width of f(n)=0 while the sign
    // and target also have their own boxes. Cutting at either smaller
    // box would give the reader a fragment of the printed operator.
    const bool nested=gap<-.6*h && gap>=-3*h && left.text.endsWith(')') &&
        (right.text=="=" || right.text==u'→') && last+2<words.size() &&
        tokens[last+2].operand && right.bounds.left()>left.bounds.left()+h &&
        left.bounds.contains(right.bounds.center()) &&
        left.bounds.contains(words[last+2].bounds.center()) &&
        words[last+2].bounds.left()>right.bounds.center().x();
    if (gap>2.6*h || (gap<-.6*h && !overlap && !nested) ||
        std::abs(left.bounds.center().y()-right.bounds.center().y())>.68*h) return false;
    // A spaced parenthesized condition following a complete pair
    // has its own reading, e.g. (X-A,Y-B) (i=1,2).
    if (depth==0 && gap>.5*h && left.text.endsWith(')') && right.text.startsWith('(')
        && (right.text.contains('=') || (last+2<words.size() && words[last+2].text=="="))) return false;
    const QRect between(left.bounds.right()+1,line.baseline-h,gap,h);
    const bool bridge=gap>=line.width && (equalsSign(line,between) ||
        ((a.seed || b.seed || left.text.endsWith(',')) && printedEllipsis(line,between)));
    const bool script=left.text.size()==1 && left.text.front().isLetter() &&
        right.text.size()==1 && right.text.front().isLetterOrNumber() &&
        displacedNeighbor(line,left.bounds,right.bounds);
    if (gap>1.25*h && !bridge &&
        (!(a.endsOp || (a.call && b.startsOp && gap<=1.5*h)) || inkBox(gray,between).isEmpty())) return false;
    // Text OCR often splits a function and its unparenthesized
    // argument at a space, e.g. "arccos x." at the end of a line.
    const bool group=functionArg ||
        (right.text.startsWith('(') && (a.call || a.seed ||
        (left.text.size()==1 && left.text.front().isLetter() && left.text!="a" &&
         left.text!="I" && left.text!="и") ||
        (left.text=="1" && left.confidence<75 && right.confidence<60 && gap<=.85*h) ||
        (left.text.size()==1 && left.text.front().isDigit() && left.confidence>=0 &&
         left.confidence<65 && right.confidence<85 && right.text.contains(',') && gap<=1.2*h)));
    // An index range can wrap at a comma before the ellipsis.
    // Keep consecutive numbers with their preceding assignment.
    const bool range=last>first && left.text.size()==2 && right.text.size()==2 &&
        left.text.back()==',' && right.text.back()==',' && left.text.front().isDigit() &&
        right.text.front().digitValue()==left.text.front().digitValue()+1 &&
        words[first].text.endsWith('=') && words[first].text.front().isLetter() && gap<=h;
    const bool list=range || (left.text.endsWith(',') && (a.dots || b.dots || (a.seed && b.seed))) ||
        (a.dots && (b.seed || b.depth<0)) || (b.dots && left.text.endsWith(';')) ||
        (b.dots && a.seed && !left.text.endsWith('.'));
    const bool coefficient=b.function && last>first && tokens[last-1].endsOp &&
        left.text.size()==1 && left.text.front().isUpper() && gap<=.85*h;
    const bool product=coefficient || (gap<=.36*line.width && a.seed && b.seed) ||
        (gap<=.65*h && ((a.norm && (b.norm || b.function)) ||
            (b.norm && left.text.size()==1 && left.text.front().isDigit()))) ||
        (last>first && gap<=.6*h && b.call && left.text.size()==2 &&
            left.text[0].isUpper() && left.text[1].isUpper()) ||
        (gap<=.6*h && left.text.size()==2 && left.text[0].isUpper() && left.text[1].isUpper() &&
            right.text.startsWith(left.text.front()) && right.text.size()>1 && b.seed &&
            last+2<words.size() && tokens[last+2].startsOp) ||
        (left.text.endsWith(')') && right.text.startsWith('['));
    const bool operatorLink=overrun || a.endsOp || b.startsOp || (a.op && left.text.size()==1) ||
                            (b.op && right.text.size()==1);
    const bool times=(right.text=="x" && (a.call || left.text.endsWith(')')) &&
        last+2<words.size() && (tokens[last+2].call || words[last+2].text.startsWith('('))) ||
        (left.text=="x" && last>first && (b.call || right.text.startsWith('(')));
    if (depth<=0 && !a.linked && !group && !bridge && !list && !operatorLink && !product && !times && !script) return false;
    if (depth<=0 && left.text.endsWith('.') && !a.dots && !overrun) return false;
    seed |= b.seed || bridge || group || operatorLink || script;
    return true;
}

QRegion FormulaLine::cropFor(int first, int last, int depth, const QString &text) const
{
    auto crop=outline(gray,words,first,last,line);
    if (!crop.isEmpty()) for (int i=first;i<=last;++i) {
        const auto b=words[i].bounds;
        if (!tokens[i].raised || b.height()<=1.6*line.height) continue;
        // A detached script can be outside the usual padded band.
        crop|=b.adjusted(-2,-2,2,2)&gray.rect();
    }
    if (afterPrefix.contains(words[first].bounds.left()))
        crop-=QRect(0,0,words[first].bounds.left(),gray.height());
    if (depth==-1 && text.contains('=') &&
        ((text.endsWith(".]") && !text.contains('[')) ||
         (text.endsWith(".)") && text.count('(')+1==text.count(')')))) {
        if (const auto tail=trailingDelimiter(gray,words[last]))
            crop-=QRect(tail->bounds.left(),0,gray.width()-tail->bounds.left(),gray.height());
    }
    // A prose dash after an index sometimes shares its text box.
    // Keep the mark for the native text when it ends this window.
    if (tokens[last].script && text.endsWith(u'—')) {
        const auto &box=words[last].bounds;
        for (const auto &dash : line.glyphs) {
            if (!box.contains(dash.center()) || dash.width()<line.height ||
                dash.width()<5*dash.height() || dash.left()<box.left()+line.height ||
                dash.right()<box.right()-.12*line.height) continue;
            crop-=QRect(dash.left(),0,gray.width()-dash.left(),gray.height());
            break;
        }
    }
    for (int i=0;i<words.size();++i)
        if (i<first || i>last) crop-=words[i].bounds;
    return crop;
}

QVector<QRegion> lineWindows(const QImage &gray, QVector<OcrWord> words, int height,
                             const QHash<QRect,QRect> &raised, QRegion &detached)
{
    std::ranges::stable_sort(words,{},[](const auto &w){return w.bounds.left();});
    const auto line=measureLine(gray,words,height);
    if (line.glyphs.isEmpty()) return {};
    auto result=damagedEquations(gray,line,words);
    result+=relationWindows(gray,line,words);
    const auto afterPrefix=prepareOperands(gray,line,words);
    auto tokens=classifyOperands(gray,line,words,raised);
    linkExpressions(gray,line,words,tokens);
    const FormulaLine context{gray,line,words,tokens,afterPrefix};
    for (int first=0;first<words.size();++first) {
        if (!tokens[first].operand) continue;
        bool seed=tokens[first].seed;
        int depth=tokens[first].depth;
        int last=first;
        while (last+1<words.size() && (last-first<16 || tokens[last].linked) &&
               context.includeNext(first,last,depth,seed))
            depth+=tokens[++last].depth;
        const bool comparison=words[last].text.size()<=2 &&
            ((depth==1 && last-first==3 && tokens[first].depth==1 &&
              dottedList(line,words[first],words[first+1],words[first+2])) ||
             (last==first+1 && joinedComparison(words[first]) &&
              dottedOperands(line,words[first].bounds,{},&detached)));
        if (!seed || (depth>0 && !comparison) || (tokens[last].op && words[last].text.size()==1) ||
            (tokens[first].op && words[first].text.size()==1) || words[first].text.startsWith('=') ||
            words[last].text.endsWith('=')) continue;
        // Leave incomplete equations to the normal row analysis. In
        // particular a list after an unmatched '=' is only the right side.
        if (first>0 && tokens[first-1].endsOp &&
            words[first].bounds.left()-words[first-1].bounds.right()<=line.height) continue;
        QString text;
        for (int i=first;i<=last;++i) text+=words[i].text;
        if (text.isEmpty()) continue;
        // A stray closing bracket in the middle can mean that the window
        // started after an opening delimiter or swallowed a neighboring term.
        if (depth<0 && text.contains(']') && !text.contains('[') && !text.endsWith(']')) continue;
        if (!tokens[first].script && !comparison && !(tokens[first].call && words[first].text==u'¢') &&
            !std::ranges::any_of(text,[](QChar c){return c.isLetter();}) &&
            !text.contains('=') && !text.contains('+') && !text.contains(QChar(0x2211)) &&
            !(text.contains("...") && text.count(',')>=2)) continue;
        if (first==last && ((text.size()<2 && !text.front().isLetter() && !tokens[first].script) ||
            (text.size()==2 && QStringLiteral(",;:.").contains(text.back()) && !tokens[first].script) ||
            (tokens[first].dots && !tokens[first].script && !text.contains(',') &&
            !text.contains('=') && !text.contains('(')))) continue;
        if (text.startsWith("...") || text.startsWith("…")) continue;
        const auto crop=context.cropFor(first,last,depth,text);
        if (!crop.isEmpty()) result.append(crop);
        first=last;
    }
    return result;
}
}

QVector<QRegion> pageFormulaWindows(const QImage &image, const QVector<OcrWord> &words, std::stop_token stop,
                                   QVector<SharedScripts> *shared)
{
    if (stop.stop_requested() || image.isNull() || words.isEmpty()) return {};
    const auto gray=image.convertToFormat(QImage::Format_Grayscale8);
    PageLines lines;
    QVector<int> heights, singleHeights;
    for (const auto &w : words) {
        if (w.bounds.isEmpty() || !gray.rect().contains(w.bounds)) continue;
        lines[{w.block,w.paragraph,w.line}].append(w);
        if (w.bounds.height()<7 || w.bounds.height()>180 || w.text.isEmpty()) continue;
        if (w.text.size()>1 && w.inlineScripts().empty()) heights.append(w.bounds.height());
        else if (w.text.front().isLetterOrNumber()) singleHeights.append(w.bounds.height());
    }
    const int height=median(heights.isEmpty() ? singleHeights : heights,0);
    if (!height) return {};
    const auto raised=raisedMarks(gray,lines,height,stop,shared);
    QVector<QRegion> result;
    for (auto &[key,line] : lines) {
        if (stop.stop_requested()) return {};
        if (line.size()>512) continue;
        QRegion detached;
        const auto windows=lineWindows(gray,std::move(line),height,raised.boxes,detached);
        for (auto window : windows) {
            if (stop.stop_requested()) return {};
            for (const auto &word : words) {
                if (!window.intersects(word.bounds)) continue;
                // A verified dot above the stem may itself have a low
                // confidence text box on another line. Keep it with j.
                const bool dot=word.confidence>=0 && word.confidence<60 &&
                    word.bounds.height()<=.35*height && word.bounds.width()<=.35*height &&
                    detached.contains(word.bounds.center());
                if (word.reviewed || word.text!=word.originalText || word.layoutBlock ||
                    (!dot && key!=raised.owners.value(word.bounds,LineKey{word.block,word.paragraph,word.line}) &&
                     !word.text.trimmed().isEmpty()))
                    window-=word.bounds;
            }
            if (window.isEmpty()) continue;
            // Removing another line can leave a narrow strip of empty
            // padding extending into it. Keep later glyph measurements
            // inside the visible ink and its normal recognition margin.
            if (window.rectCount()>1) {
                QRect visible;
                for (QRect part : window) visible |= inkBox(gray,part);
                if (visible.isEmpty()) continue;
                const int pad=std::clamp(height/9,1,4);
                window &= visible.adjusted(-pad,-pad,pad,pad);
            }
            if (window.boundingRect().width()<4 || window.boundingRect().height()<4) continue;
            // Tesseract can put the two halves of one expression into
            // different blocks. Merge outlines touching along the same
            // baseline, while keeping ink on the lines above and below separate.
            for (int i=result.size()-1;i>=0 && !window.isEmpty();--i) {
                const auto box=window.boundingRect();
                const auto other=result[i].boundingRect();
                if (!box.adjusted(-1,0,1,0).intersects(other)) continue;
                if (std::abs(box.center().y()-other.center().y())<=.55*height &&
                    (result[i].intersects(window) || result[i].translated(1,0).intersects(window) ||
                     result[i].translated(-1,0).intersects(window)))
                    window |= result.takeAt(i);
                else window-=result[i];
            }
            if (!window.isEmpty()) result.append(window);
            if (result.size()>=500) return result;
        }
    }
    return result;
}

static bool coversInlineHint(const QImage &gray, const ImageRegion &hint, const QRegion &shape)
{
    // A previous layout or inline scan can enclose just the fraction
    // in a product, or the right operand of a membership relation.
    const auto &b=hint.bounds;
    const bool mixed=hint.content=="mixed" && hint.detectedLabel=="inline_formula";
    if (!hint.autoDetected || hint.notText || (!mixed && !isScannedFormula(hint)) ||
        !hint.roleOverride.isEmpty() || !hint.language.isEmpty() || !hint.parts.isEmpty() ||
        gray.format()!=QImage::Format_Grayscale8 || !gray.rect().contains(b) ||
        shape.boundingRect().width()<b.width()+.5*b.height()) return false;
    const auto ink=inkBox(gray,b);
    if (ink.isEmpty() || !(QRegion(ink)-shape).isEmpty()) return false;
    for (const auto &part : shape-b)
        if (inkBox(gray,part).width()>=.25*b.height()) return true;
    return false;
}

QVector<int> reservePageFormulas(QVector<ImageRegion> &blocks, const QVector<QRegion> &windows,
                                 const QImage &gray)
{
    QVector<int> reserved;
    for (const auto &shape : windows) {
        if (blocks.size()>=1000) break;
        int parent=-1, hint=-1;
        bool blocked=false;
        for (int i=0;i<blocks.size();++i) {
            const auto &r=blocks[i];
            if (!r.bounds.intersects(shape.boundingRect()) || !r.shape().intersects(shape)) continue;
            if (hint<0 && coversInlineHint(gray,r,shape)) {
                hint=i;
                continue;
            }
            if (r.notText || !(r.content=="mixed" || (r.autoDetected && r.content=="text" && r.layoutRole().isEmpty())) ||
                !(shape-r.shape()).isEmpty() || parent>=0 || r.bounds==shape.boundingRect()) {
                blocked=true;
                break;
            }
            parent=i;
        }
        if (blocked || shape.isEmpty()) continue;
        // The parent contains the entire new shape, which in turn contains
        // all the ink from the hint. Its blank padding can extend past the
        // paragraph by a pixel when the fraction ends the last line.
        if (hint>=0 && (parent<0 || !blocks[parent].autoDetected)) continue;
        ImageRegion child;
        child.id=hint>=0 ? blocks[hint].id : QUuid::createUuid().toString(QUuid::WithoutBraces);
        child.content="math";
        child.autoDetected=true;
        child.detectedLabel="inline_formula_scan";
        child.setShape(shape);
        if (parent>=0) {
            blocks[parent].content="mixed";
            child.language=blocks[parent].language;
        }
        if (hint>=0) blocks[hint]=child;
        else blocks.append(child);
        reserved.append(hint>=0 ? hint : int(blocks.size()-1));
    }
    return reserved;
}
}
