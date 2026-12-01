#include "agearchive.h"
#include "agebackend.h"

#include "archiveentry.h"
#include "archiveinterface.h"
#include "options.h"
#include "queries.h"

#include <archive.h>
#include <archive_entry.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace
{

QString entryPath(struct archive_entry *entry)
{
    const wchar_t *wide = archive_entry_pathname_w(entry);
    if (wide) {
        return QString::fromWCharArray(wide);
    }
    const char *narrow = archive_entry_pathname(entry);
    return narrow ? QFile::decodeName(narrow) : QString();
}

QString normalizePath(QString path)
{
    path = QDir::fromNativeSeparators(path);
    while (path.startsWith(QStringLiteral("./"))) {
        path.remove(0, 2);
    }
    while (path.startsWith(QLatin1Char('/'))) {
        path.remove(0, 1);
    }
    while (path.endsWith(QLatin1Char('/'))) {
        path.chop(1);
    }
    return path;
}

bool stripSuffix(QString &name, const QString &suffix, Qt::CaseSensitivity cs = Qt::CaseInsensitive)
{
    if (name.endsWith(suffix, cs)) {
        name.chop(suffix.size());
        return true;
    }
    return false;
}

QString deriveRawName(const QString &archivePath, const QString &filterName)
{
    QString name = QFileInfo(archivePath).fileName();
    stripSuffix(name, QStringLiteral(".age"));

    const QString filter = filterName.toLower();
    if (filter == QStringLiteral("gzip")) {
        if (!stripSuffix(name, QStringLiteral(".svgz"))) {
            stripSuffix(name, QStringLiteral(".gz"));
        } else {
            name.chop(1);
        }
    } else if (filter == QStringLiteral("bzip2")) {
        if (!stripSuffix(name, QStringLiteral(".bz2"))) {
            stripSuffix(name, QStringLiteral(".bz"));
        }
    } else if (filter == QStringLiteral("xz")) {
        stripSuffix(name, QStringLiteral(".xz"));
    } else if (filter == QStringLiteral("zstd")) {
        if (!stripSuffix(name, QStringLiteral(".zst"))) {
            stripSuffix(name, QStringLiteral(".zstd"));
        }
    } else if (filter == QStringLiteral("lz4")) {
        stripSuffix(name, QStringLiteral(".lz4"));
    } else if (filter == QStringLiteral("lzip")) {
        stripSuffix(name, QStringLiteral(".lz"));
    } else if (filter == QStringLiteral("compress")) {
        stripSuffix(name, QStringLiteral(".Z"), Qt::CaseSensitive);
    } else if (filter == QStringLiteral("lzma")) {
        stripSuffix(name, QStringLiteral(".lzma"));
    } else if (filter == QStringLiteral("lrzip")) {
        stripSuffix(name, QStringLiteral(".lrz"));
    } else if (filter == QStringLiteral("lzop")) {
        stripSuffix(name, QStringLiteral(".lzo"));
    }

    if (name.isEmpty()) {
        name = QStringLiteral("data");
    }
    return name;
}

bool needsSeek(const QByteArray &prefix)
{
    static const QByteArray sevenZip = QByteArray::fromHex("377abcaf271c");
    static const QByteArray rar = QByteArray::fromHex("526172211a07");

    if (prefix.startsWith(sevenZip) || prefix.startsWith(rar)) {
        return true;
    }
    if (prefix.startsWith(QByteArrayLiteral("xar!")) || prefix.startsWith(QByteArrayLiteral("MSCF"))) {
        return true;
    }
    if (prefix.size() >= 32774 && prefix.mid(32769, 5) == QByteArrayLiteral("CD001")) {
        return true;
    }
    return false;
}

int createMemoryFile(QString *error)
{
#if defined(__linux__) && defined(SYS_memfd_create)
    const int fd = static_cast<int>(::syscall(SYS_memfd_create, "kage-plaintext", MFD_CLOEXEC));
    if (fd >= 0) {
        return fd;
    }
#endif
    *error = QStringLiteral(
        "This archive format needs a seekable stream, but an anonymous memory file could not be created.");
    return -1;
}

// Seek-based formats (7z, rar, cab, xar, iso) are buffered into an anonymous
// memory file before parsing.  That buffer is roughly the size of the input but
// lives in RAM/swap, so a pathological input could exhaust memory.  Cap it; the
// ceiling can be raised (or disabled with 0) via KAGE_MAX_PLAINTEXT_MB.
qint64 maxBufferedPlaintext()
{
    static const qint64 limit = []() -> qint64 {
        bool ok = false;
        const qlonglong mb = qgetenv("KAGE_MAX_PLAINTEXT_MB").toLongLong(&ok);
        if (!ok) {
            return qint64(4096) * 1024 * 1024; // default 4 GiB
        }
        if (mb <= 0) {
            return 0; // unlimited
        }
        return qint64(mb) * 1024 * 1024;
    }();
    return limit;
}

bool writeAll(int fd, const char *data, qint64 size, QString *error)
{
    qint64 written = 0;
    while (written < size) {
        const ssize_t n = ::write(fd, data + written, static_cast<size_t>(size - written));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            *error = QStringLiteral("Could not write the decrypted stream to memory: %1")
                         .arg(QString::fromLocal8Bit(strerror(errno)));
            return false;
        }
        written += n;
    }
    return true;
}

