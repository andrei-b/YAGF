#pragma once
#include "iocrengine.h"
#include <QUrl>

namespace yagf::processing {
struct PageAreaAlternative {
    QString label;
    QString type;
    double score = 0;
};
struct PageArea {
    QString label;
    QString type;
    QRect bounds;
    double score = 0;
    QVector<PageAreaAlternative> alternatives;
    QString detectedType; // Retains the model's first choice when the user changes type.
    QString id; // Stable within one model response, including live score filtering.
    QVector<QRect> parts;
    QString roleOverride;
    core::ImageRegion block() const {
        core::ImageRegion region{id,bounds,{},type=="picture",type,roleOverride.isEmpty(),label,score,parts,roleOverride};
        for (const auto &alternative : alternatives) {
            if (alternative.type != type) continue;
            region.detectedLabel = alternative.label;
            region.detectionScore = alternative.score;
            break;
        }
        return region;
    }
};
void refinePageAreaShapes(QVector<PageArea> &areas,const QImage &gray);
struct PageLayout {
    QString model;
    QVector<PageArea> areas;
    QJsonObject rawOutput;
    QVector<PageArea> rawAreas; // Unconsolidated evidence for reapplying score thresholds.
    QVector<QRect> localInlineHints; // Geometry fallback for explicit crop subdivision.
};
struct PageLayoutOptions {
    QUrl url = QUrl(QStringLiteral("http://127.0.0.1:8771"));
    QString token;
    double threshold = .5;
    int timeoutMs = 120000;
};
std::expected<PageLayout, OcrError> detectPageAreas(const QImage &image, const PageLayoutOptions &options,
                                                  std::stop_token stop = {}, QJsonObject *evidence = nullptr);
enum class InlineFormulaHandling { Mixed, Separate };
// Use dedicated crops when the surrounding prose can be partitioned safely.
// Mixed mode reserves this treatment for integrals with detached limits.
void consolidateInlineAreas(QVector<PageArea> &areas, const QImage &gray,
                            InlineFormulaHandling handling = InlineFormulaHandling::Mixed);
// Selected-block review can keep detected inline expressions as individual
// math crops and partition their containing paragraph around them.
void subdivideInlineAreas(QVector<PageArea> &areas, const QImage &gray, const QVector<QRect> &localHints);
QVector<core::ImageRegion> mergePageAreas(const QVector<core::ImageRegion> &existing,
                                         const QVector<PageArea> &accepted, bool replaceAutomatic);
}
