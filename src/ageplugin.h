#pragma once

#include "agearchive.h"
#include "archiveinterface.h"

#include <QByteArray>
#include <QStringList>

#include <atomic>

class AgePlugin : public Kerfuffle::ReadOnlyArchiveInterface
{
    Q_OBJECT

public:
    explicit AgePlugin(QObject *parent, const QVariantList &args);
    ~AgePlugin() override;

    bool list() override;
    bool testArchive() override;
    bool extractFiles(const QList<Kerfuffle::Archive::Entry *> &files,
                      const QString &destinationDirectory,
                      const Kerfuffle::ExtractionOptions &options) override;

    bool doKill() override;

private:
    bool prepare(const AgeHeader &header);
    bool ensureSecret(const AgeHeader &header);
    void clearSecret();
    void emitInfo(const AgeEntryInfo &info);
    AgeArchiveOptions makeOptions();

    QString m_ageProgram;
    AgeAuth m_auth = AgeAuth::Unknown;

    bool m_haveSecret = false;
    bool m_triedDefaultIdentities = false;
    bool m_retry = false;

    QByteArray m_secret;
    QStringList m_identityFiles;
    QString m_lastError;

    std::atomic_bool m_cancelRequested{false};
};
