#pragma once

#include "queries.h"

#include <QByteArray>
#include <QString>

/**
 * Asks for an age identity when the archive is encrypted to a key.
 *
 * Ark's PasswordNeededQuery uses a hidden single-line field and cannot load a
 * key file, which is awkward for SSH keys.  This query keeps the same hidden
 * field for pasted keys and adds a file picker.
 */
class AgeIdentityQuery : public Kerfuffle::Query
{
public:
    AgeIdentityQuery(const QString &archiveFileName, const QString &previousError);
    ~AgeIdentityQuery() override;

    void execute() override;

    bool responseCancelled() const;
    QByteArray identity() const;

private:
    QString m_archiveFileName;
    QString m_previousError;
    QByteArray m_identity;
    QByteArray m_loadedFile;
    bool m_cancelled = true;
};
