#include "formulagrowth.h"
#include "inlineexpression.h"
#include "pageformulas.h"
#include "nestedformula.h"
#include "compactassignment.h"
#include "formulatext.h"

#include <QRegion>
#include <QSet>
#include <QUuid>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>

namespace yagf::processing {
namespace {
using core::ImageRegion;

bool isFormula(const ImageRegion &region)
{
    return !region.notText && region.content == "math";
}

bool canDonate(const ImageRegion &region)
{
    return !region.notText && (region.content.isEmpty() || region.content == "text");
}

int gap(int a, int b, int c, int d)
{
    return std::max({0, a - d - 1, c - b - 1});
}

double distance(const QRect &a, const QRect &b)
{
    return std::hypot(gap(a.left(), a.right(), b.left(), b.right()),
                      gap(a.top(), a.bottom(), b.top(), b.bottom()));
}

struct Glyph {
    QRect box;
    int ink;
};

struct Neighborhood {
    QVector<Glyph> glyphs;
    int threshold;
};

Neighborhood components(const QImage &gray, const QRect &roi, int threshold = -1, cv::Mat *labelMap = nullptr)
{
    const cv::Mat pixels(roi.height(), roi.width(), CV_8UC1,
        const_cast<uchar *>(gray.constScanLine(roi.top()) + roi.left()), gray.bytesPerLine());
    cv::Mat mask, labels, stats, centers;
    if (threshold<0) {
        const auto otsu = cv::threshold(pixels, mask, 0, 255, cv::THRESH_BINARY_INV | cv::THRESH_OTSU);
        threshold = std::clamp(qRound(otsu), 60, 200);
    }
    Neighborhood data{{}, threshold};
    cv::threshold(pixels, mask, data.threshold, 255, cv::THRESH_BINARY_INV);
    const int count = cv::connectedComponentsWithStats(mask, labels, stats, centers);
    if (count > 3501) return data;
    if (labelMap) *labelMap = labels;
    for (int i = 1; i < count; ++i) {
        const int *s = stats.ptr<int>(i);
        data.glyphs.append({QRect(roi.x()+s[cv::CC_STAT_LEFT], roi.y()+s[cv::CC_STAT_TOP],
                                  s[cv::CC_STAT_WIDTH], s[cv::CC_STAT_HEIGHT]), s[cv::CC_STAT_AREA]});
    }
    return data;
}

// Look for aligned body letters or a base letter for an accent. Smaller
// adjoining pieces of a limit (e.g. i=1) can still form their own short run.
bool belongsToLine(const QRect &box, const QVector<Glyph> &glyphs, const QRect &formula,
                   double scale, const QVector<QRect> &fractionBars)
{
    // A numerator can itself resemble a short line of prose. Give neighbors
    // sharing a supported fraction bar a chance to attach as one expression.
    auto overBar = [scale](const QRect &glyph, const QRect &bar) {
        return glyph.left() >= bar.left()-1 && glyph.right() <= bar.right()+1 &&
            gap(glyph.top(),glyph.bottom(),bar.top(),bar.bottom()) < 0.55*scale;
    };
    int aligned = 0;
    for (const auto &glyph : glyphs) {
        const auto &other = glyph.box;
        if (other == box || formula.contains(other.center()) || other.height() < 0.65 * scale) continue;
        const int dx = gap(box.left(), box.right(), other.left(), other.right());
        if (dx > 1.6 * scale) continue;
        if (other.height() > 1.8 * box.height() && other.top() > box.bottom() &&
            other.top() - box.bottom() <= 0.36 * other.height() &&
            other.left()-1 <= box.center().x() && box.center().x() <= other.right()+1) return true;
        if (dx <= scale && std::abs(other.bottom()-box.bottom()) <= 0.23 * scale) {
            if (std::ranges::any_of(fractionBars, [&](const QRect &bar) {
                    return overBar(box,bar) && overBar(other,bar);
                })) continue;
            if (++aligned >= 2 || dx <= 0.32 * scale) return true;
        }
    }
    return false;
}

bool hasInk(const QImage &gray, const QRegion &area, int threshold)
{
    for (const auto &rect : area.intersected(gray.rect())) {
        for (int y = rect.top(); y <= rect.bottom(); ++y) {
            const auto *row = gray.constScanLine(y);
            if (std::any_of(row+rect.left(), row+rect.right()+1,
                            [threshold](uchar pixel) { return pixel <= threshold; })) return true;
        }
    }
    return false;
}

// Rectangular OCR crops require transferring a whole edge strip. Check even
// the part of that strip far outside the local symbol search before trimming.
QRect trimDonor(const QImage &gray, const QRect &donor, const QRect &grown, int threshold)
{
    const auto shared = donor.intersected(grown);
    QRect best;
    for (QRect kept : {QRect(donor.topLeft(), QPoint(donor.right(), shared.top()-1)),
                       QRect(QPoint(donor.left(), shared.bottom()+1), donor.bottomRight()),
                       QRect(donor.topLeft(), QPoint(shared.left()-1, donor.bottom())),
                       QRect(QPoint(shared.right()+1, donor.top()), donor.bottomRight())}) {
        if (kept.width() < 1 || kept.height() < 1 ||
            qint64(kept.width()) * kept.height() <= qint64(best.width()) * best.height()) continue;
        if (!hasInk(gray, QRegion(donor).subtracted(kept).subtracted(grown), threshold)) best = kept;
    }
    return best;
}

void growOne(const QImage &gray, QVector<ImageRegion> &blocks, int index, std::stop_token stop, bool largeOperator = false)
{
    const QRect original = blocks[index].bounds;
    if (!gray.rect().contains(original) || original.isEmpty()) return;
    const int margin = std::clamp(original.height() * 2, 16, 240);
    const QRect roi = original.adjusted(-margin,-margin,margin,margin).intersected(gray.rect());
    // Keep component labelling and the local proximity graph bounded on
    // accidental full-page selections and heavily speckled scans.
    if (qint64(roi.width()) * roi.height() > 8000000) return;
    const auto [glyphs, threshold] = components(gray, roi);
    if (glyphs.isEmpty() || stop.stop_requested()) return;

    QVector<int> seeds, heights, competitors;
    QVector<bool> allowed(glyphs.size(), false);
    for (int i = 0; i < glyphs.size(); ++i) {
        const auto &g = glyphs[i];
        if (original.contains(g.box) && g.ink >= 3) {
            seeds.append(i);
            if (g.box.height() >= 4 && g.box.width() < 5*g.box.height()) heights.append(g.box.height());
        } else {
            for (int b = 0; b < blocks.size(); ++b) {
                if (b != index && isFormula(blocks[b]) && blocks[b].bounds.contains(g.box.center())) {
                    competitors.append(i);
                    break;
                }
            }
        }
    }
    if (seeds.isEmpty() || heights.isEmpty()) return;
    auto mid = heights.begin()+heights.size()/2;
    std::nth_element(heights.begin(), mid, heights.end());
    const double scale = *mid;
    QVector<QRect> fractionBars;
    for (int seed : seeds) {
        const auto &bar = glyphs[seed].box;
        if (bar.width() < 1.25*scale || bar.width() < 5*bar.height() ||
            bar.height() > 0.3*scale) continue;
        // Require a body-sized glyph stacked with the rule. This rules out
        // the two strokes of a standalone equals sign.
        if (std::ranges::any_of(seeds, [&](int j) {
                const auto &g = glyphs[j].box;
                return g.height() >= 0.55*scale && g.center().x() >= bar.left() &&
                    g.center().x() <= bar.right() && (g.top() > bar.bottom() || g.bottom() < bar.top()) &&
                    distance(g,bar) <= 0.7*scale;
            })) fractionBars.append(bar);
    }
    const double minAnchorInk = std::max(2.0, scale*scale*0.008);
    QVector<double> rivalDistance(glyphs.size(), std::numeric_limits<double>::infinity());
    // Keep a halo of measured pixels around the search. A component touching
    // an internal ROI edge may continue beyond the labelled neighborhood.
    const QRect measured = roi.adjusted(roi.left() > 0, roi.top() > 0,
        -(roi.right() < gray.width()-1), -(roi.bottom() < gray.height()-1));
    const QRect search = original.adjusted(-qCeil(1.1*scale), -qCeil(1.25*scale),
                                           qCeil(1.1*scale), qCeil(1.25*scale)).intersected(measured);
    for (int i = 0; i < glyphs.size(); ++i) {
        if (stop.stop_requested()) return;
        const auto &g = glyphs[i];
        if (original.contains(g.box) || !search.contains(g.box) ||
            g.box.height() > 1.35*scale || g.box.width() > 1.6*scale) continue;
        const bool limit = largeOperator && g.box.height() <= 0.65 * original.height() &&
            (g.box.center().y() < original.top() || g.box.center().y() > original.bottom()) &&
            gap(g.box.left(),g.box.right(),original.left(),original.right()) <= 0.35 * original.height();
        if (std::ranges::any_of(blocks, [&](const auto &b) {
                return &b != &blocks.at(index) && !canDonate(b) && b.bounds.intersects(g.box);
            }) || (!limit && belongsToLine(g.box, glyphs, original, scale, fractionBars))) continue;
        for (int j : competitors) rivalDistance[i] = std::min(rivalDistance[i],distance(glyphs[j].box,g.box)/scale);
        allowed[i] = true;
    }

    // Greedily attach the cheapest reachable glyph. Aligned scripts get a
    // lower cost; each hop spends some of the original seed's distance budget.
    using Edge = std::pair<double,int>;
    std::priority_queue<Edge,std::vector<Edge>,std::greater<Edge>> frontier;
    QVector<double> cost(glyphs.size(), std::numeric_limits<double>::infinity());
    QVector<bool> claimed(glyphs.size(), false);
    auto offer = [&](int anchor, double previous) {
        const auto &a = glyphs[anchor].box;
        for (int i = 0; i < glyphs.size(); ++i) {
            if (!allowed[i] || claimed[i]) continue;
            const auto &b = glyphs[i].box;
            const double d = distance(a,b) / scale;
            // A detached dot or broken stroke may follow a nearby glyph,
            // but it cannot bridge the gap to another symbol.
            if (glyphs[i].ink < minAnchorInk && d > 0.18) continue;
            const bool stacked = gap(a.left(),a.right(),b.left(),b.right()) <= 0.18*scale;
            const double score = previous + d + (stacked ? 0.10 : 0.24);
            if (d > 0.80 || score > 1.35 || score >= cost[i]) continue;
            // Ties between adjacent equations are too ambiguous to transfer.
            if (rivalDistance[i] <= score + 0.08) continue;
            cost[i] = score;
            frontier.emplace(score,i);
        }
    };
    for (int seed : seeds) {
        if (stop.stop_requested()) return;
        offer(seed,0);
    }
    QVector<int> ordered;
    while (!frontier.empty() && !stop.stop_requested()) {
        auto [score,i] = frontier.top();
        frontier.pop();
        if (claimed[i]) continue;
        claimed[i] = true;
        ordered.append(i);
        if (glyphs[i].ink >= minAnchorInk) offer(i,score);
    }
    if (ordered.isEmpty() || stop.stop_requested()) return;

    auto apply = [&](const QRect &grown) {
        if (grown == blocks[index].bounds) return true;
        for (int i = 0; i < glyphs.size(); ++i) {
            const auto &box = glyphs[i].box;
            if (grown.intersected(box) != original.intersected(box) &&
                (!claimed[i] || !grown.contains(box))) return false;
        }
        QVector<std::pair<int,QRect>> trims;
        for (int b = 0; b < blocks.size(); ++b) {
            if (b == index || !blocks[b].bounds.intersects(grown)) continue;
            if (!blocks[b].parts.isEmpty() || !canDonate(blocks[b]) || original.intersects(blocks[b].bounds)) return false;
            if (grown.contains(blocks[b].bounds) && std::ranges::any_of(ordered, [&](int i) {
                    return blocks[b].bounds.contains(glyphs[i].box.center());
                })) {
                trims.append({b,QRect{}}); // Every glyph in this little block moved to the formula.
                continue;
            }
            const auto kept = trimDonor(gray,blocks[b].bounds,grown,threshold);
            if (kept.isEmpty()) return false;
            trims.append({b,kept});
        }
        auto resize = [&](int b, const QRect &box) {
            blocks[b].bounds = box;
            blocks[b].autoDetected = false;
            blocks[b].detectedLabel.clear();
            blocks[b].detectionScore = -1;
        };
        for (const auto &[b,kept] : trims) resize(b,kept);
        resize(index,grown);
        return true;
    };
    QRect combined = original;
    for (int i : ordered) combined |= glyphs[i].box;
    if (!apply(combined)) {
        for (int i : ordered) {
            if (stop.stop_requested()) return;
            apply(blocks[index].bounds.united(glyphs[i].box));
        }
    }
}
} // namespace

QVector<QRect> boundedIntegralSigns(const QImage &gray, QRect candidate)
{
    if (gray.format() != QImage::Format_Grayscale8 || candidate.height() < 8) return {};
    const int halo = std::clamp(2 * candidate.height(), 24, 160);
    const int side = std::max(8,halo/4);
    const QRect roi = candidate.adjusted(-side, -halo, side, halo).intersected(gray.rect());
    if (roi.isEmpty() || qint64(roi.width()) * roi.height() > 1000000) return {};
    const auto [glyphs, threshold] = components(gray, roi);
    QVector<QRect> signs;
    for (const auto &glyph : glyphs) {
        const QRect op = glyph.box;
        const int h = op.height(), w = op.width();
        if (!candidate.contains(op.center()) || h < 16 || w < 4 || h < 2*w || h > 9*w) continue;
        // An integral has opposing hooks. Compare each end to the nearby
        // stem so this also works with slanted type and residual page skew.
        const auto inkSpan = [&](int first, int last) {
            int left = w, right = -1;
            for (int y = first; y <= last; ++y) {
                const auto *row = gray.constScanLine(op.y()+y) + op.x();
                for (int x = 0; x < w; ++x) if (row[x] <= threshold) {
                    left = std::min(left,x); right = std::max(right,x);
                }
            }
            return std::pair(left,right);
        };
        const auto top = inkSpan(0,h/5), upperStem = inkSpan(h/4,h/3);
        const auto bottom = inkSpan(h-1-h/5,h-1), lowerStem = inkSpan(2*h/3,3*h/4);
        const int hook = std::max(2,w/4);
        if (top.second-upperStem.second < hook || lowerStem.first-bottom.first < hook ||
            upperStem.second-upperStem.first+1 > .65*w || lowerStem.second-lowerStem.first+1 > .65*w) continue;
        QRect upper, lower;
        for (const auto &piece : glyphs) {
            const QRect b = piece.box;
            if (piece.ink < 3 || b.height() < 2 || b.height() > .55*h || b.width() > .85*h ||
                std::abs(b.center().x()-op.center().x()) > .48*h ||
                gap(b.left(),b.right(),op.left(),op.right()) > .22*h) continue;
            const bool above = b.bottom() < op.top() && op.top()-b.bottom() <= .42*h;
            const bool below = op.bottom() < b.top() && b.top()-op.bottom() <= .42*h;
            if ((!above && !below) || belongsToLine(b,glyphs,op,.45*h,{})) continue;
            if (above) upper |= b;
            else lower |= b;
        }
        if (upper.isValid() && lower.isValid()) signs.append(op | upper | lower);
    }
    return signs;
}

QRect growSymbolCrop(const QImage &gray, QRect seed, QRect window,
    const QVector<QRect> &protectedBoxes, bool largeOperator, std::stop_token stop)
{
    const int halo = std::clamp(seed.height()*2,16,240);
    const QRect roi = seed.adjusted(-halo,-halo,halo,halo).intersected(window).intersected(gray.rect());
    if (!roi.contains(seed)) return seed;
    QVector<ImageRegion> boxes{{"seed",seed.translated(-roi.topLeft()),{},false,"math"}};
    for (const auto &box : protectedBoxes) if (box.intersects(roi))
        boxes.append({{},box.translated(-roi.topLeft()),{},true,"picture"});
    growOne(gray.copy(roi),boxes,0,stop,largeOperator);
    return boxes[0].bounds.translated(roi.topLeft());
}

QVector<core::ImageRegion> growFormulaBlocks(const QImage &image,
    const QVector<core::ImageRegion> &blocks, std::stop_token stop, bool nestedOnly)
{
    auto result = blocks;
    const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    for (int i = 0; i < blocks.size() && !stop.stop_requested(); ++i) {
        const auto &child = blocks[i];
        if (!isFormula(child) || !child.parts.isEmpty() || isScannedFormula(child)) continue;
        const auto parent = std::ranges::find_if(blocks,[&](const auto &r){return core::containsFormula(r,child);});
        if (parent == blocks.end()) {
            if (!nestedOnly) growOne(gray,result,i,stop);
            continue;
        }
        // A nested line can lend the child its fraction column without
        // moving the parent or taking a rectangular strip from another line.
        const auto shape = inlineFormulaShape(gray,child.bounds,parent->bounds);
        const auto extra = shape - child.bounds;
        if (extra.isEmpty() || !(shape - parent->shape()).isEmpty()) continue;
        if (std::ranges::any_of(blocks,[&](const auto &r) {
                return &r != &*parent && &r != &child && r.shape().intersects(extra);
            })) continue;
        result[i].setShape(shape);
    }
    if (stop.stop_requested()) return blocks;
    for (qsizetype i = result.size(); i-- > 0;)
        if (result[i].bounds.isEmpty() && !blocks[i].bounds.isEmpty()) result.removeAt(i);
    return result;
}
// Estimate expression extents from fraction stacks and paired equals strokes.
// Tight groups of letters on either side are prose boundaries. Short,
// separated groups can be variables, signs, powers or a second fraction.
QVector<QRect> findInlineFormulaHints(const QImage &gray, QRect parent, std::stop_token stop)
{
    if (gray.format() != QImage::Format_Grayscale8 || !gray.rect().contains(parent) ||
        parent.isEmpty() || qint64(parent.width())*parent.height() > 8000000) return {};
    const auto data = components(gray, parent);
    QVector<int> heights;
    for (const auto &g : data.glyphs)
        if (g.box.height() >= 4 && g.box.width() <= g.box.height()*3) heights.append(g.box.height());
    if (heights.size() < 4) return {};
    auto middle = heights.begin()+heights.size()/2;
    std::nth_element(heights.begin(), middle, heights.end());
    const int em = *middle;
    QVector<QRect> hints;
    for (const auto &g : data.glyphs) {
        if (stop.stop_requested()) return {};
        QRect bar = g.box;
        if (bar.width() < std::max(6, em) || bar.width() > 12*em ||
            bar.height()*4 > bar.width() || bar.height() > std::max(2, em/3) ||
            g.ink < .55*bar.width()*bar.height()) continue;
        QRect above, below, equals;
        for (const auto &other : data.glyphs) {
            const QRect b = other.box;
            if (b == bar || b.left() < bar.left()-1 || b.right() > bar.right()+1) continue;
            const int dy = gap(bar.top(),bar.bottom(),b.top(),b.bottom());
            if (dy > .65*em || b.intersects(bar)) continue;
            if (b.top() > bar.bottom() && dy <= em/2 && std::abs(b.width()-bar.width()) <= bar.width()/6 &&
                b.height() <= bar.height()+1 && b.height()*4 <= b.width()) equals = b;
            if (b.height() < .45*em || b.height() > 1.8*em) continue;
            if (b.bottom() < bar.top()) above |= b;
            else below |= b;
        }
        QRect seed;
        if (!above.isEmpty() && !below.isEmpty()) seed = bar | above | below;
        else if (!equals.isEmpty()) seed = bar | equals;
        else continue;

        // Group glyphs by horizontal gaps at the operator's baseline. Joined
        // numerator/denominator projections are already part of the seed.
        QVector<QRect> glyphs;
        const int mid = bar.center().y();
        for (const auto &other : data.glyphs) {
            const auto b = other.box;
            if (b.bottom() < mid-em/2 || b.top() > mid+em/2 ||
                gap(b.left(),b.right(),bar.left(),bar.right()) > 10*em) continue;
            glyphs.append(b);
        }
        std::ranges::sort(glyphs, {}, &QRect::left);
        QVector<QRect> groups;
        for (const auto &b : glyphs) {
            if (groups.isEmpty() || b.left()-groups.last().right()-1 > std::max(1, em/4)) groups.append(b);
            else groups.last() |= b;
        }
        const auto extend = [&](const QRect &group) {
            if ((group.width() < .55*em && group.height() < .45*em) ||
                gap(seed.left(),seed.right(),group.left(),group.right()) > em ||
                (group.width() > 1.65*em && !group.intersects(bar))) return false;
            seed |= group;
            return true;
        };
        for (auto it = groups.crbegin(); it != groups.crend(); ++it)
            if (it->left() <= bar.right() && !extend(*it)) break;
        for (const auto &group : groups)
            if (group.right() >= bar.left() && !extend(group)) break;
        // Equals without an operand could be two short parallel rules.
        if (above.isEmpty() && seed.width() <= bar.width()+2) continue;
        for (qsizetype i = hints.size(); i-- > 0;)
            if (hints[i].intersects(seed)) seed |= hints.takeAt(i);
        hints.append(seed);
    }
    return hints;
}

// Inspect overlapping line bands in page coordinates. A recentered pass can
// see operands and limits that were cut off at the first window boundary.
QVector<QRect> paragraphFormulaWindows(const QImage &gray, QRect paragraph, std::stop_token stop)
{
    paragraph = paragraph.intersected(gray.rect());
    if (gray.format() != QImage::Format_Grayscale8 || paragraph.isEmpty() ||
        qint64(paragraph.width()) * paragraph.height() > 8000000) return {};
    const auto data = components(gray, paragraph);
    QVector<int> heights;
    for (const auto &glyph : data.glyphs)
        if (glyph.box.height() >= 4 && glyph.box.width() <= 3 * glyph.box.height())
            heights.append(glyph.box.height());
    if (heights.isEmpty()) return {};
    auto middle = heights.begin() + heights.size()/2;
    std::nth_element(heights.begin(), middle, heights.end());
    const int em = *middle;
    QVector<QRect> found;
    const auto include = [&](QRect hint) {
        for (auto &previous : found) {
            const QRect common = previous.intersected(hint);
            if (common.isEmpty()) continue;
            const auto area = [](QRect box) { return qint64(box.width()) * box.height(); };
            if (area(common) * 2 >= std::min(area(previous), area(hint))) {
                previous |= hint;
                return;
            }
        }
        found.append(hint);
    };
    const auto column = paragraph.adjusted(-em, -2*em, em, 2*em).intersected(gray.rect());
    for (int y = paragraph.top()-em; y <= paragraph.bottom() && !stop.stop_requested(); y += 3*em) {
        const auto band = QRect(column.left(), y, column.width(), 6*em).intersected(column);
        auto hints = findInlineFormulaHints(gray, band, stop);
        hints += boundedIntegralSigns(gray, band);
        for (auto hint : hints) {
            if (!paragraph.intersects(hint)) continue;
            if (hint.top() <= band.top()+1 || hint.bottom() >= band.bottom()-1) {
                const auto retry = hint.adjusted(-4*em,-3*em,4*em,3*em).intersected(column);
                for (const auto &other : findInlineFormulaHints(gray, retry, stop))
                    if (other.contains(hint.center())) hint |= other;
            }
            include(hint);
        }
    }
    std::stable_sort(found.begin(), found.end(), [](QRect a, QRect b) {
        return std::pair(a.top(), a.left()) < std::pair(b.top(), b.left());
    });
    return found;
}

QVector<QRect> inkComponents(const QImage &gray, QRect area, int threshold)
{
    area &= gray.rect();
    if (area.isEmpty() || gray.format() != QImage::Format_Grayscale8) return {};
    const auto data = components(gray, area, threshold);
    QVector<QRect> boxes;
    for (const auto &glyph : data.glyphs)
        if (glyph.ink >= 2) boxes.append(glyph.box);
    return boxes;
}

QRegion completeInlineStrokes(const QImage &gray, QRect box, bool expectScript)
{
    QRegion shape(box);
    if (gray.format()!=QImage::Format_Grayscale8 || !gray.rect().contains(box) ||
        box.height()<6 || box.width()<3 || (!expectScript && !hasInk(gray,shape-box.adjusted(1,1,-1,-1),175)))
        return shape;

    // A clipped script is often less than half the height of its base.
    // Reject strokes continuing outside the search window or mostly outside
    // the OCR box. In particular, never follow a rule across the page.
    const int margin=std::clamp(box.height()*2/5,3,48);
    const auto window=gray.rect().intersected(box.adjusted(-margin,-margin,expectScript ? 2*margin : margin,margin));
    cv::Mat labels;
    const auto data=components(gray,window,-1,&labels);
    // A clipped dot can be separated from its stem by white space. An
    // entire index can also fall just outside a tight single-letter box.
    // Only extend to a unique match. Do not copy its bounding rectangle.
    int detached=-1;
    if (expectScript && data.glyphs.size()<=24) {
        const double h=box.height();
        QVector<QRect> letters;
        for (const auto &g : data.glyphs)
            if (box.contains(g.box.center()) && g.box.height()>=.25*h) letters.append(g.box);
        std::ranges::sort(letters,{},&QRect::left);
        for (int i=0;i<data.glyphs.size();++i) {
            const auto &[r,ink]=data.glyphs[i];
            if (box.intersects(r) || ink<2 || !window.adjusted(1,1,-1,-1).contains(r)) continue;
            bool plausible=false;
            if (letters.size()==2) {
                const auto stem=letters.last();
                plausible=stem.width()<=.4*h && stem.height()<=.65*h &&
                    r.width()<=.23*h && r.height()<=.23*h &&
                    std::abs(r.center().x()-stem.center().x())<=.16*h &&
                    r.bottom()<stem.top() && r.bottom()>=stem.top()-.35*h;
            } else if (letters.size()==1) {
                const auto base=letters.first();
                const double shift=(r.center().y()-base.center().y())/h;
                plausible=base.height()>=.7*h && r.left()>base.right() &&
                    r.left()-base.right()<=.31*h && r.width()>=.12*h && r.width()<=.65*h &&
                    r.height()>=.28*h && r.height()<=.75*h &&
                    ((shift>=.26 && r.bottom()>base.bottom()) || (shift<=-.26 && r.top()<base.top()));
            }
            if (!plausible) continue;
            if (detached>=0) { detached=-1; break; }
            detached=i;
        }
    }
    for (int i=0; i<data.glyphs.size(); ++i) {
        const auto &[bounds,ink]=data.glyphs[i];
        if (box.contains(bounds) || !window.adjusted(1,1,-1,-1).contains(bounds)) continue;
        const int label=i+1;
        if (i!=detached) {
            if (!box.intersects(bounds) || ink<5) continue;
            const auto inside=bounds.intersected(box);
            const cv::Rect overlap(inside.x()-window.x(),inside.y()-window.y(),inside.width(),inside.height());
            const int kept=cv::countNonZero(labels(overlap)==label);
            if (kept<3 || kept*3<ink) continue;
        }
        // Only add runs of the crossing component. A rectangular extension
        // can also pick up detached pieces of the next word.
        for (const auto &strip : QRegion(bounds)-box) {
            for (int y=strip.top(); y<=strip.bottom(); ++y) {
                const auto *row=labels.ptr<int>(y-window.y());
                int x=strip.left();
                while (x<=strip.right()) {
                    if (row[x-window.x()]!=label) { ++x; continue; }
                    const int start=x;
                    while (x<=strip.right() && row[x-window.x()]==label) ++x;
                    shape+=QRect(start,y,x-start,1);
                }
            }
        }
    }
    return shape;
}

// A binding shadow can connect the top and bottom scan edges. The row
// projection then sees a single page-high line and splits it into vertical
// strips at every excluded block. Erase only the connected frame pixels
// from automatic detection, leaving the source and selected crops intact.
bool maskScanFrame(QImage &uncovered)
{
    const int w=uncovered.width(), h=uncovered.height();
    if (w<256 || h<256 || uncovered.format()!=QImage::Format_Grayscale8) return false;
    const cv::Mat gray(h,w,CV_8UC1,const_cast<uchar *>(uncovered.constBits()),uncovered.bytesPerLine());
    cv::Mat mask=gray<175;
    // Any component spanning the page must cross this row. Flood filling
    // here avoids a full page of integer labels for high-resolution scans.
    constexpr uchar visited=128, frame=64;
    bool found=false;
    const auto visit=[&](cv::Point seed) {
        if (mask.at<uchar>(seed)!=255) return;
        cv::Rect box;
        const int area=cv::floodFill(mask,seed,visited,&box,{},{},8);
        const bool margin=box.x<.05*w || box.x+box.width>.95*w;
        const bool binding=w>h && std::abs(box.x+.5*box.width-.5*w)<.10*w;
        const bool spans=box.height>=.90*h && area<=.18*w*h &&
            (box.width>=.80*w || (box.width<.20*w && (margin || binding)));
        // Deskewing can break a faint outer edge into parallel hairlines
        // and tiny, low-contrast fragments between them.
        const bool fragment=(box.x<w/50 || box.x+box.width>w-w/50) &&
            box.width<=std::max(2,w/500) &&
            (box.height>=5*box.width || (box.width<=2 && !cv::countNonZero(gray(box)<145)));
        if (spans || fragment) cv::floodFill(mask,seed,frame,nullptr,{},{},8);
        found |= spans;
    };
    for (int x=0;x<w;++x) visit({x,h/2});
    if (!found) return false;
    for (int y=0;y<h;++y) for (int dx=0;dx<w/50;++dx) {
        visit({dx,y});
        visit({w-1-dx,y});
    }
    cv::Mat(h,w,CV_8UC1,uncovered.bits(),uncovered.bytesPerLine()).setTo(255,mask==frame);
    return true;
}

QRect inkBox(const QImage &gray, QRect area)
{
    if (!area.isValid() || gray.format() != QImage::Format_Grayscale8) return {};
    area = area.intersected(gray.rect());
    int left = area.right() + 1, top = area.bottom() + 1, right = -1, bottom = -1;
    for (int y = area.top(); y <= area.bottom(); ++y) {
        const auto *line = gray.constScanLine(y);
        for (int x = area.left(); x <= area.right(); ++x) if (line[x] < 175) {
            left = std::min(x, left); right = std::max(x, right);
            top = std::min(y, top); bottom = y;
        }
    }
    return right < left ? QRect{} : QRect(QPoint(left, top), QPoint(right, bottom));
}

// Look beyond the row break only in the columns belonging to a fraction.
// A prose line just above the expression must stay out of the formula image.
QRegion inlineFormulaShape(const QImage &gray, QRect seed, QRect window,
                           const QVector<core::OcrWord> &words)
{
    window &= gray.rect();
    if (gray.format() != QImage::Format_Grayscale8 || !window.contains(seed) || seed.height() < 5 ||
        seed.height() > 400 || seed.width() > 8000) return seed;
    // A symbol or script hint can select just the middle of a sum.
    // Grow only from an owned word and only within the enclosing block.
    for (const auto [first,last] : inlineExpressions(words)) {
        if (first==last) continue;
        QRect span;
        bool owned=false;
        for (int j=first; j<=last; ++j) {
            span |= words[j].bounds;
            owned |= seed.contains(words[j].bounds.center());
        }
        if (owned && window.contains(span)) seed |= span;
    }
    const int h = seed.height();
    const auto roi = seed.adjusted(-2*h,-2*h,2*h,2*h) & window;
    if (qint64(roi.width())*roi.height() > 8000000) return seed;
    const auto data = components(gray,roi);
    const auto rule = [&](const Glyph &g) {
        const QRect b = g.box;
        return b.width() >= std::max(6,h/3) && b.width() >= 4*b.height() &&
               g.ink >= .45*b.width()*b.height();
    };
    bool leftRule = false, rightRule = false;
    for (const auto &g : data.glyphs) {
        if (!rule(g) || !seed.contains(g.box.center())) continue;
        leftRule |= g.box.left() <= seed.left()+2;
        rightRule |= g.box.right() >= seed.right()-2;
    }
    QRect body = seed;
    QRegion stacks;
    for (const auto &g : data.glyphs) {
        const auto bar = g.box;
        if (!rule(g) || bar.width() > 9*h || bar.center().y() < seed.top() || bar.center().y() > seed.bottom()) continue;
        if (!bar.intersects(seed) && !(rightRule && bar.left() > seed.right() && bar.left()-seed.right() <= h) &&
            !(leftRule && bar.right() < seed.left() && seed.left()-bar.right() <= h)) continue;
        QRect above, below;
        for (const auto &other : data.glyphs) {
            const auto b = other.box;
            if (b.left() < bar.left()-1 || b.right() > bar.right()+1 || b.height() < std::max(3,h/5) ||
                b.height() > 1.4*h || rule(other) || other.ink < 3) continue;
            const int dy = gap(bar.top(),bar.bottom(),b.top(),b.bottom());
            if (dy > .6*h) continue;
            if (b.bottom() < bar.top()) above |= b;
            if (b.top() > bar.bottom()) below |= b;
        }
        if (above.isEmpty() || below.isEmpty() ||
            std::abs(above.center().x()-bar.center().x()) > .32*bar.width() ||
            std::abs(below.center().x()-bar.center().x()) > .32*bar.width()) continue;
        const QRect stack = above | bar | below;
        if (std::ranges::any_of(words,[&](const auto &w) {
                return w.bounds.intersects(stack) && (w.reviewed ||
                    (!seed.contains(w.bounds.center()) && w.bounds.width() > 1.5*bar.width()));
            })) continue;
        stacks |= stack;
        body |= bar;
    }

    // OCR sometimes reads a whole run of math as one damaged word, with
    // overlapping tokens inside it. Only cross a short gap at an open operator.
    const auto extend = [&](bool right) {
        const core::OcrWord *next = nullptr;
        int distance = h+1;
        for (const auto &w : words) {
            const auto b = w.bounds;
            const int d = right ? b.left()-seed.right()-1 : seed.left()-b.right()-1;
            if (d < 0 || d >= distance || b.top() > seed.center().y() || b.bottom() < seed.center().y()) continue;
            next = &w;
            distance = d;
        }
        if (!next || next->reviewed || next->geometryInferred || next->layoutBlock ||
            next->confidence < 0 || next->confidence > 35 || !window.contains(next->bounds) ||
            next->bounds.height() > 2*h || next->bounds.width() > 16*h) return;
        const QRect token = next->bounds;
        static const QRegularExpression damaged(QStringLiteral("[{}=+*/^]|\\p{L}\\d|\\d\\p{L}"));
        const bool overlapping = std::ranges::any_of(words,[&](const auto &other) {
            return &other != next && !other.reviewed && other.confidence >= 0 && other.confidence < 40 &&
                token.contains(other.bounds.center()) && other.bounds.width() < token.width()/2;
        });
        if (!overlapping && !next->text.contains(damaged)) return;
        QRect extra = inkBox(gray,token);
        // Keep a trailing prose dash out of a joined OCR token.
        if (right && next->text.endsWith(QChar(0x2014))) {
            const auto tail = components(gray,token);
            for (const auto &mark : tail.glyphs)
                if (rule(mark) && mark.box.right() == extra.right() && mark.box.left() > token.center().x())
                    extra.setRight(mark.box.left()-1);
            extra = inkBox(gray,extra);
        }
        if (!extra.isEmpty()) body |= extra;
    };
    if (leftRule) extend(false);
    if (rightRule) extend(true);
    // Finish glyphs cut by a baseline split, including an exponent which
    // straddles the top edge. Extend only through their own columns.
    QRegion edges;
    for (const auto &g : data.glyphs) {
        const auto b = g.box;
        if (b.height() > 1.5*h || b.width() > 2*h || !body.contains(b.center()) ||
            b.left() < body.left() || b.right() > body.right() || body.contains(b)) continue;
        edges |= b;
    }
    if (stacks.isEmpty()) return edges | body;

    // When the detector already supplied a tall rectangle, narrow the parts
    // above and below the line to the fraction columns. Preserve side operands.
    QRect line;
    for (const auto &g : data.glyphs) {
        const auto b = g.box;
        if (body.contains(b.center()) && !stacks.contains(b.center()) &&
            b.top() <= stacks.boundingRect().center().y()+h/5 &&
            b.bottom() >= stacks.boundingRect().center().y()-h/5)
            line |= b & body;
    }
    if (!line.isEmpty() && line.height() >= h/3) {
        body.setTop(line.top());
        body.setBottom(line.bottom());
    }
    return stacks | edges | body;
}

// Snap one formula to clear gutters without cutting through a neighboring line.
static QRect inlineFormulaCut(const QImage &gray, QRect parent, QRect hint, QVector<qint8> &rowInk)
{
    const QRect seed = inkBox(gray,hint);
    if (seed.isEmpty()) return {};
    const auto rowHasInk = [&](int y) {
        auto &ink = rowInk[y-parent.top()];
        if (ink < 0) {
            const auto *row = gray.constScanLine(y);
            ink = std::any_of(row+parent.left(), row+parent.right()+1, [](uchar value){return value < 175;});
        }
        return ink != 0;
    };
    QRect cut = seed;
    const int verticalLimit = seed.height()+4;
    while (cut.top() > parent.top() && rowHasInk(cut.top()-1)) {
        if (seed.top()-cut.top() >= verticalLimit) return {};
        cut.adjust(0,-1,0,0);
    }
    while (cut.bottom() < parent.bottom() && rowHasInk(cut.bottom()+1)) {
        if (cut.bottom()-seed.bottom() >= verticalLimit) return {};
        cut.adjust(0,0,0,1);
    }
    const auto columnHasInk = [&](int x) {
        for (int y = cut.top(); y <= cut.bottom(); ++y)
            if (gray.constScanLine(y)[x] < 175) return true;
        return false;
    };
    while (cut.left() > parent.left() && columnHasInk(cut.left()-1)) {
        if (seed.left()-cut.left() >= seed.height()) return {};
        cut.adjust(-1,0,0,0);
    }
    while (cut.right() < parent.right() && columnHasInk(cut.right()+1)) {
        if (cut.right()-seed.right() >= seed.height()) return {};
        cut.adjust(0,0,1,0);
    }
    return cut;
}

QVector<InlinePart> partitionInlineFormulas(const QImage &gray, QRect parent, const QVector<QRect> &hints)
{
    if (gray.format() != QImage::Format_Grayscale8 || !gray.rect().contains(parent) ||
        parent.isEmpty() || hints.isEmpty()) return {};
    // Formula hints on the same line share the row projections.
    QVector<qint8> rowInk(parent.height(), -1);
    QVector<InlinePart> cuts;
    QSet<int> accepted;
    for (int i = 0; i < hints.size(); ++i) {
        if (!parent.contains(hints[i])) continue;
        const QRect cut = inlineFormulaCut(gray,parent,hints[i],rowInk);
        if (cut.isEmpty()) continue;
        const bool conflict = std::ranges::any_of(cuts,[&](const InlinePart &p) {
            const bool sameBand = p.bounds.top() == cut.top() && p.bounds.bottom() == cut.bottom();
            return sameBand ? p.bounds.intersects(cut)
                            : p.bounds.top() <= cut.bottom() && cut.top() <= p.bounds.bottom();
        });
        if (conflict) continue;
        cuts.append({cut,i});
        accepted.insert(i);
    }
    if (cuts.isEmpty()) return {};
    std::ranges::sort(cuts, {}, [](const InlinePart &p){return std::pair(p.bounds.top(),p.bounds.left());});
    QVector<InlinePart> result;
    const auto append = [&](QRect cell, int formula = -1) {
        if (cell.isEmpty()) return;
        const auto ink = inkBox(gray,cell);
        if (!ink.isEmpty()) result.append({ink.adjusted(-1,-1,1,1).intersected(cell),formula});
    };
    int top = parent.top();
    bool besideText = false;
    for (int i = 0; i < cuts.size();) {
        const QRect band = cuts[i].bounds;
        append({parent.left(),top,parent.width(),band.top()-top});
        int left = parent.left();
        const auto appendBeside = [&](int end) {
            const auto before = result.size();
            append({left,band.top(),end-left,band.height()});
            besideText |= result.size() != before;
        };
        do {
            const auto &piece = cuts[i++];
            appendBeside(piece.bounds.left());
            append(piece.bounds,piece.formula);
            left = piece.bounds.right()+1;
        } while (i < cuts.size() && cuts[i].bounds.top()==band.top());
        appendBeside(parent.right()+1);
        top = band.bottom()+1;
    }
    if (!besideText) return {};
    append({parent.left(),top,parent.width(),parent.bottom()-top+1});
    for (int i = 0; i < hints.size(); ++i) {
        if (accepted.contains(i) || !parent.contains(hints[i])) continue;
        for (auto &part : result)
            if (part.formula < 0 && part.bounds.intersects(hints[i])) part.containsUnsplitFormula = true;
    }
    return result;
}

// Split the shared strip at the midpoint, then bend that boundary around
// connected ink. Only compare vertically staggered neighbors, never nested
// model alternatives, illustrations, or neighboring columns.
static void refineLinePair(const QImage &gray, ImageRegion &upper, ImageRegion &lower,
                           const QVector<ImageRegion> &blocks)
{
    const QRect u = upper.bounds, l = lower.bounds;
    const int left = std::max(u.left(),l.left()), right = std::min(u.right(),l.right());
    const int overlap = u.bottom()+1-l.top();
    const int height = std::min(u.height(),l.height());
    if (height < 6 || l.top() <= u.top() || l.bottom() <= u.bottom() ||
        2*overlap > height || overlap < -2 || right-left+1 < std::min(u.width(),l.width())/2 ||
        right-left < 4) return;
    const int seam = (u.bottom()+1+l.top())/2;
    const int halo = std::clamp(height,12,120);
    const QRect roi = QRect(QPoint(left-2,seam-halo),QPoint(right+2,seam+halo)).intersected(gray.rect());
    if (roi.isEmpty() || qint64(roi.width())*roi.height() > 1000000) return;
    const auto beforeUpper = upper.shape(), beforeLower = lower.shape();
    if (overlap > 0 && (!upper.parts.isEmpty() || !lower.parts.isEmpty()) &&
        !beforeUpper.intersects(beforeLower)) return;
    const QRegion owned = beforeUpper | beforeLower;
    const auto glyphs = components(gray,roi).glyphs;
    if (glyphs.isEmpty()) return;
    const auto signs = boundedIntegralSigns(gray,roi);
    QRegion upperInk, lowerInk, upperPadded, lowerPadded;
    bool protrudes = false;
    for (const auto &glyph : glyphs) {
        const QRect b = glyph.box;
        if (b.right() < left || b.left() > right || b.top() > std::max(l.top(),u.bottom()+1)+1 ||
            b.bottom() < std::min(l.top(),u.bottom()+1)-1 || !owned.intersects(b)) continue;
        const auto sign = std::ranges::find_if(signs,[&](QRect s){return s.contains(b);});
        const QRect group = sign == signs.end() ? b : *sign;
        const int above = std::clamp(seam-group.top(),0,group.height());
        const int below = group.height()-above;
        if (above && below && 3*std::min(above,below) > 2*std::max(above,below)) return;
        const bool toUpper = above > below;
        const auto footprint = group.adjusted(-1,-1,1,1).intersected(gray.rect());
        if ((toUpper && beforeLower.intersects(group)) || (!toUpper && beforeUpper.intersects(group)))
            protrudes = true;
        (toUpper ? upperInk : lowerInk) |= group;
        (toUpper ? upperPadded : lowerPadded) |= footprint;
    }
    if (!protrudes || upperInk.intersects(lowerInk)) return;
    // Two separate glyphs can be close enough for their padding to touch.
    // Give the actual glyphs priority and leave shared padding at the seam.
    const QRegion sharedPadding = upperPadded & lowerPadded;
    upperInk |= upperPadded - sharedPadding;
    lowerInk |= lowerPadded - sharedPadding;
    const QRect shared = u.intersected(l);
    QRegion top = beforeUpper, bottom = beforeLower;
    if (!shared.isEmpty()) {
        const auto mutual = top & bottom;
        QRect above = shared; above.setBottom(seam-1);
        top -= mutual.subtracted(above);
        bottom -= mutual.intersected(above);
    }
    // Only transfer pixels within the original pair or the narrow gap that
    // separates them. Never acquire content from another column or block.
    QRegion transferable = owned;
    if (overlap < 0) transferable |= QRect(left,u.bottom()+1,right-left+1,-overlap);
    upperInk &= transferable; lowerInk &= transferable;
    top = (top - lowerInk) | upperInk;
    bottom = (bottom - upperInk) | lowerInk;
    if (top.isEmpty() || bottom.isEmpty() || top.rectCount()>4096 || bottom.rectCount()>4096) return;
    const QRegion acquired = (top-beforeUpper) | (bottom-beforeLower);
    for (const auto &other : blocks)
        if (&other != &upper && &other != &lower && acquired.intersects(other.bounds) &&
            acquired.intersects(other.shape())) return;
    if (top != beforeUpper) upper.setShape(top);
    if (bottom != beforeLower) lower.setShape(bottom);
}

void refineLineShapes(const QImage &image, QVector<ImageRegion> &blocks, std::stop_token stop)
{
    const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    if (gray.isNull()) return;
    QSet<int> nested;
    for (int i = 0; i < blocks.size(); ++i)
        if (core::nestedFormula(blocks[i], blocks) || core::hasNestedFormulas(blocks[i], blocks) ||
            isScannedFormula(blocks[i])) nested.insert(i);
    for (int i=0; i<blocks.size() && !stop.stop_requested(); ++i) {
        if (nested.contains(i) || blocks[i].notText || blocks[i].content=="picture") continue;
        for (int j=i+1; j<blocks.size() && !stop.stop_requested(); ++j) {
            if (nested.contains(j) || blocks[j].notText || blocks[j].content=="picture") continue;
            const bool firstAbove = blocks[i].bounds.top() < blocks[j].bounds.top();
            refineLinePair(gray,blocks[firstAbove ? i : j],blocks[firstAbove ? j : i],blocks);
        }
    }
}

namespace {
// Find a short, displaced run immediately to the right of an isolated base.
// Estimate the body height and baseline locally so neighboring lines, headings
// and a small page skew don't determine the threshold for the entire block.
QVector<QRegion> scriptClusters(const QImage &gray, std::stop_token stop)
{
    auto [glyphs, threshold] = components(gray, gray.rect());
    std::ranges::sort(glyphs, {}, [](const Glyph &g) { return g.box.left(); });
    const auto median = [](QVector<int> &values) {
        auto middle = values.begin() + values.size()/2;
        std::nth_element(values.begin(), middle, values.end());
        return *middle;
    };
    QVector<QRegion> result;
    for (int i = 0; i < glyphs.size(); ++i) {
        if (stop.stop_requested()) return {};
        const QRect base = glyphs[i].box;
        const int h = base.height();
        if (h < 7 || base.width() < .18*h || base.width() > 1.5*h) continue;
        QVector<int> heights, bottoms;
        bool joined = false;
        const auto first = std::ranges::lower_bound(glyphs, base.left()-8*h, {}, [](const Glyph &g){return g.box.left();});
        for (auto it = first; it != glyphs.end() && it->box.left() <= base.right()+8*h; ++it) {
            const QRect b = it->box;
            if (b == base || b.height() < .65*h || b.height() > 1.55*h ||
                std::abs(b.bottom()-base.bottom()) > .32*h) continue;
            if (b.right() < base.left() && base.left()-b.right()-1 <= .22*h) joined = true;
            heights.append(b.height());
            bottoms.append(b.bottom());
        }
        if (joined || heights.size() < 3) continue;
        const int em = median(heights), baseline = median(bottoms);
        if (std::abs(base.bottom()-baseline) > .2*em) continue;
        QRegion scripts;
        for (int j = i+1; j < glyphs.size(); ++j) {
            const auto &g = glyphs[j];
            const QRect b = g.box;
            const int right = std::max(base.right(), scripts.boundingRect().right());
            if (b.left()-right-1 > .35*em || b.left() > base.right()+1.6*em) break;
            if (b.left() < base.right() || b.height() < .38*em || b.height() > .83*em ||
                b.width() < .14*em || b.width() > em || g.ink < .06*em*em) continue;
            // A comma starts near the baseline and tapers into a thin tail.
            if (b.top() >= baseline-.35*em && b.height() <= .62*em && b.width() <= .4*em) {
                int tail = 0;
                const int rows = std::max(1, b.height()/3);
                for (int y = b.bottom(); y > b.bottom()-rows; --y)
                    for (int x = b.left(); x <= b.right(); ++x)
                        tail += gray.constScanLine(y)[x] <= threshold;
                if (tail*b.height() < g.ink*rows) continue;
            }
            const double shift = double(b.bottom()-baseline)/em;
            if ((shift < -.43 && shift >= -1.05) || (shift > .18 && shift <= .55)) scripts |= b;
        }
        if (scripts.isEmpty()) continue;
        // A dot or accent over a normal letter, or a footnote on a word.
        const bool attached = std::ranges::any_of(glyphs, [&](const Glyph &g) {
            const QRect b = g.box;
            return b != base && b.height() >= .65*em && std::abs(b.bottom()-baseline) <= .17*em &&
                b.left() >= base.right() && b.left() <= scripts.boundingRect().right()+.2*em;
        });
        if (!attached) result.append(scripts | base);
    }
    return result;
}
}

int inlinePatternEnd(const QVector<core::OcrWord> &words, int first)
{
    if (first < 0 || first >= words.size()) return -1;
    const int expression=inlineExpressionEnd(words,first);
    if (expression>=first) return expression;
    // A subscript is frequently read as a baseline letter, comma or
    // semicolon. Require arguments, a relation or a repeated indexed list.
    static const QRegularExpression function(
        R"(^(?:\p{L}|[A-Z]{1,3}[a-z]?|rank[A-Z]|Ker|ker|dim|det|Im|Hom|Link|sin|cos|tan|log|exp)(?:[_^]?[0-9₀-₉]{1,3}|[,;’′']|[−-]\d)?$)");
    static const QRegularExpression argument(R"(^[\p{L}\d₀-₉²³(),.;:…’′'_~^+×/=−—∂-]+$)");
    static const QRegularExpression prose(R"(\p{Ll}{3,})");
    static const QRegularExpression relation(
        R"(^(?:\p{L}[\d₀-₉]*|[A-Z][ijklnmr]|\d+)[=≅≈≡≠≤≥∈∉⊂⊆∪∩→↦×±+−](?:\p{L}[\d₀-₉]*|[A-Z][ijklnmr]|\d+)$)");
    static const QRegularExpression series(
        R"(^(\p{L})[\dijklmnr,;]+,(?:\.{2,}|…|[-.]{3}),\1[\dijklmnr,;-]+$)");
    static const QString operators = QStringLiteral("=≅≈≡≠≤≥∈∉⊂⊆∪∩→↦×±+−");
    const auto &seed = words[first];
    QString text;
    int best = -1;
    for (int j = first; j < words.size() && j < first+7; ++j) {
        const auto &w = words[j];
        if (w.block != seed.block || w.paragraph != seed.paragraph || w.line != seed.line ||
            w.layoutBlock || w.reviewed || w.geometryInferred || w.text != w.originalText ||
            !w.alternative.text.isEmpty() || !w.latexText.isEmpty() || w.text.isEmpty() ||
            w.bounds.isEmpty() || w.bounds.height()>180 || text.size()+w.text.size()>80) break;
        if (j > first) {
            const auto &prev = words[j-1].bounds;
            const int gap = w.bounds.left()-prev.right()-1;
            const int h = std::max(seed.bounds.height(), w.bounds.height());
            if (gap < -.15*h || gap > .85*h || std::abs(w.bounds.center().y()-seed.bounds.center().y()) > .6*h) break;
            // A separate parenthesis after prose often starts a citation or
            // equation number. Require an indexed head for a split call.
            if (text.count('(')==text.count(')') && !text.endsWith(',') && !text.endsWith("...") &&
                !operators.contains(text.back()) && !operators.contains(w.text.front()) &&
                !(w.text.startsWith('(') && (text.back().isDigit() || !words[j-1].inlineScripts().empty()))) break;
        }
        text += w.text;
        QString body = text;
        if (QStringLiteral(".,;:").contains(body.back())) body.chop(1);
        if (body.isEmpty()) break;
        const auto open = body.indexOf('(');
        if (open > 0) {
            if (!function.match(body.left(open)).hasMatch()) break;
            const auto args = body.mid(open+1);
            if (prose.match(args).hasMatch() || args.startsWith("cf.") || args.startsWith("p.")) break;
            if (body.endsWith(')') && body.count('(')==body.count(')') &&
                args.size()>1 && argument.match(args).hasMatch()) return j;
        } else if (series.match(body).hasMatch() ||
                   (relation.match(body).hasMatch() && std::ranges::any_of(body, [](QChar c){return c.isLetter();}))) {
            best = j;
            if (body != text) break;
        } else if (prose.match(body).hasMatch() && !function.match(body).hasMatch()) break;
    }
    return best;
}

QVector<ImageRegion> reanalyzeMixedBlocks(const QImage &image, const QVector<ImageRegion> &regions,
    const QVector<core::OcrWord> &words, const QSet<QString> &selected, std::stop_token stop)
{
    auto result = regions;
    const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    for (int i = 0; i < regions.size() && result.size() < 1000; ++i) {
        if (stop.stop_requested()) return regions;
        const auto &parent = regions[i];
        if (parent.notText || parent.content != "mixed" || (!selected.isEmpty() && !selected.contains(parent.id)) ||
            !gray.rect().contains(parent.bounds) || parent.bounds.isEmpty() ||
            qint64(parent.bounds.width())*parent.bounds.height() > 8000000) continue;
        const auto pixels = parent.crop(gray).convertToFormat(QImage::Format_Grayscale8);
        const auto origin = parent.bounds.topLeft();
        auto hints = paragraphFormulaWindows(pixels, pixels.rect(), stop);
        auto scriptsFound = scriptClusters(pixels, stop);
        QRegion protectedInk;
        QVector<core::OcrWord> localWords;
        for (const auto &word : words) {
            if (word.bounds.isEmpty() || !parent.bounds.contains(word.bounds)) continue;
            const auto local = word.bounds.translated(-origin);
            if (word.reviewed) { protectedInk |= local; continue; }
            if (word.geometryInferred && !(word.layoutBlock && !word.readingEngine.isEmpty())) continue;
            localWords.append(word);
            localWords.last().bounds = local;
            if (word.confidence > 70 && word.text.size() > 3 && word.inlineScripts().empty())
                scriptsFound.removeIf([&](const QRegion &candidate){return local.contains(candidate.boundingRect().center());});
            const auto text = core::formulaSourceText(word).trimmed();
            const auto spans = core::mathTextSpans(text);
            const auto scripts = word.inlineScripts();
            if ((spans.size() == 1 && spans.front().length == text.size()) || compactAssignment(text) ||
                (text.contains('=') && text.size() < 16 && !text.contains(' ') &&
                 std::ranges::any_of(hints,[&](QRect hint){return hint.intersects(local);})) ||
                (!scripts.empty() && scripts.front().start == 1 && !text.isEmpty() && text.size() <= 5 && text.front().isLetter()))
                hints.append(local);
        }
        for (int first=0; first<localWords.size(); ++first) {
            const int last = inlinePatternEnd(localWords, first);
            if (last < first) continue;
            QRect box;
            for (int j=first; j<=last; ++j) box |= localWords[j].bounds;
            hints.append(box);
            first = last;
        }
        // A fraction and the assignment beside it may arrive as separate
        // hints. Combine their actual ink ownership, preserving any notches.
        QVector<QRegion> merged;
        const auto addCrop = [&](QRegion crop) {
            for (qsizetype j = merged.size(); j-- > 0;)
                if (merged[j].intersects(crop)) crop |= merged.takeAt(j);
            merged.append(crop);
        };
        for (auto box : hints) {
            if (stop.stop_requested()) return regions;
            if (box.isEmpty() || inkBox(pixels,box).isEmpty()) continue;
            addCrop(inlineFormulaShape(pixels,box,pixels.rect(),localWords));
        }
        for (const auto &cluster : scriptsFound) addCrop(cluster);
        const auto shape = parent.shape();
        for (auto crop : merged) {
            if (stop.stop_requested()) return regions;
            if (result.size() >= 1000) break;
            if (protectedInk.intersects(crop)) continue;
            const int pad = std::clamp(crop.boundingRect().height()/10, 1, 5);
            QRegion padded;
            for (QRect part : crop) padded |= part.adjusted(-pad,-pad,pad,pad) & pixels.rect();
            const auto margin = padded - crop;
            if (std::ranges::none_of(margin,[&](QRect strip){return !inkBox(pixels,strip).isEmpty();}))
                crop = padded;
            crop.translate(origin);
            if (crop.boundingRect() == parent.bounds || !(crop-shape).isEmpty() ||
                std::ranges::any_of(result, [&](const auto &other) {
                    return &other != &result.at(i) && other.bounds.intersects(crop.boundingRect()) &&
                        other.shape().intersects(crop);
                })) continue;
            result[i].autoDetected = false;
            ImageRegion child;
            child.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            child.setShape(crop);
            child.language = parent.language;
            child.content = "math";
            child.detectedLabel = "inline_formula_geometry";
            result.append(std::move(child));
        }
    }
    return stop.stop_requested() ? regions : result;
}

QVector<core::ImageRegion> refineFormulaRegions(const QImage &image,
    const QVector<core::ImageRegion> &regions, const QVector<core::OcrWord> &words, std::stop_token stop)
{
    QVector<QRect> wordHints;
    for (const auto [first,last] : inlineExpressions(words)) {
        if (first==last) continue;
        QRect span;
        for (int i=first; i<=last; ++i) span |= words[i].bounds;
        wordHints.append(span);
    }
    for (const auto &word : words) {
        if (word.geometryInferred || word.bounds.isEmpty()) continue;
        const auto text = core::formulaSourceText(word).trimmed();
        const auto spans = core::mathTextSpans(text);
        if ((spans.size() == 1 && spans[0].length == text.size()) || compactAssignment(text))
            wordHints.append(word.bounds);
    }
    const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    auto shaped = regions;
    refineLineShapes(gray,shaped,stop);
    const auto grown = growFormulaBlocks(gray,shaped,stop);
    QVector<core::ImageRegion> result;
    for (int i = 0; i < grown.size(); ++i) {
        if (stop.stop_requested()) return regions;
        const auto &parent = grown[i];
        QVector<InlinePart> parts;
        if (!parent.notText && !core::hasNestedFormulas(parent, grown) && (parent.content.isEmpty() || parent.content=="text" || parent.content=="mixed")) {
            const bool compound = !parent.parts.isEmpty();
            const auto pixels = compound ? parent.crop(gray).convertToFormat(QImage::Format_Grayscale8) : gray;
            const auto offset = compound ? parent.bounds.topLeft() : QPoint();
            const QRect bounds = parent.bounds.translated(-offset);
            auto hints = findInlineFormulaHints(pixels,bounds,stop);
            for (const auto &box : wordHints) {
                const auto local = box.translated(-offset);
                if (bounds.contains(local) && (!compound || QRegion(box).subtracted(parent.shape()).isEmpty()) &&
                    std::ranges::none_of(hints,[&](QRect hint){return hint.contains(local);}))
                    hints.append(local);
            }
            parts = partitionInlineFormulas(pixels,bounds,hints);
            for (auto &part : parts) part.bounds.translate(offset);
        }
        if (parts.isEmpty() || result.size()+parts.size()+grown.size()-i-1 > 1000) {
            result.append(parent);
            continue;
        }
        for (const auto &part : parts) {
            core::ImageRegion child;
            child.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            child.setShape(parent.shape().intersected(part.bounds));
            if (child.bounds.isEmpty()) continue;
            child.content = part.content();
            if (part.formula >= 0) child.detectedLabel = "inline_formula_geometry";
            child.language = parent.language;
            result.append(std::move(child));
        }
    }
    return stop.stop_requested() ? regions : result;
}
} // namespace yagf::processing
