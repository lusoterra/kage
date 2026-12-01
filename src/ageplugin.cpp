#include "ageplugin.h"
#include "ageformat.h"
#include "agequeries.h"

#include "archiveentry.h"
#include "options.h"
#include "queries.h"

#include <KLocalizedString>
#include <KPluginFactory>

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

#include <utility>

namespace
{

QString findAgeProgram()
{
    const QString forced = qEnvironmentVariable("KAGE_AGE_BINARY");
    if (!forced.isEmpty()) {
        return forced;
    }

    const QStringList candidates = {
        QStringLiteral("age"),
        QStringLiteral("rage"),
    };
    for (const QString &candidate : candidates) {
        const QString path = QStandardPaths::findExecutable(candidate);
        if (!path.isEmpty()) {
            return path;
        }
    }
    return {};
}

QStringList defaultIdentityFiles()
{
    QStringList files;

    const QString configDir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    const QStringList relative = {
        QStringLiteral("age/keys.txt"),
        QStringLiteral("age/identity"),
        QStringLiteral("rage/identity"),
    };
    for (const QString &path : relative) {
        const QString candidate = configDir + QLatin1Char('/') + path;
        if (QFileInfo::exists(candidate)) {
            files.append(candidate);
        }
    }

    const QString home = QDir::homePath();
    const QStringList sshKeys = {
        QStringLiteral(".ssh/id_ed25519"),
        QStringLiteral(".ssh/id_rsa"),
    };
    for (const QString &path : sshKeys) {
        const QString candidate = home + QLatin1Char('/') + path;
        if (QFileInfo::exists(candidate)) {
            files.append(candidate);
        }
    }

    files.removeDuplicates();
    return files;
}

} // namespace

AgePlugin::AgePlugin(QObject *parent, const QVariantList &args)
    : Kerfuffle::ReadOnlyArchiveInterface(parent, args)
    , m_ageProgram(findAgeProgram())
{
}

AgePlugin::~AgePlugin()
{
    m_cancelRequested = true;
    clearSecret();
}

bool AgePlugin::prepare(const AgeHeader &header)
{
    if (m_auth != header.auth) {
        clearSecret();
        m_triedDefaultIdentities = false;
        m_retry = false;
        m_auth = header.auth;
    }

    if (m_ageProgram.isEmpty()) {
        Q_EMIT error(i18n("Neither age nor rage was found in PATH."));
        return false;
    }

    return true;
}

bool AgePlugin::ensureSecret(const AgeHeader &header)
{
    if (m_haveSecret) {
        return true;
    }

    if (header.auth == AgeAuth::Passphrase) {
        Kerfuffle::PasswordNeededQuery query(filename(), m_retry);
        Q_EMIT userQuery(&query);
        query.waitForResponse();

        if (query.responseCancelled()) {
            Q_EMIT cancelled();
            return false;
        }

        QString password = query.password();
        if (password.isEmpty()) {
            Q_EMIT cancelled();
            return false;
        }

        m_secret = password.toUtf8();
        // Wipe the temporary UTF-16 copy before it is freed.  (The query's own
        // buffer is owned by Kerfuffle and cleared there.)
        password.fill(QChar(u'\0'));
        m_haveSecret = true;
        m_retry = false;
        return true;
    }

    if (!m_triedDefaultIdentities) {
        m_triedDefaultIdentities = true;
        m_identityFiles = defaultIdentityFiles();
        if (!m_identityFiles.isEmpty()) {
            m_secret.clear();
            m_haveSecret = true;
            return true;
        }
    }

    AgeIdentityQuery query(filename(), m_lastError);
    Q_EMIT userQuery(&query);
    query.waitForResponse();

    if (query.responseCancelled()) {
        Q_EMIT cancelled();
        return false;
    }

    m_secret = query.identity();
    if (m_secret.isEmpty()) {
        Q_EMIT cancelled();
        return false;
    }

    m_identityFiles.clear();
    m_haveSecret = true;
    m_retry = false;
    return true;
}

void AgePlugin::clearSecret()
{
    m_secret.fill('\0');
    m_secret.clear();
    m_identityFiles.clear();
    m_haveSecret = false;
}

AgeArchiveOptions AgePlugin::makeOptions()
{
    AgeArchiveOptions options;
    options.archivePath = filename();
    options.program = m_ageProgram;
    options.auth = m_auth;
    options.secret = m_secret;
    options.identityFiles = m_identityFiles;
    options.cancel = &m_cancelRequested;
    options.progress = [this](double value) {
        Q_EMIT progress(value);
    };
    options.askUser = [this](Kerfuffle::Query *query) {
        Q_EMIT userQuery(query);
    };
    return options;
}

