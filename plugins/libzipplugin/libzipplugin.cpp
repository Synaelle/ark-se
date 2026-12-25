/*
    SPDX-FileCopyrightText: 2017 Ragnar Thomsen <rthomsen6@gmail.com>
    SPDX-FileCopyrightText: 2023 Ilya Pominov <ipominov@astralinux.ru>

    SPDX-License-Identifier: BSD-2-Clause
*/

#include "libzipplugin.h"
#include "../config.h"
#include "ark_debug.h"
#include "paralleldeflate.h"
#include "queries.h"

#include <KIO/Global>
#include <KLocalizedString>
#include <KPluginFactory>

#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QThread>
#include <QThreadPool>
#include <qplatformdefs.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

#if !HAVE_CHRONO_CAST
#include <utime.h>
#endif

K_PLUGIN_CLASS_WITH_JSON(LibzipPlugin, "kerfuffle_libzip.json")

template<auto fn>
using deleter_from_fn = std::integral_constant<decltype(fn), fn>;
template<typename T, auto fn>
using ark_unique_ptr = std::unique_ptr<T, deleter_from_fn<fn>>;

class ZipSource
{
public:
    ZipSource(const QString &fileName)
    {
        const auto &file = m_files.emplace_back(std::make_unique<QFile>(fileName));
        m_length = static_cast<zip_uint64_t>(file->size());
        m_multiVolumeName = fileName;
        zip_error_init(&m_error);

        // Multi-volume zip's are named name.zip.001, try find other parts
        if (fileName.endsWith(QStringLiteral(".zip.001"), Qt::CaseInsensitive)) {
            m_multiVolumeName.resize(m_multiVolumeName.size() - 4);
            auto fNameSize = fileName.size();
            for (int i = 2; i <= 999; ++i) {
                auto partFileName = fileName;
                partFileName.replace(fNameSize - 3, 3, QStringLiteral("%1").arg(i, 3, 10, QLatin1Char('0')));
                if (!QFileInfo::exists(partFileName)) {
                    break;
                }
                const auto &part = m_files.emplace_back(std::make_unique<QFile>(partFileName));
                m_length += static_cast<zip_uint64_t>(part->size());
            }
        }
    }

    int numberOfVolumes() const
    {
        return static_cast<int>(m_files.size());
    }

    QString multiVolumeName() const
    {
        return m_multiVolumeName;
    }

    zip_int64_t stat(zip_stat_t *info)
    {
        zip_stat_init(info);
        if (!info) {
            zip_error_set(&m_error, ZIP_ER_ZLIB, 0);
            return -1;
        }

        info->size = m_length;
        info->valid = ZIP_STAT_SIZE;
        return sizeof(struct zip_stat);
    }

    zip_int64_t seek(void *data, zip_uint64_t len)
    {
        zip_int64_t newOffset = zip_source_seek_compute_offset(m_offset, m_length, data, len, &m_error);
        if (newOffset < 0) {
            zip_error_set(&m_error, ZIP_ER_SEEK, 0);
            return -1;
        }

        m_offset = static_cast<zip_uint64_t>(newOffset);
        return 0;
    }

    zip_int64_t read(void *data, zip_uint64_t len)
    {
        if (len == 0 || m_offset >= m_length) {
            return 0;
        }

        zip_int64_t ret = 0;
        zip_uint64_t offset = m_offset;
        for (auto &file : m_files) {
            const auto length = static_cast<zip_uint64_t>(file->size());
            if (offset >= length) {
                offset -= length;
                continue;
            }

            if (!file->isOpen() && !file->open(QIODevice::ReadOnly)) {
                qCDebug(ARK_LOG) << "ZipSource error: Can't open" << file->fileName();
                break;
            }

            const auto available = (length - offset) < len ? length - offset : len;
            if (!file->seek(static_cast<qint64>(offset))) {
                qCDebug(ARK_LOG) << "ZipSource error: Can't seek to" << available << "in file" << file->fileName();
                break;
            }

            const auto readed = file->read(reinterpret_cast<char *>(data), static_cast<qint64>(available));
            if (static_cast<zip_uint64_t>(readed) != available) {
                qCDebug(ARK_LOG) << "ZipSource error: Read" << readed << "bytes instead" << available << "in file" << file->fileName();
                break;
            }

            ret += static_cast<zip_int64_t>(available);
            m_offset += available;
            offset = 0;
            len -= available;
            data = reinterpret_cast<char *>(data) + available;
            if (len == 0) {
                return ret;
            }
        }

        zip_error_set(&m_error, ZIP_ER_READ, 0);
        return -1;
    }

    // Commands should return -1 on error. ZIP_SOURCE_ERROR will be called to retrieve the error code.
    // On success, commands return 0, unless specified otherwise in the description above.
    // See https://libzip.org/documentation/zip_source_function_create.html for more details.
    static zip_int64_t callbackFn(void *userdata, void *data, zip_uint64_t len, zip_source_cmd_t cmd)
    {
        auto source = reinterpret_cast<ZipSource *>(userdata);
        switch (cmd) {
        case ZIP_SOURCE_OPEN:
            return 0;
        case ZIP_SOURCE_READ:
            return source->read(data, len);
        case ZIP_SOURCE_CLOSE:
            return 0;
        case ZIP_SOURCE_STAT:
            return source->stat(reinterpret_cast<zip_stat_t *>(data));
        case ZIP_SOURCE_ERROR:
            return zip_error_to_data(&source->m_error, data, len);
        case ZIP_SOURCE_FREE:
            return 0;
        case ZIP_SOURCE_SEEK:
            return source->seek(data, len);
        case ZIP_SOURCE_TELL:
            return static_cast<zip_int64_t>(source->m_offset);
        case ZIP_SOURCE_SUPPORTS:
            return ZIP_SOURCE_SUPPORTS_SEEKABLE;
        default:
            zip_error_set(&source->m_error, ZIP_ER_INVAL, 0);
            break;
        }
        return -1;
    }

    static ark_unique_ptr<zip_t, zip_discard> create(LibzipPlugin *plugin, ZipSource &zipSource, int zipOpenFlags)
    {
        zip_error_t err;
        zip_error_init(&err);
        ark_unique_ptr<zip_t, zip_discard> archive;
        if (plugin->isMultiVolume()) {
            auto source = zip_source_function_create(&ZipSource::callbackFn, &zipSource, nullptr);
            archive.reset(zip_open_from_source(source, zipOpenFlags, &err));
            if (!archive) {
                zip_source_free(source);
            }
        } else {
            int errcode = 0;
            archive.reset(zip_open(QFile::encodeName(plugin->filename()).constData(), zipOpenFlags, &errcode));
            zip_error_init_with_code(&err, errcode);
        }
        if (!archive) {
            qCCritical(ARK_LOG) << "Failed to open archive. Code:" << zip_error_code_zip(&err);
            Q_EMIT plugin->error(xi18n("Failed to open archive: %1", QString::fromUtf8(zip_error_strerror(&err))));
        }
        return archive;
    }

private:
    std::vector<std::unique_ptr<QFile>> m_files;
    QString m_multiVolumeName;
    zip_error_t m_error;
    zip_uint64_t m_length = 0;
    zip_uint64_t m_offset = 0;
};

