#pragma once

#include "ocrdocument.h"
#include <QImage>
#include <stop_token>

namespace yagf::processing {
// A currency sign between mathematical operands merits a specialist reading.
bool suspiciousRelation(const core::OcrPage &page, int index);

// Check the native token and a competing inline formula against the same ink.
bool keepNativePower(const QImage &gray, const core::OcrWord &native, const core::OcrWord &formula);

// One value per open document. Workers get a snapshot and publish it only
// after successful full-page recognition. Never learn from inferred repairs.
struct BookSubscripts {
    struct Example {
        QChar base, index;
        QImage body, mark;
        QSize bodySize, markSize;
        double shift;
        int page;
        QString family;
        bool bold, italic, confirmed, hasArgument;
    };
    QVector<Example> examples;
    QVector<QVector<Example>> sequences;
};

void refinePageSymbols(core::OcrPage &page, const QImage &image, std::stop_token stop = {},
                       BookSubscripts *book = nullptr);
}
