#include "pageformulas.h"

#include "compactassignment.h"
#include "formulagrowth.h"
#include "inlineexpression.h"
#include "formulatext.h"
#include "inlinesymbols.h"

#include <QRegularExpression>
#include <QUuid>
#include <algorithm>
#include <map>
#include <tuple>

namespace yagf::processing {
using core::ImageRegion;
using core::OcrWord;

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

namespace {
int median(QVector<int> values, int fallback)
{
    if (values.isEmpty()) return fallback;
    auto mid=values.begin()+values.size()/2;
    std::nth_element(values.begin(),mid,values.end());
    return *mid;
}

struct Line {
    int height, baseline, width;
    QVector<QRect> glyphs;
};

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
    bool linked=false;
    bool seed=false, dots=false, call=false;
    int depth=0;
};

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

// Find a printed '=' even when the text reader lost the operator entirely.
bool equalsSign(const Line &line, QRect area)
{
    QRect previous;
    for (const auto &b : line.glyphs) {
        if (!area.contains(b.center()) || b.width()<.55*line.height || b.width()<3*b.height() ||
            b.width()>1.6*line.height) continue;
        if (!previous.isEmpty() && std::abs(b.left()-previous.left())<=.18*line.height &&
            std::abs(b.right()-previous.right())<=.18*line.height &&
            std::abs(b.top()-previous.top())<=.5*line.height && !b.intersects(previous)) return true;
        previous=b;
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
            b.height()<.5*h || b.height()>1.25*h || std::abs(b.width()-b.height())>.2*h ||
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
    return dx>=.18*line.height && dx<=.75*line.height &&
        std::abs(points[2].x()-points[1].x()-dx)<=.14*line.height &&
        std::abs(points[0].y()-points[1].y())<=.12*line.height &&
        std::abs(points[2].y()-points[1].y())<=.12*line.height;
}

Token classify(const QImage &gray, const OcrWord &word, const Line &line, bool repeatedCall)
{
    const auto &b=word.bounds;
    const auto &s=word.text;
    if (s.isEmpty() || s.size()>80 || word.reviewed || word.geometryInferred || word.layoutBlock ||
        s!=word.originalText || !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
        b.height()>2.5*line.height || b.width()>40*line.height || ordinaryNumberedLabel(s)) return {};
    static const QRegularExpression names(R"(^(?:Link|Ker|ker|Hom|Im|sin|cos|tan|log|exp|lim|det|dim|rank|int)(?=[(A-Z]|$))");
    static const QRegularExpression prose(
        R"(\p{Ll}{3,}|\p{L}{4,}|^[([]?\p{Lu}\p{Ll}{2,}|^\((?:cf|pp?|fig|eq)\.|^(?:\p{L}\.){2,})"
        R"(|^(?:an|as|of|by|to|in|or|is|at|we|be|on|if|it|no)[,;:.]?$)");
    static const QRegularExpression pair(R"(^\p{Ll}{2}[,;:.]?$)");
    static const QRegularExpression number(R"(^\(?\d+(?:[.-]\d+)*\)?[.,;:]?$)");
    static const QRegularExpression ellipsis(R"(…|⋯|[.·]{2,}|[-.][.·:-][.-])");
    static const QRegularExpression indexed(R"(\p{L}[\d₀-₉²³]|[\p{L}\d][_^]|[₀-₉])");
    static const QString signs=QStringLiteral("=+−±×÷*/≅≈≡≠<>≤≥∈∉⊂⊆∪∩→↦∞∫∑√∂∇");
    const bool named=names.match(s).hasMatch();
    // A crushed product of indexed variables can look like a long word.
    // Accept it as an operand only with both an index and internal punctuation.
    const bool hasIndex=indexed.match(s).hasMatch();
    const bool uncertainProduct=word.confidence>=0 && word.confidence<35 && hasIndex &&
        s.size()<16 && (s.indexOf(';')>0 || s.indexOf(',')>0) && s.back().isLetter();
    if (!named && !uncertainProduct && !repeatedCall && prose.match(s).hasMatch()) return {};
    const bool dots=ellipsis.match(s).hasMatch();
    const int h=line.height;
    const bool shortWord=s.size()<=5 && b.width()<=3*h;
    bool displaced=!word.inlineScripts().empty();
    if (!displaced && shortWord && (s.size()==1 || s.front().isLetter())) {
        const auto measured=measureInlineSymbol(gray,word,h,line.baseline,line.baseline-.5*h);
        displaced=!measured.run.isEmpty() || !measured.accent.isEmpty();
    }
    if (!named && !displaced && pair.match(s).hasMatch()) return {};
    Token t;
    t.depth=s.count('(')+s.count('[')+s.count('{')-s.count(')')-s.count(']')-s.count('}');
    t.operand=true;
    if (number.match(s).hasMatch()) return t;
    const bool hasOp=std::ranges::any_of(s,[](QChar c){return signs.contains(c);}) ||
                     (shortWord && equalsSign(line,b));
    const bool call=s.indexOf('(')>0 && !s.startsWith("Fig");
    const bool variable=shortWord && (s.size()==1 || s.front().isUpper() || s.contains(')') ||
                        s.contains(u'™') || s.endsWith(':') || s.startsWith(u'—') ||
                        s.contains('(') || s.contains(']') || s.contains('[') || s.contains('\'') ||
                        s.contains("’") || s.contains("′") || s.contains(','));
    if (!named && !hasOp && !dots && !displaced && !call && !hasIndex && !variable) return {};
    t.call=call || named;
    t.dots=dots;
    t.seed=call || (hasIndex && !uncertainProduct) || displaced || dots || hasOp;
    t.op=hasOp || s=="—" || s=="-" || s=="|" || s==":" || s=="¥" || s=="€" || s=="U" || s=="&";
    t.startsOp=signs.contains(s.front()) || s.front()==u'—' || s.front()=='-';
    t.endsOp=signs.contains(s.back()) || s.back()==u'—' || s.back()=='-' || s.back()==':' || s.back()==u'®';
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
        if (b.height()>1.6*h) b &= QRect(b.left(),line.baseline-h,b.width(),h);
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

QVector<QRegion> lineWindows(const QImage &gray, QVector<OcrWord> words, int height)
{
    std::ranges::stable_sort(words,{},[](const auto &w){return w.bounds.left();});
    const auto line=measureLine(gray,words,height);
    if (line.glyphs.isEmpty()) return {};
    // This temporary word is only used for deciding the crop. Only the
    // formula reader can supply the actual character in the document.
    for (int i=words.size()-1; i>0; --i) {
        const auto &left=words[i-1], &right=words[i];
        if (left.text.endsWith('+') || right.text.startsWith('+')) continue;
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
    QVector<Token> tokens;
    for (int i=0;i<words.size();++i) {
        auto &w=words[i];
        // A damaged argument can look like prose (e.g. "g(Lifte)").
        // The same function on both sides of '=' provides context.
        static const QRegularExpression call(R"(^\p{L}\([\p{L}\d]{2,6}\)$)");
        const bool repeatedCall=w.confidence>=0 && w.confidence<35 && i+2<words.size() &&
            words[i+1].text=="=" && call.match(w.text).hasMatch() && words[i+2].text.startsWith(w.text.left(2));
        auto token=classify(gray,w,line,repeatedCall);
        if (token.operand && w.text.size()==1 && w.text.front().isLetter()) {
            const int next=i+1<words.size() ? words[i+1].bounds.left() : gray.width();
            for (const auto &mark : line.glyphs) {
                if (mark.right()>=next || !displacedNeighbor(line,w.bounds,mark)) continue;
                w.bounds |= mark;
                token.seed=true;
                break;
            }
        }
        tokens.append(token);
    }
    // An isolated lower-case pair is often prose. An operand in a complete
    // sum or delimited expression has stronger evidence from its neighbors.
    for (const auto [first,last] : inlineExpressions(words)) {
        for (int i=first; i<=last; ++i) {
            auto &t=tokens[i];
            const auto &s=words[i].text;
            t.operand=true;
            t.seed |= i==first;
            t.linked=i<last;
            t.depth=s.count('(')+s.count('[')+s.count('{')-s.count(')')-s.count(']')-s.count('}');
        }
    }
    QVector<QRegion> result;
    for (int first=0;first<words.size();++first) {
        if (!tokens[first].operand) continue;
        bool seed=tokens[first].seed;
        int depth=tokens[first].depth;
        int last=first;
        while (last+1<words.size() && (last-first<16 || tokens[last].linked)) {
            const auto &a=tokens[last], &b=tokens[last+1];
            if (!b.operand) break;
            const auto &left=words[last], &right=words[last+1];
            const int gap=right.bounds.left()-left.bounds.right()-1;
            const int h=line.height;
            // Text OCR sometimes extends a box past the comma into the
            // next indexed operand. Keep the two inside their open group.
            const bool overlap=depth>0 && left.text.endsWith(',') && right.bounds.right()>left.bounds.right()
                && gap>=-1.5*h;
            if (gap>2.6*h || (gap<-.6*h && !overlap) ||
                std::abs(left.bounds.center().y()-right.bounds.center().y())>.68*h) break;
            // A spaced parenthesized condition following a complete pair
            // has its own reading, e.g. (X-A,Y-B) (i=1,2).
            if (depth==0 && gap>.5*h && left.text.endsWith(')') && right.text.startsWith('(')
                && (right.text.contains('=') || (last+2<words.size() && words[last+2].text=="="))) break;
            const QRect between(left.bounds.right()+1,line.baseline-h,gap,h);
            const bool bridge=gap>=line.width && (equalsSign(line,between) ||
                ((a.seed || b.seed || left.text.endsWith(',')) && printedEllipsis(line,between)));
            const bool script=left.text.size()==1 && left.text.front().isLetter() &&
                right.text.size()==1 && right.text.front().isLetterOrNumber() &&
                displacedNeighbor(line,left.bounds,right.bounds);
            if (gap>1.25*h && !bridge && (!a.endsOp || inkBox(gray,between).isEmpty())) break;
            const bool group=right.text.startsWith('(') && (a.call || a.seed ||
                (left.text.size()==1 && left.text.front().isLetter() && left.text!="a" && left.text!="I"));
            const bool list=(left.text.endsWith(',') && (a.dots || b.dots || (a.seed && b.seed))) ||
                (a.dots && b.seed) ||
                (b.dots && a.seed && !left.text.endsWith('.'));
            const bool product=(gap<=.36*line.width && a.seed && b.seed) ||
                (last>first && gap<=.6*h && b.call && left.text.size()==2 &&
                    left.text[0].isUpper() && left.text[1].isUpper()) ||
                (left.text.endsWith(')') && right.text.startsWith('['));
            const bool operatorLink=a.endsOp || b.startsOp || (a.op && left.text.size()==1) ||
                                    (b.op && right.text.size()==1);
            const bool times=(right.text=="x" && (a.call || left.text.endsWith(')')) &&
                last+2<words.size() && (tokens[last+2].call || words[last+2].text.startsWith('('))) ||
                (left.text=="x" && last>first && (b.call || right.text.startsWith('(')));
            if (depth<=0 && !a.linked && !group && !bridge && !list && !operatorLink && !product && !times && !script) break;
            if (depth<=0 && left.text.endsWith('.') && !a.dots) break;
            seed |= b.seed || bridge || group || operatorLink || script;
            depth+=b.depth;
            ++last;
        }
        if (!seed || depth>0 || (tokens[last].op && words[last].text.size()==1) ||
            (tokens[first].op && words[first].text.size()==1) || words[first].text.startsWith('=') ||
            words[last].text.endsWith('=')) continue;
        // Leave incomplete equations to the normal row analysis. In
        // particular a list after an unmatched '=' is only the right side.
        if (first>0 && tokens[first-1].endsOp &&
            words[first].bounds.left()-words[first-1].bounds.right()<=line.height) continue;
        QString text;
        for (int i=first;i<=last;++i) text+=words[i].text;
        // A stray closing bracket in the middle can mean that the window
        // started after an opening delimiter or swallowed a neighboring term.
        if (depth<0 && text.contains(']') && !text.contains('[') && !text.endsWith(']')) continue;
        if (!std::ranges::any_of(text,[](QChar c){return c.isLetter();}) &&
            !text.contains('=') && !text.contains('+') && !text.contains(QChar(0x2211)) &&
            !(text.contains("...") && text.count(',')>=2)) continue;
        if (first==last && ((text.size()<2 && !text.front().isLetter()) ||
            (text.size()==2 && QStringLiteral(",;:.").contains(text.back())) ||
            (tokens[first].dots && !text.contains(',') &&
            !text.contains('=') && !text.contains('(')))) continue;
        if (text.startsWith("...") || text.startsWith("…")) continue;
        auto crop=outline(gray,words,first,last,line);
        for (int i=0;i<words.size();++i)
            if (i<first || i>last) crop-=words[i].bounds;
        if (!crop.isEmpty()) result.append(crop);
        first=last;
    }
    return result;
}
}

QVector<QRegion> pageFormulaWindows(const QImage &image, const QVector<OcrWord> &words, std::stop_token stop)
{
    if (stop.stop_requested() || image.isNull() || words.isEmpty()) return {};
    const auto gray=image.convertToFormat(QImage::Format_Grayscale8);
    std::map<std::tuple<int,int,int>,QVector<OcrWord>> lines;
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
    QVector<QRegion> result;
    for (auto &[key,line] : lines) {
        if (stop.stop_requested()) return {};
        if (line.size()>512) continue;
        const auto windows=lineWindows(gray,std::move(line),height);
        for (auto window : windows) {
            if (stop.stop_requested()) return {};
            for (const auto &word : words) {
                if (!window.intersects(word.bounds)) continue;
                if (word.reviewed || word.text!=word.originalText || word.layoutBlock ||
                    key!=std::tuple(word.block,word.paragraph,word.line)) window-=word.bounds;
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

bool plausiblePageFormula(const QVector<OcrWord> &words, const QVector<int> &span, const OcrWord &reading)
{
    const auto &latex=reading.text;
    if (span.isEmpty() || latex.trimmed().isEmpty() || (reading.confidence>=0 && reading.confidence<50) || latex.contains('\n') ||
        latex.contains("\\begin") || latex.contains("\\text{")) return false;
    QString native;
    for (int i : span) native+=words[i].text;
    if (!preservesInlineStructure(native,latex)) return false;
    static const QRegularExpression relation(R"([=≅≈≡≠≤≥→]|\\(?:doteq|equiv|cong|sim|simeq|approx|to|mapsto|leq|geq|neq|rightarrow)\b)");
    if (native.contains('=') && (!latex.contains(relation) || latex.trimmed().startsWith('=') ||
        latex.trimmed().endsWith('='))) return false;
    if (latex.size()>32+10*native.size() || (span.size()==1 && native.count('(')==native.count(')') &&
        latex.count('(')!=latex.count(')'))) return false;
    if (native.contains("...") || native.contains(u'…') || native.contains(u'⋯')) {
        if (!latex.contains("dots") && !latex.contains("...") && !latex.contains("\\cdot\\cdot")) return false;
        if (native.count(',')>=2 && latex.count(',')<2) return false;
    }
    if (span.size()>1) {
        // A repeated pair of capitals on both sides of a relation is
        // stronger evidence than a model replacing a letter with a sign.
        static const QRegularExpression capitals(R"(^([A-Z]{2}).*\1)");
        const auto repeated=capitals.match(native);
        if (repeated.hasMatch())
            for (const auto letter : repeated.captured(1))
                if (!latex.contains(letter)) return false;
        return true;
    }
    // Short, clear operands and function calls have little context. Reject
    // changes to a known base, prime or index so native script matching and
    // the book dictionary still have the original reading to work with.
    static const QRegularExpression shortName(R"(^\p{L}[\p{L}\d,;’′'*]{0,3}[.,;]?$)");
    static const QRegularExpression indexedCall(R"(^[A-Z][\dijklmndqr]\()");
    static const QRegularExpression call(R"(^[A-Z]\(\p{L}\)[.,;]?$)");
    if (!shortName.match(native).hasMatch() && !indexedCall.match(native).hasMatch() &&
        !call.match(native).hasMatch()) return true;
    // A prime is a complete decoration on its own. Preserve the base,
    // number of primes and trailing punctuation even without a ^ or _.
    static const QRegularExpression decorated(R"(^(\p{L})([’′']{1,2}|\*)([.,;]?)$)");
    const auto mark=decorated.match(native);
    if (mark.hasMatch()) {
        const auto base=mark.captured(1), suffix=mark.captured(3);
        if (mark.captured(2)=="*")
            return latex==base+"^{\\ast}"+suffix || latex==base+"^{*}"+suffix;
        const auto count=mark.capturedLength(2);
        return latex==base+QString(count,'\'')+suffix ||
               latex==base+QString(count,u'′')+suffix ||
               latex==base+"^{"+QStringLiteral("\\prime").repeated(count)+"}"+suffix;
    }
    if ((native.contains(u'’') || native.contains(u'′')) &&
        !latex.contains("prime") && !latex.contains('\'') && !latex.contains(u'′')) return false;
    auto text=core::unicodeMath(QString(latex).remove('_').remove('^'));
    if (!text) return false;
    const auto plain=text->normalized(QString::NormalizationForm_KC).remove(' ');
    if (plain.isEmpty() || plain.front()!=native.front()) return false;
    if (indexedCall.match(native).hasMatch() && !plain.startsWith(native.left(2)) &&
        !(native[1]=='i' && plain.startsWith(native.left(1)+"1("))) return false;
    if (call.match(native).hasMatch() && !plain.contains(native.mid(1,3))) return false;
    if (shortName.match(native).hasMatch()) {
        if (!latex.contains('_') && !latex.contains('^')) return false;
        if (latex.contains("\\boldsymbol") || latex.contains("\\mathfrak")) return false;
        if (latex.count('_')+latex.count('^')>1 || plain.size()>native.size()+1) return false;
        if (native.size()>1 && native[1].isLetterOrNumber() && !plain.startsWith(native.left(2)) &&
            !(native[1]=='7' && plain.startsWith(native.left(1)+"γ"))) return false;
    }
    return true;
}

void reservePageFormulas(QVector<ImageRegion> &blocks, const QVector<QRegion> &windows)
{
    for (auto shape : windows) {
        if (blocks.size()>=1000) break;
        int parent=-1;
        bool blocked=false;
        for (int i=0;i<blocks.size();++i) {
            const auto &r=blocks[i];
            if (!r.bounds.intersects(shape.boundingRect()) || !r.shape().intersects(shape)) continue;
            if (r.notText || !(r.content=="mixed" || (r.autoDetected && r.content=="text" && r.layoutRole().isEmpty())) ||
                !(shape-r.shape()).isEmpty() || parent>=0 || r.bounds==shape.boundingRect()) {
                blocked=true;
                break;
            }
            parent=i;
        }
        if (blocked || shape.isEmpty()) continue;
        ImageRegion child;
        child.id=QUuid::createUuid().toString(QUuid::WithoutBraces);
        child.content="math";
        child.autoDetected=true;
        child.detectedLabel="inline_formula_scan";
        child.setShape(shape);
        if (parent>=0) {
            blocks[parent].content="mixed";
            child.language=blocks[parent].language;
        }
        blocks.append(child);
    }
}
}