/**
 * The files being added with the Deflate method. They reach libzip already compressed,
 * since libzip itself compresses one file at a time on a single core.
 */
struct LibzipPlugin::DeflatedFiles {
    struct Source {
        DeflatedFiles *files;
        QString path;
        qint64 size;
        time_t mtime;
        zip_int64_t zipIndex = -1;
        qsizetype position = -1;
        bool isRead = false;
        zip_error_t error = {};
    };

    std::vector<std::unique_ptr<Source>> sources;
    std::unique_ptr<ParallelFileDeflater> deflater;
    std::function<void(qint64)> onProgress;

    // Compresses in the order libzip writes the entries, which is that of their index.
    void start(int level)
    {
        std::sort(sources.begin(), sources.end(), [](const auto &a, const auto &b) {
            return a->zipIndex < b->zipIndex;
        });
        QList<ParallelFileDeflater::File> files;
        for (const auto &source : sources) {
            source->position = files.size();
            files.append({source->path, source->size});
        }
        deflater = std::make_unique<ParallelFileDeflater>(files, level);
    }

    static zip_int64_t callbackFn(void *userdata, void *data, zip_uint64_t len, zip_source_cmd_t cmd)
    {
        auto source = static_cast<Source *>(userdata);
        auto deflater = source->files->deflater.get();
        switch (cmd) {
        case ZIP_SOURCE_OPEN:
            source->isRead = false;
            deflater->open(source->position);
            return 0;
        case ZIP_SOURCE_READ: {
            const qint64 readBytes = deflater->read(static_cast<char *>(data), static_cast<qint64>(len));
            if (readBytes < 0) {
                zip_error_set(&source->error, ZIP_ER_READ, 0);
                return -1;
            }
            source->isRead = readBytes == 0;
            source->files->onProgress(deflater->processedSize());
            return readBytes;
        }
        case ZIP_SOURCE_CLOSE:
        case ZIP_SOURCE_FREE:
            return 0;
        case ZIP_SOURCE_STAT: {
            auto info = static_cast<zip_stat_t *>(data);
            zip_stat_init(info);
            info->comp_method = ZIP_CM_DEFLATE;
            info->size = static_cast<zip_uint64_t>(source->size);
            info->mtime = source->mtime;
            info->valid = ZIP_STAT_COMP_METHOD | ZIP_STAT_SIZE | ZIP_STAT_MTIME;
            // known once the whole stream has been read
            if (source->isRead) {
                info->crc = deflater->crc();
                info->comp_size = static_cast<zip_uint64_t>(deflater->compressedSize());
                info->valid |= ZIP_STAT_CRC | ZIP_STAT_COMP_SIZE;
            }
            return sizeof(zip_stat_t);
        }
        case ZIP_SOURCE_ERROR:
            return zip_error_to_data(&source->error, data, len);
        case ZIP_SOURCE_SUPPORTS:
            return zip_source_make_command_bitmap(ZIP_SOURCE_OPEN, ZIP_SOURCE_READ, ZIP_SOURCE_CLOSE, ZIP_SOURCE_STAT, ZIP_SOURCE_ERROR, ZIP_SOURCE_FREE, -1);
        default:
            zip_error_set(&source->error, ZIP_ER_OPNOTSUPP, 0);
            return -1;
        }
    }
};

/**
 * An entry to extract, or to read to its end if it has no destination.
 */
struct LibzipPlugin::ExtractedFile {
    zip_int64_t index;
    QString name;
    qulonglong size;
    time_t mtime;
    QString destination;
};

static void restoreMtime(const QString &path, time_t mtime)
{
    // Set the access time too, otherwise it's uninitialized.
#if HAVE_CHRONO_CAST
    std::error_code error_code;
    const auto time = std::chrono::clock_cast<std::chrono::file_clock>(std::chrono::system_clock::from_time_t(mtime));
    std::filesystem::last_write_time(QFileInfo(path).filesystemAbsoluteFilePath(), time, error_code);
    if (error_code) {
        qCWarning(ARK_LOG) << "Failed to restore mtime:" << path << error_code.message();
    }
#else
    utimbuf times;
    times.actime = mtime;
    times.modtime = mtime;
    if (utime(QFile::encodeName(path).constData(), &times) != 0) {
        qCWarning(ARK_LOG) << "Failed to restore mtime:" << path;
    }
#endif
}

void LibzipPlugin::progressCallback(zip_t *, double progress, void *that)
{
    static_cast<LibzipPlugin *>(that)->emitProgress(progress);
}

int LibzipPlugin::cancelCallback(zip_t *, void * /* unused that*/)
{
    return QThread::currentThread()->isInterruptionRequested();
}

LibzipPlugin::LibzipPlugin(QObject *parent, const QVariantList &args)
    : ReadWriteArchiveInterface(parent, args)
    , m_overwriteAll(false)
    , m_skipAll(false)
    , m_listAfterAdd(false)
    , m_backslashedZip(false)
    , m_zipSource(std::make_unique<ZipSource>(filename()))
{
    qCDebug(ARK_LOG) << "Initializing libzip plugin";

    if (m_zipSource->numberOfVolumes() > 1) {
        m_numberOfVolumes = m_zipSource->numberOfVolumes();
        setMultiVolume(true);
        m_multiVolumeName = m_zipSource->multiVolumeName();
    }
}

LibzipPlugin::~LibzipPlugin()
{
    for (const auto e : std::as_const(m_emittedEntries)) {
        // Entries might be passed to pending slots, so we just schedule their deletion.
        e->deleteLater();
    }
}

bool LibzipPlugin::list()
{
    qCDebug(ARK_LOG) << "Listing archive contents for:" << QFile::encodeName(filename());
    m_numberOfEntries = 0;

    // Open archive.
    auto archive = ZipSource::create(this, *m_zipSource, ZIP_RDONLY);
    if (!archive) {
        return false;
    }

    detectBackslashedZip(archive.get());

    // Fetch archive comment.
    m_comment = QString::fromUtf8(zip_get_archive_comment(archive.get(), nullptr, ZIP_FL_ENC_GUESS));

    // Get number of archive entries.
    const auto nofEntries = zip_get_num_entries(archive.get(), 0);
    qCDebug(ARK_LOG) << "Found entries:" << nofEntries;

    // Loop through all archive entries.
    for (int i = 0; i < nofEntries; i++) {
        if (QThread::currentThread()->isInterruptionRequested()) {
            break;
        }

        emitEntryForIndex(archive.get(), i);
        // Listing takes no time next to the writing that came before it.
        if (!m_listAfterAdd) {
            emitProgress(double(i + 1) / nofEntries);
        }
    }

    m_listAfterAdd = false;
    return true;
}