int writeHeaderToDisk(struct archive *writer, struct archive_entry *entry)
{
    return archive_write_header(writer, entry);
}

} // namespace

class AgeArchiveSession
{
public:
    explicit AgeArchiveSession(const AgeArchiveOptions &options)
        : m_options(options)
    {
    }

    ~AgeArchiveSession()
    {
        if (m_archive) {
            archive_read_free(m_archive);
        }
        if (m_memfd >= 0) {
            ::close(m_memfd);
        }
        delete m_stream;
        m_prefix.fill('\0');
        m_readBuffer.fill('\0');
    }

    bool open(QString *error, bool *authFailed)
    {
        *authFailed = false;
        m_encryptedSize = QFileInfo(m_options.archivePath).size();

        m_stream = new AgeStream(m_options.program,
                                 m_options.archivePath,
                                 m_options.auth,
                                 m_options.secret,
                                 m_options.identityFiles);
        if (!m_stream->start(error)) {
            return false;
        }

        m_prefix.resize(64 * 1024);
        qint64 received = 0;
        while (received < m_prefix.size()) {
            if (cancelled()) {
                abort();
                *error = QStringLiteral("Cancelled.");
                return false;
            }
            const qint64 n = m_stream->read(m_prefix.data() + received, m_prefix.size() - received);
            if (n < 0) {
                *error = QStringLiteral("Could not read the decrypted stream.");
                return false;
            }
            if (n == 0) {
                break;
            }
            received += n;
        }
        m_prefix.resize(received);
        m_emptyPlaintext = (received == 0);

        m_archive = archive_read_new();
        if (!m_archive) {
            *error = QStringLiteral("Could not allocate the archive reader.");
            return false;
        }
        archive_read_support_filter_all(m_archive);
        archive_read_support_format_all(m_archive);
        archive_read_support_format_raw(m_archive);

        if (needsSeek(m_prefix)) {
            m_memfd = createMemoryFile(error);
            if (m_memfd < 0) {
                return false;
            }
            if (!writeAll(m_memfd, m_prefix.constData(), m_prefix.size(), error)) {
                return false;
            }

            const qint64 limit = maxBufferedPlaintext();
            qint64 bufferedBytes = m_prefix.size();

            QByteArray buffer(64 * 1024, '\0');
            for (;;) {
                if (cancelled()) {
                    abort();
                    *error = QStringLiteral("Cancelled.");
                    return false;
                }
                const qint64 n = m_stream->read(buffer.data(), buffer.size());
                if (n < 0) {
                    *error = QStringLiteral("Could not read the decrypted stream.");
                    return false;
                }
                if (n == 0) {
                    break;
                }
                bufferedBytes += n;
                if (limit > 0 && bufferedBytes > limit) {
                    abort();
                    *error = QStringLiteral(
                        "The decrypted data exceeds the %1 MiB in-memory limit for this archive "
                        "format. Raise KAGE_MAX_PLAINTEXT_MB to open it.")
                                 .arg(limit / (1024 * 1024));
                    return false;
                }
                if (!writeAll(m_memfd, buffer.constData(), n, error)) {
                    return false;
                }
            }
            buffer.fill('\0');

            AgeProcessResult result;
            if (!m_stream->finish(&result)) {
                m_verified = true;
                m_processResult = result;
                *error = result.error;
                *authFailed = result.authFailed;
                return false;
            }
            m_verified = true;
            m_processResult = result;

            if (::lseek(m_memfd, 0, SEEK_SET) < 0) {
                *error = QStringLiteral("Could not rewind the decrypted stream.");
                return false;
            }
            if (archive_read_open_fd(m_archive, m_memfd, 64 * 1024) != ARCHIVE_OK) {
                *error = QString::fromUtf8(archive_error_string(m_archive));
                return false;
            }
        } else if (archive_read_open(m_archive, this, openCallback, readCallback, closeCallback) != ARCHIVE_OK) {
            *error = QString::fromUtf8(archive_error_string(m_archive));
            return false;
        }

        const char *filter = archive_filter_name(m_archive, 0);
        if (filter && qstrcmp(filter, "none") != 0) {
            m_filterName = QString::fromLatin1(filter);
        }
        m_rawName = deriveRawName(m_options.archivePath, m_filterName);
        return true;
    }

