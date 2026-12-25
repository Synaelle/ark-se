/*
    SPDX-FileCopyrightText: 2026 Synaelle

    SPDX-License-Identifier: BSD-2-Clause
*/

#ifndef PARALLELDEFLATE_H
#define PARALLELDEFLATE_H

#include "kerfuffle_export.h"

#include <QByteArray>
#include <QFuture>
#include <QIODevice>
#include <QList>
#include <QQueue>
#include <QString>
#include <QThreadPool>

namespace Kerfuffle
{
/**
 * A piece of a deflate stream. Pieces written one after the other make a single valid stream.
 */
struct DeflatedChunk {
    QByteArray data;
    // Checksum and size, in bytes, of what was compressed.
    quint32 crc = 0;
    qint64 inputSize = 0;
    // Why the piece could not be made, empty if it could.
    QString error;
};

/**
 * Compresses what is written to it into one gzip stream, on all processor cores.
 */
class KERFUFFLE_EXPORT ParallelGzipWriter
{
public:
    /**
     * @param device Where the gzip stream goes. It must be open and outlive the writer.
     */
    ParallelGzipWriter(QIODevice *device, int level);
    ~ParallelGzipWriter();

    /**
     * @return Whether everything compressed so far could be written to the device.
     */
    bool write(const char *data, qint64 size);

    /**
     * Ends the stream. Nothing can be written afterwards.
     */
    bool finish();

private:
    void compressBuffer(bool isLast);
    bool writeNextChunk();

    QIODevice *m_device;
    int m_level;
    QByteArray m_buffer;
    // The end of the previous piece, which the next one may refer to.
    QByteArray m_dictionary;
    quint32 m_crc = 0;
    qint64 m_inputSize = 0;
    bool m_failed = false;
    QThreadPool m_pool;
    QQueue<QFuture<DeflatedChunk>> m_chunks;
};

/**
 * Compresses a list of files into one deflate stream each, on all processor cores.
 * The streams are read one at a time while the next files are compressed ahead.
 */
class KERFUFFLE_EXPORT ParallelFileDeflater
{
public:
    struct File {
        QString path;
        qint64 size;
    };

    ParallelFileDeflater(const QList<File> &files, int level);
    ~ParallelFileDeflater();

    /**
     * Starts reading the stream of the file at @p index. Fastest in the order of the list.
     */
    void open(qsizetype index);

    /**
     * @return The number of bytes read, 0 at the end of the stream and -1 on error.
     */
    qint64 read(char *data, qint64 size);

    /**
     * Checksum of the current file and size of its stream, complete once read() has returned 0.
     */
    quint32 crc() const;
    qint64 compressedSize() const;

    QString error() const;

    /**
     * @return How many bytes of all the files have been compressed and read so far.
     */
    qint64 processedSize() const;

private:
    struct PendingChunk {
        qsizetype file;
        qint64 offset;
        qint64 size;
        bool isLast;
        QFuture<DeflatedChunk> chunk;
    };

    void compressAhead();

    QList<File> m_files;
    int m_level;
    qsizetype m_nextFile = 0;
    qint64 m_nextOffset = 0;
    qint64 m_pendingSize = 0;

    DeflatedChunk m_current;
    qint64 m_currentPosition = 0;
    bool m_currentIsLast = false;
    quint32 m_crc = 0;
    qint64 m_compressedSize = 0;
    qint64 m_processedSize = 0;
    QString m_error;

    QThreadPool m_pool;
    QQueue<PendingChunk> m_chunks;
};
}

#endif // PARALLELDEFLATE_H