bool LibzipPlugin::addFiles(const QList<Archive::Entry *> &files,
                            const Archive::Entry *destination,
                            const CompressionOptions &options,
                            uint numberOfEntriesToAdd)
{
    Q_UNUSED(numberOfEntriesToAdd)
    int errcode = 0;
    zip_error_t err;

    // Declared before the archive, which still refers to the sources while it is closed or discarded.
    DeflatedFiles deflatedFiles;

    // Open archive and don't write changes in unique_ptr destructor but instead call zip_close manually when needed.
    ark_unique_ptr<zip_t, zip_discard> archive{zip_open(QFile::encodeName(filename()).constData(), ZIP_CREATE, &errcode)};
    zip_error_init_with_code(&err, errcode);
    if (!archive) {
        qCCritical(ARK_LOG) << "Failed to open archive. Code:" << errcode;
        Q_EMIT error(xi18n("Failed to open archive: %1", QString::fromUtf8(zip_error_strerror(&err))));
        return false;
    }

    detectBackslashedZip(archive.get());

    const bool isNewArchive = zip_get_num_entries(archive.get(), 0) == 0;

    uint i = 0;
    for (const Archive::Entry *e : files) {
        if (QThread::currentThread()->isInterruptionRequested()) {
            break;
        }

        // If entry is a directory, traverse and add all its files and subfolders.
        if (QFileInfo(e->fullPath()).isDir()) {
            if (!writeEntry(archive.get(), e->fullPath(), destination, options, deflatedFiles, true)) {
                return false;
            }

            QDirIterator it(e->fullPath(), QDir::AllEntries | QDir::Readable | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);

            while (!QThread::currentThread()->isInterruptionRequested() && it.hasNext()) {
                const QString path = it.next();

                if (QFileInfo(path).isDir()) {
                    if (!writeEntry(archive.get(), path, destination, options, deflatedFiles, true)) {
                        return false;
                    }
                } else {
                    if (!writeEntry(archive.get(), path, destination, options, deflatedFiles)) {
                        return false;
                    }
                }
                i++;
            }
        } else {
            if (!writeEntry(archive.get(), e->fullPath(), destination, options, deflatedFiles)) {
                return false;
            }
        }
        i++;
    }
    qCDebug(ARK_LOG) << "Writing " << i << "entries to disk...";

    qint64 deflatedSize = 0;
    for (const auto &source : deflatedFiles.sources) {
        deflatedSize += source->size;
    }
    deflatedFiles.start(options.isCompressionLevelSet() ? options.compressionLevel() : 6);

    // libzip counts entries, so a large file would show no progress at all. Count bytes when
    // every byte written goes through our sources, which is not so when old entries are copied.
    const bool countBytes = isNewArchive && deflatedSize > 0;
    deflatedFiles.onProgress = [this, countBytes, deflatedSize](qint64 processedSize) {
        if (countBytes) {
            emitProgress(double(processedSize) / double(deflatedSize));
        }
    };
    if (!countBytes) {
        zip_register_progress_callback_with_state(archive.get(), 0.001, progressCallback, nullptr, this);
    }
#if LIBZIP_CANCELATION
    zip_register_cancel_callback_with_state(archive.get(), cancelCallback, nullptr, this);
#endif

    if (zip_close(archive.get()) != 0) {
        reportWriteError(archive.get(), deflatedFiles.deflater->error());
        return false;
    }
    // zip_close() has freed the archive.
    archive.release();

    if (QThread::currentThread()->isInterruptionRequested()) {
        return false;
    }

    // We list the entire archive after adding files to ensure entry
    // properties are up-to-date.
    m_listAfterAdd = true;
    list();

    return true;
}

void LibzipPlugin::emitProgress(double value)
{
    // each signal crosses to another thread, so drop those nobody could see
    const int permille = static_cast<int>(1000 * value);
    if (permille != m_lastPermille) {
        m_lastPermille = permille;
        Q_EMIT progress(value);
    }
}

void LibzipPlugin::reportWriteError(zip_t *archive, const QString &reason)
{
    if (zip_error_code_zip(zip_get_error(archive)) == ZIP_ER_CANCELLED) {
        return;
    }
    const QString details = reason.isEmpty() ? QString::fromUtf8(zip_strerror(archive)) : reason;
    qCCritical(ARK_LOG) << "Failed to write archive:" << details;
    Q_EMIT error(xi18n("Failed to write archive.") + QLatin1Char('\n') + details);
}