    struct archive *reader() const
    {
        return m_archive;
    }

    bool finish(QString *error, bool *authFailed)
    {
        *authFailed = false;
        if (!m_stream) {
            *error = QStringLiteral("The decryption process was never started.");
            return false;
        }

        if (!m_verified) {
            AgeProcessResult result;
            const bool ok = m_stream->finish(&result);
            m_verified = true;
            m_processResult = result;
            if (!ok) {
                *error = result.error;
                *authFailed = result.authFailed;
                return false;
            }
        }

        if (m_processResult.cancelled) {
            *error = QStringLiteral("Cancelled.");
            return false;
        }
        if (m_readError) {
            *error = m_processResult.error.isEmpty()
                ? QStringLiteral("Could not read the decrypted stream.")
                : m_processResult.error;
            *authFailed = m_processResult.authFailed;
            return false;
        }
        return true;
    }

    void abort()
    {
        if (m_stream) {
            m_stream->abort();
        }
    }

    bool cancelledByUser() const
    {
        return m_options.cancel && m_options.cancel->load();
    }

    QString filterName() const
    {
        return m_filterName;
    }

    QString rawName() const
    {
        return m_rawName;
    }

    bool emptyPlaintext() const
    {
        return m_emptyPlaintext;
    }

    qint64 encryptedSize() const
    {
        return m_encryptedSize;
    }

    qint64 decryptedBytes() const
    {
        return m_stream ? m_stream->bytesRead() : 0;
    }

private:
    bool cancelled() const
    {
        return cancelledByUser();
    }

    static int openCallback(struct archive *, void *)
    {
        return ARCHIVE_OK;
    }

    static la_ssize_t readCallback(struct archive *, void *clientData, const void **buffer)
    {
        return static_cast<AgeArchiveSession *>(clientData)->readFromStream(buffer);
    }

    static int closeCallback(struct archive *, void *)
    {
        return ARCHIVE_OK;
    }

    la_ssize_t readFromStream(const void **buffer)
    {
        if (m_prefixPos < m_prefix.size()) {
            const qsizetype remaining = m_prefix.size() - m_prefixPos;
            *buffer = m_prefix.constData() + m_prefixPos;
            m_prefixPos = m_prefix.size();
            return remaining;
        }

        if (cancelled()) {
            abort();
            return -1;
        }

        m_readBuffer.resize(64 * 1024);
        const qint64 n = m_stream->read(m_readBuffer.data(), m_readBuffer.size());
        if (n < 0) {
            m_readError = true;
            return -1;
        }
        if (n == 0) {
            return 0;
        }

        *buffer = m_readBuffer.constData();
        return n;
    }

