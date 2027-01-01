#include "pageformulas.h"

#include "formulagrowth.h"
#include "inlineexpression.h"
#include "iocrengine.h"

#include <QRegularExpression>
#include <algorithm>

namespace yagf::processing {
using core::OcrWord;

namespace {
int wordHeight(const QImage &gray, const QVector<OcrWord> &words)
{
    QVector<int> sizes;
    for (const auto &w : words)
        if (w.confidence>55 && w.text.size()>=2 && w.bounds.height()>4 && gray.rect().contains(w.bounds))
            sizes.append(w.bounds.height());
    if (sizes.empty()) return 0;
    const auto middle=sizes.begin()+sizes.size()/2;
    std::nth_element(sizes.begin(),middle,sizes.end());
    return *middle>=7 && *middle<=gray.height()/4 ? *middle : 0;
}

using Band = std::pair<int,int>; // inclusive

// Find both operands of a rule independently of the text reader's line
// breaks. The numerator and denominator must each be centred on the rule.
QRect fractionColumn(const QVector<QRect> &ink, QRect bar, int height)
{
    QVector<QRect> above,below;
    for (const auto &box : ink) {
        if (box.left()<bar.left()-.10*height || box.right()>bar.right()+.10*height ||
            box.top()<bar.top()-1.76*height || box.bottom()>bar.bottom()+1.76*height) continue;
        if (box.bottom()<bar.top()) above.append(box);
        if (box.top()>bar.bottom()) below.append(box);
    }
    if (above.isEmpty() || below.isEmpty()) return {};
    const auto operand=[&](QVector<QRect> &parts,bool upper) {
        std::ranges::sort(parts,{},[&](QRect r){return upper ? -r.bottom() : r.top();});
        QRect result;
        int edge=upper ? bar.top() : bar.bottom();
        for (const auto &part : parts) {
            const int gap=upper ? edge-part.bottom()-1 : part.top()-edge-1;
            if (gap>.4*height) break;
            // The partner stroke of an equals sign is not an operand.
            if (result.isEmpty() && part.width()>.8*bar.width() && part.width()>=4*part.height())
                return QRect{};
            result|=part;
            edge=upper ? result.top() : result.bottom();
        }
        return result;
    };
    const auto upper=operand(above,true),lower=operand(below,false);
    if (upper.isEmpty() || lower.isEmpty()) return {};
    const int up=bar.top()-upper.top(),down=lower.bottom()-bar.bottom();
    if (std::min(up,down)<.57*height || std::max(up,down)>2*std::min(up,down) ||
        std::abs(upper.center().x()-bar.center().x())>.28*bar.width() ||
        std::abs(lower.center().x()-bar.center().x())>.28*bar.width()) return {};
    const QRect column=upper|bar|lower;
    if (column.height()<1.6*height) return {};
    // Keep out connected text and strokes crossing the proposed cut.
    for (const auto &box : ink)
        if (column.adjusted(2,0,-2,0).intersects(box) && !column.contains(box)) return {};
    return column;
}

QRect inContext(const QImage &gray, const QVector<QRect> &ink, const QVector<OcrWord> &words,
                QRect column, QRect bar, int height)
{
    // Require a neighbouring prose boundary. Leave whole display lines
    // to the standalone engine, even when it abstained on a long formula.
    static const QRegularExpression prose(
        R"(^[([]?(?:\p{L}{3,}|[иао]|if|or|is|of|by|in|to|on|at|as|an|i\.e\.)[,.:;!?]?$)");
    static const QRegularExpression function(
        R"(^[([]?(?:(?:arc)?(?:sin|cos|tan|cot|ctg|tg)|lim|exp|log|sup|max|min)\p{L}?$)",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression number(R"(^\d{1,2}[.)]$)");
    const int y=bar.center().y();
    int left=column.left()-14*height, right=column.right()+14*height;
    bool text=false;
    for (const auto &word : words) {
        auto b=word.bounds;
        if (word.confidence<55 || std::abs(b.center().y()-y)>.62*height ||
            b.right()<left || b.left()>right || b.height()>1.8*height) continue;
        bool boundary=false;
        if (prose.match(word.text).hasMatch() && !function.match(word.text).hasMatch()) {
            // A short, weak word can also be a damaged limit operator.
            boundary=word.text.size()>4 || word.confidence>=85;
        } else if (const auto split=attachedProse(gray,word)) {
            b=split->prefix.bounds;
            boundary=true;
        } else if (!number.match(word.text).hasMatch()) continue;
        // Keep the number next to the preceding exercise heading.
        if (b.right()<column.left()) left=std::max(left,b.right()+1);
        else if (b.left()>column.right()) right=std::min(right,b.left()-1);
        else continue;
        text|=boundary;
    }
    if (!text) return {};

    QVector<QRect> before,after;
    for (const auto &box : ink) {
        if (box.left()<left || box.right()>right || std::abs(box.center().y()-y)>1.17*height ||
            box.top()<y-1.7*height || box.bottom()>y+1.7*height) continue;
        if (box.right()<column.left()) before.append(box);
        if (box.left()>column.right()) after.append(box);
    }
    // Work outwards from the rule so that a prime or a closing bracket
    // between the variable and the fraction stays with the same crop.
    std::ranges::sort(before,std::greater{},&QRect::right);
    std::ranges::sort(after,{},&QRect::left);
    for (const auto &b : before) {
        if (column.left()-b.right()-1>1.16*height) break;
        column|=b;
    }
    for (const auto &b : after) {
        if (b.left()-column.right()-1>1.16*height) break;
        // Text OCR can split the first letter off the next word. A
        // detached punctuation mark still belongs to the formula.
        if (right-b.right()<.16*height && b.left()-column.right()>.5*height &&
            b.height()>.5*height) break;
        column|=b;
    }
    if (column.width()>17*height || std::min(column.left()-left,right-column.right())>1.8*height)
        return {};
    const auto box=column.adjusted(-2,-2,2,2)&gray.rect();
    for (const auto &word : words) {
        if (!box.intersects(word.bounds)) continue;
        if (word.reviewed || word.layoutBlock || word.text!=word.originalText) return {};
        // A word such as "to" may share a tall OCR token with the
        // fraction itself. Avoid interpreting it as a product.
        if (word.bounds.intersects(bar) && word.confidence>=80 &&
            word.bounds.left()<bar.left()-height && prose.match(word.text).hasMatch() &&
            !function.match(word.text).hasMatch()) return {};
    }
    return box;
}

QVector<Band> inkBands(const QVector<int> &projection, int threshold, int gap)
{
    QVector<Band> bands;
    for (int i=0; i<projection.size(); ++i) {
        if (projection[i]<threshold) continue;
        if (bands.isEmpty() || i-bands.back().second>gap+1) bands.append(Band{i,i});
        else bands.back().second=i;
    }
    return bands;
}

// A raised fraction's numerator and rule can form a separate band, with
// the denominator on the main row. Verify an actual column spanning the
// gap before admitting a whole neighbouring line of normal type height.
bool crossesFraction(const QImage &gray, QRect area, int upperEnd, int lowerStart, int height)
{
    if (qint64(area.width())*area.height()>8000000) return false;
    const auto parts=inkComponents(gray,area,175);
    for (const auto &bar : parts) {
        if (bar.bottom()>upperEnd || upperEnd-bar.bottom()>.18*height ||
            bar.width()<.55*height || bar.width()>3*height || bar.width()<4*bar.height()) continue;
        const auto column=fractionColumn(parts,bar,height);
        if (!column.isEmpty() && column.bottom()>=lowerStart) return true;
    }
    return false;
}

QRect displayBody(const QImage &gray, QRect box, const QVector<OcrWord> &words, int height)
{
    // Text OCR often splits a display over several baselines. Look for
    // continuous prose within the ink band irrespective of token order.
    static const QRegularExpression prose(QStringLiteral(R"(^\p{L}{4,}[,.:;!?]?$)"));
    static const QRegularExpression connective(
        QStringLiteral("^(?:if|the|or|and|for|but|для|где|или|при)$"),QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression function(
        QStringLiteral("^(?:arc|sin|cos|tan|ctg|lim|exp|log|sup|max|min)"),QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression label(QStringLiteral(R"(^\((?:[a-zA-Z]|\d{1,3}|[IVX]{2,6})\)[.,]?$)"));
    int count=0;
    QVector<const OcrWord *> edges;
    for (const auto &word : words) {
        if (!word.bounds.intersects(box)) continue;
        if (word.reviewed || word.text!=word.originalText || word.layoutBlock) return {};
        if (!box.contains(word.bounds.center())) continue;
        if (std::abs(word.bounds.left()-box.left())<=.12*height) {
            if (const auto split=attachedProse(gray,word); split && !split->indexed &&
                (split->printedAssignment || word.text.contains('='))) {
                box.setLeft(split->variable.left());
                continue;
            }
        }
        if (word.confidence>=80 && connective.match(word.text).hasMatch()) return {};
        if (word.confidence>=15 && prose.match(word.text).hasMatch() && !function.match(word.text).hasMatch()
            && (word.confidence>=65 || ++count>=2)) return {};
        if ((word.bounds.height()<.70*box.height() || (word.confidence>=80 && label.match(word.text).hasMatch())) &&
            (word.bounds.left()<box.left()+2*height || word.bounds.right()>box.right()-2*height))
            edges.append(&word);
    }
    // Preserve a separate equation or exercise number as native text.
    // The label may itself occupy three OCR tokens, e.g. '(' '4' ')'.
    std::ranges::sort(edges,{},[](const auto *w){return w->bounds.left();});
    for (bool leading : {true,false}) {
        QString text;
        QRect number;
        for (int j=0; j<3 && j<edges.size(); ++j) {
            const auto &word=*edges[leading ? j : edges.size()-1-j];
            text=leading ? text+word.text : word.text+text;
            number |= word.bounds;
            if (!label.match(text).hasMatch()) continue;
            // The only short token can be on the opposite edge.
            // Check the margin before cutting anything from the row.
            const int margin=leading ? number.left()-box.left() : box.right()-number.right();
            if (std::abs(margin)>=.18*height || number.width()>2.4*height) break;
            // On a single row the number can be as tall as the formula.
            // Require a separate, confident token and a wider clear gap.
            const bool tall=number.height()>.70*box.height();
            if (tall && (j || word.confidence<80 || number.height()>1.65*height)) break;
            auto body=box;
            if (leading) body.setLeft(number.right()+1);
            else body.setRight(number.left()-1);
            body=inkBox(gray,body);
            if (body.isEmpty()) return {};
            const int gap=leading ? body.left()-number.right()-1 : number.left()-body.right()-1;
            // A short trailing "(x)" beside a function is its argument.
            // A letter used as an equation label needs a clear margin.
            const bool argument=!leading && text.size()>=3 && text[1].isLetter();
            if (gap>=(argument ? .7 : tall ? .55 : .36)*height) box=body;
            break;
        }
    }
    return box;
}
}

QRect printedEquals(const QVector<QRect> &glyphs, QRect area, int height, const QImage &gray)
{
    QVector<QRect> bars;
    for (const auto &b : glyphs) {
        if (!area.contains(b.center()) || b.width()<.55*height ||
            b.width()>1.6*height) continue;
        // A little bleed can join the two strokes. Only accept two
        // distinct bands of near-full horizontal coverage.
        if (!gray.isNull() && b.width()>=1.8*b.height() && b.height()>=.2*b.width()) {
            int bands=0;
            bool inside=false;
            for (int y=b.top();y<=b.bottom();++y) {
                const auto row=gray.constScanLine(y);
                const int width=std::count_if(row+b.left(),row+b.right()+1,[](uchar p){return p<165;});
                const bool dark=width>=.72*b.width();
                bands+=dark && !inside;
                inside=dark;
            }
            if (bands==2) return b;
        }
        if (b.width()<3*b.height()) continue;
        // A minus on the right can be enumerated between these bars.
        for (const auto &other : bars)
            if (std::abs(b.left()-other.left())<=.18*height &&
                std::abs(b.right()-other.right())<=.18*height &&
                std::abs(b.top()-other.top())<=.5*height && !b.intersects(other)) return b|other;
        bars.append(b);
    }
    return {};
}

bool plausiblePageFallback(const QImage &gray, const OcrWord &reading, int words)
{
    const auto box=reading.bounds;
    if (gray.format()!=QImage::Format_Grayscale8 || !box.isValid() || !gray.rect().contains(box)) return false;

    // Check both sides of each cut. Ink touching the inside of a tight
    // box is normal. Strokes continuing through the edge indicate that
    // a glyph, a stacked expression or a diagram has been sliced in two.
    const int limit=std::max(2,box.height()/10);
    for (int x : {box.left(),box.right()+1}) {
        if (!x || x==gray.width()) continue;
        int crosses=0;
        for (int y=box.top(); y<=box.bottom(); ++y) {
            const auto *pixels=gray.constScanLine(y);
            if (pixels[x-1]<175 && pixels[x]<175 && ++crosses>limit) return false;
        }
    }
    for (int y : {box.top(),box.bottom()+1}) {
        if (!y || y==gray.height()) continue;
        const auto *above=gray.constScanLine(y-1);
        const auto *below=gray.constScanLine(y);
        int crosses=0;
        for (int x=box.left(); x<=box.right(); ++x)
            if (above[x]<175 && below[x]<175 && ++crosses>limit) return false;
    }
    if (qint64(box.width())*box.height()>8000000) return false;
    const auto parts=inkComponents(gray,box,175);
    if (parts.isEmpty() || !completeFallbackExpression(reading.text,parts.size(),words)) return false;

    QRect ink;
    for (const auto &part : parts) ink|=part;
    // Two distant pieces of adjacent rows have no shared math axis.
    const auto middle=ink.adjusted(0,ink.height()/3,0,-ink.height()/3);
    if (std::ranges::none_of(parts,[&](QRect p){return p.intersects(middle);})) return false;
    if (reading.text.contains('/')) {
        // An italic l amid prose can look like a division slash. Check
        // for a rising stroke with visible operands on both sides.
        const auto slash=[&](QRect part) {
            if (part.height()<.45*ink.height() || part.width()<.22*part.height() ||
                part.width()>part.height() || part.left()<=ink.left() || part.right()>=ink.right())
                return false;
            const auto center=[&](int y) {
                const auto row=gray.constScanLine(y);
                int sum=0, count=0;
                for (int x=part.left(); x<=part.right(); ++x) if (row[x]<175) {
                    sum+=x-part.left();
                    ++count;
                }
                return count ? double(sum)/count : -1.;
            };
            const auto top=center(part.top()+part.height()/6);
            const auto bottom=center(part.bottom()-part.height()/6);
            return bottom>=0 && top-bottom>=.19*part.height();
        };
        if (std::ranges::none_of(parts,slash)) return false;
    }

    // Text OCR sometimes splits a line into "f(x)" and "= 0". The
    // fallback can invent a convincing operand on the missing side.
    // Check where the two bars actually start or end on the scan.
    const int height=std::max(5,qRound(.8*ink.height()));
    for (const bool left : {true,false}) {
        auto edge=ink;
        if (left) edge.setWidth(height);
        else edge.setLeft(ink.right()-height+1);
        const auto sign=printedEquals(parts,edge,height,gray);
        if (sign.isEmpty()) continue;
        const int room=left ? sign.left()-ink.left() : ink.right()-sign.right();
        if (room<.14*height) return false;
    }
    return true;
}

QList<QRect> pageDisplayCandidates(const QImage &gray, const QVector<OcrWord> &words, std::stop_token stop)
{
    if (gray.isNull() || gray.format()!=QImage::Format_Grayscale8 || stop.stop_requested()) return {};
    const int height=wordHeight(gray,words);
    if (!height) return {};

    // Ignore dark binding edges. A narrow isolated row above or below
    // a large row can supply the numerator, denominator or limits.
    const int margin=gray.width()/28;
    QVector<int> rows(gray.height());
    for (int y=0;y<gray.height();++y) {
        if (stop.stop_requested()) return {};
        const auto *pixels=gray.constScanLine(y);
        for (int x=margin;x<gray.width()-margin;++x) rows[y]+=pixels[x]<175;
    }
    const auto bands=inkBands(rows,std::max(2,height/10),height/5);
    QList<QRect> result, singleRows;
    for (int i=0; i<bands.size(); ++i) {
        if (stop.stop_requested()) return {};
        auto [top,bottom]=bands[i];
        if (bottom-top+1<.78*height || bottom-top+1>7.5*height) continue;
        if (i && top-bands[i-1].second-1<=.62*height) {
            const auto [start,end]=bands[i-1];
            const int size=end-start+1;
            if (size<.78*height || (size<=1.25*height && bottom-top+1>=1.8*height &&
                crossesFraction(gray,{margin,start,gray.width()-2*margin,bottom-start+1},end,top,height)))
                top=start;
        }
        if (i+1<bands.size() && bands[i+1].first-bottom-1<=.58*height &&
            bands[i+1].second-bands[i+1].first+1<.78*height) bottom=bands[i+1].second;
        top=std::max(0,top-3);
        bottom=std::min(gray.height()-1,bottom+3);
        QVector<int> cols(gray.width());
        for (int y=top; y<=bottom; ++y) {
            const auto *pixels=gray.constScanLine(y);
            for (int x=margin; x<gray.width()-margin; ++x) cols[x]+=pixels[x]<175;
        }
        for (const auto &[left,right] : inkBands(cols,1,qRound(1.35*height))) {
            if (right-left+1<2.4*height) continue;
            const auto ink=inkBox(gray,QRect(QPoint(left,top),QPoint(right,bottom)));
            if (ink.width()<.90*ink.height()) continue;
            const auto box=displayBody(gray,ink,words,height);
            if (box.width()<2.4*height) continue;
            const auto crop=box.adjusted(-2,-2,2,2) & gray.rect();
            if (box.height()<1.53*height) {
                // Long isolated equations can be only one text line high.
                // Do not feed ordinary prose to the formula reader. Look
                // for both strokes and room for operands on each side.
                if (singleRows.size()>=32 || box.width()<5*height || box.height()<.78*height ||
                    qint64(box.width())*box.height()>8000000) continue;
                const auto sign=printedEquals(inkComponents(gray,box,175),box,height,gray);
                if (!sign.isEmpty() && std::min(sign.left()-box.left(),box.right()-sign.right())>=.38*height)
                    singleRows.append(crop);
                continue;
            }
            result.append(crop);
            if (result.size()>=32) return result;
        }
    }
    // Reserve the budget for stacked equations first, including any
    // nearby limits the main band could have left out.
    result.append(singleRows.mid(0,32-result.size()));
    return result;
}

QVector<FractionWindow> pageInlineFractions(const QImage &gray, const QVector<OcrWord> &words,
                                             std::stop_token stop)
{
    if (gray.isNull() || gray.format()!=QImage::Format_Grayscale8 || stop.stop_requested()) return {};
    const int height=wordHeight(gray,words);
    if (!height || height>180 || gray.width()>8000000/(6*height)) return {};
    // Overlapping strips bound the space for connected-component labels.
    // Visit each bar only once while retaining both operand rows.
    const int step=std::min(10*height,8000000/gray.width()-4*height);
    QVector<FractionWindow> result;
    QRegion covered;
    for (int y=0;y<gray.height();y+=step) {
        const auto band=QRect(0,y-2*height,gray.width(),step+4*height) & gray.rect();
        const auto ink=inkComponents(gray,band,171);
        for (auto bar : ink) {
            if (stop.stop_requested()) return {};
            if (bar.center().y()<y || bar.center().y()>=y+step || covered.intersects(bar) ||
                bar.width()<.74*height || bar.width()>9*height || bar.width()<4*bar.height() ||
                bar.height()>.30*height) continue;
            const auto stack=fractionColumn(ink,bar,height);
            if (stack.isEmpty()) continue;
            const auto bounds=inContext(gray,ink,words,stack,bar,height);
            if (bounds.isEmpty() || covered.intersects(bounds)) continue;
            result.append({bounds,bar});
            covered|=bounds;
            if (result.size()>=24) return result;
        }
    }
    return result;
}

QVector<QRegion> PageEquations::inlineWindows(const QVector<QRegion> &primary) const
{
    if (fineWindows.isEmpty()) return primary;
    QVector<QRegion> first, extra;
    for (auto fine : fineWindows) {
        const auto box=fine.boundingRect();
        const auto outer=box.adjusted(-2,-2,2,2);
        QVector<QRect> terms;
        for (const auto &part : primary) {
            const auto b=part.boundingRect();
            if (!box.intersects(b)) continue;
            // Padding from two different rasterizations can overlap an
            // adjacent line by a few pixels. Preserve the existing crop
            // and mask the shared strip in the additional source crop.
            if ((box&b).height()<=.16*std::min(b.height(),box.height()))
                fine-=part;
            else if (b.width()<.58*box.width() && outer.contains(b))
                terms.append(b);
        }
        // Prefer a complete equation when the page resolution lost a
        // faint equals sign and left a crop on just one side of it.
        if (!terms.isEmpty() && box.width()>=3*box.height() && box.height()>=9 && box.height()<=90) {
            const QRect area(box.topLeft()*2,box.size()*2);
            const auto sign=printedEquals(inkComponents(detail,area,175),area,qRound(.66*area.height()),detail);
            if (!sign.isEmpty() && sign.left()-area.left()>=area.height() &&
                area.right()-sign.right()>=area.height() && std::ranges::any_of(terms,[&](QRect b){
                    return 2*b.right()+1<sign.left() || 2*b.left()>sign.right();
                })) {
                first.append(fine);
                continue;
            }
        }
        extra.append(fine);
    }
    return first+primary+extra;
}

PageEquations pageEquations(const QImage &gray, const QVector<OcrWord> &words,
                            const OcrOptions &options, bool displays, bool fractions, std::stop_token stop)
{
    PageEquations result;
    if ((!displays && !fractions) || gray.isNull() || stop.stop_requested()) return result;
    auto scan=[&](const QImage &image, const QVector<OcrWord> &text) {
        if (displays) result.displays=pageDisplayCandidates(image,text,stop);
        if (fractions) result.fractions=pageInlineFractions(image,text,stop);
    };
    // At low resolution one row of type can be shorter than a fraction
    // rule is wide. Detect the entire row before reserving any of its
    // parts for inline OCR. Preserve the original text and its protections.
    if (options.inlineDetail && options.inlineOriginal.size()==gray.size()) {
        const int height=wordHeight(gray,words);
        if (height && height<=18) {
            const auto high=options.inlineDetail(stop);
            if (high.size()==gray.size()*2 && high.format()==QImage::Format_Grayscale8) {
                auto scaled=words;
                for (auto &word : scaled)
                    word.bounds=QRect(word.bounds.topLeft()*2,word.bounds.size()*2);
                scan(high,scaled);
                const auto pageBox=[](QRect b) {
                    // Both ends are inclusive. Rounding the width instead
                    // would drop a final column after an odd left edge.
                    return QRect(QPoint(b.left()/2,b.top()/2),QPoint(b.right()/2,b.bottom()/2));
                };
                for (auto &box : result.displays) box=pageBox(box);
                for (auto &part : result.fractions) {
                    part.bounds=pageBox(part.bounds);
                    part.rule=pageBox(part.rule);
                }
                if (fractions) {
                    for (const auto &window : pageFormulaWindows(high,scaled,stop)) {
                        QRegion mapped;
                        for (auto part : window) mapped|=pageBox(part);
                        if (!mapped.isEmpty()) result.fineWindows.append(mapped);
                    }
                }
                result.detail=high;
                return result;
            }
        }
    }
    scan(gray,words);
    return result;
}
}