bool LibzipPlugin::writeEntry(zip_t *archive,
                              const QString &file,
                              const Archive::Entry *destination,
                              const CompressionOptions &options,
                              DeflatedFiles &deflatedFiles,
                              bool isDir)
{
    Q_ASSERT(archive);

    QByteArray destFile;
    if (destination) {
        destFile = fromUnixSeparator(QString(destination->fullPath() + file)).toUtf8();
    } else {
        destFile = fromUnixSeparator(file).toUtf8();
    }

    qlonglong index;
    if (isDir) {
        index = zip_dir_add(archive, destFile.constData(), ZIP_FL_ENC_GUESS);
        if (index == -1) {
            // If directory already exists in archive, we get an error.
            qCWarning(ARK_LOG) << "Failed to add dir " << file << ":" << zip_strerror(archive);
            return true;
        }
        zip_file_set_mtime(archive, index, static_cast<time_t>(QFileInfo(file).lastModified().toSecsSinceEpoch()), 0);
    } else {
        const QFileInfo fileInfo(file);
        const bool isDeflate = options.compressionMethod().isEmpty() || options.compressionMethod() == QLatin1String("Default")
            || options.compressionMethod() == QLatin1String("Deflate");
        DeflatedFiles::Source *deflatedSource = nullptr;
        zip_source_t *src = nullptr;
        if (isDeflate && fileInfo.isFile() && fileInfo.size() > 0) {
            deflatedSource = deflatedFiles.sources
                                 .emplace_back(std::make_unique<DeflatedFiles::Source>(DeflatedFiles::Source{
                                     .files = &deflatedFiles,
                                     .path = fileInfo.absoluteFilePath(),
                                     .size = fileInfo.size(),
                                     .mtime = static_cast<time_t>(fileInfo.lastModified().toSecsSinceEpoch()),
                                 }))
                                 .get();
            src = zip_source_function(archive, DeflatedFiles::callbackFn, deflatedSource);
        } else {
            src = zip_source_file(archive, QFile::encodeName(file).constData(), 0, -1);
        }
        Q_ASSERT(src);

        index = zip_file_add(archive, destFile.constData(), src, ZIP_FL_ENC_GUESS | ZIP_FL_OVERWRITE);
        if (index == -1) {
            zip_source_free(src);
            qCCritical(ARK_LOG) << "Could not add entry" << file << ":" << zip_strerror(archive);
            Q_EMIT error(xi18n("Failed to add entry: %1", QString::fromUtf8(zip_strerror(archive))));
            return false;
        }
        if (deflatedSource) {
            deflatedSource->zipIndex = index;
        }
    }

#ifndef Q_OS_WIN
    // Set permissions.
    QT_STATBUF result;
    if (QT_STAT(QFile::encodeName(file).constData(), &result) != 0) {
        qCWarning(ARK_LOG) << "Failed to read permissions for:" << file;
    } else {
        zip_uint32_t attributes = result.st_mode << 16;
        if (zip_file_set_external_attributes(archive, index, ZIP_FL_UNCHANGED, ZIP_OPSYS_UNIX, attributes) != 0) {
            qCWarning(ARK_LOG) << "Failed to set external attributes for:" << file;
        }
    }
#endif

    if (!password().isEmpty()) {
        Q_ASSERT(!options.encryptionMethod().isEmpty());
        if (options.encryptionMethod() == QLatin1String("AES128")) {
            zip_file_set_encryption(archive, index, ZIP_EM_AES_128, password().toUtf8().constData());
        } else if (options.encryptionMethod() == QLatin1String("AES192")) {
            zip_file_set_encryption(archive, index, ZIP_EM_AES_192, password().toUtf8().constData());
        } else if (options.encryptionMethod() == QLatin1String("AES256")) {
            zip_file_set_encryption(archive, index, ZIP_EM_AES_256, password().toUtf8().constData());
        }
    }

    // Set compression level and method.
    zip_int32_t compMethod = ZIP_CM_DEFAULT;
    if (!options.compressionMethod().isEmpty()) {
        if (options.compressionMethod() == QLatin1String("Deflate")) {
            compMethod = ZIP_CM_DEFLATE;
        } else if (options.compressionMethod() == QLatin1String("BZip2")) {
            compMethod = ZIP_CM_BZIP2;
#ifdef ZIP_CM_ZSTD
        } else if (options.compressionMethod() == QLatin1String("Zstd")) {
            compMethod = ZIP_CM_ZSTD;
#endif
#ifdef ZIP_CM_LZMA
        } else if (options.compressionMethod() == QLatin1String("LZMA")) {
            compMethod = ZIP_CM_LZMA;
#endif
#ifdef ZIP_CM_XZ
        } else if (options.compressionMethod() == QLatin1String("XZ")) {
            compMethod = ZIP_CM_XZ;
#endif
        } else if (options.compressionMethod() == QLatin1String("Store")) {
            compMethod = ZIP_CM_STORE;
        }
    }
    const int compLevel = options.isCompressionLevelSet() ? options.compressionLevel() : 6;
    if (zip_set_file_compression(archive, index, compMethod, compLevel) != 0) {
        qCCritical(ARK_LOG) << "Could not set compression options for" << file << ":" << zip_strerror(archive);
        Q_EMIT error(xi18n("Failed to set compression options for entry: %1", QString::fromUtf8(zip_strerror(archive))));
        return false;
    }

    return true;
}

bool LibzipPlugin::emitEntryForIndex(zip_t *archive, qlonglong index)
{
    Q_ASSERT(archive);

    zip_stat_t statBuffer;
    if (zip_stat_index(archive, index, ZIP_FL_ENC_GUESS, &statBuffer)) {
        qCCritical(ARK_LOG) << "Failed to read stat for index" << index;
        return false;
    }

    auto e = new Archive::Entry();
    auto name = toUnixSeparator(QString::fromUtf8(statBuffer.name));

    if (statBuffer.valid & ZIP_STAT_NAME) {
        e->setFullPath(name);
    }

    if (e->fullPath(PathFormat::WithTrailingSlash).endsWith(QDir::separator())) {
        e->setProperty("isDirectory", true);
    }

    if (statBuffer.valid & ZIP_STAT_MTIME) {
        e->setProperty("timestamp", QDateTime::fromSecsSinceEpoch(statBuffer.mtime));
    }
    if (statBuffer.valid & ZIP_STAT_SIZE) {
        e->setProperty("size", (qulonglong)statBuffer.size);
    }
    if (statBuffer.valid & ZIP_STAT_COMP_SIZE) {
        e->setProperty("compressedSize", (qlonglong)statBuffer.comp_size);
    }
    if (statBuffer.valid & ZIP_STAT_CRC) {
        if (!e->isDir()) {
            e->setProperty("CRC", QStringLiteral("%1").arg((qulonglong)statBuffer.crc, /*fieldWidth*/ 8, /*base*/ 16, QLatin1Char('0')).toUpper());
        }
    }
    if (statBuffer.valid & ZIP_STAT_COMP_METHOD) {
        switch (statBuffer.comp_method) {
        case ZIP_CM_STORE:
            e->setProperty("method", QStringLiteral("Store"));
            Q_EMIT compressionMethodFound(QStringLiteral("Store"));
            break;
        case ZIP_CM_DEFLATE:
            e->setProperty("method", QStringLiteral("Deflate"));
            Q_EMIT compressionMethodFound(QStringLiteral("Deflate"));
            break;
        case ZIP_CM_DEFLATE64:
            e->setProperty("method", QStringLiteral("Deflate64"));
            Q_EMIT compressionMethodFound(QStringLiteral("Deflate64"));
            break;
        case ZIP_CM_BZIP2:
            e->setProperty("method", QStringLiteral("BZip2"));
            Q_EMIT compressionMethodFound(QStringLiteral("BZip2"));
            break;
#ifdef ZIP_CM_ZSTD
        case ZIP_CM_ZSTD:
            e->setProperty("method", QStringLiteral("Zstd"));
            Q_EMIT compressionMethodFound(QStringLiteral("Zstd"));
            break;
#endif
#ifdef ZIP_CM_LZMA
        case ZIP_CM_LZMA:
            e->setProperty("method", QStringLiteral("LZMA"));
            Q_EMIT compressionMethodFound(QStringLiteral("LZMA"));
            break;
#endif
#ifdef ZIP_CM_XZ
        case ZIP_CM_XZ:
            e->setProperty("method", QStringLiteral("XZ"));
            Q_EMIT compressionMethodFound(QStringLiteral("XZ"));
            break;
#endif
        }
    }
    if (statBuffer.valid & ZIP_STAT_ENCRYPTION_METHOD) {
        if (statBuffer.encryption_method != ZIP_EM_NONE) {
            e->setProperty("isPasswordProtected", true);
            switch (statBuffer.encryption_method) {
            case ZIP_EM_TRAD_PKWARE:
                Q_EMIT encryptionMethodFound(QStringLiteral("ZipCrypto"));
                break;
            case ZIP_EM_AES_128:
                Q_EMIT encryptionMethodFound(QStringLiteral("AES128"));
                break;
            case ZIP_EM_AES_192:
                Q_EMIT encryptionMethodFound(QStringLiteral("AES192"));
                break;
            case ZIP_EM_AES_256:
                Q_EMIT encryptionMethodFound(QStringLiteral("AES256"));
                break;
            }
        }
    }

    // Read external attributes, which contains the file permissions.
    zip_uint8_t opsys;
    zip_uint32_t attributes;
    if (zip_file_get_external_attributes(archive, index, ZIP_FL_UNCHANGED, &opsys, &attributes) == -1) {
        qCCritical(ARK_LOG) << "Could not read external attributes for entry:" << name;
        Q_EMIT error(xi18n("Failed to read metadata for entry: %1", name));
        return false;
    }

    // Set permissions.
    switch (opsys) {
    case ZIP_OPSYS_UNIX:
        // Unix permissions are stored in the leftmost 16 bits of the external file attribute.
        e->setProperty("permissions", permissionsToString(attributes >> 16));
        break;
    default: // TODO: non-UNIX.
        break;
    }

    Q_EMIT entry(e);
    m_emittedEntries << e;

    return true;
}

