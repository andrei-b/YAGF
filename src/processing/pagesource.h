#pragma once

#include <QRect>
#include <QString>
#include <QStringList>

namespace yagf::processing {

enum class PageSourceKind { Image, Pdf, DjVu };
PageSourceKind pageSourceKind(const QString &path);
bool isPagedSource(const QString &path);

struct SourceCommand {
    QString program;
    QStringList arguments;
    QString outputPath;
};

SourceCommand pageCountCommand(const QString &path);
SourceCommand pageRenderCommand(const QString &path, int page, const QString &outputPrefix,
                               bool thumbnail = false, int dpi = 150);
SourceCommand pagePreviewCommand(const QString &path, int page, const QString &outputPrefix,
                                QSize pagePixels, QRect crop);

} // namespace yagf::processing