    const AgeArchiveOptions &m_options;
    AgeStream *m_stream = nullptr;
    struct archive *m_archive = nullptr;
    int m_memfd = -1;

    QByteArray m_prefix;
    qsizetype m_prefixPos = 0;
    QByteArray m_readBuffer;

    bool m_emptyPlaintext = false;
    bool m_verified = false;
    bool m_readError = false;
    AgeProcessResult m_processResult;

    QString m_filterName;
    QString m_rawName;
    qint64 m_encryptedSize = 0;
};

namespace
{

void reportProgress(const AgeArchiveOptions &options, const AgeArchiveSession &session)
{
    if (!options.progress) {
        return;
    }
    const qint64 total = session.encryptedSize();
    if (total <= 0) {
        return;
    }
    const double value = qBound(0.0, double(session.decryptedBytes()) / double(total), 1.0);
    options.progress(value);
}

AgeEntryInfo infoFromEntry(struct archive_entry *entry)
{
    AgeEntryInfo info;
    info.fullPath = normalizePath(entryPath(entry));
    info.displayName = info.fullPath.section(QLatin1Char('/'), -1);

    const mode_t mode = archive_entry_mode(entry);
    info.isDirectory = S_ISDIR(mode);
    info.isExecutable = (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
    if (mode != 0) {
        info.permissions = Kerfuffle::ReadOnlyArchiveInterface::permissionsToString(mode);
    }

    if (archive_entry_size_is_set(entry)) {
        info.size = static_cast<qulonglong>(archive_entry_size(entry));
        info.sizeSet = true;
    }

    const char *owner = archive_entry_uname(entry);
    info.owner = owner && *owner ? QString::fromUtf8(owner)
                                 : QString::number(archive_entry_uid(entry));
    const char *group = archive_entry_gname(entry);
    info.group = group && *group ? QString::fromUtf8(group)
                                 : QString::number(archive_entry_gid(entry));

    const char *symlink = archive_entry_symlink(entry);
    if (symlink && *symlink) {
        info.link = QFile::decodeName(symlink);
    } else {
        const char *hardlink = archive_entry_hardlink(entry);
        if (hardlink && *hardlink) {
            info.link = QFile::decodeName(hardlink);
        }
    }

    if (archive_entry_mtime_is_set(entry)) {
        info.timestamp = QDateTime::fromSecsSinceEpoch(archive_entry_mtime(entry));
    }

    if (archive_entry_sparse_count(entry) > 0) {
        archive_entry_sparse_reset(entry);
        la_int64_t offset = 0;
        la_int64_t length = 0;
        qulonglong sparseSize = 0;
        while (archive_entry_sparse_next(entry, &offset, &length) == ARCHIVE_OK) {
            sparseSize += static_cast<qulonglong>(length);
        }
        info.isSparse = true;
        info.sparseSize = sparseSize;
    }

    return info;
}

bool isSelected(const QString &path, const QSet<QString> &wanted, bool extractAll)
{
    if (extractAll || wanted.contains(path)) {
        return true;
    }
    for (const QString &prefix : wanted) {
        if (!prefix.isEmpty() && path.startsWith(prefix + QLatin1Char('/'))) {
            return true;
        }
    }
    return false;
}

struct CurrentDirectoryGuard {
    CurrentDirectoryGuard()
        : previous(QDir::currentPath())
    {
    }

    ~CurrentDirectoryGuard()
    {
        QDir::setCurrent(previous);
    }

    QString previous;
};

} // namespace

bool listAgeArchive(const AgeArchiveOptions &options,
                    QList<AgeEntryInfo> &entries,
                    QString *filterName,
                    QString *error,
                    bool *authFailed)
{
    entries.clear();
    *authFailed = false;
    *error = QString();

    AgeArchiveSession session(options);
    if (!session.open(error, authFailed)) {
        return false;
    }

    struct archive *reader = session.reader();
    struct archive_entry *entry = nullptr;
    int result = ARCHIVE_RETRY;
    bool isRaw = false;

    while (!session.cancelledByUser()) {
        result = archive_read_next_header(reader, &entry);
        if (result == ARCHIVE_EOF) {
            break;
        }
        if (result != ARCHIVE_OK && result != ARCHIVE_WARN) {
            break;
        }

        isRaw = (archive_format(reader) == ARCHIVE_FORMAT_RAW);
        const QString path = isRaw ? session.rawName() : normalizePath(entryPath(entry));

        AgeEntryInfo info;
        if (isRaw) {
            info.fullPath = path;
            info.displayName = path;
            info.compressedSize = static_cast<qulonglong>(session.encryptedSize());
            info.compressedSizeSet = true;

            QByteArray buffer(64 * 1024, '\0');
            qulonglong total = 0;
            la_ssize_t n = 0;
            while (!session.cancelledByUser()
                   && (n = archive_read_data(reader, buffer.data(), buffer.size())) > 0) {
                total += static_cast<qulonglong>(n);
            }
            buffer.fill('\0');
            if (n < 0) {
                *error = QString::fromUtf8(archive_error_string(reader));
                if (error->isEmpty()) {
                    *error = QStringLiteral("Could not read the decrypted file.");
                }
                break;
            }
            info.size = total;
            info.sizeSet = true;
        } else {
            info = infoFromEntry(entry);
            if (info.fullPath.isEmpty() || info.fullPath == QLatin1String(".")) {
                archive_read_data_skip(reader);
                continue;
            }
            archive_read_data_skip(reader);
        }

        entries.append(info);
        reportProgress(options, session);
    }

    if (session.cancelledByUser()) {
        archive_read_close(reader);
        *error = QStringLiteral("Cancelled.");
        return false;
    }

    if (result != ARCHIVE_EOF && result != ARCHIVE_OK && result != ARCHIVE_WARN) {
        *error = QString::fromUtf8(archive_error_string(reader));
        if (error->isEmpty()) {
            *error = QStringLiteral("Could not read the archive.");
        }
        archive_read_close(reader);
        session.finish(error, authFailed);
        entries.clear();
        return false;
    }

    if (entries.isEmpty() && session.emptyPlaintext()) {
        AgeEntryInfo info;
        info.fullPath = session.rawName();
        info.displayName = session.rawName();
        info.size = 0;
        info.sizeSet = true;
        info.compressedSize = static_cast<qulonglong>(session.encryptedSize());
        info.compressedSizeSet = true;
        entries.append(info);
    }

    archive_read_close(reader);

    if (!session.finish(error, authFailed)) {
        entries.clear();
        return false;
    }

    if (filterName) {
        *filterName = session.filterName();
    }
    if (options.progress) {
        options.progress(1.0);
    }
    return true;
}

bool extractAgeArchive(const AgeArchiveOptions &options,
                       const QList<Kerfuffle::Archive::Entry *> &files,
                       const QString &destinationDirectory,
                       const Kerfuffle::ExtractionOptions &extractionOptions,
                       QString *error,
                       bool *authFailed,
                       bool *cancelled,
                       int *writtenEntries)
{
    *authFailed = false;
    *cancelled = false;
    *writtenEntries = 0;
    *error = QString();

    AgeArchiveSession session(options);
    if (!session.open(error, authFailed)) {
        return false;
    }

    const QString destination = QDir(destinationDirectory).absolutePath();
    if (!QDir().mkpath(destination)) {
        *error = QStringLiteral("Could not create the destination directory.");
        return false;
    }

    CurrentDirectoryGuard guard;
    if (!QDir::setCurrent(destination)) {
        *error = QStringLiteral("Could not enter the destination directory.");
        return false;
    }

    const bool extractAll = files.isEmpty();
    const bool preservePaths = extractionOptions.preservePaths();
    QSet<QString> wanted;
    if (!extractAll) {
        for (const Kerfuffle::Archive::Entry *file : files) {
            if (!file) {
                continue;
            }
            wanted.insert(normalizePath(file->fullPath(Kerfuffle::NoTrailingSlash)));
        }
    }

    struct archive *reader = session.reader();
    struct archive *writer = archive_write_disk_new();
    if (!writer) {
        *error = QStringLiteral("Could not allocate the archive writer.");
        return false;
    }

    bool overwriteAll = false;
    bool skipAll = false;
    bool ok = true;
    struct archive_entry *entry = nullptr;
    int result = ARCHIVE_RETRY;

    // An empty decrypted stream still represents one empty file.
    if (session.emptyPlaintext()) {
        const QString name = QDir::cleanPath(session.rawName());
        const bool selected = isSelected(name, wanted, extractAll);
        const bool validName = !name.isEmpty() && name != QLatin1String(".")
            && name != QLatin1String("..") && !name.startsWith(QStringLiteral("../"))
            && !QDir::isAbsolutePath(name);
        if (selected && validName) {
            bool write = true;
            const QString absolutePath = QDir(destination).filePath(name);
            if (QFileInfo::exists(absolutePath) || QFileInfo(absolutePath).isSymLink()) {
                Kerfuffle::OverwriteQuery query(absolutePath);
                query.setArchiveFileName(options.archivePath);
                query.setArchiveMimeType(QStringLiteral("application/x-age"));
                query.setDestination(destination);
                query.setNoRenameMode(true);
                if (options.askUser) {
                    options.askUser(&query);
                    query.waitForResponse();
                }
                if (query.responseCancelled()) {
                    *cancelled = true;
                    *error = QStringLiteral("Cancelled.");
                    ok = false;
                    write = false;
                } else if (query.responseAutoSkip() || query.responseSkip()) {
                    write = false;
                }
            }
            if (write) {
                QFile file(name);
                if (file.open(QIODevice::WriteOnly)) {
                    file.close();
                    ++(*writtenEntries);
                } else {
                    *error = QStringLiteral("Could not create %1.").arg(name);
                    ok = false;
                }
            }
        }
        archive_write_free(writer);
        if (!session.finish(error, authFailed)) {
            return false;
        }
        return ok;
    }

    while (!session.cancelledByUser()) {
        result = archive_read_next_header(reader, &entry);
        if (result == ARCHIVE_EOF) {
            break;
        }
        if (result != ARCHIVE_OK && result != ARCHIVE_WARN) {
            *error = QString::fromUtf8(archive_error_string(reader));
            if (error->isEmpty()) {
                *error = QStringLiteral("Could not read the archive.");
            }
            ok = false;
            break;
        }

        const bool isRaw = (archive_format(reader) == ARCHIVE_FORMAT_RAW);
        QString path = isRaw ? session.rawName() : normalizePath(entryPath(entry));
        const bool entryIsDir = S_ISDIR(archive_entry_mode(entry));

        if (!isSelected(path, wanted, extractAll)) {
            archive_read_data_skip(reader);
            continue;
        }
        if (!preservePaths && entryIsDir) {
            archive_read_data_skip(reader);
            continue;
        }

        QString relative = path;
        if (!preservePaths) {
            relative = QFileInfo(path).fileName();
        }
        relative = QDir::cleanPath(relative);

        if (relative.isEmpty() || relative == QLatin1String(".")
            || relative == QLatin1String("..") || relative.startsWith(QStringLiteral("../"))
            || QDir::isAbsolutePath(relative)) {
            archive_read_data_skip(reader);
            continue;
        }

        const QString absolutePath = QDir(destination).filePath(relative);

        if (!entryIsDir
            && (QFileInfo::exists(absolutePath) || QFileInfo(absolutePath).isSymLink())) {
            if (skipAll) {
                archive_read_data_skip(reader);
                continue;
            }
            if (!overwriteAll) {
                Kerfuffle::OverwriteQuery query(absolutePath);
                query.setArchiveFileName(options.archivePath);
                query.setArchiveMimeType(QStringLiteral("application/x-age"));
                query.setDestination(destination);
                query.setNoRenameMode(true);
                if (options.askUser) {
                    options.askUser(&query);
                    query.waitForResponse();
                }
                if (query.responseCancelled()) {
                    *cancelled = true;
                    *error = QStringLiteral("Cancelled.");
                    archive_read_data_skip(reader);
                    ok = false;
                    break;
                }
                if (query.responseOverwriteAll()) {
                    overwriteAll = true;
                } else if (query.responseAutoSkip()) {
                    skipAll = true;
                }
                if (query.responseSkip()) {
                    archive_read_data_skip(reader);
                    continue;
                }
            }
        }

        if (isRaw) {
            // libarchive's disk writer refuses streams whose size is not known
            // up front.  A raw age payload has no size field, so write it
            // directly instead.
            QFile output(relative);
            if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                *error = QStringLiteral("Could not create %1.").arg(relative);
                ok = false;
                break;
            }

            QByteArray buffer(64 * 1024, '\0');
            la_ssize_t n = 0;
            while (!session.cancelledByUser()
                   && (n = archive_read_data(reader, buffer.data(), buffer.size())) > 0) {
                if (output.write(buffer.constData(), n) != n) {
                    *error = QStringLiteral("Could not write %1.").arg(relative);
                    ok = false;
                    break;
                }
            }
            buffer.fill('\0');

            if (!ok) {
                output.close();
                break;
            }
            if (n < 0) {
                *error = QString::fromUtf8(archive_error_string(reader));
                if (error->isEmpty()) {
                    *error = QStringLiteral("Could not read the decrypted file.");
                }
                output.close();
                ok = false;
                break;
            }
            if (session.cancelledByUser()) {
                *cancelled = true;
                output.close();
                ok = false;
                break;
            }

            output.setFileTime(QFileInfo(options.archivePath).lastModified(),
                               QFileDevice::FileModificationTime);
            output.close();
            ::chmod(QFile::encodeName(relative).constData(), 0644);

            ++(*writtenEntries);
            reportProgress(options, session);
            continue;
        }

        const QByteArray encodedPath = QFile::encodeName(relative);
        archive_entry_copy_pathname(entry, encodedPath.constData());

        int flags = ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS
            | ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_SYMLINKS;
        if (archive_entry_sparse_count(entry) > 0) {
            flags |= ARCHIVE_EXTRACT_SPARSE;
        }
        archive_write_disk_set_options(writer, flags);

        const int headerResult = writeHeaderToDisk(writer, entry);
        if (headerResult == ARCHIVE_FATAL) {
            *error = QString::fromUtf8(archive_error_string(writer));
            ok = false;
            break;
        }
        if (headerResult != ARCHIVE_OK) {
            *error = QString::fromUtf8(archive_error_string(writer));
            archive_read_data_skip(reader);
            ok = false;
            break;
        }

        const void *block = nullptr;
        size_t blockSize = 0;
        la_int64_t blockOffset = 0;
        int dataResult = ARCHIVE_RETRY;
        while ((dataResult = archive_read_data_block(reader, &block, &blockSize, &blockOffset))
               == ARCHIVE_OK) {
            if (archive_write_data_block(writer, block, blockSize, blockOffset) != ARCHIVE_OK) {
                *error = QString::fromUtf8(archive_error_string(writer));
                ok = false;
                break;
            }
            if (session.cancelledByUser()) {
                *cancelled = true;
                ok = false;
                break;
            }
        }

        if (!ok) {
            break;
        }
        if (dataResult != ARCHIVE_EOF) {
            *error = QString::fromUtf8(archive_error_string(reader));
            if (error->isEmpty()) {
                *error = QStringLiteral("Could not read an archive entry.");
            }
            ok = false;
            break;
        }

        if (archive_write_finish_entry(writer) != ARCHIVE_OK) {
            *error = QString::fromUtf8(archive_error_string(writer));
            ok = false;
            break;
        }

        ++(*writtenEntries);
        reportProgress(options, session);
    }

    archive_write_close(writer);
    archive_write_free(writer);
    archive_read_close(reader);

    if (session.cancelledByUser() && ok) {
        *cancelled = true;
        *error = QStringLiteral("Cancelled.");
        ok = false;
    }

    const bool finished = session.finish(error, authFailed);
    if (!finished) {
        return false;
    }
    return ok;
}

bool testAgeArchive(const AgeArchiveOptions &options, QString *error, bool *authFailed)
{
    QList<AgeEntryInfo> entries;
    QString filter;
    return listAgeArchive(options, entries, &filter, error, authFailed);
}