bool LibzipPlugin::deleteFiles(const QList<Archive::Entry *> &files)
{
    int errcode = 0;
    zip_error_t err;

    // Open archive and don't write changes in unique_ptr destructor but instead call zip_close manually when needed.
    ark_unique_ptr<zip_t, zip_discard> archive{zip_open(QFile::encodeName(filename()).constData(), 0, &errcode)};
    zip_error_init_with_code(&err, errcode);
    if (archive.get() == nullptr) {
        qCCritical(ARK_LOG) << "Failed to open archive. Code:" << errcode;
        Q_EMIT error(xi18n("Failed to open archive: %1", QString::fromUtf8(zip_error_strerror(&err))));
        return false;
    }

    detectBackslashedZip(archive.get());

    qulonglong i = 0;
    for (const Archive::Entry *e : files) {
        if (QThread::currentThread()->isInterruptionRequested()) {
            break;
        }

        const qlonglong index = zip_name_locate(archive.get(), fromUnixSeparator(e->fullPath()).toUtf8().constData(), ZIP_FL_ENC_GUESS);
        if (index == -1) {
            qCCritical(ARK_LOG) << "Could not find entry to delete:" << e->fullPath();
            Q_EMIT error(xi18n("Failed to delete entry: %1", e->fullPath()));
            return false;
        }
        if (zip_delete(archive.get(), index) == -1) {
            qCCritical(ARK_LOG) << "Could not delete entry" << e->fullPath() << ":" << zip_strerror(archive.get());
            Q_EMIT error(xi18n("Failed to delete entry: %1", QString::fromUtf8(zip_strerror(archive.get()))));
            return false;
        }
        Q_EMIT entryRemoved(e->fullPath());
        Q_EMIT progress(float(++i) / files.size());
    }
    qCDebug(ARK_LOG) << "Deleted" << i << "entries";

    // Write and close archive manually.
    if (zip_close(archive.get()) != 0) {
        reportWriteError(archive.get());
        return false;
    }
    // zip_close() has freed the archive.
    archive.release();
    return true;
}

bool LibzipPlugin::addComment(const QString &comment)
{
    int errcode = 0;
    zip_error_t err;

    // Open archive and don't write changes in unique_ptr destructor but instead call zip_close manually when needed.
    ark_unique_ptr<zip_t, zip_discard> archive{zip_open(QFile::encodeName(filename()).constData(), 0, &errcode)};
    zip_error_init_with_code(&err, errcode);
    if (archive.get() == nullptr) {
        qCCritical(ARK_LOG) << "Failed to open archive. Code:" << errcode;
        Q_EMIT error(xi18n("Failed to open archive: %1", QString::fromUtf8(zip_error_strerror(&err))));
        return false;
    }

    // Set archive comment.
    if (zip_set_archive_comment(archive.get(), comment.toUtf8().constData(), comment.length())) {
        qCCritical(ARK_LOG) << "Failed to set comment:" << zip_strerror(archive.get());
        return false;
    }

    // Write comment to archive.
    if (zip_close(archive.get()) != 0) {
        reportWriteError(archive.get());
        return false;
    }
    // zip_close() has freed the archive.
    archive.release();
    return true;
}

bool LibzipPlugin::testArchive()
{
    qCDebug(ARK_LOG) << "Testing archive";

    // Open archive performing extra consistency checks, free memory using zip_discard as no write oprations needed.
    auto archive = ZipSource::create(this, *m_zipSource, ZIP_RDONLY | ZIP_CHECKCONS);
    if (!archive) {
        return false;
    }

    detectBackslashedZip(archive.get());

    // libzip checks the CRC-32 of each entry that is read to its end.
    QList<ExtractedFile> files;
    const auto nofEntries = zip_get_num_entries(archive.get(), 0);
    for (zip_int64_t i = 0; i < nofEntries; i++) {
        zip_stat_t statBuffer;
        if (zip_stat_index(archive.get(), i, ZIP_FL_ENC_GUESS, &statBuffer) != 0) {
            qCCritical(ARK_LOG) << "Failed to read stat for index" << i;
            return false;
        }
        files.append({i, toUnixSeparator(QString::fromUtf8(statBuffer.name)), statBuffer.size, statBuffer.mtime, QString()});
    }

    if (!extractInParallel(files)) {
        return false;
    }

    Q_EMIT testSuccess();
    return true;
}

bool LibzipPlugin::doKill()
{
    return false;
}

