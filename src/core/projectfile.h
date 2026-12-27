#pragma once

#include "ocrdocument.h"

#include <functional>

namespace yagf::core {

class ProjectFile {
public:
    enum class SaveStage { Checking, Preparing, Writing, CopyingSource };
    // Reports the completed share of a save in permille (0–1000), on the saving thread.
    using SaveProgress = std::function<void(int permille, SaveStage stage)>;

    static bool save(const QString &path, const OcrDocument &document, QString *error,
                     const SaveProgress &progress = {});
    static bool load(const QString &path, OcrDocument *document, QString *error);
    static bool savePortable(const QString &directory, const OcrDocument &document, QString *error,
                             const SaveProgress &progress = {});
    static bool loadPortable(const QString &directory, OcrDocument *document, QString *error);
};

} // namespace yagf::core
