#include "ui/mainwindow.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QIcon>
#include <QTimer>
#include <QUrl>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationVersion(QStringLiteral(YAGF_VERSION));
    QApplication::setApplicationName(QStringLiteral("yagf2"));
    QApplication::setApplicationDisplayName(QStringLiteral("YAGF " YAGF_VERSION));
    QApplication::setDesktopFileName(QStringLiteral("io.github.andrei_b.YAGF"));
    QIcon icon(QStringLiteral(":/legacy/yagf-48.png"));
    icon.addFile(QStringLiteral(":/legacy/yagf.png"));
    QApplication::setWindowIcon(icon);
    QCommandLineParser parser;
    parser.setApplicationDescription(QApplication::applicationDisplayName() + QStringLiteral(" OCR studio"));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({QStringLiteral("paddleocr-vl-url"),
        QStringLiteral("Use a PaddleOCR-VL YAGF bridge as the page OCR backend."), QStringLiteral("url")});
    parser.addPositionalArgument(QStringLiteral("document"), QStringLiteral("Images, JP2 folder or ZIP, PDF, DjVu or YAGF project to open."),
                                 QStringLiteral("[document ...]"));
    parser.process(app);

    yagf::ui::MainWindow window;
    if (parser.isSet(QStringLiteral("paddleocr-vl-url")) &&
        !window.usePaddleVlService(QUrl(parser.value(QStringLiteral("paddleocr-vl-url"))))) {
        qCritical("Enter a valid HTTP(S) base URL for --paddleocr-vl-url.");
        return 2;
    }
    if (!parser.positionalArguments().isEmpty()) {
        const auto paths = parser.positionalArguments();
        const QString path = paths.first();
        if (paths.size() == 1 && (path.endsWith(QStringLiteral(".yagf.json"), Qt::CaseInsensitive) ||
                                  path.endsWith(QStringLiteral(".yagfproj"), Qt::CaseInsensitive)))
            window.loadProject(path);
        else window.loadSources(paths);
    }
    window.show();
    if (parser.positionalArguments().isEmpty())
        QTimer::singleShot(0, &window, &yagf::ui::MainWindow::restoreLastSession);
    return QApplication::exec();
}
