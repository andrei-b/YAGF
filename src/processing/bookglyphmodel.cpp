#include "bookglyphmodel.h"
#include "formulagrowth.h"
#include "formulatext.h"
#include "inlinemathreader.h"

#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <cmath>

namespace yagf::processing {
namespace {

struct Pair {
    QRect base, mark;
    QChar role;
};

// A simple printed call contributes two labeled glyphs. Require both
// parentheses and reject touching letters and multiple arguments.
QVector<QRect> callLetters(const QImage &gray, QRect box, const QString &text)
{
    if (text.size()!=4 || !text[0].isLetter() || text[1]!='(' ||
        !text[2].isLetterOrNumber() || text[3]!=')') return {};
    auto parts=inkComponents(gray,box);
    if (parts.size()!=4) return {};
    std::ranges::sort(parts,{},&QRect::left);
    for (int i=1;i<4;++i)
        if (parts[i-1].right()>=parts[i].left()) return {};
    for (int i : {1,3})
        if (parts[i].height()<.70*box.height() || parts[i].width()>.55*parts[i].height()) return {};
    return parts;
}

// Use the complete right-hand ink, including a detached one-pixel dot. A
// connected-component filter alone often discards the dot on an i or j.
Pair split(const QImage &gray, QRect area, bool allowTucked=false)
{
    if (!gray.rect().contains(area) || area.height()<8 || area.height()>240 ||
        area.width()>3*area.height()) return {};
    area=inkBox(gray,area);
    if (area.height()<8) return {};
    for (int threshold : {175,130}) {
        auto parts=inkComponents(gray,area,threshold);
        if (parts.size()<2 || parts.size()>4) continue;
        std::ranges::sort(parts,{},&QRect::left);
        auto base=parts.first();
        if (base.height()<.55*area.height() || base.width()<.22*base.height() ||
            base.left()>area.left()+1) continue;
        // A separate stop, another index or a second baseline letter
        // makes this an unsafe two-glyph crop.
        const int gap=parts[1].left()-base.right();
        if (gap>.5*base.height()+1) continue;
        if (gap<0 && (!allowTucked || parts.size()!=2 || gap<-.2*base.height())) continue;
        const auto mark=gap<0 ? parts[1] : inkBox(gray,QRect(QPoint(base.right()+1,area.top()),area.bottomRight()));
        const double h=base.height();
        if (mark.height()<4 || mark.width()<2 || mark.width()>1.12*h ||
            mark.height()<.28*h || mark.height()>1.04*h ||
            mark.width()>1.5*mark.height()) continue;
        if (parts.size()>2 && (parts.size()>3 || !parts[1].intersects(mark) ||
            !parts[2].intersects(mark) || parts[2].left()>parts[1].right()+1 ||
            std::min(parts[1].height(),parts[2].height())>.35*mark.height())) continue;
        const double offset=(mark.bottom()-base.bottom())/h;
        if (offset>=.09 && offset<=.62 && mark.top()>=base.top()+.17*h &&
            mark.center().y()>=base.center().y()+.18*h) return {base,mark,'_'};
        if (offset<=-.34 && offset>=-1.08 && mark.top()<=base.top()+.08*h &&
            mark.center().y()<=base.center().y()-.17*h) return {base,mark,'^'};
    }
    return {};
}

// Downsample before normalizing to the comparison grid. At six pixels a
// fine diagonal and a detached dot can share a pixel with the background.
QImage descriptor(const QImage &image, int height)
{
    auto ink=image;
    if (height<ink.height()) {
        const auto size=QSize(std::max(2,qRound(ink.width()*double(height)/ink.height())),height);
        ink=ink.scaled(size,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    }
    ink=ink.scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    return ink.convertToFormat(QImage::Format_Grayscale8);
}

double distance(const QImage &a, const QImage &b)
{
    int cross=0, left=0, right=0;
    for (int y=0;y<12;++y) {
        const auto *s=a.constScanLine(y), *t=b.constScanLine(y);
        for (int x=0;x<12;++x) {
            const int u=255-s[x], v=255-t[x];
            cross+=u*v;
            left+=u*u;
            right+=v*v;
        }
    }
    return left && right ? 100*(1-cross/std::sqrt(double(left)*right)) : 100.;
}

struct Neighbours {
    int page=0;
    double first=100, second=100, reviewed=100;
    void add(double d, int source, bool confirmed)
    {
        if (confirmed) reviewed=std::min(reviewed,d);
        if (d<first) {
            if (source!=page) second=first;
            first=d;
            page=source;
        } else if (source!=page) second=std::min(second,d);
    }
};

// Match the components in reading order. Accept an extra dot only above
// the corresponding i or j, with a clear gap from the next letter.
QVector<QRect> alignedLetters(const QImage &gray, const core::OcrWord &word)
{
    auto parts=inkComponents(gray,word.bounds);
    if (parts.size()<word.text.size() || parts.size()>2*word.text.size()) return {};
    std::ranges::sort(parts,{},&QRect::left);
    QVector<QRect> letters;
    const double height=word.bounds.height();
    int cursor=0;
    for (QChar c : word.text) {
        if (cursor>=parts.size()) return {};
        auto box=parts[cursor++];
        if ((c=='i' || c=='j') && cursor<parts.size() && parts[cursor].left()<=box.right()) {
            auto dot=parts[cursor++];
            if (dot.top()>box.top()) std::swap(dot,box);
            if (dot.height()>.30*height || dot.width()>.35*height ||
                dot.bottom()>=box.top() || box.top()-dot.bottom()>.35*height+1 ||
                box.height()<.38*height || dot.center().x()<box.left()-1 ||
                dot.center().x()>box.right()+1) return {};
            box=box.united(dot);
        }
        if ((!letters.empty() && box.left()<=letters.back().right()) ||
            box.height()<.55*height || box.center().y()<word.bounds.top()+.28*height ||
            box.center().y()>word.bounds.top()+.72*height) return {};
        letters.append(box);
    }
    return cursor==parts.size() ? letters : QVector<QRect>{};
}
}

void BookGlyphModel::learnPage(int page, const QImage &gray, const QVector<core::OcrWord> &words,
                               std::stop_token stop)
{
    if (page<=0 || gray.format()!=QImage::Format_Grayscale8) return;
    for (auto it=samples.begin();it!=samples.end();) {
        for (auto *pool : {&it->normal,&it->small})
            pool->removeIf([&](const Sample &s){return s.page==page;});
        if (it->normal.empty() && it->small.empty()) it=samples.erase(it);
        else ++it;
    }
    for (const auto &w : words) {
        if (stop.stop_requested()) return;
        learn(page,gray,w);
    }
}

void BookGlyphModel::learnCorrections(int page, const QImage &gray, const QVector<core::OcrWord> &words,
                                      std::stop_token stop)
{
    if (page<=0 || gray.format()!=QImage::Format_Grayscale8) return;
    for (const auto &w : words) {
        if (stop.stop_requested()) return;
        if (!w.reviewed || w.geometryInferred || !gray.rect().contains(w.bounds)) continue;
        for (auto it=samples.begin();it!=samples.end();) {
            for (auto *pool : {&it->normal,&it->small})
                pool->removeIf([&](const Sample &s){return s.page==page && s.box.intersects(w.bounds);});
            if (it->normal.empty() && it->small.empty()) it=samples.erase(it);
            else ++it;
        }
        learn(page,gray,w);
    }
}

void BookGlyphModel::learn(int page, const QImage &gray, const core::OcrWord &w)
{
    if (w.bounds.height()<8 || w.bounds.height()>240 || w.bounds.width()>1000 ||
        !gray.rect().contains(w.bounds) || w.atOcrCropEdge ||
        (!w.reviewed && (w.confidence<90 || w.confidence>100 || w.text!=w.originalText ||
            !w.alternative.text.isEmpty() || w.readingEngine==inlineMathEngine ||
            w.readingEngine=="fastimr-book"))) return;
    const auto add=[&](QChar c, QRect box, bool small, QRect base={}, QChar role={}) {
        if (!c.isLetterOrNumber() || box.height()<(small ? 5 : 8) || box.width()<2 ||
            box.width()>1.6*box.height() || (!samples.contains(c) && samples.size()>=128)) return;
        auto &group=samples[c];
        auto &pool=small ? group.small : group.normal;
        // Keep reviewed references when later pages fill the sample budget.
        const bool fullPage=std::ranges::count(pool,page,&Sample::page)>=2;
        if (fullPage || pool.size()>=24) {
            if (fullPage && !w.reviewed) return;
            const auto replaceable=[&](const Sample &s){return !s.reviewed && (!fullPage || s.page==page);};
            auto oldest=std::ranges::find_if(pool,replaceable);
            if (oldest==pool.end()) {
                if (!w.reviewed) return;
                oldest=fullPage ? std::ranges::find(pool,page,&Sample::page) : pool.begin();
            }
            pool.erase(oldest);
        }
        auto ink=gray.copy(box);
        if (ink.height()>36) ink=ink.scaledToHeight(36,Qt::SmoothTransformation);
        pool.append({page,box,std::move(ink),w.fontFamily,w.bold,w.italic,w.reviewed,
                     base.height(),box.bottom()-base.bottom(),role});
    };
    if (w.layoutBlock || !w.latexText.isEmpty() || !w.scripts.isEmpty()) {
        QChar base, role, index;
        if (!w.layoutBlock && w.latexText.isEmpty()) {
            if (!w.reviewed || w.text.size()!=2 || w.scripts.size()!=1 ||
                w.scripts[0].start!=1 || w.scripts[0].length!=1) return;
            base=w.text[0];
            role=w.scripts[0].position==core::ScriptPosition::Subscript ? '_' : '^';
            index=w.text[1];
        } else {
            static const QRegularExpression notation(
                R"(^(\p{L}|\\[a-zA-Z]+)\s*([_^])\{(\p{L}|\d|\\[a-zA-Z]+)\}$)");
            auto source=core::formulaSourceText(w).trimmed();
            if (source.startsWith("\\(") && source.endsWith("\\)"))
                source=source.mid(2,source.size()-4).trimmed();
            if (source.size()==1) {
                add(source.front(),inkBox(gray,w.bounds),false);
                return;
            }
            const auto call=callLetters(gray,w.bounds,source);
            if (!call.isEmpty()) {
                add(source[0],call[0],false);
                add(source[2],call[2],false);
                return;
            }
            const auto m=notation.match(source);
            if (!m.hasMatch()) return;
            const auto a=core::unicodeMath(m.captured(1)), b=core::unicodeMath(m.captured(3));
            if (!a || !b || a->size()!=1 || b->size()!=1) return;
            base=a->front(); role=m.captured(2).front(); index=b->front();
        }
        const auto pair=split(gray,w.bounds);
        if (pair.role!=role) return;
        add(base,pair.base,false);
        add(index,pair.mark,true,pair.base,role);
        return;
    }
    // Require a one-to-one mapping for native letters. Ligatures, broken
    // characters and uncertain alignment cannot provide labels.
    if (w.geometryInferred) return;
    const auto call=callLetters(gray,w.bounds,w.text);
    if (!call.isEmpty()) {
        add(w.text[0],call[0],false);
        add(w.text[2],call[2],false);
        return;
    }
    if (w.text.isEmpty() || w.text.size()>12 ||
        !std::ranges::all_of(w.text,[](QChar c){return c.isLetterOrNumber();})) return;
    if (w.text.size()==1) {
        add(w.text[0],inkBox(gray,w.bounds),false);
        return;
    }
    const bool digits=w.text.front().isDigit();
    if ((!digits && w.text.size()<3) ||
        std::ranges::any_of(w.text,[&](QChar c){return c.isDigit()!=digits;})) return;
    const auto parts=alignedLetters(gray,w);
    for (int i=0;i<parts.size();++i) add(w.text[i],parts[i],false);
}

bool BookGlyphModel::fitsBookScript(QRect base, QRect mark, QChar role, int page,
                                     const core::OcrWord &word) const
{
    const auto height=double(base.height());
    const auto offset=mark.bottom()-base.bottom();
    QSet<int> pages;
    for (const auto &group : samples) {
        for (const auto &ref : group.small) {
            if (ref.page==page || ref.role!=role || ref.baseHeight<=0 ||
                ref.bold!=word.bold || ref.italic!=word.italic ||
                (!ref.family.isEmpty() && !word.fontFamily.isEmpty() && ref.family!=word.fontFamily)) continue;
            const auto scale=height/ref.baseHeight;
            if (std::abs(scale*ref.box.width()-mark.width())>.16*height+1 ||
                std::abs(scale*ref.box.height()-mark.height())>.10*height+1 ||
                std::abs(scale*ref.baselineOffset-offset)>.08*height+1) continue;
            pages.insert(ref.page);
            if (pages.size()>=4) return true;
        }
    }
    return false;
}

BookGlyphModel::Match BookGlyphModel::match(const QImage &gray, QRect bounds, int page,
                                           const core::OcrWord &word) const
{
    if (page<=0 || empty() || word.reviewed || gray.format()!=QImage::Format_Grayscale8) return {};
    const auto pair=split(gray,bounds,true);
    if (pair.role.isNull()) return {};
    if (pair.mark.left()>=pair.base.right()) return classify(gray,pair.mark,pair.role,page,word);
    // An index can tuck under the right side of an italic capital.
    // Require two disconnected components, independent observations
    // of this print size and offset, and a verified glyph match.
    if (!fitsBookScript(pair.base,pair.mark,pair.role,page,word)) return {};
    const auto vote=classify(gray,pair.mark,pair.role,page,word);
    return vote.strong || vote.reviewedMatch ? vote : Match{};
}

BookGlyphModel::Match BookGlyphModel::classify(const QImage &gray, QRect box, QChar role, int page,
                                              const core::OcrWord &word) const
{
    const bool script=!role.isNull();
    const int height=box.height();
    const auto target=descriptor(gray.copy(box),height);
    // Compare script print first. A scaled text font is only a fallback,
    // since quantization can turn a narrow i into a t or a k into a K.
    for (bool normal : {false,true}) {
        if (!normal && !script) continue;
        double best=100, next=100, winningFirst=100, twoPages=100;
        bool reviewed=false;
        QChar winner;
        for (auto [label,group] : samples.asKeyValueRange()) {
            const auto &pool=normal ? group.normal : group.small;
            Neighbours hits;
            for (const auto &ref : pool) {
                if (ref.page==page || ref.bold!=word.bold || ref.italic!=word.italic ||
                    (!ref.family.isEmpty() && !word.fontFamily.isEmpty() && ref.family!=word.fontFamily)) continue;
                const double scale=double(ref.box.height())/height;
                // Preserve the difference between cap height and x-height
                // when both samples come from ordinary print.
                if (!script && (scale<.8 || scale>1.25)) continue;
                if (script && (normal ? (scale<1.10 || scale>3.1) : (scale<.62 || scale>1.6))) continue;
                const double ratio=ref.box.width()/(box.width()*scale);
                if (ratio<.58 || ratio>1.72) continue;
                const double error=distance(target,descriptor(ref.ink,height))+9*std::abs(std::log(ratio));
                hits.add(error,ref.page,ref.reviewed);
            }
            // A close reviewed sample can nominate a suggestion at its own
            // print size. Automatic formatting still needs two other pages.
            const double consensus=.6*hits.first+.4*hits.second;
            const bool confirmed=hits.reviewed<=4 && !(normal && script);
            const double score=confirmed ? std::min(hits.reviewed,consensus) : consensus;
            if (score<best) {
                next=std::min(next,winningFirst);
                best=score;
                winningFirst=hits.first;
                winner=label;
                twoPages=consensus;
                reviewed=confirmed;
            } else next=std::min(next,hits.first);
        }
        if (best>12) continue;
        if (next-best<3) return {};
        const bool strong=twoPages<=7 && next-twoPages>=5;
        const bool verified=reviewed && next-best>=5;
        if (!strong && !verified && (normal || twoPages>12 || next-twoPages<3)) return {};
        // At this scale case and detached dots require real script print.
        if (normal && script && (winner.isUpper() || (height<=6 && box.width()<=3))) return {};
        return {winner,role,box,strong,verified};
    }
    return {};
}

static QString candidateText(const core::OcrPage &page, const core::OcrWord &word)
{
    if (word.reviewed || !word.alternative.text.isEmpty() || word.atOcrCropEdge ||
        !word.scripts.isEmpty() || word.readingEngine==inlineMathEngine ||
        word.readingEngine=="fastimr-book" || word.bounds.height()<9 || word.bounds.height()>240 ||
        word.bounds.width()>5*word.bounds.height() || word.text.size()>9) return {};
    auto text=core::formulaSourceText(word);
    if (text!=word.originalText && word.text!=word.originalText) return {};
    const bool wrapped=text.startsWith("\\(") && text.endsWith("\\)");
    if (wrapped) text=text.mid(2,text.size()-4);
    if (text.size()==4 && text[0].isLetter() && text[1]=='(' && text[3]==')' &&
        (QStringLiteral("xXzZL").contains(text[0]) || QStringLiteral("xXzZL").contains(text[2]))) return text;
    if (text.size()==5 && text[0].isLetter() && (text[1]=='_' || text[1]=='^') &&
        text[2]=='{' && text[3].isLetterOrNumber() && text[4]=='}') return text;
    if (text.size()==1 && QStringLiteral("xXzZL").contains(text[0]) &&
        (wrapped || !word.latexText.isEmpty() || core::isFormulaWord(page,word))) return text;
    return {};
}

bool BookGlyphModel::hasCandidates(const core::OcrPage &page)
{
    return std::ranges::any_of(page.words,[&](const auto &w){return !candidateText(page,w).isEmpty();});
}

bool BookGlyphModel::suggestSymbols(core::OcrPage &page, const QImage &gray, std::stop_token stop) const
{
    if (empty() || gray.format()!=QImage::Format_Grayscale8 || page.number<1) return false;
    bool changed=false;
    for (auto &word : page.words) {
        if (stop.stop_requested()) return false;
        auto text=candidateText(page,word);
        if (text.isEmpty() || !gray.rect().contains(word.bounds)) continue;
        QVector<QRect> parts;
        if (text.size()==5) {
            const auto pair=split(gray,word.bounds);
            if (pair.role!=text[1]) continue;
            const auto vote=classify(gray,pair.mark,pair.role,page.number,word);
            // Only a reviewed printed index may challenge another formula's
            // existing index. Preserve the base and vertical position.
            if (vote.reviewedMatch && vote.index!=text[3] && vote.index.unicode()<128) {
                text[3]=vote.index;
                word.alternative={inlineMathEngine,text,{word.text},true,{}};
                changed=true;
                continue;
            }
            parts={pair.base};
        } else if (text.size()==1) {
            parts=inkComponents(gray,word.bounds);
            if (parts.size()!=1) continue;
        } else parts=callLetters(gray,word.bounds,text);
        for (int at=0;at<parts.size();at+=2) {
            if (!QStringLiteral("xXzZL").contains(text[at]) || parts[at].height()<7) continue;
            const auto vote=classify(gray,parts[at],{},page.number,word);
            if (!vote || vote.index==text[at]) continue;
            if (!((vote.reviewedMatch && vote.index.toLower()==text[at].toLower()) ||
                  (QStringLiteral("xz").contains(text[at]) && QStringLiteral("xz").contains(vote.index)) ||
                  (QStringLiteral("LZ").contains(text[at]) && QStringLiteral("LZ").contains(vote.index)))) continue;
            text[at]=vote.index;
            word.alternative={inlineMathEngine,text,{word.text},true,{}};
            changed=true;
            break;
        }
    }
    return changed;
}
} // namespace yagf::processing
