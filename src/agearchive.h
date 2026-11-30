#pragma once

#include "ageformat.h"
#include "archiveentry.h"

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>

namespace Kerfuffle
{
class ExtractionOptions;
class Query;
} // namespace Kerfuffle

struct AgeEntryInfo {
    QString fullPath;
    QString displayName;
    qulonglong size = 0;
    bool sizeSet = false;
    qulonglong compressedSize = 0;
    bool compressedSizeSet = false;
    bool isDirectory = false;
    bool isExecutable = false;
    bool isSparse = false;
    qulonglong sparseSize = 0;
    QString permissions;
    QString owner;
    QString group;
    QString link;
    QDateTime timestamp;
};

struct AgeArchiveOptions {
    QString archivePath;
    QString program;
    AgeAuth auth;
    QByteArray secret;
    QStringList identityFiles;
    const std::atomic_bool *cancel = nullptr;
    std::function<void(double)> progress;
    std::function<void(Kerfuffle::Query *)> askUser;
};

bool listAgeArchive(const AgeArchiveOptions &options,
                    QList<AgeEntryInfo> &entries,
                    QString *filterName,
                    QString *error,
                    bool *authFailed);

bool extractAgeArchive(const AgeArchiveOptions &options,
                       const QList<Kerfuffle::Archive::Entry *> &files,
                       const QString &destinationDirectory,
                       const Kerfuffle::ExtractionOptions &extractionOptions,
                       QString *error,
                       bool *authFailed,
                       bool *cancelled,
                       int *writtenEntries);

bool testAgeArchive(const AgeArchiveOptions &options, QString *error, bool *authFailed);
