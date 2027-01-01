#pragma once

#include "ocrdocument.h"
#include <QImage>
#include <QMap>
#include <stop_token>

namespace yagf::processing {

// A bounded, per-document nearest-neighbour classifier. Keep normal-size
// letters separate from actual small print so they can be sampled at the
// resolution of a query. No OCR predictions from this model are training data.
class BookGlyphModel {
public:
    struct Match {
        QChar index;
        QChar role;
        QRect box;
        bool strong = false;
        bool reviewedMatch = false;
        explicit operator bool() const { return !index.isNull(); }
    };

    bool empty() const { return samples.isEmpty(); }
    void learnPage(int page, const QImage &gray, const QVector<core::OcrWord> &words,
                   std::stop_token stop = {});
    void learnCorrections(int page, const QImage &gray, const QVector<core::OcrWord> &words,
                          std::stop_token stop = {});
    Match match(const QImage &gray, QRect bounds, int page, const core::OcrWord &word) const;
    static bool hasCandidates(const core::OcrPage &page);
    // Review an isolated symbol, an index or a short function call.
    bool suggestSymbols(core::OcrPage &page, const QImage &gray, std::stop_token stop = {}) const;

private:
    struct Sample {
        int page;
        QRect box;
        QImage ink;
        QString family;
        bool bold, italic, reviewed;
        int baseHeight, baselineOffset;
        QChar role;
    };
    struct Class {
        QVector<Sample> normal, small;
    };
    QMap<QChar,Class> samples;

    void learn(int page, const QImage &gray, const core::OcrWord &word);
    bool fitsBookScript(QRect base, QRect mark, QChar role, int page, const core::OcrWord &word) const;
    Match classify(const QImage &gray, QRect box, QChar role, int page,
                   const core::OcrWord &word) const;
};

} // namespace yagf::processing