void AgePlugin::emitInfo(const AgeEntryInfo &info)
{
    auto *entry = new Kerfuffle::Archive::Entry();
    entry->setProperty("fullPath", info.fullPath);
    entry->setProperty("displayName", info.displayName);
    entry->setProperty("isDirectory", info.isDirectory);
    entry->setProperty("isExecutable", info.isExecutable);
    entry->setProperty("isPasswordProtected", true);

    if (info.sizeSet) {
        entry->setProperty("size", info.size);
    }
    if (info.compressedSizeSet) {
        entry->setProperty("compressedSize", info.compressedSize);
        entry->compressedSizeIsSet = true;
    }
    if (info.isSparse) {
        entry->setProperty("isSparse", true);
        entry->setProperty("sparseSize", info.sparseSize);
    }
    if (!info.permissions.isEmpty()) {
        entry->setProperty("permissions", info.permissions);
    }
    if (!info.owner.isEmpty()) {
        entry->setProperty("owner", info.owner);
    }
    if (!info.group.isEmpty()) {
        entry->setProperty("group", info.group);
    }
    if (!info.link.isEmpty()) {
        entry->setProperty("link", info.link);
    }
    if (info.timestamp.isValid()) {
        entry->setProperty("timestamp", info.timestamp);
    }

    Q_EMIT this->entry(entry);
}

bool AgePlugin::list()
{
    m_cancelRequested = false;

    const AgeHeader header = readAgeHeader(filename());
    if (!header.valid) {
        Q_EMIT error(header.error);
        return false;
    }
    if (!prepare(header)) {
        return false;
    }

    for (;;) {
        if (!ensureSecret(header)) {
            return false;
        }

        QList<AgeEntryInfo> entries;
        QString filterName;
        QString errorMessage;
        bool authFailed = false;

        AgeArchiveOptions options = makeOptions();
        const bool ok = listAgeArchive(options, entries, &filterName, &errorMessage, &authFailed);
        options.secret.fill('\0');

        if (ok) {
            m_lastError.clear();
            m_retry = false;
            setPassword(QStringLiteral("age"));

            for (const AgeEntryInfo &info : std::as_const(entries)) {
                emitInfo(info);
            }
            Q_EMIT encryptionMethodFound(QStringLiteral("age"));
            if (!filterName.isEmpty()) {
                Q_EMIT compressionMethodFound(filterName);
            }
            return true;
        }

        if (m_cancelRequested.load()) {
            Q_EMIT cancelled();
            return false;
        }

        if (authFailed) {
            clearSecret();
            m_lastError = errorMessage;
            m_retry = true;
            continue;
        }

        Q_EMIT error(errorMessage);
        return false;
    }
}

bool AgePlugin::testArchive()
{
    m_cancelRequested = false;

    const AgeHeader header = readAgeHeader(filename());
    if (!header.valid) {
        Q_EMIT error(header.error);
        return false;
    }
    if (!prepare(header)) {
        return false;
    }

    for (;;) {
        if (!ensureSecret(header)) {
            return false;
        }

        QString errorMessage;
        bool authFailed = false;

        AgeArchiveOptions options = makeOptions();
        const bool ok = testAgeArchive(options, &errorMessage, &authFailed);
        options.secret.fill('\0');

        if (ok) {
            m_lastError.clear();
            m_retry = false;
            Q_EMIT testSuccess();
            return true;
        }

        if (m_cancelRequested.load()) {
            Q_EMIT cancelled();
            return false;
        }

        if (authFailed) {
            clearSecret();
            m_lastError = errorMessage;
            m_retry = true;
            continue;
        }

        Q_EMIT error(errorMessage);
        return false;
    }
}

bool AgePlugin::extractFiles(const QList<Kerfuffle::Archive::Entry *> &files,
                             const QString &destinationDirectory,
                             const Kerfuffle::ExtractionOptions &options)
{
    m_cancelRequested = false;

    const AgeHeader header = readAgeHeader(filename());
    if (!header.valid) {
        Q_EMIT error(header.error);
        return false;
    }
    if (!prepare(header)) {
        return false;
    }

    for (;;) {
        if (!ensureSecret(header)) {
            return false;
        }

        QString errorMessage;
        bool authFailed = false;
        bool userCancelled = false;
        int writtenEntries = 0;

        AgeArchiveOptions archiveOptions = makeOptions();
        const bool ok = extractAgeArchive(archiveOptions,
                                          files,
                                          destinationDirectory,
                                          options,
                                          &errorMessage,
                                          &authFailed,
                                          &userCancelled,
                                          &writtenEntries);
        archiveOptions.secret.fill('\0');

        if (ok) {
            m_lastError.clear();
            m_retry = false;
            return true;
        }

        if (userCancelled || m_cancelRequested.load()) {
            Q_EMIT cancelled();
            return false;
        }

        if (authFailed && writtenEntries == 0) {
            clearSecret();
            m_lastError = errorMessage;
            m_retry = true;
            continue;
        }

        Q_EMIT error(errorMessage);
        return false;
    }
}

bool AgePlugin::doKill()
{
    m_cancelRequested = true;
    return true;
}

K_PLUGIN_CLASS_WITH_JSON(AgePlugin, "kerfuffle_age.json")

#include "ageplugin.moc"