bool LibzipPlugin::extractFiles(const QList<Archive::Entry *> &files, const QString &destinationDirectory, const ExtractionOptions &options)
{
    qCDebug(ARK_LOG) << "Extracting files to:" << destinationDirectory;
    const bool extractAll = files.isEmpty();
    const bool removeRootNode = options.isDragAndDropEnabled();

    // Open archive, free memory using zip_discard as no write oprations needed.
    auto archive = ZipSource::create(this, *m_zipSource, ZIP_RDONLY);
    if (!archive) {
        return false;
    }

    detectBackslashedZip(archive.get());

    // Add trailing slash to destination if not present.
    QString destDir(destinationDirectory);
    if (!destDir.endsWith(QDir::separator())) {
        destDir.append(QDir::separator());
    }

    m_overwriteAll = false; // Whether to overwrite all files
    m_skipAll = false; // Whether to skip all files

    // Everything that may need the user is settled first, then the files are written in parallel.
    QList<ExtractedFile> plannedFiles;
    QList<ExtractedFile> folders;
    QSet<QString> plannedDestinations;
    QHash<QString, std::filesystem::file_time_type> parentMtimes;

    const qlonglong nofEntries = extractAll ? zip_get_num_entries(archive.get(), 0) : files.size();
    for (qlonglong i = 0; i < nofEntries; i++) {
        if (QThread::currentThread()->isInterruptionRequested()) {
            return false;
        }

        ExtractedFile file;
        QString rootNode;
        if (extractAll) {
            file.index = i;
            file.name = toUnixSeparator(QString::fromUtf8(zip_get_name(archive.get(), i, ZIP_FL_ENC_GUESS)));
        } else {
            file.name = files.at(i)->fullPath();
            file.index = zip_name_locate(archive.get(), fromUnixSeparator(file.name).toUtf8().constData(), ZIP_FL_ENC_GUESS);
            rootNode = files.at(i)->rootNode;
        }
        const bool isDirectory = file.name.endsWith(QDir::separator());

        // Remove rootnode if supplied and set destination path.
        if (options.preservePaths()) {
            file.destination = destDir + (removeRootNode ? file.name.mid(rootNode.size()) : file.name);
        } else if (isDirectory) {
            qCDebug(ARK_LOG) << "Skipping directory:" << file.name;
            continue;
        } else {
            file.destination = destDir + QFileInfo(file.name).fileName();
        }

        // Create parent directories for files. For directories create them.
        const QString folder = QFileInfo(file.destination).path();
        if (!parentMtimes.contains(folder)) {
            if (!QDir().mkpath(folder)) {
                qCDebug(ARK_LOG) << "Failed to create directory:" << folder;
                Q_EMIT error(xi18n("Failed to create directory: %1", folder));
                return false;
            }
            std::error_code error_code;
            parentMtimes.insert(folder, std::filesystem::last_write_time(QFileInfo(folder).filesystemAbsoluteFilePath(), error_code));
        }

        zip_stat_t statBuffer;
        if (file.index == -1 || zip_stat_index(archive.get(), file.index, ZIP_FL_ENC_GUESS, &statBuffer) != 0) {
            if (isDirectory && file.index == -1) {
                qCWarning(ARK_LOG) << "Skipping folder without entry:" << file.name;
                continue;
            }
            qCCritical(ARK_LOG) << "Failed to read stat for entry" << file.name;
            Q_EMIT error(xi18n("Failed to locate entry: %1", file.name));
            return false;
        }
        file.size = statBuffer.size;
        file.mtime = statBuffer.mtime;

        if (isDirectory) {
            folders.append(file);
            continue;
        }

        if (!resolveExistingFile(file, plannedDestinations)) {
            return false;
        }
        if (file.destination.isEmpty()) {
            continue;
        }
        if (plannedDestinations.contains(file.destination)) {
            plannedFiles.removeIf([&file](const ExtractedFile &other) {
                return other.destination == file.destination;
            });
        }
        plannedDestinations.insert(file.destination);
        plannedFiles.append(file);
    }

    if (!extractInParallel(plannedFiles)) {
        return false;
    }

    // Writing the files has touched the folders. Top-level items don't restore the mtime of the destination.
    parentMtimes.remove(QFileInfo(destDir).path());
    for (auto it = parentMtimes.constBegin(); it != parentMtimes.constEnd(); ++it) {
        std::error_code error_code;
        std::filesystem::last_write_time(QFileInfo(it.key()).filesystemAbsoluteFilePath(), it.value(), error_code);
        if (error_code) {
            qCWarning(ARK_LOG) << "Failed to restore mtime of folder:" << it.key() << error_code.message();
        }
    }
    for (const ExtractedFile &folder : std::as_const(folders)) {
        restoreMtime(folder.destination, folder.mtime);
    }

    return true;
}

bool LibzipPlugin::resolveExistingFile(ExtractedFile &file, const QSet<QString> &plannedDestinations)
{
    QString renamedEntry = file.name;
    while (!m_overwriteAll && (plannedDestinations.contains(file.destination) || QFileInfo::exists(file.destination))) {
        if (m_skipAll) {
            file.destination.clear();
            return true;
        }

        Kerfuffle::OverwriteQuery query(renamedEntry);
        query.setArchiveFileName(filename());
        query.setArchiveMimeType(mimetype().name());
        query.setDestination(file.destination);
        Q_EMIT userQuery(&query);
        query.waitForResponse();

        if (query.responseCancelled()) {
            Q_EMIT cancelled();
            return false;
        } else if (query.responseSkip()) {
            file.destination.clear();
            return true;
        } else if (query.responseAutoSkip()) {
            m_skipAll = true;
            file.destination.clear();
            return true;
        } else if (query.responseRename()) {
            const QString newName(query.newFilename());
            file.destination = QFileInfo(file.destination).path() + QDir::separator() + QFileInfo(newName).fileName();
            renamedEntry = QFileInfo(file.name).path() + QDir::separator() + QFileInfo(newName).fileName();
        } else if (query.responseOverwriteAll()) {
            m_overwriteAll = true;
        } else if (query.responseOverwrite()) {
            break;
        }
    }
    return true;
}

