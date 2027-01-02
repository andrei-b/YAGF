#include "imageprocessor.h"

#include <QPainter>
#include <QTransform>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cmath>

using yagf::core::PreprocessSettings;
using yagf::processing::ImageProcessor;

static void testDescreenTextLine()
{
    QImage line(384,128,QImage::Format_Grayscale8);
    line.fill(Qt::white);
    line.setDotsPerMeterX(11811);
    line.setDotsPerMeterY(11811);
    const auto unchanged=[](const QImage &im) {
        assert(ImageProcessor::descreenTextLine(im).cacheKey()==im.cacheKey());
    };
    unchanged(line);
    // Fine, widely scattered points alone must remain untouched.
    for (int y=4;y<124;y+=8)
        for (int x=4;x<380;x+=8) line.scanLine(y)[x]=0;
    unchanged(line);
    line.fill(Qt::white);
    // Dense pairs of tiny dots forming large strokes.
    for (int start : {24,108,196,280})
        for (int y=16;y<112;y+=2)
            for (int x=start;x<start+24;x+=4) {
                line.scanLine(y)[x]=0;
                line.scanLine(y)[x+1]=0;
            }
    const auto original=line.copy();
    const auto result=ImageProcessor::descreenTextLine(line);
    assert(line==original && result.size()==line.size());
    assert(result.dotsPerMeterX()==11811 && result.dotsPerMeterY()==11811);
    assert(result.constScanLine(50)[36]>100 && result.constScanLine(50)[36]<210);
    assert(result.constScanLine(50)[75]==255);
    unchanged(result);
    unchanged(line.copy(0,0,180,48));
    // Solid type, including a small raised glyph, rules out filtering.
    QPainter painter(&line);
    painter.fillRect(60,40,18,55,Qt::black);
    painter.fillRect(80,23,10,19,Qt::black);
    painter.end();
    unchanged(line);
}

