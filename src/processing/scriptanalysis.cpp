#include "scriptanalysis.h"
#include "formulagrowth.h"
#include "inlinemathreader.h"
#include "formulatext.h"

#include <QRegularExpression>
#include <algorithm>
#include <cmath>

namespace yagf::processing {
namespace {
using core::OcrWord;
using core::ScriptGlyph;
using core::ScriptPosition;
using Run = BookSubscripts::Run;

struct Glyph {
    QRect box;
    bool dotted = false;
    QRect stem;
};

// A dot and stem form one letter. Keep overlapping, vertically separated
// components (e.g. the minus over a subscript) in separate slots.
QVector<Glyph> letters(const QImage &gray, QRect area, int threshold=-1)
{
    auto parts=inkComponents(gray,area,threshold);
    if (parts.size()>160) return {};
    std::ranges::sort(parts,{},&QRect::left);
    QVector<Glyph> result;
    for (int i=0; i<parts.size(); ++i) {
        const auto stem=parts[i];
        if (stem.isEmpty()) continue;
        Glyph glyph{stem,false,stem};
        if (stem.height()>=5 && stem.width()<=.85*stem.height()) {
            for (int j=i+1; j<parts.size(); ++j) {
                auto &dot=parts[j];
                if (!dot.isEmpty() && dot.left()>stem.right()) break;
                if (dot.isEmpty() || dot.bottom()>=stem.top() || dot.width()>.55*stem.width()+1 ||
                    dot.height()>.4*stem.height() || stem.top()-dot.bottom()>.6*stem.height() ||
                    dot.center().x()<stem.left() || dot.center().x()>stem.right()) continue;
                glyph.box|=dot;
                glyph.dotted=true;
                dot={};
                break;
            }
        }
        result.append(glyph);
    }
    return result;
}

QRect spanBox(const QVector<Glyph> &line, int start, int count)
{
    QRect box;
    for (int i=start; i<start+count; ++i) box|=line[i].box;
    return box;
}

ScriptGlyph script(QRect bounds, QRect box, int start, int length, ScriptPosition position=ScriptPosition::Subscript)
{
    box.translate(-bounds.topLeft());
    const double w=bounds.width(), h=bounds.height();
    return {start,length,{box.x()/w,box.y()/h,box.width()/w,box.height()/h},position};
}

struct Line {
    int baseline=0, middle=0;
    bool fits(QRect base, QRect mark, bool descender) const
    {
        const double h=base.height();
        if (h<8 || mark.left()-base.right()>.46*h || mark.left()<base.right()-.2*h ||
            mark.bottom()<base.bottom()+.11*h || mark.bottom()>base.bottom()+(descender ? .85 : .65)*h ||
            mark.center().y()<base.center().y()+.18*h) return false;
        if (!baseline) return true;
        return base.top()<middle && base.bottom()>middle && std::abs(base.bottom()-baseline)<=.23*h &&
            mark.center().y()>middle && mark.bottom()>=baseline+.09*h;
    }
};

Line localLine(const core::OcrPage &page, int at)
{
    const auto &word=page.words[at];
    QVector<int> feet, centers;
    static const QRegularExpression prose(R"(^\p{L}{2,}$)"), descender("[gjpqy]");
    for (int i=std::max(0,at-8); i<page.words.size() && i<=at+8; ++i) {
        const auto &other=page.words[i];
        if (i==at || word.line!=other.line || word.block!=other.block || word.paragraph!=other.paragraph ||
            other.layoutBlock || !other.scripts.isEmpty() || other.geometryInferred ||
            !prose.match(other.text).hasMatch() || other.text.contains(descender)) continue;
        feet.append(other.bounds.bottom());
        centers.append(other.bounds.center().y());
    }
    if (feet.size()<2) return {};
    std::ranges::sort(feet);
    std::ranges::sort(centers);
    return {feet[feet.size()/2],centers[centers.size()/2]};
}

bool compoundFits(const QVector<Glyph> &ink, int start, QStringView value, Line line)
{
    const auto base=ink[start-1].box;
    const auto h=double(base.height());
    if (!line.fits(base,ink[start].box,QStringLiteral("pqgyj").contains(value[0])) ||
        base.width()<.28*h || base.width()>1.7*h) return false;
    const int bottom=ink[start].box.bottom();
    for (int j=0; j<value.size(); ++j) {
        const auto &g=ink[start+j];
        const auto &box=g.box;
        if (j && box.left()-ink[start+j-1].box.right()>.55*h) return false;
        if (box.center().y()<=base.center().y()+.14*h || box.top()<base.top()+.1*h) return false;
        if (value[j]=='-' || value[j]==QChar(0x2212)) {
            if (box.width()<3*box.height() || box.width()<.38*h) return false;
        } else if (value[j]=='+') {
            if (box.width()<.7*box.height() || box.width()>1.35*box.height() || box.height()<.45*h) return false;
        } else if (value[j]=='(' || value[j]==')') {
            if (box.width()>.6*box.height() || box.height()<.7*h || box.height()>1.6*h) return false;
        } else if (box.height()<.32*h || box.height()>1.12*h ||
                   (value[j]=='i' && !g.dotted && box.width()>.7*box.height()) ||
                   std::abs(box.bottom()-bottom)>.36*h || (value[j].isDigit() && g.dotted)) return false;
    }
    return true;
}

// Align a flat product or a compound index to a unique stretch of ink.
// The transcription is in printed order, one slot per visible character.
bool aligned(const QVector<Glyph> &ink, int offset, const Run &run, Line line)
{
    if (offset+run.text.size()>ink.size()) return false;
    const auto first=ink[offset].box;
    for (const auto &s : run.scripts) {
        const auto start=offset+s.start;
        if (s.position==ScriptPosition::Superscript) {
            const auto bar=ink[start].box, digit=ink[start+1].box;
            if (bar.width()<3*bar.height() || digit.bottom()>first.center().y() ||
                std::abs(digit.center().y()-bar.center().y())>.25*first.height()) return false;
            continue;
        }
        const auto base=ink[start-1].box;
        if (std::abs(base.bottom()-first.bottom())>.22*first.height() ||
            (s.start>1 && base.left()-ink[start-2].box.right()>.52*first.height()) ||
            !compoundFits(ink,start,QStringView(run.text).mid(s.start,s.length),line)) return false;
    }
    return true;
}

QImage shape(const QImage &gray, QRect box)
{
    return gray.copy(box).scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
}

double distance(const QImage &a, const QImage &b)
{
    int sum=0;
    for (int y=0;y<12;++y)
        for (int x=0;x<12;++x) sum+=std::abs(a.constScanLine(y)[x]-b.constScanLine(y)[x]);
    return sum/144.;
}

void learnRuns(const OcrWord &word, int page, const QImage &gray, BookSubscripts &book)
{
    if (!word.reviewed && word.readingEngine==inlineMathEngine) return;
    if ((!word.layoutBlock && word.latexText.isEmpty()) ||
        (!word.reviewed && word.confidence>=0 && word.confidence<65)) return;
    auto source=core::formulaSourceText(word);
    if (source.size()>1024 || !source.contains('_') || source.contains("\\frac") ||
        source.contains("\\begin") || source.contains("\\\\") || source.contains('\n')) return;
    source.remove(' ');
    static const QRegularExpression operand(
        R"((\\[a-zA-Z]+|\p{L})_\{([\p{L}\d](?:[+\-−][\p{L}\d]){0,3}|\p{L}\([\p{L}\d]\))\}(\^\{[-−]1\})?)");
    const auto ink=letters(gray,word.bounds);
    auto matches=operand.globalMatch(source);
    while (matches.hasNext()) {
        Run run{{},word.fontFamily,page,word.bold,word.italic,{},{}};
        do {
            const auto match=matches.next();
            const auto base=core::unicodeMath(match.captured(1));
            if (!base || base->size()!=1 || !base->front().isLetter()) break;
            run.text+=*base;
            run.scripts.append({int(run.text.size()),int(match.capturedLength(2)),{},ScriptPosition::Subscript});
            run.text+=match.captured(2);
            if (match.capturedLength(3)>0) {
                run.scripts.append({int(run.text.size()),2,{},ScriptPosition::Superscript});
                run.text+="−1";
                break;
            }
            if (!matches.hasNext() || matches.peekNext().capturedStart()!=match.capturedEnd()) break;
        } while (run.text.size()<24);
        if (run.text.size()<3 || run.text.size()>24) continue;
        int offset=-1;
        for (int i=0; i+run.text.size()<=ink.size(); ++i) {
            if (!aligned(ink,i,run,{})) continue;
            if (offset>=0) {offset=-1; break;}
            offset=i;
        }
        if (offset<0) continue;
        for (int i=0; i<run.text.size(); ++i) {
            const auto &glyph=ink[offset+i];
            const auto box=run.text[i]=='i' ? glyph.stem : glyph.box;
            run.letters.append({shape(gray,box),box.size(),glyph.dotted});
        }
        // A compound index elsewhere in the formula can prevent the
        // single-pair collector from learning these unambiguous dotted i's.
        for (const auto &s : run.scripts) {
            if (s.length!=1 || run.text[s.start]!='i' || !run.letters[s.start].dotted) continue;
            const auto body=ink[offset+s.start-1].box, mark=ink[offset+s.start].box;
            book.examples.append({run.text[s.start-1],'i',shape(gray,body),shape(gray,mark),
                body.size(),mark.size(),(mark.bottom()-body.bottom())/double(body.height()),
                page,word.fontFamily,word.bold,word.italic,word.reviewed || word.confidence>=80,false,
                body | mark,word.reviewed});
        }
        book.runs.append(std::move(run));
    }
}

bool matchRun(OcrWord &word, const QImage &gray, const QVector<Glyph> &ink, Line line,
              const BookSubscripts &book)
{
    const Run *winner=nullptr;
    for (const auto &run : book.runs) {
        const int count=run.text.size(), extra=ink.size()-count;
        if (extra<0 || extra>4 || extra>=word.text.size() || run.bold!=word.bold || run.italic!=word.italic ||
            (!word.fontFamily.isEmpty() && !run.family.isEmpty() && word.fontFamily!=run.family) ||
            (extra && !QStringLiteral(".,;)]").contains(word.text[word.text.size()-extra])) ||
            !aligned(ink,0,run,line)) continue;
        const auto body=run.text.front()=='i' ? ink.first().stem : ink.first().box;
        const double scale=double(body.height())/run.letters.first().size.height();
        if (scale<.8 || scale>1.25) continue;
        if (ink.size()==word.text.size() && std::ranges::any_of(run.scripts,[&](const auto &s){
                for (int j=s.start; j<s.start+s.length; ++j)
                    if (word.text[j].isDigit() && run.text[j].isDigit() && word.text[j]!=run.text[j]) return true;
                return false;
            })) continue;
        double total=0;
        int i=0;
        for (; i<count; ++i) {
            const auto box=run.text[i]=='i' ? ink[i].stem : ink[i].box;
            const auto &ref=run.letters[i];
            if (std::abs(box.width()-scale*ref.size.width())>1+.24*box.width() ||
                std::abs(box.height()-scale*ref.size.height())>1+.23*box.height()) break;
            const double error=distance(shape(gray,box),ref.shape);
            if (error>66) break;
            total+=error;
        }
        if (i!=count || total>43*count) continue;
        if (winner && winner->text!=run.text) return false;
        winner=&run;
    }
    if (!winner) return false;
    const int suffix=ink.size()-winner->text.size();
    word.text=word.originalText=winner->text+word.text.right(suffix);
    word.scripts.clear();
    for (const auto &s : winner->scripts)
        word.scripts.append(script(word.bounds,spanBox(ink,s.start,s.length),s.start,s.length,s.position));
    return true;
}

bool editable(const OcrWord &w, const QImage &gray)
{
    return !w.reviewed && !w.layoutBlock && !w.geometryInferred && w.text==w.originalText &&
        !w.text.isEmpty() && w.text.size()<=40 && w.latexText.isEmpty() && w.alternative.text.isEmpty() &&
        w.sourceBoxes.size()<=1 && w.bounds.height()<=240 && w.bounds.width()<=1600 &&
        gray.rect().contains(w.bounds) && core::mathTextSpans(w.text).isEmpty();
}

// In a label such as Q_enc the capital's tail can descend as far as
// the index and the small letters can touch. Compare their whole run
// with the surrounding prose baseline, not the bottom of the capital.
bool loweredLabel(OcrWord &word, const QVector<Glyph> &ink, Line line)
{
    if (ink.size()<2 || ink.size()>word.text.size()) return false;
    const auto base=ink.first().box;
    const int h=line.baseline-base.top()+1;
    if (h<11 || base.top()>=line.middle || std::abs(base.bottom()-line.baseline)>.35*h ||
        base.width()<.35*h || base.width()>1.55*h) return false;
    QRect label;
    for (int j=1;j<ink.size();++j) {
        const auto part=ink[j].box;
        const int gap=part.left()-ink[j-1].box.right()-1;
        if (gap<(j==1 ? 0 : -.10*h) || gap>.32*h || part.top()<line.baseline-.45*h ||
            part.bottom()<line.baseline+.13*h || part.bottom()>line.baseline+.50*h ||
            part.height()<.30*h || part.height()>.78*h) return false;
        label|=part;
    }
    const int length=word.text.size()-1;
    if (label.width()<.22*h*length || label.width()>.85*h*length) return false;
    word.scripts={script(word.bounds,label,1,length)};
    return true;
}

// Recover a single span even if OCR originally marked only the digits.
bool nativeIndex(OcrWord &word, const QVector<Glyph> &ink, Line line)
{
    if (ink.size()!=word.text.size()) return false;
    static const QRegularExpression compound(
        R"(^\p{L}([\p{L}\d](?:[-+−][\p{L}\d]){1,3}|\p{L}\([\p{L}\d]\))[.,;]?$)");
    static const QRegularExpression function(R"(^[A-Z]{2,5}(\d)\(\p{L}\)[.,;]?$)");
    auto m=compound.match(word.text);
    if (!m.hasMatch() && line.baseline) m=function.match(word.text);
    if (!m.hasMatch()) return false;
    const int first=m.capturedStart(1), length=m.capturedLength(1);
    if (!compoundFits(ink,first,m.capturedView(1),line)) return false;
    for (const auto &s : std::as_const(word.scripts))
        if (s.start<first || s.start+s.length>first+length || s.position!=ScriptPosition::Subscript) return false;
    word.scripts={script(word.bounds,spanBox(ink,first,length),first,length)};
    return true;
}

// The relation and two repeated operands constrain a damaged recurrence.
// Both bodies and both i's must match a printed example. The offset is
// accepted only for an actual cross and a digit matching a learned 1.
bool indexedRelation(OcrWord &word, const QImage &gray, const QVector<Glyph> &ink,
                     const BookSubscripts &book, Line line)
{
    if (ink.size()!=7 || !word.text.contains('|') || word.confidence>=75 ||
        !ink[1].dotted || !ink[6].dotted || !compoundFits(ink,1,u"i+1",line) ||
        !compoundFits(ink,6,u"i",line)) return false;
    const auto bar=ink[4].box;
    if (bar.height()<ink[0].box.height() || bar.width()>.22*bar.height() ||
        bar.top()>ink[0].box.center().y() || bar.bottom()<ink[0].box.bottom()) return false;
    const auto cross=ink[2].box;
    int horizontal=0,vertical=0;
    for (int x=cross.left();x<=cross.right();++x)
        horizontal+=gray.constScanLine(cross.center().y())[x]<170;
    for (int y=cross.top();y<=cross.bottom();++y)
        vertical+=gray.constScanLine(y)[cross.center().x()]<170;
    if (horizontal<.7*cross.width() || vertical<.7*cross.height()) return false;
    const auto a=shape(gray,ink[0].box), b=shape(gray,ink[5].box);
    const auto i=shape(gray,ink[1].box), j=shape(gray,ink[6].box), one=shape(gray,ink[3].box);
    QSet<QChar> bases, digits;
    for (const auto &ref : book.examples) {
        if (ref.bold!=word.bold || ref.italic!=word.italic ||
            (!ref.family.isEmpty() && !word.fontFamily.isEmpty() && ref.family!=word.fontFamily) ||
            std::abs(ref.bodySize.height()-ink[0].box.height())>.22*ink[0].box.height() ||
            distance(a,ref.body)>50 || distance(b,ref.body)>50) continue;
        if (ref.index=='i' && distance(i,ref.mark)<49 && distance(j,ref.mark)<49) bases.insert(ref.base);
        if (ref.index=='1' && distance(one,ref.mark)<47) digits.insert(ref.base);
    }
    bases.intersect(digits);
    if (bases.size()!=1) return false;
    const QString base=*bases.cbegin();
    word.text=word.originalText=base+"i+1|"+base+"i";
    word.scripts={script(word.bounds,spanBox(ink,1,3),1,3),script(word.bounds,ink[6].box,6,1)};
    return true;
}

// A currency sign inside a function argument can be a misread variable.
// Compare the actual letter with indexed bodies from the same document.
void checkArgument(OcrWord &word, const QImage &gray, const BookSubscripts &book)
{
    static const QRegularExpression operand(R"(^\p{L}[\p{L}\d]?\((\p{Sc})\)[.,;]?$)");
    const auto m=operand.match(word.text);
    if (!m.hasMatch()) return;
    const int pos=m.capturedStart(1);
    const auto ink=letters(gray,word.bounds);
    if (ink.size()!=word.text.size()) return;
    const auto box=ink[pos].box;
    if (box.height()<9 || box.height()>.95*ink[pos-1].box.height() ||
        std::abs(box.bottom()-ink[0].box.bottom())>.2*box.height()) return;
    const auto body=shape(gray,box);
    QSet<QChar> labels;
    for (const auto &ref : book.examples) {
        if (ref.bold!=word.bold || ref.italic!=word.italic ||
            (!ref.family.isEmpty() && !word.fontFamily.isEmpty() && ref.family!=word.fontFamily) ||
            std::abs(box.width()-ref.bodySize.width())>.2*box.width() ||
            std::abs(box.height()-ref.bodySize.height())>.2*box.height()) continue;
        if (distance(body,ref.body)<40) labels.insert(ref.base);
    }
    if (labels.size()==1) {
        word.text[pos]=*labels.cbegin();
        word.originalText=word.text;
    }
}

// OCR may have split the index into a separate word. Preserve both source
// IDs and their individual boxes so selection and correction still work.
void splitIndex(core::OcrPage &page, int at, const QImage &gray, Line line, const BookSubscripts &book)
{
    if (at==0) return;
    auto &mark=page.words[at];
    const auto &base=page.words.at(at-1);
    if (!editable(base,gray) || base.block!=mark.block || base.paragraph!=mark.paragraph ||
        base.line!=mark.line || base.text.size()!=1 || !base.text[0].isLetter() ||
        !base.scripts.isEmpty() || !mark.scripts.isEmpty() || mark.bounds.left()<base.bounds.right() ||
        mark.bounds.left()-base.bounds.right()>.35*base.bounds.height()) return;
    static const QRegularExpression tail(R"(^[\p{L}\d](?:[-+−][\p{L}\d]|\([\p{L}\d]\))?$)");
    if (!tail.match(mark.text).hasMatch()) return;
    const auto region=base.bounds|mark.bounds;
    for (int threshold : {-1,90,205}) {
        const auto ink=letters(gray,region,threshold);
        if (ink.size()!=mark.text.size()+1 || !base.bounds.contains(ink[0].box) ||
            !compoundFits(ink,1,mark.text,line)) continue;
        const auto box=spanBox(ink,1,mark.text.size());
        if (!mark.bounds.contains(box)) continue;
        if (mark.text.size()==1) {
            const auto body=shape(gray,ink[0].box), index=shape(gray,box);
            if (std::ranges::none_of(book.examples,[&](const auto &ref){
                return ref.base==base.text[0] && ref.index==mark.text[0] &&
                    ref.bold==base.bold && ref.italic==base.italic &&
                    (ref.family.isEmpty() || base.fontFamily.isEmpty() || ref.family==base.fontFamily) &&
                    distance(body,ref.body)<44 && distance(index,ref.mark)<42;
            })) continue;
        }
        mark.scripts={script(mark.bounds,box,0,mark.text.size())};
        return;
    }
}
}

void collectScriptRuns(const core::OcrPage &page, const QImage &gray, BookSubscripts &book, std::stop_token stop)
{
    book.runs.removeIf([&](const auto &r){return r.page==page.number;});
    for (const auto &word : page.words) {
        if (stop.stop_requested()) return;
        if (word.bounds.width()<=4096 && word.bounds.height()<=300 && gray.rect().contains(word.bounds))
            learnRuns(word,page.number,gray,book);
    }
    if (book.runs.size()>96) book.runs.remove(0,book.runs.size()-96);
}

void checkScriptLayout(core::OcrPage &page, const QImage &gray, const BookSubscripts &book, std::stop_token stop)
{
    static const QRegularExpression possible(R"([+\-−(|\d;])");
    static const QRegularExpression label(R"(^[A-Z][a-z]{2,4}$)");
    for (int i=0; i<page.words.size(); ++i) {
        if (stop.stop_requested()) return;
        auto &word=page.words[i];
        if (!editable(word,gray)) continue;
        if (word.text.contains('(') && !book.examples.isEmpty()) checkArgument(word,gray,book);
        const bool split=i && page.words.at(i-1).text.size()==1;
        const bool product=!book.runs.isEmpty() && word.text.size()>=2 &&
            (word.confidence<65 || possible.match(word.text).hasMatch());
        const bool checkLabel=label.match(word.text).hasMatch() &&
            !(word.scripts.size()==1 && word.scripts.first().length==word.text.size()-1);
        const bool checkRun=split || product || possible.match(word.text).hasMatch();
        if (!checkLabel && !checkRun) continue;
        const auto line=localLine(page,i);
        if (split) splitIndex(page,i,gray,line,book);
        if (word.text.size()<3 || word.bounds.height()<9 ||
            std::ranges::any_of(std::as_const(word.scripts),[](const auto &s){
                return s.start==0 || s.position==ScriptPosition::Superscript;
            })) continue;
        // The text reader may have marked only the first small letter.
        if (checkLabel && line.baseline && loweredLabel(word,letters(gray,word.bounds,175),line)) continue;
        if (!checkRun) continue;
        for (int threshold : {-1,90,205}) {
            const auto ink=letters(gray,word.bounds,threshold);
            if (ink.isEmpty()) continue;
            if (nativeIndex(word,ink,line) || indexedRelation(word,gray,ink,book,line) ||
                (product && matchRun(word,gray,ink,line,book))) break;
        }
    }
}
}
