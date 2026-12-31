#include "pagepreview.h"
#include "pagesource.h"

#include <QFutureWatcher>
#include <QGraphicsPixmapItem>
#include <QGraphicsScene>
#include <QImageReader>
#include <QPainter>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>
#include <QtConcurrentRun>

namespace yagf::ui {
namespace {

struct PreviewRequest {
    QSize pagePixels;
    QRect crop;
    bool operator==(const PreviewRequest &) const = default;
};

QImage renderPreview(core::DocumentPageSource source, int turns, PreviewRequest request)
{
    const QTransform rotation = QTransform().rotate(90 * turns);
    const QSize size = turns % 2 ? request.pagePixels.transposed() : request.pagePixels;
    const auto upright = QImage::trueMatrix(rotation, size.width(), size.height());
    const QRect crop = upright.inverted().mapRect(request.crop);
    QTemporaryDir directory;
    if (!directory.isValid()) return {};
    const auto command = processing::pagePreviewCommand(source.path, source.page,
        directory.filePath("preview"), size, crop);
    QProcess renderer;
    renderer.start(command.program, command.arguments);
    if (!renderer.waitForFinished(15000)) {
        renderer.kill();
        renderer.waitForFinished();
        return {};
    }
    if (renderer.exitStatus() != QProcess::NormalExit || renderer.exitCode()) return {};
    QImageReader reader(command.outputPath);
    if (reader.size() != crop.size()) return {};
    return reader.read().transformed(rotation);
}

// Keep the full-resolution pixmap and its scene coordinates intact for OCR,
// block editing and copying. Only the pixels drawn by paint() depend on zoom.
class PagePreviewItem final : public QGraphicsPixmapItem {
public:
    PagePreviewItem(const QImage &image, const PagePreviewSource &source)
        : QGraphicsPixmapItem(QPixmap::fromImage(image)), turns(source.preprocessing.quarterTurns)
    {
        setTransformationMode(Qt::SmoothTransformation);
        // A rotated crop can be mapped exactly. Other edits (e.g. deskew or
        // restoration) make the prepared raster the source of truth.
        auto edits = source.preprocessing;
        edits.quarterTurns = 0;
        if (edits.isIdentity() && processing::isPagedSource(source.page.path))
            document = source.page;

        debounce.setSingleShot(true);
        debounce.setInterval(100);
        QObject::connect(&debounce, &QTimer::timeout, &debounce, [this] { startRender(); });
        QObject::connect(&watcher, &QFutureWatcher<QImage>::finished, &watcher, [this] {
            const auto completed = running;
            running = {};
            if (completed == wanted) {
                cached = completed;
                preview = watcher.result();
                update();
            } else if (!debounce.isActive()) {
                startRender();
            }
        });
    }

    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget) override
    {
        const auto transform = painter->worldTransform();
        const qreal scale = transform.m11() * painter->device()->devicePixelRatioF();
        const QSize pixels = (boundingRect().size() * scale).toSize();
        if (widget && !pixels.isEmpty() && pixels != pixmap().size() &&
            (!document.path.isEmpty() || scale < 1)) {
            const auto toPixels = QTransform::fromScale(pixels.width() / boundingRect().width(),
                                                        pixels.height() / boundingRect().height());
            const QRect page(QPoint(), pixels);
            const auto viewport = transform.inverted().mapRect(QRectF(widget->rect()));
            const QRect visible = toPixels.mapRect(viewport).toAlignedRect().intersected(page);
            if (cached.pagePixels == pixels && cached.crop.contains(visible)) {
                request({});
                if (!preview.isNull()) {
                    painter->setRenderHint(QPainter::SmoothPixmapTransform);
                    painter->drawImage(toPixels.inverted().mapRect(QRectF(cached.crop)), preview);
                    return;
                }
            } else if (wanted.pagePixels != pixels || !wanted.crop.contains(visible)) {
                // Render a little past the viewport so short pans reuse the same pixels.
                const QRect crop = document.path.isEmpty() ? page :
                    visible.adjusted(-192, -192, 192, 192).intersected(page);
                request({pixels, crop});
            }
        } else {
            request({});
        }
        QGraphicsPixmapItem::paint(painter, option, widget);
    }

private:
    void request(PreviewRequest next)
    {
        if (next == wanted) return;
        wanted = next;
        if (wanted.crop.isEmpty() || wanted == running) debounce.stop();
        else debounce.start();
    }

    void startRender()
    {
        if (wanted.crop.isEmpty() || !running.crop.isEmpty()) return;
        running = wanted;
        // Workers only own values. Changing pages may destroy this item immediately.
        if (document.path.isEmpty()) {
            watcher.setFuture(QtConcurrent::run([image = pixmap().toImage(), size = running.pagePixels] {
                return image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            }));
        } else {
            watcher.setFuture(QtConcurrent::run(renderPreview, document, turns, running));
        }
    }

    core::DocumentPageSource document;
    int turns;
    PreviewRequest wanted, running, cached;
    QImage preview;
    QTimer debounce;
    QFutureWatcher<QImage> watcher;
};
} // namespace

void addPagePreview(QGraphicsScene *scene, const QImage &image, const PagePreviewSource &source)
{
    scene->addItem(new PagePreviewItem(image, source));
}

QIcon fitPageIcon()
{
    QIcon icon;
    for (int size : {16, 20, 24, 32, 40, 48, 64}) {
        QPixmap pixmap(size, size);
        pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.scale(size / 20., size / 20.);
        painter.setPen(QPen(QColor("#216ec1"), 1.6, Qt::SolidLine, Qt::RoundCap));
        painter.setBrush(QColor("#c9dff8"));
        painter.drawRoundedRect(QRectF(6, 4, 8, 12), 1, 1);
        painter.translate(10, 10);
        for (int corner = 0; corner < 4; ++corner) {
            painter.drawLine(-8, -8, -5, -8);
            painter.drawLine(-8, -8, -8, -5);
            painter.rotate(90);
        }
        painter.end();
        icon.addPixmap(pixmap);
    }
    return icon;
}

} // namespace yagf::ui
