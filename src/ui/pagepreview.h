#pragma once

#include "ocrdocument.h"
#include <QIcon>

class QGraphicsScene;

namespace yagf::ui {

struct PagePreviewSource {
    core::DocumentPageSource page;
    core::PreprocessSettings preprocessing;
};

void addPagePreview(QGraphicsScene *scene, const QImage &image, const PagePreviewSource &source = {});
QIcon fitPageIcon();

} // namespace yagf::ui
