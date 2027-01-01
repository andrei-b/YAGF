#pragma once

#include "ocrdocument.h"

#include <QPainter>
#include <QSet>

namespace yagf::test {
struct ScanFixture {
    static core::OcrPage reading(const QVector<core::OcrWord> &words, QSize size)
    {
        core::OcrPage page;
        page.id = "page-1";
        page.width = page.sourceWidth = size.width();
        page.height = page.sourceHeight = size.height();
        page.engineId = "tesseract";
        page.language = "rus";
        page.words = words;
        page.rebuildHierarchy();
        return page;
    }

    static core::OcrWord word(int block, int line, QRect box, const QString &text)
    {
        return {1, block, 1, line, box, text, text, 95};
    }

    static QImage scan(const core::OcrPage &page, QRect missing = {})
    {
        QImage image(page.width, page.height, QImage::Format_RGB32);
        image.fill(Qt::white);
        QPainter painter(&image);
        for (const auto &word : page.words) painter.fillRect(word.bounds, Qt::black);
        if (!missing.isEmpty()) painter.fillRect(missing, Qt::black);
        return image;
    }

    static QStringList text(const core::OcrPage &page)
    {
        QStringList result;
        QSet<QString> ids;
        for (const auto &word : page.words) {
            result.append(word.text);
            if (word.id.isEmpty() || ids.contains(word.id)) return {"Invalid word IDs"};
            ids.insert(word.id);
        }
        return result;
    }
};
} // namespace yagf::test
