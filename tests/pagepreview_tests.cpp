#include "pagepreview.h"
#include "regionoutline.h"

#include <QGraphicsView>
#include <QPdfWriter>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

using namespace yagf;

class PagePreviewTests : public QObject {
    Q_OBJECT

    static QColor sample(QGraphicsView &view, QPointF point)
    {
        const auto screen = view.viewport()->grab().toImage();
        return screen.pixelColor(view.mapFromScene(point) * screen.devicePixelRatio());
    }

private slots:
    void constantBlockStroke()
    {
        QGraphicsScene scene;
        core::ImageRegion region;
        region.bounds = {10, 10, 30, 30};
        for (bool irregular : {false, true}) {
            if (irregular) region.parts = {{0, 0, 30, 15}, {0, 15, 20, 15}};
            auto *box = new ui::RegionOutline(region);
            scene.addItem(box);
            box->setPen(ui::overlayPen(Qt::black, 2));
            for (int zoom : {1, 4, 8}) {
                QImage image(50 * zoom, 50 * zoom, QImage::Format_RGB32);
                image.fill(Qt::white);
                QPainter painter(&image);
                scene.render(&painter, {}, {0, 0, 50, 50});
                painter.end();
                int ink = 0;
                for (int x = 0; x < 20 * zoom; ++x)
                    ink += image.pixelColor(x, 20 * zoom) == Qt::black;
                QCOMPARE(ink, 2);
            }
            scene.clear();
        }
    }

    void originalRasterAfterZoom()
    {
        QImage source(1000, 500, QImage::Format_RGB32);
        source.fill(Qt::white);
        for (int x = 0; x < source.width(); x += 5)
            for (int y = 0; y < source.height(); ++y) source.setPixelColor(x, y, Qt::black);
        QGraphicsScene scene;
        ui::addPagePreview(&scene, source);
        QGraphicsView view(&scene);
        view.resize(280, 200);
        view.show();
        const qreal reduction = .2 / view.devicePixelRatioF();
        view.scale(reduction, reduction);
        // Every five columns have one black pixel, even after zooming back out.
        QTRY_VERIFY(qAbs(sample(view, {500, 250}).red() - 204) < 3);
        view.setTransform(QTransform::fromScale(4, 4));
        view.centerOn(500, 250);
        QVERIFY(sample(view, {500.5, 250}).red() < 60);
        QVERIFY(sample(view, {502, 250}).red() > 250);
        view.setTransform(QTransform::fromScale(reduction, reduction));
        QTRY_VERIFY(qAbs(sample(view, {500, 250}).red() - 204) < 3);
    }

    void pdfPageZoomAndPan()
    {
        if (QStandardPaths::findExecutable("pdftoppm").isEmpty()) QSKIP("pdftoppm unavailable");
        QTemporaryDir directory;
        const QString path = directory.filePath("two pages.pdf");
        {
            QPdfWriter writer(path);
            writer.setResolution(72);
            writer.setPageSize(QPageSize(QSize(600, 400)));
            writer.setPageMargins(QMarginsF());
            QPainter painter(&writer);
            painter.fillRect(0, 0, 600, 400, Qt::green);
            QVERIFY(writer.newPage());
            painter.fillRect(0, 0, 300, 400, Qt::red);
            painter.fillRect(300, 0, 300, 400, Qt::blue);
        }
        QGraphicsScene scene;
        QImage original(600, 400, QImage::Format_RGB32);
        original.fill(Qt::gray);
        ui::addPagePreview(&scene, original, {{path, 2}, {}});
        QGraphicsView view(&scene);
        view.resize(270, 180);
        view.show();
        view.fitInView(scene.sceneRect(), Qt::KeepAspectRatio);
        QTRY_COMPARE(sample(view, {100, 100}), QColor(Qt::red));
        view.setTransform(QTransform::fromScale(3.75, 3.75));
        view.centerOn(510, 300);
        QTRY_COMPARE(sample(view, {510, 300}), QColor(Qt::blue));
        view.centerOn(90, 90);
        QTRY_COMPARE(sample(view, {90, 90}), QColor(Qt::red));
        QCOMPARE(scene.sceneRect(), QRectF(original.rect()));
        auto *item = qgraphicsitem_cast<QGraphicsPixmapItem *>(scene.items().first());
        QVERIFY(item);
        QCOMPARE(item->pixmap().toImage(), original);

        scene.clear();
        core::PreprocessSettings edits;
        edits.quarterTurns = 1;
        ui::addPagePreview(&scene, original.transformed(QTransform().rotate(90)), {{path, 2}, edits});
        scene.setSceneRect(0, 0, 400, 600);
        view.centerOn(100, 510);
        QTRY_COMPARE(sample(view, {100, 510}), QColor(Qt::blue));
        view.centerOn(300, 90);
        QTRY_COMPARE(sample(view, {300, 90}), QColor(Qt::red));

        // A corrected raster must never be replaced with raw PDF content.
        scene.clear();
        edits.quarterTurns = 0;
        edits.deskewDegrees = 1.5;
        ui::addPagePreview(&scene, original, {{path, 2}, edits});
        scene.setSceneRect(original.rect());
        view.centerOn(100, 100);
        QTest::qWait(250);
        QCOMPARE(sample(view, {100, 100}), QColor(Qt::gray));
    }

    void djvuCropOrigin()
    {
        if (QStandardPaths::findExecutable("ddjvu").isEmpty() ||
            QStandardPaths::findExecutable("c44").isEmpty()) QSKIP("DjVu tools unavailable");
        QTemporaryDir directory;
        const QString input = directory.filePath("page.ppm");
        const QString path = directory.filePath("page.djvu");
        QImage image(400, 600, QImage::Format_RGB32);
        image.fill(Qt::white);
        QPainter painter(&image);
        painter.fillRect(0, 0, 400, 300, Qt::black);
        painter.end();
        QVERIFY(image.save(input));
        QCOMPARE(QProcess::execute("c44", {input, path}), 0);
        image.fill(Qt::gray);
        QGraphicsScene scene;
        ui::addPagePreview(&scene, image, {{path, 1}, {}});
        QGraphicsView view(&scene);
        view.resize(260, 200);
        view.scale(3, 3);
        view.show();
        view.centerOn(200, 80);
        QTRY_VERIFY(sample(view, {200, 80}).red() < 10);
        view.centerOn(200, 530);
        QTRY_VERIFY(sample(view, {200, 530}).red() > 245);
    }
};

QTEST_MAIN(PagePreviewTests)
#include "pagepreview_tests.moc"