int main()
{
    testDescreenTextLine();
    QImage clean(900, 650, QImage::Format_ARGB32);
    clean.fill(Qt::white);
    {
        QPainter painter(&clean);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Qt::black);
        for (int line = 0; line < 7; ++line)
            for (int word = 0; word < 6; ++word)
                painter.drawRect(90 + word * 115, 80 + line * 75, 55 + (word % 3) * 11, 10);
    }
    const QImage skewed = clean.transformed(QTransform().rotate(4.0), Qt::SmoothTransformation);
    const auto assessment = ImageProcessor::assess(skewed);
    assert(assessment.has_value());
    assert(std::abs(assessment->skewDegrees - 4.0) < 1.5);
    const auto corrected = ImageProcessor::apply(skewed, {.deskewDegrees = assessment->skewDegrees});
    assert(corrected.has_value());
    const auto after = ImageProcessor::assess(*corrected);
    assert(after.has_value());
    assert(std::abs(after->skewDegrees) < 1.0);

    QImage faded(25, 25, QImage::Format_ARGB32);
    faded.fill(qRgb(200, 200, 200));
    for (int y = 4; y < 20; ++y)
        for (int x = 4; x < 20; ++x) faded.setPixel(x, y, qRgb(115, 115, 115));
    faded.setPixel(2, 2, Qt::black);
    const auto improved = ImageProcessor::apply(faded, {.autoContrast = true, .denoise = true});
    assert(improved.has_value());
    assert(qGray(improved->pixel(22, 22)) > 240);
    assert(qGray(improved->pixel(10, 10)) < 20);
    assert(qGray(improved->pixel(2, 2)) > 150);
    QImage faint(25, 25, QImage::Format_ARGB32);
    faint.fill(qRgb(205, 205, 205));
    for (int y = 4; y < 20; ++y)
        for (int x = 4; x < 20; ++x) faint.setPixel(x, y, qRgb(198, 198, 198));
    const auto restored = ImageProcessor::apply(faint, {.autoContrast = true});
    assert(restored.has_value());
    assert(qGray(restored->pixel(10, 10)) < 20);
    assert(qGray(restored->pixel(22, 22)) > 240);
    assert(!ImageProcessor::assess(QImage()).has_value());
    assert(!ImageProcessor::apply(clean, {.deskewDegrees = 25.0}).has_value());
    // Strong shadows make a global Otsu threshold classify much of the paper
    // as ink. Local binarization must still recover the text's actual tilt.
    QImage uneven(1200,900,QImage::Format_RGB32);
    for(int y=0;y<uneven.height();++y) for(int x=0;x<uneven.width();++x) {
        const int paper=75+170*x/uneven.width();
        uneven.setPixel(x,y,qRgb(paper,paper,paper));
    }
    {
        QPainter painter(&uneven);
        for(int row=0;row<16;++row)for(int column=0;column<30;++column) {
            const int x=80+column*34, y=80+row*44;
            const int ink=qMax(0,75+170*x/uneven.width()-55);
            painter.fillRect(x,y,18,10,QColor(ink,ink,ink));
        }
    }
    uneven.setDotsPerMeterX(11811);uneven.setDotsPerMeterY(11811);
    const auto tilted=uneven.transformed(QTransform().rotate(5.0),Qt::SmoothTransformation);
    const auto unevenAssessment=ImageProcessor::assess(tilted);
    assert(unevenAssessment && std::abs(unevenAssessment->skewDegrees-5.0)<0.6);
    const auto binary=ImageProcessor::apply(uneven,{.adaptiveBinarization=true});
    assert(binary && qGray(binary->pixel(10,20))==255 && qGray(binary->pixel(1000,20))==255);
    assert(qGray(binary->pixel(82,82))==0);
    assert(binary->dotsPerMeterY()==11811);
    // Confident words calibrate the entire page, including unread strokes
    // outside those boxes. Speckles on the paper should disappear.
    QImage speckled = uneven;
    for (int y = 5; y < 55; y += 7) {
        for (int x = 20; x < 1100; x += 9) {
            const int speck = qGray(uneven.pixel(x, y)) - 25;
            speckled.setPixel(x, y, qRgb(speck, speck, speck));
        }
    }
    const QVector<QRect> boxes{{76,76,28,18}, {110,76,28,18}, {144,76,28,18}};
    const int threshold = ImageProcessor::estimateInkThreshold(speckled, boxes);
    assert(threshold > 0);
    const auto guided = ImageProcessor::apply(speckled, {.adaptiveBinarization=true, .inkThreshold=threshold});
    const auto legacy = ImageProcessor::apply(speckled, {.adaptiveBinarization=true});
    assert(guided && legacy);
    assert(qGray(legacy->pixel(20,5)) == 0 && qGray(guided->pixel(20,5)) == 255);
    assert(qGray(guided->pixel(423,390)) == 0);
    assert(ImageProcessor::estimateInkThreshold(speckled, {}) == 0);
    const auto leveled = ImageProcessor::apply(uneven, {.levelShadows=true});
    assert(leveled && qGray(leveled->pixel(15, 30)) > 220);
    assert(qGray(leveled->pixel(895, 30)) > 235);
    assert(qGray(leveled->pixel(82, 82)) + 55 < qGray(leveled->pixel(82, 70)));

    for (int sign : {-1, 1}) {
        // Generate a curved target with known, independent pixel coordinates.
        QImage curve(800, 600, QImage::Format_RGB32);
        curve.fill(Qt::white);
        for (int x = 20; x < 780; ++x) {
            if (x % 17 < 4) continue;
            const double t = x / 799.;
            const int displacement = qRound(sign * 30 * 4*t*(1-t));
            for (int baseline = 50; baseline <= 550; baseline += 40)
                for (int y = baseline; y < baseline+7; ++y)
                    curve.setPixelColor(x, y+displacement, Qt::black);
        }
        // Symbols on the page boundaries must survive as well.
        curve.setPixelColor(0, 0, Qt::red);
        curve.setPixelColor(400, 599, Qt::blue);
        const auto estimated = ImageProcessor::estimateBendPercent(curve);
        assert(estimated && std::abs(*estimated - sign*5.) < .65);
        const auto flat = ImageProcessor::apply(curve, {.bendPercent=sign*5.});
        assert(flat && flat->size() == QSize(800, 630));
        const int margin = sign > 0 ? 30 : 0;
        assert(flat->pixelColor(0, margin) == Qt::red);
        assert(flat->pixelColor(400, 599 + margin - sign*30) == Qt::blue);
        for (int x : {208, 401, 685})
            assert(flat->pixelColor(x, 132 + margin) == Qt::black);
        const auto residual = ImageProcessor::estimateBendPercent(*flat);
        assert(residual && *residual == 0.);
    }
    assert(!ImageProcessor::apply(clean, {.bendPercent=9}));
    QImage blank(800, 600, QImage::Format_RGB32);
    blank.fill(Qt::white);
    assert(!ImageProcessor::estimateBendPercent(blank));
    const auto rotate=ImageProcessor::apply(uneven,{.quarterTurns=1,.adaptiveBinarization=true});
    assert(rotate && rotate->size()==QSize(900,1200));
    assert(!ImageProcessor::apply(uneven,{.quarterTurns=4}));

}
