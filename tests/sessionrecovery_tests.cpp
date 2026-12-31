#include "projectfile.h"
#include "sessionrecovery.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSysInfo>
#include <QTemporaryDir>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

using namespace yagf::core;

namespace {
OcrDocument sampleDocument()
{
    OcrDocument document;
    document.sourcePath = QStringLiteral("/tmp/book.pdf");
    document.totalPages = 3;
    for (int number : {1, 2}) {
        OcrPage page;
        page.number = number;
        page.width = 200;
        page.height = 100;
        page.words.append({1, 1, 1, 1, QRect(10, 20, 30, 12), QStringLiteral("page%1").arg(number),
                           QStringLiteral("page%1").arg(number), 90, false});
        document.replacePage(std::move(page));
    }
    return document;
}

QJsonArray pageFiles(const QString &checkpoint)
{
    QFile file(checkpoint);
    assert(file.open(QIODevice::ReadOnly));
    return QJsonDocument::fromJson(file.readAll()).object().value("page_files").toArray();
}

void testIncrementalCheckpoint(const QString &root)
{
    SessionRecovery recovery(root);
    const auto checkpoint = recovery.snapshotPath();
    const QDir pages(checkpoint + ".pages");
    auto book = sampleDocument();
    QString error;
    assert(recovery.save(book, {}, &error));
    const auto initial = pageFiles(checkpoint);
    assert(initial.size() == 2);

    book.page(2)->words[0].text = QStringLiteral("Edited");
    assert(recovery.save(book, {}, &error));
    const auto updated = pageFiles(checkpoint);
    assert(updated.size() == 2 && updated[0] == initial[0] && updated[1] != initial[1]);
    assert(pages.entryList({"*.json"}, QDir::Files).size() == 2);

    book.context.description = QStringLiteral("A book");
    assert(recovery.save(book, {}, &error));
    assert(pageFiles(checkpoint) == updated);

    auto invalid = book;
    invalid.page(1)->language = QStringLiteral("eng");
    invalid.page(2)->recognitionHistory.runs.append(RecognitionRun{});
    assert(!recovery.save(invalid, {}, &error));
    assert(pageFiles(checkpoint) == updated);
    assert(pages.entryList({"*.json"}, QDir::Files).size() == 2);
    OcrDocument restored;
    assert(ProjectFile::load(checkpoint, &restored, &error));
    assert(restored.context.description == book.context.description);
    assert(restored.page(1)->language.isEmpty());
    assert(restored.page(2)->words.first().text == QStringLiteral("Edited"));

    // A missing second page must not publish the first one to the caller.
    const auto second = pages.filePath(updated.at(1).toObject().value("id").toString() + ".json");
    const auto aside = second + ".keep";
    assert(QFile::rename(second, aside));
    restored.sourcePath = QStringLiteral("previous.pdf");
    restored.pages.clear();
    assert(!ProjectFile::load(checkpoint, &restored, &error) && !error.isEmpty());
    assert(restored.sourcePath == QStringLiteral("previous.pdf") && restored.pages.isEmpty());
    assert(QFile::rename(aside, second));

    book.removePage(2);
    assert(recovery.save(book, {}, &error));
    assert(pageFiles(checkpoint) == QJsonArray{updated[0]});
    assert(pages.entryList({"*.json"}, QDir::Files).size() == 1);
    assert(ProjectFile::load(checkpoint, &restored, &error));
    assert(restored.pages.size() == 1 && !restored.page(2));
    recovery.discard();
    assert(!pages.exists() && !QFileInfo::exists(checkpoint));
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    assert(directory.isValid());
    const QString root = directory.filePath(QStringLiteral("recovery"));
    QString error;

    testIncrementalCheckpoint(root);

    // Nothing is written until the first save, and a live session's copy is never offered.
    {
        SessionRecovery live(root);
        assert(!QFileInfo::exists(live.snapshotPath()));
        assert(live.save(sampleDocument(), {}, &error));
        assert(QFileInfo::exists(live.snapshotPath()));
        assert(!SessionRecovery::orphanedSnapshot(root));
        OcrDocument restored;
        assert(ProjectFile::load(live.snapshotPath(), &restored, &error));
        assert(restored.pages.size() == 2 && restored.page(2)->words.first().text == QStringLiteral("page2"));
    }
    // A session that ends normally leaves nothing behind.
    assert(!SessionRecovery::orphanedSnapshot(root));
    assert(QDir(root).entryList(QDir::Files).isEmpty());

    // Discarding (project saved or abandoned) removes the copy.
    {
        SessionRecovery live(root);
        assert(live.save(sampleDocument(), {}, &error));
        live.discard();
        assert(!QFileInfo::exists(live.snapshotPath()));
    }

    // A copy whose lock names a process that no longer exists is offered once.
    const QString crashed = QDir(root).filePath(QStringLiteral("crashed.yagf.json"));
    assert(ProjectFile::save(crashed, sampleDocument(), &error));
    QFile staleLock(QDir(root).filePath(QStringLiteral("crashed.lock")));
    assert(staleLock.open(QIODevice::WriteOnly));
    staleLock.write("2147483000\nyagf2\n" + QSysInfo::machineHostName().toUtf8() + "\n");
    staleLock.close();
    const auto orphan = SessionRecovery::orphanedSnapshot(root);
    assert(orphan && QFileInfo(orphan->path) == QFileInfo(crashed) && orphan->originalProject.isEmpty());
    SessionRecovery::removeSnapshot(orphan->path);
    assert(!SessionRecovery::orphanedSnapshot(root));

    // Changes to a saved project remember that project, so they can be saved back to it.
    const QString savedProject = directory.filePath(QStringLiteral("book.yagf.json"));
    QString leftSnapshot;
    {
        SessionRecovery live(root);
        assert(live.save(sampleDocument(), savedProject, &error));
        leftSnapshot = live.snapshotPath();
        assert(QFileInfo::exists(QString(leftSnapshot).replace(QStringLiteral(".yagf.json"), QStringLiteral(".origin"))));
        // Saving again as an untitled project forgets the origin.
        assert(live.save(sampleDocument(), {}, &error));
        assert(!QFileInfo::exists(QString(leftSnapshot).replace(QStringLiteral(".yagf.json"), QStringLiteral(".origin"))));
        assert(live.save(sampleDocument(), savedProject, &error));
        // Simulate a crash: the copy and its origin stay, the lock goes with the process.
        assert(QFile::rename(leftSnapshot, leftSnapshot + QStringLiteral(".keep")));
        assert(QDir().rename(leftSnapshot + ".pages", leftSnapshot + ".pages.keep"));
        assert(QFile::rename(QString(leftSnapshot).replace(QStringLiteral(".yagf.json"), QStringLiteral(".origin")),
                             leftSnapshot + QStringLiteral(".origin.keep")));
    }
    assert(QFile::rename(leftSnapshot + QStringLiteral(".keep"), leftSnapshot));
    assert(QDir().rename(leftSnapshot + ".pages.keep", leftSnapshot + ".pages"));
    assert(QFile::rename(leftSnapshot + QStringLiteral(".origin.keep"),
                         QString(leftSnapshot).replace(QStringLiteral(".yagf.json"), QStringLiteral(".origin"))));
    const auto savedOrphan = SessionRecovery::orphanedSnapshot(root);
    assert(savedOrphan && savedOrphan->path == QFileInfo(leftSnapshot).absoluteFilePath());
    assert(savedOrphan->originalProject == QFileInfo(savedProject).absoluteFilePath());
    OcrDocument restored;
    assert(ProjectFile::load(savedOrphan->path, &restored, &error));
    assert(restored.page(2)->words.first().text == QStringLiteral("page2"));
    SessionRecovery::removeSnapshot(savedOrphan->path);
    assert(!QDir(leftSnapshot + ".pages").exists());
    assert(QDir(root).entryList(QDir::Files).isEmpty());

    // A copy whose lock file disappeared is also orphaned; empty copies are dropped.
    assert(ProjectFile::save(crashed, sampleDocument(), &error));
    assert(SessionRecovery::orphanedSnapshot(root));
    SessionRecovery::removeSnapshot(crashed);
    QFile empty(QDir(root).filePath(QStringLiteral("empty.yagf.json")));
    assert(empty.open(QIODevice::WriteOnly));
    empty.close();
    assert(!SessionRecovery::orphanedSnapshot(root));
    assert(!QFileInfo::exists(empty.fileName()));
    return 0;
}