bool LibzipPlugin::extractInParallel(QList<ExtractedFile> files)
{
    // Largest first, so that no core is left with a large file once the others are done.
    std::stable_sort(files.begin(), files.end(), [](const ExtractedFile &a, const ExtractedFile &b) {
        return a.size > b.size;
    });

    qint64 totalSize = 0;
    for (const ExtractedFile &file : std::as_const(files)) {
        totalSize += static_cast<qint64>(file.size);
    }

    std::atomic<qint64> processedSize = 0;
    std::atomic<bool> stop = false;
    QString firstError;
    bool isPasswordRetry = false;

    while (!files.isEmpty()) {
        std::atomic<qsizetype> nextFile = 0;
        std::mutex mutex;
        QList<ExtractedFile> lockedFiles;

        QThreadPool pool;
        // each worker opens the archive again, which a few small files are not worth
        const qint64 workers = qBound(1, 1 + files.size() / 64 + totalSize / (4 * 1024 * 1024), qint64(QThread::idealThreadCount()));
        pool.setMaxThreadCount(static_cast<int>(workers));

        for (qint64 i = 0; i < workers; ++i) {
            pool.start([&, password = password().toUtf8()]() {
                ZipSource source(filename());
                auto archive = ZipSource::create(this, source, ZIP_RDONLY);
                if (!archive) {
                    stop = true;
                    return;
                }
                if (!password.isEmpty()) {
                    zip_set_default_password(archive.get(), password.constData());
                }

                QByteArray buffer(256 * 1024, Qt::Uninitialized);
                for (auto index = nextFile++; index < files.size() && !stop; index = nextFile++) {
                    const ExtractedFile &file = files.at(index);
                    QString errorText;
                    const ReadResult result = readFile(archive.get(), file, buffer, processedSize, stop, errorText);

                    std::lock_guard lock(mutex);
                    if (result == ReadResult::WrongPassword) {
                        lockedFiles.append(file);
                    } else if (result == ReadResult::Damaged || result == ReadResult::WriteFailed) {
                        qCCritical(ARK_LOG) << errorText;
                        if (firstError.isEmpty()) {
                            firstError = errorText;
                        }
                        // the other files of a damaged archive may still be fine
                        if (result == ReadResult::WriteFailed) {
                            stop = true;
                        }
                    }
                }
            });
        }

        while (!pool.waitForDone(50)) {
            if (QThread::currentThread()->isInterruptionRequested()) {
                stop = true;
            }
            if (totalSize > 0) {
                emitProgress(double(processedSize) / double(totalSize));
            }
        }

        if (stop || lockedFiles.isEmpty()) {
            break;
        }

        Kerfuffle::PasswordNeededQuery query(filename(), isPasswordRetry || !password().isEmpty());
        Q_EMIT userQuery(&query);
        query.waitForResponse();
        if (query.responseCancelled()) {
            Q_EMIT cancelled();
            return false;
        }
        setPassword(query.password());
        isPasswordRetry = true;
        files = lockedFiles;
    }

    if (!firstError.isEmpty()) {
        Q_EMIT error(firstError);
        return false;
    }
    if (!stop) {
        emitProgress(1.0);
    }
    return !stop;
}

LibzipPlugin::ReadResult LibzipPlugin::readFile(zip_t *archive,
                                                const ExtractedFile &file,
                                                QByteArray &buffer,
                                                std::atomic<qint64> &processedSize,
                                                const std::atomic<bool> &stop,
                                                QString &errorText)
{
    ark_unique_ptr<zip_file, zip_fclose> zipFile{zip_fopen_index(archive, file.index, 0)};
    if (!zipFile) {
        const int code = zip_error_code_zip(zip_get_error(archive));
        if (code == ZIP_ER_NOPASSWD || code == ZIP_ER_WRONGPASSWD) {
            return ReadResult::WrongPassword;
        }
        errorText = xi18n("Failed to open '%1':<nl/>%2", file.name, QString::fromUtf8(zip_strerror(archive)));
        return ReadResult::Damaged;
    }

    QFile output(file.destination);
    const bool isWritten = !file.destination.isEmpty();
    if (isWritten && !output.open(QIODevice::WriteOnly | QIODevice::Unbuffered)) {
        errorText = xi18n("Failed to open file for writing: %1", file.destination);
        return ReadResult::WriteFailed;
    }

    // Read up to the end and not only up to the expected size, since the CRC is checked there.
    while (true) {
        if (stop) {
            return ReadResult::Stopped;
        }
        const auto readBytes = zip_fread(zipFile.get(), buffer.data(), static_cast<zip_uint64_t>(buffer.size()));
        if (readBytes < 0) {
            errorText = xi18n("Failed to read data for entry: %1", file.name);
            return ReadResult::Damaged;
        }
        if (readBytes == 0) {
            break;
        }
        if (isWritten && output.write(buffer.constData(), readBytes) != readBytes) {
            errorText = xi18n("Failed to write data for entry: %1", file.name);
            return ReadResult::WriteFailed;
        }
        processedSize += readBytes;
    }

    if (!isWritten) {
        return ReadResult::Done;
    }

    zip_uint8_t opsys;
    zip_uint32_t attributes;
    if (zip_file_get_external_attributes(archive, static_cast<zip_uint64_t>(file.index), ZIP_FL_UNCHANGED, &opsys, &attributes) == -1) {
        errorText = xi18n("Failed to read metadata for entry: %1", file.name);
        return ReadResult::Damaged;
    }
    // Inspired by fuse-zip source code: fuse-zip/lib/fileNode.cpp
    if (opsys == ZIP_OPSYS_UNIX && attributes != 0) {
        // Unix permissions are stored in the leftmost 16 bits of the external file attribute.
        output.setPermissions(KIO::convertPermissions(attributes >> 16));
    }
    output.close();

    restoreMtime(file.destination, file.mtime);
    return ReadResult::Done;
}

bool LibzipPlugin::moveFiles(const QList<Archive::Entry *> &files, Archive::Entry *destination, const CompressionOptions &options)
{
    Q_UNUSED(options)
    int errcode = 0;
    zip_error_t err;

    // Open archive.
    ark_unique_ptr<zip_t, zip_discard> archive{zip_open(QFile::encodeName(filename()).constData(), 0, &errcode)};
    zip_error_init_with_code(&err, errcode);
    if (archive.get() == nullptr) {
        qCCritical(ARK_LOG) << "Failed to open archive. Code:" << errcode;
        Q_EMIT error(xi18n("Failed to open archive: %1", QString::fromUtf8(zip_error_strerror(&err))));
        return false;
    }

    detectBackslashedZip(archive.get());

    QStringList filePaths = entryFullPaths(files);
    filePaths.sort();
    const QStringList destPaths = entryPathsFromDestination(filePaths, destination, entriesWithoutChildren(files).count());

    int i;
    for (i = 0; i < filePaths.size(); ++i) {
        const int index = zip_name_locate(archive.get(), fromUnixSeparator(filePaths.at(i)).toUtf8().constData(), ZIP_FL_ENC_GUESS);
        if (index == -1) {
            qCCritical(ARK_LOG) << "Could not find entry to move:" << filePaths.at(i);
            Q_EMIT error(xi18n("Failed to move entry: %1", filePaths.at(i)));
            return false;
        }

        if (zip_file_rename(archive.get(), index, fromUnixSeparator(destPaths.at(i)).toUtf8().constData(), ZIP_FL_ENC_GUESS) == -1) {
            qCCritical(ARK_LOG) << "Could not move entry:" << filePaths.at(i);
            Q_EMIT error(xi18n("Failed to move entry: %1", filePaths.at(i)));
            return false;
        }

        Q_EMIT entryRemoved(filePaths.at(i));
        emitEntryForIndex(archive.get(), index);
        Q_EMIT progress(i / filePaths.count());
    }

    // Write and close archive manually.
    if (zip_close(archive.get()) != 0) {
        reportWriteError(archive.get());
        return false;
    }
    // zip_close() has freed the archive.
    archive.release();

    qCDebug(ARK_LOG) << "Moved" << i << "entries";

    return true;
}

