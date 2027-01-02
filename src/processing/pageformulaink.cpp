#include "pageformulaink.h"

#include "formulagrowth.h"
#include "formulatext.h"
#include "pageformulas.h"

#include <QRegularExpression>
#include <algorithm>

namespace yagf::processing::pageink {
using core::OcrWord;

QChar latinCapital(QChar letter)
{
    static const QString similar=QStringLiteral("АВЕКМНОРСТХ");
    static const QString latin=QStringLiteral("ABEKMHOPCTX");
    const auto i=similar.indexOf(letter);
    return i<0 ? letter : latin[i];
}

bool simpleDifferential(const QString &text)
{
    static const QRegularExpression change(R"(^[AΔd][xyz][,;.]?$)");
    return change.match(text).hasMatch();
}

// Test a single connected component. A horizontal rule has no wings,
// a comparison sign has no shaft and a left arrow has its wings reversed.
bool rightArrowInk(const QImage &gray, QRect component)
{
    const int w=component.width(), h=component.height();
    if (w<12 || h<5 || w<1.8*h || w>6*h || gray.format()!=QImage::Format_Grayscale8 ||
        !gray.rect().contains(component)) return false;
    bool upper=false, lower=false, shaft=false;
    for (int y=0;y<h;++y) {
        const auto *row=gray.constScanLine(component.top()+y)+component.left();
        const bool edge=y<.22*h || y+1>.78*h;
        int count=0;
        for (int x=0;x<w;++x) {
            if (row[x]>=165) continue;
            ++count;
            if (!edge) continue;
            if (x<.34*w || x>.88*w) return false;
            if (y<h/2) upper=true;
            else lower=true;
        }
        if (!edge && count>=.72*w) shaft=true;
    }
    return shaft && upper && lower;
}

// Italic i,j can be transcribed as an opening brace, comma and slash.
// Check the independent printed comma and the dotted second operand,
// whether the comparison sign was attached or boxed separately.
bool dottedOperands(const Line &line, QRect left, QRect right, QRegion *detached)
{
    const bool attached=detached!=nullptr;
    const int h=line.height;
    if (h<11) return false;
    QVector<QRect> parts;
    for (const auto &g : line.glyphs)
        if (left.contains(g.center()) || right.contains(g.center())) parts.append(g);
    if (parts.size()!=(attached ? 5 : 4)) return false;
    std::ranges::sort(parts,{},&QRect::left);
    if (attached && (parts[4].width()<.65*h || parts[4].height()<.6*h ||
        parts[4].left()<=std::max(parts[2].right(),parts[3].right()))) return false;
    const auto &first=parts[0], &comma=parts[1];
    if (parts[2].top()<parts[3].top()) std::swap(parts[2],parts[3]);
    const auto &stem=parts[2], &dot=parts[3];
    const bool valid=first.height()>=.7*h && first.width()<=.58*h && first.right()<comma.left() &&
        left.contains(comma.center()) && comma.width()<=.3*h &&
        comma.height()<=.45*h && comma.top()>=first.bottom()-.28*h && comma.bottom()>first.bottom() &&
        stem.left()>comma.right() && stem.height()>=.54*h && dot.bottom()<stem.top() &&
        stem.top()-dot.bottom()<=.24*h && dot.width()<=.32*h && dot.height()<=.32*h &&
        std::abs(dot.top()-first.top())<=.22*h && dot.center().x()>=stem.left() &&
        dot.center().x()<=stem.right()+.12*h;
    if (valid && detached) *detached|=dot;
    return valid;
}

bool joinedComparison(const OcrWord &word)
{
    const auto &s=word.text;
    return word.confidence>=0 && word.confidence<35 && s.size()==4 && s[1]==',' &&
        QStringLiteral("/ijl1").contains(s[2]) && QStringLiteral("<>").contains(s[3]);
}

bool dottedList(const Line &line, const OcrWord &left, const OcrWord &right, const OcrWord &sign)
{
    return left.confidence>=0 && left.confidence<35 && left.text.size()==2 &&
        QStringLiteral("([{").contains(left.text.front()) && left.text.endsWith(',') &&
        right.text.size()==1 && QStringLiteral("/ijl1").contains(right.text.front()) &&
        sign.text.size()==1 && QStringLiteral("<>≤≥=").contains(sign.text.front()) &&
        sign.confidence>=75 && left.bounds.width()<=1.4*line.height && right.bounds.width()<=line.height &&
        dottedOperands(line,left.bounds,right.bounds);
}

// A script can be a separate OCR word, or missing altogether. Require a
// small neighbor shifted past the normal top or baseline, close to the base.
bool displacedNeighbor(const Line &line, QRect base, QRect mark)
{
    const int h=line.height;
    const int gap=mark.left()-base.right()-1;
    if (gap<-.12*h || gap>.38*h || base.height()<.68*h || base.height()>1.4*h ||
        std::abs(base.bottom()+1-line.baseline)>.28*h || mark.height()<.4*h ||
        mark.height()>.82*h || mark.width()<.18*h || mark.width()>.9*h) return false;
    const double offset=(mark.center().y()-line.baseline)/double(h)+.5;
    return (offset>.20 && mark.bottom()+1>=line.baseline+.12*h && mark.top()>=line.baseline-.6*h) ||
           (offset<-.20 && mark.top()<=line.baseline-.97*h && mark.bottom()+1<=line.baseline-.36*h);
}

// OCR sometimes reports a comma after an operand but stops its box
// at the right edge of the base. Recover the low index and the separate
// stop only if all three are present before the next word.
QRect clippedIndex(const Line &line, const OcrWord &word, int next)
{
    const auto &s=word.text;
    const auto b=word.bounds;
    const int h=line.height;
    if (word.confidence<0 || word.confidence>=75 || s.size()!=2 || !s.front().isLetterOrNumber() ||
        !QStringLiteral(".,;").contains(s.back()) || b.width()>1.4*h ||
        std::ranges::count_if(line.glyphs,[&](QRect g){return b.contains(g.center());})!=1) return {};
    for (const auto &g : line.glyphs) {
        if (g.right()>=next || g.height()<.46*h || g.bottom()<=b.bottom()+.22*h ||
            !displacedNeighbor(line,b,g)) continue;
        QRect stop;
        for (const auto &part : line.glyphs) {
            if (part.left()<=g.right() || part.right()>=next || part.left()>g.right()+.42*h ||
                part.height()>.46*h || part.width()>.32*h || part.top()<b.top()+.2*h) continue;
            stop|=part;
        }
        if (!stop.isEmpty() && stop.width()<=.32*h && std::abs(stop.bottom()-b.bottom())<=.28*h)
            return g|stop;
    }
    return {};
}

// A row like AB_iB_j often becomes one word with commas, colons or
// even a plus in place of i. Check each base and every low stroke.
// Allow an initial plain coefficient, never an intervening full-sized
// sign or another baseline.
int indexedRun(const QVector<QRect> &ink, QRect word)
{
    if (word.height()<12 || word.width()<1.8*word.height() || word.width()>6*word.height()) return 0;
    QVector<QRect> glyphs;
    for (auto g : ink)
        if (word.contains(g.center()) && g.height()>=.27*word.height()) glyphs.append(g);
    if (glyphs.size()<4 || glyphs.size()>9) return 0;
    std::ranges::sort(glyphs,{},&QRect::left);
    const auto first=glyphs[0];
    const int h=first.height();
    if (h<10 || h<.55*word.height() || first.left()>word.left()+.22*h) return 0;
    int pairs=0;
    for (int i=0;i<glyphs.size();) {
        const auto base=glyphs[i++];
        if (std::abs(base.top()-first.top())>.16*h || std::abs(base.bottom()-first.bottom())>.16*h ||
            base.width()<.45*h || base.width()>1.4*h || i==glyphs.size()) return 0;
        const auto next=glyphs[i];
        if (next.left()<base.right()-.14*h || next.left()>base.right()+.38*h) return 0;
        if (i==1 && next.top()<=first.top()+.16*h) continue;
        if (next.height()<.38*h || next.height()>.90*h || next.width()<.15*h || next.width()>.70*h ||
            next.top()<base.top()+.46*h || next.bottom()<base.bottom()+.15*h) return 0;
        ++i;
        ++pairs;
    }
    return pairs;
}

// On worn type the text reader often puts a base and its index in a
// single box and calls the index a comma. Check the actual ink inside
// that word. A sentence stop or two letters on one baseline do not qualify.
bool embeddedScript(const Line &line, const OcrWord &token, bool besideOperator)
{
    const int h=line.height;
    const auto &word=token.bounds;
    if (h<9 || word.height()<.78*h || word.width()>4.5*h) return false;
    QVector<QRect> parts;
    for (const auto &g : line.glyphs) {
        if (!word.contains(g.center()) || g.height()<.36*h || g.width()<.13*h) continue;
        if (parts.size()>=6) return false;
        parts.append(g);
    }
    if (parts.size()<2) return false;
    std::ranges::sort(parts,{},&QRect::left);
    if (parts.first().left()>word.left()+.3*h) return false;
    // Both tails in a product like y₁y₂ can reach the lower baseline.
    // Compare the repeated sizes and positions of both pairs instead
    // of requiring the index to extend below either descender.
    const bool comma=parts.size()==5 && token.text.endsWith(',') &&
        parts.last().width()<=.30*h && parts.last().height()<=.5*h &&
        parts.last().top()>=line.baseline-.3*h;
    if ((parts.size()==4 || comma) && token.confidence<80 &&
        std::ranges::any_of(token.text,[](QChar c){return c.isDigit();})) {
        const auto pair=[&](QRect body,QRect index) {
            return body.height()>=.82*h && body.height()<=1.35*h &&
                index.height()>=.46*h && index.height()<=.70*body.height() &&
                index.width()>=.2*h && index.width()<=.72*body.width() &&
                index.left()-body.right()>=-.1*h && index.left()-body.right()<=.3*h &&
                index.top()>=body.top()+.25*h && std::abs(index.bottom()-body.bottom())<=.18*h;
        };
        if (pair(parts[0],parts[1]) && pair(parts[2],parts[3]) &&
            std::abs(parts[0].top()-parts[2].top())<=.12*h &&
            std::abs(parts[1].top()-parts[3].top())<=.12*h) return true;
    }
    int pairs=0;
    for (int i=1;i<parts.size();++i) {
        const auto &base=parts[i-1];
        if (base.width()<.2*h || base.width()>1.4*h || base.height()<.54*h ||
            base.height()>1.4*h || std::abs(base.bottom()+1-line.baseline)>.38*h) continue;
        const auto &index=parts[i];
        const int gap=index.left()-base.right()-1;
        if (gap<-.12*h || gap>.34*h || index.width()<.17*h || index.width()>.87*h ||
            index.height()>std::max(.83*h,.77*base.height())) continue;
        const int dy=index.top()-base.top();
        const int drop=index.bottom()-base.bottom();
        // A small superscript can sit entirely inside the cap height.
        // Require much stronger size and confidence evidence in that case.
        const bool insideCap=token.confidence>=0 && token.confidence<70 && token.text.size()==2 &&
            token.text.front().isUpper() && index.height()<=.53*base.height() &&
            index.width()<=.60*base.width() && dy<=.25*base.height() && drop<=-.30*base.height();
        const bool raised=drop<=-.26*h && index.bottom()+1<=line.baseline-qRound(.26*h) &&
            ((dy<=.05*h && index.top()<=line.baseline-.90*h) || insideCap);
        // A line with many subscripts can have a biased baseline. Use
        // the adjacent capital as the anchor for a clear local drop.
        const bool local=token.confidence>=0 && token.confidence<80 &&
            token.text.size()>=2 && token.text.front().isUpper() &&
            base.height()>=.75*h && index.height()<=.77*base.height() &&
            index.width()<=.70*base.width() && dy>=.45*base.height() && drop>=.23*base.height();
        const bool lowered=local || (dy>=.15*h && drop>=.11*h && index.bottom()+1>=line.baseline+.03*h &&
                           index.top()>=line.baseline-.60*h);
        if (!raised && !lowered) continue;
        // A bold comma can reach half a line high. A narrow, short
        // stem needs a dot just above it, as in i or j. Keep the
        // larger gap above the tail of a semicolon out of this test.
        if (lowered && index.height()<.54*h && index.width()<.31*h &&
            !(drop>=.26*h && index.height()>=.44*h && index.width()>=.22*h)) {
            const auto dot=[&](const QRect &g) {
                const int separation=index.top()-g.bottom()-1;
                return g.height()>=.06*h && g.height()<=.22*h &&
                    g.width()<=.25*h && g.width()>=.06*h && separation>=1 && separation<=.18*h &&
                    g.center().x()>=index.left() && g.center().x()<=index.right()+1 &&
                    word.contains(g.center());
            };
            if (index.height()<.39*h || !std::ranges::any_of(line.glyphs,dot)) continue;
        }
        if (lowered && token.confidence>=85 && token.text.size()==2 && token.text.back().isLetter() &&
            index.height()>=.88*base.height()) continue;
        // A coefficient can precede an indexed factor. Away from a
        // visible operator, require a second pair for a longer product.
        ++pairs;
        if (besideOperator || (i==1 && word.width()<=3*h) || pairs>=2 ||
            (i==2 && token.text.startsWith('(') && token.text.contains(')') && token.confidence<70)) return true;
    }
    return false;
}

// Check the ink before interpreting a lone '(' in an indexed term.
// OCR can see a bracket instead of a curved capital in a list, or
// miss the closing bracket and both indices in a nested expression.
bool completeIndexedTerm(const Line &line, const OcrWord &word, bool inList)
{
    const auto &s=word.text;
    if (word.confidence<0 || word.confidence>=65 || s.size()>4 || !s.startsWith('(') ||
        s.contains(')') || !embeddedScript(line,word)) return false;
    const int h=line.height;
    QVector<QRect> parts;
    for (const auto &g : line.glyphs)
        if (word.bounds.contains(g.center()) && g.height()>=.34*h) parts.append(g);
    std::ranges::sort(parts,{},&QRect::left);
    if (inList && s.endsWith(',') && parts.size()==2)
        return parts[0].width()>=.65*h && displacedNeighbor(line,parts[0],parts[1]);
    if (parts.size()!=5 || s.size()<2 || !s[1].isUpper()) return false;
    const auto &left=parts[0], &right=parts[3], &base=parts[1];
    // Both indices are placed relative to the inner capital. The
    // parenthesis itself extends several pixels below the baseline.
    const Line anchored{line.height,base.bottom()+1,line.width,{}};
    auto outer=base;
    outer.moveRight(right.right());
    return left.height()>=1.1*h && left.width()<=.53*h && right.width()<=.53*h &&
        std::abs(left.top()-right.top())<=.15*h && std::abs(left.bottom()-right.bottom())<=.15*h &&
        std::abs(base.bottom()+1-line.baseline)<=.30*h &&
        displacedNeighbor(anchored,base,parts[2]) && displacedNeighbor(anchored,outer,parts[4]) &&
        std::abs(parts[2].top()-parts[4].top())<=.20*h;
}

// Find a printed '=' even when the text reader lost the operator entirely.
bool equalsSign(const Line &line, QRect area, const QImage &gray)
{
    return !printedEquals(line.glyphs,area,line.height,gray).isEmpty();
}

// A round initial in a product can be joined to the following capital
// or split off as a separate word. Require a nearby assignment first.
bool possibleSigmaFactor(const QVector<OcrWord> &words, int index)
{
    if (index<2 || index>=words.size() || words[index-1].text!="=") return false;
    const auto &w=words[index], &left=words[index-2];
    if (w.text.isEmpty() || !QStringLiteral("oOG@").contains(w.text.front()) ||
        (left.inlineScripts().empty() && (left.text.size()!=1 || !left.text.front().isLetter()))) return false;
    const bool joined=w.text.size()>1;
    if (!joined && index+1>=words.size()) return false;
    static const QRegularExpression capital(R"(^[A-Z][.,;:]?$)");
    if (!capital.match(joined ? w.text.mid(1) : words[index+1].text).hasMatch()) return false;
    for (int j=index-2;j<(joined ? index : index+1);++j) {
        const auto &a=words[j], &b=words[j+1];
        if (a.block!=b.block || a.paragraph!=b.paragraph || a.line!=b.line ||
            a.bounds.right()>=b.bounds.left() ||
            b.bounds.left()-a.bounds.right()>std::max(left.bounds.height(),w.bounds.height())) return false;
    }
    return true;
}

// These marks often appear in OCR in place of Greek letters, script
// capitals and relations. They invite a visual check, never a fixed
// substitution. Exclude ordinary currency, addresses and references.
bool possibleMathSymbol(const QVector<OcrWord> &words, int index, bool checkRound)
{
    if (index<0 || index>=words.size()) return false;
    const auto &word=words[index];
    const auto &s=word.text;
    static const QRegularExpression suspect(R"([§@€£$])");
    if (s.isEmpty() || s.size()>16 || word.reviewed || word.layoutBlock ||
        word.geometryInferred || s!=word.originalText || !word.alternative.text.isEmpty() ||
        !word.latexText.isEmpty() || !core::mathTextSpans(s).isEmpty()) return false;
    if (checkRound && possibleSigmaFactor(words,index)) return true;
    if (checkRound && (s=="6" || s=="0" || s=="O")) {
        // Only a lone glyph in running text, never a number in a list
        // or a digit beside an operator. Check the actual crossbar below.
        if (index==0 || index+1>=words.size()) return false;
        for (int j : {index-1,index+1}) {
            const auto &other=words[j];
            if (other.block!=word.block || other.paragraph!=word.paragraph || other.line!=word.line ||
                other.text.size()<2 || !other.text[0].isLetter() || !other.text[1].isLetter()) return false;
        }
        return true;
    }
    if (!s.contains(suspect)) return false;
    static const QRegularExpression prose(
        R"(\s|://|\p{L}{4}|[\p{L}\d._%+-]@[\p{L}\d]|^@[\p{L}\d_]|[§€£$][+-]?[.,]?\d|\d[€£$]|§§)");
    if (s.contains(prose)) return false;
    if (s.indexOf(suspect)==0 && (s.size()==1 || QStringLiteral(",.;:").contains(s[1]))) {
        static const QRegularExpression section(R"(^(?:[IVXLCDM]+|[A-Z])\b)");
        static const QRegularExpression amount(R"(^[+-]?[.,]?\d[\d.,]*$)");
        for (int j : {index-1,index+1}) {
            if (j<0 || j>=words.size()) continue;
            const auto &other=words[j];
            if (word.block!=other.block || word.paragraph!=other.paragraph || word.line!=other.line) continue;
            const auto &t=other.text;
            if (t.isEmpty()) continue;
            // A preceding expression such as i-1 or x2 can end in a
            // digit. Only a separate number is evidence of a price.
            if (j>index ? t.front().isDigit() : amount.match(t).hasMatch()) return false;
            if (s.front()=='@' && t.contains('.')) return false;
            if (j>index && s.front()==QChar(0x00a7) && section.match(t).hasMatch()) return false;
            if (j<index && t.compare("i.",Qt::CaseInsensitive)==0) return false;
        }
    }
    return true;
}

// A round digit has no straight crossbar between two enclosed spaces.
// Only send a possible theta to the reader when both spaces, both
// sides and an unbroken central bar are visible in the original ink.
static bool barredOval(const QImage &gray, const QRect &box)
{
    const int w=box.width(), h=box.height();
    if (h<14 || w<.38*h || w>.90*h) return false;
    int upper=0, lower=0, bar=0;
    for (int y=0;y<h;++y) {
        const auto *row=gray.constScanLine(box.top()+y)+box.left();
        int runs=0, ink=0;
        for (int x=0;x<w;++x) {
            if (row[x]>=165) continue;
            ++ink;
            if (!x || row[x-1]>=165) ++runs;
        }
        if (runs==2 && ink>=.20*w && ink<=.82*w) {
            if (y<.42*h) ++upper;
            if (y>.58*h) ++lower;
        }
        if (runs==1 && ink>=.80*w && y>=.39*h && y<=.61*h) ++bar;
    }
    return upper>=.15*h && lower>=.15*h && bar>=.04*h && bar<=.18*h;
}

// A trig function and its short product may occupy one or two word
// boxes. An address or a price alone must never trigger this check.
QString damagedTrigFunction(const QString &text)
{
    static const QRegularExpression product(
        R"(^((?:arc)?(?:sin|cos|tan|cot))\p{L}?[§@€£$][\p{L}\d]{0,2}\p{L}[.,;:]?$)");
    return product.match(text).captured(1);
}

bool greekTrigProduct(const QString &name, const QString &product)
{
    static const QRegularExpression trig(R"(^(?:arc)?(?:sin|cos|tan|cot)$)");
    static const QRegularExpression argument(R"(^(?=[A-Za-zα-ω]*[α-ω])[A-Za-zα-ω]{2,4}[,.;:]?$)");
    return trig.match(name).hasMatch() && argument.match(product).hasMatch();
}

bool thetaProductInk(const QImage &gray, const Line &line, const QRect &box)
{
    if (gray.format()!=QImage::Format_Grayscale8 || box.height()<14) return false;
    for (const auto &g : line.glyphs) {
        if (box.contains(g.center()) && g.height()>=.60*box.height() &&
            g.left()-box.left()>=.40*g.height() && box.right()-g.right()>=.35*g.height() &&
            gray.rect().contains(g) && barredOval(gray,g)) return true;
    }
    return false;
}

static QVector<QRect> overlappingParts(const QImage &gray, QRect box, QRect search)
{
    QVector<QRect> parts;
    for (const auto &b : inkComponents(gray,search)) {
        const auto covered=b&box;
        if (covered.isEmpty() || b.width()*b.height()<5) continue;
        if (covered.width()<.18*b.width() || covered.height()<.35*b.height()) continue;
        parts.append(b);
    }
    return parts;
}

// A lowercase sigma projects to the right above the oval. A real o/O
// or the open side of a G must not be changed on context alone.
static bool sigmaArm(const QImage &gray, QRect box)
{
    const int h=box.height(), w=box.width();
    if (w<h || w>1.65*h) return false;
    const auto top=inkBox(gray,box.adjusted(0,0,0,-3*h/4));
    const auto body=inkBox(gray,box.adjusted(0,h/3,0,-h/4));
    return !top.isEmpty() && !body.isEmpty() && top.width()>=.60*w &&
        top.right()-body.right()>=.10*w;
}

bool possiblePrimedSymbol(const OcrWord &word)
{
    static const QRegularExpression primed(R"(^[§@£€$][’′'][,.;:]?$)");
    if (!primed.match(word.text).hasMatch()) return false;
    const auto scripts=word.inlineScripts();
    return scripts.empty() || (scripts.size()==1 && scripts[0].start==1 && scripts[0].length==1 &&
        scripts[0].position==core::ScriptPosition::Superscript);
}

// Never infer a character position in a joined or damaged word. For an
// isolated mark the native box may cover only the middle of the stroke.
// Follow that component out to the paper, keeping punctuation separate.
QRect suspectGlyph(const QImage &gray, const OcrWord &word, bool sigmaFactor)
{
    const auto &s=word.text;
    static const QRegularExpression single(R"(^[([]?[§@£€$][)\]]?[,.;:]?$)");
    static const QRegularExpression call(R"(^(?:\p{L}\([§@£€$]\)|[§@£€$]\(\p{L}\))[,.;]?$)");
    static const QRegularExpression sign(R"([§@£€$])");
    const auto box=word.bounds;
    const bool round=!sigmaFactor && (s=="6" || s=="0" || s=="O");
    const bool prime=possiblePrimedSymbol(word);
    if ((!round && !sigmaFactor && !prime && !single.match(s).hasMatch() && !call.match(s).hasMatch()) ||
        s.isEmpty() || (!prime && !word.inlineScripts().empty()) ||
        gray.format()!=QImage::Format_Grayscale8 ||
        !gray.rect().contains(box) || box.height()<9 || box.height()>240 || box.width()>6*box.height())
        return {};
    const int pad=std::clamp(box.height()*2/3,6,64);
    auto search=box.adjusted(-pad,-pad,pad,pad)&gray.rect();
    auto parts=overlappingParts(gray,box,search);
    // At low resolution OCR can box just one side of a letter.
    // Widen only a clipped crop. Enlarging every search can change
    // the local ink threshold enough to lose fine strokes.
    if (!round && s.size()==1 && parts.size()==1 && box.width()<box.height() &&
        (parts[0].left()==search.left() || parts[0].right()==search.right())) {
        const auto clipped=parts[0];
        search=search.adjusted(-pad,0,pad,0)&gray.rect();
        parts=overlappingParts(gray,box,search);
        if (parts.size()!=1 || !parts[0].contains(clipped.center())) return {};
    }
    if (parts.size()!=s.size()) return {};
    std::ranges::sort(parts,{},&QRect::left);
    const int pos=round || sigmaFactor ? 0 : s.indexOf(sign);
    const auto b=parts[pos];
    if (!search.adjusted(1,1,-1,-1).contains(b) || b.height()<9 || b.width()<5 ||
        b.height()<.40*box.height() || b.width()>2.2*b.height() ||
        (pos && parts[pos-1].right()>=b.left()) ||
        (pos+1<parts.size() && parts[pos+1].left()<=b.right())) return {};
    if (round && !barredOval(gray,b)) return {};
    if (sigmaFactor && !sigmaArm(gray,b)) return {};
    if (prime) {
        // A separate prime leans up to the right. Keep the mark and
        // any sentence punctuation out of the base-letter crop.
        const auto mark=parts[1];
        const int trim=mark.height()*2/3;
        if (!word.scripts.isEmpty() && !word.scripts[0].imageBox(box).contains(mark.center())) return {};
        if (mark.height()<.20*b.height() || mark.height()>.80*b.height() ||
            mark.width()>.85*mark.height() || mark.left()-b.right()>.45*b.height() ||
            mark.bottom()>b.top()+.35*b.height() || mark.top()<b.top()-.9*b.height() ||
            !search.adjusted(1,1,-1,-1).contains(mark)) return {};
        const auto tip=inkBox(gray,mark.adjusted(0,0,0,-trim));
        const auto foot=inkBox(gray,mark.adjusted(0,trim,0,0));
        if (tip.isEmpty() || foot.isEmpty() || tip.center().x()<=foot.center().x()) return {};
    }
    return b;
}

// A space after a comma often splits an enumerated set into several
// OCR words. Only join a complete, short list on one line.
bool isSetEnumeration(const QString &text)
{
    static const QRegularExpression list(
        R"(^\{[+\-−–—]?(?:\d+(?:\.\d+)?|\p{L})(?:,[+\-−–—]?(?:\d+(?:\.\d+)?|\p{L})){1,7}\}[.,;:]?$)");
    return list.match(text).hasMatch();
}

int setEnumerationEnd(const QVector<OcrWord> &words, int first)
{
    if (first<0 || first>=words.size() || !words[first].text.startsWith('{')) return -1;
    const auto &start=words[first];
    QString list;
    for (int j=first;j<words.size() && j<first+16;++j) {
        const auto &w=words[j];
        if (w.block!=start.block || w.paragraph!=start.paragraph || w.line!=start.line ||
            w.reviewed || w.geometryInferred || w.layoutBlock || w.text!=w.originalText ||
            !w.latexText.isEmpty() || !w.alternative.text.isEmpty() || !w.scripts.isEmpty() ||
            w.bounds.isEmpty() || w.text.isEmpty() || list.size()+w.text.size()>48) break;
        if (j>first) {
            const auto &prev=words[j-1].bounds;
            if (w.bounds.left()<=prev.left() ||
                w.bounds.left()-prev.right()>std::max(start.bounds.height(),w.bounds.height())) break;
        }
        list+=w.text;
        if (list.contains('}')) return isSetEnumeration(list) ? j : -1;
    }
    return -1;
}

// The open side of ∈ has three horizontal bands. A euro has two
// crossbars. When searching all the ink on a line, also require a curved
// left edge and open spaces between the bars to exclude E, B and e.
bool membershipInk(const QImage &gray, QRect box, bool requireArc)
{
    box=inkBox(gray,box);
    const int w=box.width(), h=box.height();
    if (w<7 || h<9 || w<.55*h || w>1.3*h) return false;
    for (int threshold : {145,195}) {
        QVector<int> bands;
        int last=-2, spine=0, open=0;
        int upper=0, lower=0;
        for (int y=0;y<h;++y) {
            const auto *row=gray.constScanLine(box.top()+y)+box.left();
            const int left=std::find_if(row,row+w,[&](uchar c){return c<threshold;})-row;
            if (left<=w/3) ++spine;
            const int start=w/2;
            const int count=std::count_if(row+start,row+w,[&](uchar c){return c<threshold;});
            if (!count) ++open;
            if (count<.55*(w-start)) continue;
            if (y>last+1) bands.append(y);
            if (y<.16*h) upper=std::max(upper,left);
            if (y>=.80*h) lower=std::max(lower,left);
            last=y;
        }
        if (requireArc && (open<.30*h || std::min(upper,lower)<.14*w || upper+lower<.45*w)) continue;
        if (spine>=.65*h && bands.size()==3 && bands[0]<.2*h &&
            bands[1]>=.32*h && bands[1]<=.6*h && bands[2]>=.73*h) return true;
    }
    return false;
}

// A slashed equals sign can be transcribed as #, ¥ or a narrow 4.
// Check for two full crossbars and a single stroke running from the
// upper right to the lower left. A printed number sign has two stems.
bool slashedEquals(const QImage &gray, const OcrWord &word)
{
    const auto &area=word.bounds;
    const int h=area.height();
    if (word.text.size()!=1 || !QStringLiteral("#¥4").contains(word.text.front()) ||
        h<10 || h>180 || area.width()>1.5*h || word.confidence>=90 ||
        gray.format()!=QImage::Format_Grayscale8 || !gray.rect().contains(area)) return false;
    for (const auto &box : inkComponents(gray,area.adjusted(-h/2,0,h/2,0).intersected(gray.rect()))) {
        const int w=box.width();
        if (!area.contains(box.center()) || w<.65*h || w>1.3*h || box.height()<.85*h) continue;
        int bars=0;
        bool inside=false, diagonal=true;
        for (int y=box.top();y<=box.bottom();++y) {
            const auto row=gray.constScanLine(y);
            int width=0;
            for (int x=box.left();x<=box.right();++x) {
                if (row[x]>=165) continue;
                ++width;
                if ((y-box.top()<.18*h && x-box.left()<.55*w) ||
                    (box.bottom()-y<.18*h && box.right()-x<.55*w)) diagonal=false;
            }
            const bool bar=width>=.72*w;
            bars+=bar && !inside;
            inside=bar;
        }
        if (diagonal && bars==2) return true;
    }
    return false;
}

// A plus can disappear completely from the text OCR. Require one isolated
// cross with four arms through the middle and clear corners. A bar, a dot
// or the off-centre crossbar of a letter must not join two text words.
QRect printedPlus(const QImage &gray, const Line &line, QRect gap)
{
    const int h=line.height;
    if (gap.width()<.6*h || gap.width()>2.6*h) return {};
    QRect mark;
    for (const auto &b : line.glyphs) {
        if (!gap.contains(b.center()) || b.height()<.2*h) continue;
        if (!mark.isEmpty() || b.left()<=gap.left() || b.right()>=gap.right() ||
            b.height()<.5*h || b.height()>1.4*h || std::abs(b.width()-b.height())>.27*h ||
            std::abs(b.center().y()-(line.baseline-h/2))>.22*h) return {};
        mark=b;
    }
    if (mark.width()<5 || mark.height()<5) return {};
    const auto center=mark.center();
    int rows=0, columns=0;
    for (int y=mark.top(); y<=mark.bottom(); ++y) {
        int width=0;
        for (int x=mark.left(); x<=mark.right(); ++x) {
            if (gray.constScanLine(y)[x]>=175) continue;
            if (std::abs(y-center.y())>.22*mark.height() && std::abs(x-center.x())>.22*mark.width()) return {};
            ++width;
        }
        rows+=width>=.85*mark.width();
    }
    for (int x=mark.left(); x<=mark.right(); ++x) {
        int height=0;
        for (int y=mark.top(); y<=mark.bottom(); ++y) height+=gray.constScanLine(y)[x]<175;
        columns+=height>=.85*mark.height();
    }
    return rows && columns ? mark : QRect{};
}

// One OCR word can span a sum, with the right operand reported again
// in its own box. Locate the plus inside the overlap before treating the
// wide, unreliable first word as a barrier to the rest of the equation.
QRect overlappingSum(const QImage &gray, const Line &line, const OcrWord &left, const OcrWord &right)
{
    const int h=line.height;
    const auto a=left.bounds, b=right.bounds;
    if (left.reviewed || left.text!=left.originalText || left.layoutBlock || left.geometryInferred ||
        left.confidence<0 || left.confidence>=55 || left.text.isEmpty() || left.text.size()>7 ||
        a.width()<2*h || a.width()>6*h || b.left()<a.left()+1.5*h || b.left()>a.right()-.45*h ||
        right.text.size()!=1 || !right.text.front().isLetterOrNumber() ||
        b.width()>1.3*h || std::abs(a.center().y()-b.center().y())>.45*h) return {};
    QRect operand;
    for (const auto &g : line.glyphs)
        if (a.contains(g.center()) && g.left()<=a.left()+.18*h && g.height()>=.55*h &&
            g.width()>=.25*h && g.width()<=1.5*h) operand|=g;
    if (operand.isEmpty()) return {};
    const QRect gap(operand.right()+1,line.baseline-h,b.left()-operand.right()-1,h);
    return printedPlus(gray,line,gap);
}

// A row of three dots is often entirely absent from the native reading.
// Only bridge the gap between plausible operands with aligned, spaced ink.
bool printedEllipsis(const Line &line, QRect gap)
{
    QVector<QPoint> points;
    for (const auto &b : line.glyphs) {
        if (!gap.contains(b.center())) continue;
        if (b.height()>.24*line.height || b.width()>.24*line.height || points.size()==3) return false;
        points.append(b.center());
    }
    if (points.size()!=3) return false;
    std::ranges::sort(points,{},&QPoint::x);
    const int dx=points[1].x()-points[0].x();
    return dx>=.18*line.height && dx<=.90*line.height &&
        std::abs(points[2].x()-points[1].x()-dx)<=.14*line.height &&
        std::abs(points[0].y()-points[1].y())<=.12*line.height &&
        std::abs(points[2].y()-points[1].y())<=.12*line.height;
}

// Two narrow strokes extending above and below the body of the type
// often disappear into a word such as "lx" or "yll". Look for at
// least two matching double bars on the line before using this cue.
QVector<QRect> normBars(const Line &line)
{
    const int h=line.height;
    QVector<QRect> bars, pairs;
    if (h<14) return {};
    for (const auto &g : line.glyphs)
        if (g.height()>=.76*h && g.height()<=1.35*h && g.width()<=.13*g.height() &&
            std::abs(g.bottom()+1-line.baseline)<=.35*h) bars.append(g);
    std::ranges::sort(bars,{},&QRect::left);
    for (int i=1;i<bars.size();++i) {
        const auto &a=bars[i-1], &b=bars[i];
        const int distance=b.center().x()-a.center().x();
        if (distance<.10*h || distance>.27*h || b.left()<=a.right() ||
            std::abs(a.top()-b.top())>.10*h || std::abs(a.bottom()-b.bottom())>.10*h) continue;
        pairs.append(a|b);
        ++i;
    }
    return pairs.size()<2 ? QVector<QRect>{} : pairs;
}

// At low resolution an entire indexed variable can look like a single
// digit or a pair of non-letters. Never infer the base from this token.
// The reader must still identify the pair and agree on the script side.
QChar obscuredPair(const QImage &gray, const OcrWord &word)
{
    const auto &s=word.text;
    if (word.confidence<0 || word.confidence>=45 || s.isEmpty() || s.size()>2 ||
        !gray.rect().contains(word.bounds) || word.bounds.height()<12 || word.bounds.height()>180 ||
        word.bounds.width()>1.4*word.bounds.height()) return {};
    const bool digit=s.size()==1 && s.front().isDigit() && word.confidence<20;
    const bool marks=(s=="(*" || s=="*," || (s.front().isSymbol() && s.endsWith(',')));
    if (!digit && !marks) return {};
    auto parts=inkComponents(gray,word.bounds);
    if (parts.size()<2 || parts.size()>3) return {};
    std::ranges::sort(parts,{},&QRect::left);
    auto base=parts.first();
    const auto mark=parts.last();
    if (parts.size()==3) {
        const auto tip=parts[1];
        if (tip.left()-base.right()>.11*base.height() || tip.right()>=mark.left() ||
            tip.height()>.22*base.height() || tip.width()>.28*base.height()) return {};
        base|=tip;
    }
    const int h=base.height();
    if (h<11 || base.width()<.42*h || base.width()>1.35*h || mark.left()<=base.right() ||
        mark.left()-base.right()>.31*h || mark.width()<.18*h || mark.width()>.64*h ||
        mark.width()>.75*base.width() || mark.height()>.83*h) return {};
    if (mark.top()>=base.top()+.58*h && mark.bottom()>=base.bottom()+.25*h &&
        mark.height()>=.46*h) return '_';
    if (!digit && mark.top()<=base.top()+.18*h && mark.bottom()<=base.top()+.53*h &&
        mark.height()>=.3*h) return '^';
    return {};
}

// A round capital and a small, raised mark can look like a reference
// in parentheses to the text reader. Require exactly two ink islands,
// leaving no strokes unaccounted for on either side of the capital.
bool raisedPair(const QImage &gray, const OcrWord &word)
{
    const auto &s=word.text;
    const auto &b=word.bounds;
    const int h=b.height();
    if (s.size()!=3 || s.front()!='(' || s.back()!=')' || !s[1].isUpper() ||
        word.confidence<0 || word.confidence>=35 || h<16 || h>180 ||
        b.width()>1.5*h || !gray.rect().contains(b)) return false;
    auto parts=inkComponents(gray,b);
    if (parts.size()!=2) return false;
    if (parts[0].left()>parts[1].left()) std::swap(parts[0],parts[1]);
    const auto &base=parts.front(), &mark=parts.back();
    return base.height()>=.91*h && base.width()>=.5*h && mark.left()>base.right() &&
        mark.left()-base.right()<=.26*h && mark.top()<=base.top()+.21*h &&
        mark.height()>=.28*h && mark.height()<=.48*h && mark.width()>=.22*h &&
        mark.width()<=.55*h && mark.bottom()<=base.top()+.57*h;
}

// A short call such as t(Δ) can lose the letter before the opening
// parenthesis even when the native box still covers it. Require four
// separate islands and two tall, matching delimiters.
bool leadingFunction(const QImage &gray, const OcrWord &word)
{
    const auto &s=word.text;
    if (s.size()!=3 || s.front()!='(' || s.back()!=')' || !s[1].isUpper() ||
        word.confidence<0 || word.confidence>=70 || word.bounds.height()<13 ||
        word.bounds.width()<1.45*word.bounds.height() || word.bounds.width()>3.5*word.bounds.height() ||
        !gray.rect().contains(word.bounds)) return false;
    auto parts=inkComponents(gray,word.bounds);
    if (parts.size()!=4) return false;
    std::ranges::sort(parts,{},&QRect::left);
    const auto &f=parts[0], &left=parts[1], &arg=parts[2], &right=parts[3];
    const int h=left.height();
    return h>=.82*word.bounds.height() && std::abs(left.height()-right.height())<=.12*h &&
        std::abs(left.top()-right.top())<=.10*h && std::max(left.width(),right.width())<=.41*h &&
        arg.height()>=.57*h && arg.width()>=.37*h && f.height()>=.55*h && f.width()>=.23*h &&
        left.left()-f.right()>=.10*h && left.left()-f.right()<=.55*h &&
        f.bottom()<=left.bottom() && std::abs(f.bottom()-arg.bottom())<=.19*h;
}

} // namespace yagf::processing::pageink
