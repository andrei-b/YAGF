#pragma once

#include <QString>
#include <functional>
#include <optional>

class QWidget;
class QImage;
class QRect;

namespace yagf::core { struct OcrPage; }

namespace yagf::ui {

using FormulaReread = std::function<std::optional<QString>(QWidget *, const QString &)>;
std::optional<QString> editFormulaSource(QWidget *parent, const QString &source, bool display,
                                         const FormulaReread &reread = {});
std::optional<QString> reviewFormulaWithAi(QWidget *parent, const core::OcrPage &page, int wordIndex,
    qsizetype start, qsizetype length, const QImage &image, QRect crop, const QString &draft, QString &token);

}