bool LibzipPlugin::copyFiles(const QList<Archive::Entry *> &files, Archive::Entry *destination, const CompressionOptions &options)
{
    Q_UNUSED(options)
    int errcode = 0;
    zip_error_t err;

    // Open archive and don't write changes in unique_ptr destructor but instead call zip_close manually when needed.
    ark_unique_ptr<zip_t, zip_discard> archive{zip_open(QFile::encodeName(filename()).constData(), 0, &errcode)};
    zip_error_init_with_code(&err, errcode);
    if (archive.get() == nullptr) {
        qCCritical(ARK_LOG) << "Failed to open archive. Code:" << errcode;
        Q_EMIT error(xi18n("Failed to open archive: %1", QString::fromUtf8(zip_error_strerror(&err))));
        return false;
    }

    detectBackslashedZip(archive.get());

    const QStringList filePaths = entryFullPaths(files);
    const QStringList destPaths = entryPathsFromDestination(filePaths, destination, 0);

    int i;
    for (i = 0; i < filePaths.size(); ++i) {
        QString dest = destPaths.at(i);

        if (dest.endsWith(QDir::separator())) {
            if (zip_dir_add(archive.get(), fromUnixSeparator(dest).toUtf8().constData(), ZIP_FL_ENC_GUESS) == -1) {
                // If directory already exists in archive, we get an error.
                qCWarning(ARK_LOG) << "Failed to add dir " << dest << ":" << zip_strerror(archive.get());
                continue;
            }
        }

        const int srcIndex = zip_name_locate(archive.get(), fromUnixSeparator(filePaths.at(i)).toUtf8().constData(), ZIP_FL_ENC_GUESS);
        if (srcIndex == -1) {
            qCCritical(ARK_LOG) << "Could not find entry to copy:" << filePaths.at(i);
            Q_EMIT error(xi18n("Failed to copy entry: %1", filePaths.at(i)));
            return false;
        }

        zip_source_t *src = zip_source_zip(archive.get(), archive.get(), srcIndex, 0, 0, -1);
        if (!src) {
            qCCritical(ARK_LOG) << "Failed to create source for:" << filePaths.at(i);
            return false;
        }

        const int destIndex = zip_file_add(archive.get(), fromUnixSeparator(dest).toUtf8().constData(), src, ZIP_FL_ENC_GUESS | ZIP_FL_OVERWRITE);
        if (destIndex == -1) {
            zip_source_free(src);
            qCCritical(ARK_LOG) << "Could not add entry" << dest << ":" << zip_strerror(archive.get());
            Q_EMIT error(xi18n("Failed to add entry: %1", QString::fromUtf8(zip_strerror(archive.get()))));
            return false;
        }

        // Get permissions from source entry.
        zip_uint8_t opsys;
        zip_uint32_t attributes;
        if (zip_file_get_external_attributes(archive.get(), srcIndex, ZIP_FL_UNCHANGED, &opsys, &attributes) == -1) {
            qCCritical(ARK_LOG) << "Failed to read external attributes for source:" << filePaths.at(i);
            Q_EMIT error(xi18n("Failed to read metadata for entry: %1", filePaths.at(i)));
            return false;
        }

        // Set permissions on dest entry.
        if (zip_file_set_external_attributes(archive.get(), destIndex, ZIP_FL_UNCHANGED, opsys, attributes) != 0) {
            qCCritical(ARK_LOG) << "Failed to set external attributes for destination:" << dest;
            Q_EMIT error(xi18n("Failed to set metadata for entry: %1", dest));
            return false;
        }
    }

    // Register the callback function to get progress feedback and cancelation.
    zip_register_progress_callback_with_state(archive.get(), 0.001, progressCallback, nullptr, this);
#if LIBZIP_CANCELATION
    zip_register_cancel_callback_with_state(archive.get(), cancelCallback, nullptr, this);
#endif

    // Write and close archive manually before using list() function.
    if (zip_close(archive.get()) != 0) {
        reportWriteError(archive.get());
        return false;
    }
    // zip_close() has freed the archive.
    archive.release();

    if (QThread::currentThread()->isInterruptionRequested()) {
        return false;
    }

    // List the archive to update the model.
    m_listAfterAdd = true;
    list();

    qCDebug(ARK_LOG) << "Copied" << i << "entries";

    return true;
}

QString LibzipPlugin::fromUnixSeparator(const QString &path)
{
    if (!m_backslashedZip) {
        return path;
    }
    return QString(path).replace(QLatin1Char('/'), QLatin1Char('\\'));
}

QString LibzipPlugin::toUnixSeparator(const QString &path)
{
    if (!m_backslashedZip) {
        return path;
    }
    return QString(path).replace(QLatin1Char('\\'), QLatin1Char('/'));
}

// The zip format separates folders with a forward slash, and a backslash is a valid character in
// an entry name. Some Windows programs write the native separator instead. Read a backslash as a
// separator only in an archive that was written on DOS or Windows and that holds no forward slash
// at all, which is the rule libarchive follows.
void LibzipPlugin::detectBackslashedZip(zip_t *archive)
{
    m_backslashedZip = false;

    bool backslashSeen = false;
    const qlonglong nofEntries = zip_get_num_entries(archive, 0);
    for (qlonglong i = 0; i < nofEntries; i++) {
        const char *name = zip_get_name(archive, i, ZIP_FL_ENC_GUESS);
        if (!name) {
            continue;
        }

        const QByteArrayView entry(name);
        if (entry.contains('/')) {
            return;
        }
        if (!entry.contains('\\')) {
            continue;
        }

        zip_uint8_t opsys;
        zip_uint32_t attributes;
        if (zip_file_get_external_attributes(archive, i, ZIP_FL_UNCHANGED, &opsys, &attributes) == -1
            || (opsys != ZIP_OPSYS_DOS && opsys != ZIP_OPSYS_WINDOWS_NTFS)) {
            return;
        }
        backslashSeen = true;
    }

    m_backslashedZip = backslashSeen;
}

bool LibzipPlugin::hasBatchExtractionProgress() const
{
    return true;
}

bool LibzipPlugin::isReadOnly() const
{
    return isMultiVolume() || ReadWriteArchiveInterface::isReadOnly();
}

QString LibzipPlugin::multiVolumeName() const
{
    return m_multiVolumeName.isEmpty() ? filename() : m_multiVolumeName;
}

#include "libzipplugin.moc"
#include "moc_libzipplugin.cpp"
