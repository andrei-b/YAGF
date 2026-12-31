#include "pagesource.h"
#include "rendersettings.h"

#include <QFileInfo>

namespace yagf::processing {

PageSourceKind pageSourceKind(const QString &path)
{
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == "pdf") return PageSourceKind::Pdf;
    if (suffix == "djvu" || suffix == "djv") return PageSourceKind::DjVu;
    return PageSourceKind::Image;
}

bool isPagedSource(const QString &path) { return pageSourceKind(path) != PageSourceKind::Image; }

SourceCommand pageCountCommand(const QString &path)
{
    if (pageSourceKind(path) == PageSourceKind::DjVu) return {"djvused", {path, "-e", "n"}, {}};
    return {"pdfinfo", {path}, {}};
}

SourceCommand pageRenderCommand(const QString &path, int page, const QString &prefix, bool thumbnail, int dpi)
{
    if (!core::validRenderDpi(dpi)) dpi = 150;
    if (pageSourceKind(path) == PageSourceKind::DjVu) {
        const QString output = prefix + ".ppm";
        return {"ddjvu", {"-format=ppm", "-page=" + QString::number(page),
                          thumbnail ? QStringLiteral("-size=160x160") : QStringLiteral("-scale=%1").arg(dpi),
                          path, output}, output};
    }
    QStringList arguments{"-f", QString::number(page), "-l", QString::number(page), "-singlefile"};
    arguments += thumbnail ? QStringList{"-scale-to", "160"} : QStringList{"-r", QString::number(dpi)};
    arguments += QStringList{"-png", path, prefix};
    return {"pdftoppm", arguments, prefix + ".png"};
}

SourceCommand pagePreviewCommand(const QString &path, int page, const QString &prefix,
                                 QSize pagePixels, QRect crop)
{
    const QString output = prefix + ".ppm";
    if (pageSourceKind(path) == PageSourceKind::DjVu) {
        // ddjvu measures the segment offset from the bottom left.
        const int bottom = pagePixels.height() - crop.y() - crop.height();
        return {"ddjvu", {"-format=ppm", "-page=" + QString::number(page),
                          QStringLiteral("-size=%1x%2").arg(pagePixels.width()).arg(pagePixels.height()),
                          "-aspect=no", QStringLiteral("-segment=%1x%2+%3+%4")
                              .arg(crop.width()).arg(crop.height()).arg(crop.x()).arg(bottom),
                          path, output}, output};
    }
    // The target dimensions already include any rotation encoded in the PDF.
    return {"pdftoppm", {"-f", QString::number(page), "-l", QString::number(page), "-singlefile",
                          "-scale-dimension-before-rotation",
                          "-scale-to-x", QString::number(pagePixels.width()),
                          "-scale-to-y", QString::number(pagePixels.height()),
                          "-x", QString::number(crop.x()), "-y", QString::number(crop.y()),
                          "-W", QString::number(crop.width()), "-H", QString::number(crop.height()),
                          path, prefix}, output};
}

} // namespace yagf::processing
