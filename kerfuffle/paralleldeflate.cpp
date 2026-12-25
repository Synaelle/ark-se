/*
    SPDX-FileCopyrightText: 2026 Synaelle

    SPDX-License-Identifier: BSD-2-Clause
*/

#include "paralleldeflate.h"

#include <KLocalizedString>

#include <QFile>
#include <QThread>
#include <QtConcurrentRun>
#include <QtEndian>

#include <zlib.h>

#include <cstring>

namespace Kerfuffle
{
// Large enough for the flush that ends each piece to cost nothing noticeable in size.
static constexpr qint64 CHUNK_BYTES = 1024 * 1024;
// How far back deflate can refer to.
static constexpr qint64 WINDOW_BYTES = 32 * 1024;
// Bounds the open files and tasks when there are many tiny files.
static constexpr qsizetype PENDING_CHUNKS_MAX = 4096;

static DeflatedChunk deflateChunk(QByteArrayView input, QByteArrayView dictionary, int level, bool isLast)
{
    DeflatedChunk chunk;
    chunk.inputSize = input.size();
    chunk.crc = crc32(0, reinterpret_cast<const Bytef *>(input.data()), static_cast<uInt>(input.size()));

    z_stream stream = {};
    // negative window bits: a raw stream, without the zlib header
    if (deflateInit2(&stream, level, Z_DEFLATED, -MAX_WBITS, MAX_MEM_LEVEL, Z_DEFAULT_STRATEGY) != Z_OK) {
        chunk.error = i18n("Not enough memory to compress.");
        return chunk;
    }
    if (!dictionary.isEmpty()) {
        deflateSetDictionary(&stream, reinterpret_cast<const Bytef *>(dictionary.data()), static_cast<uInt>(dictionary.size()));
    }

    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());
    chunk.data.resize(static_cast<qsizetype>(deflateBound(&stream, static_cast<uLong>(input.size()))) + 16);

    qsizetype written = 0;
    while (true) {
        stream.next_out = reinterpret_cast<Bytef *>(chunk.data.data() + written);
        stream.avail_out = static_cast<uInt>(chunk.data.size() - written);
        // a sync flush ends the piece on a whole byte, so that the next one can follow it
        const int result = deflate(&stream, isLast ? Z_FINISH : Z_SYNC_FLUSH);
        written = chunk.data.size() - stream.avail_out;
        if (isLast ? result == Z_STREAM_END : stream.avail_out > 0) {
            break;
        }
        chunk.data.resize(chunk.data.size() * 2);
    }
    deflateEnd(&stream);

    chunk.data.truncate(written);
    return chunk;
}

static DeflatedChunk deflateFileChunk(const QString &path, qint64 offset, qint64 size, int level, bool isLast)
{
    DeflatedChunk chunk;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) {
        chunk.error = xi18n("Failed to open <filename>%1</filename>: %2", path, file.errorString());
        return chunk;
    }

    const qint64 dictionarySize = qMin(offset, WINDOW_BYTES);
    QByteArray data(dictionarySize + size, Qt::Uninitialized);
    qint64 filled = 0;
    if (file.seek(offset - dictionarySize)) {
        while (filled < data.size()) {
            const qint64 readBytes = file.read(data.data() + filled, data.size() - filled);
            if (readBytes <= 0) {
                break;
            }
            filled += readBytes;
        }
    }
    if (filled != data.size()) {
        chunk.error = xi18n("Failed to read <filename>%1</filename>, or it changed while it was compressed.", path);
        return chunk;
    }

    const QByteArrayView view(data);
    return deflateChunk(view.sliced(dictionarySize), view.first(dictionarySize), level, isLast);
}

ParallelGzipWriter::ParallelGzipWriter(QIODevice *device, int level)
    : m_device(device)
    , m_level(level)
{
    m_pool.setMaxThreadCount(QThread::idealThreadCount());
    m_buffer.reserve(CHUNK_BYTES);

    // magic number, deflate, no flags, no time, no hint, written on Unix
    static constexpr char header[] = {'\x1f', '\x8b', 8, 0, 0, 0, 0, 0, 0, 3};
    m_failed = m_device->write(header, sizeof(header)) != sizeof(header);
}

ParallelGzipWriter::~ParallelGzipWriter()
{
    m_pool.clear();
}

bool ParallelGzipWriter::write(const char *data, qint64 size)
{
    while (size > 0 && !m_failed) {
        const qint64 taken = qMin(size, CHUNK_BYTES - m_buffer.size());
        m_buffer.append(data, taken);
        data += taken;
        size -= taken;
        if (m_buffer.size() == CHUNK_BYTES) {
            compressBuffer(false);
        }
    }
    return !m_failed;
}

bool ParallelGzipWriter::finish()
{
    compressBuffer(true);
    while (!m_chunks.isEmpty() && !m_failed) {
        m_failed = !writeNextChunk();
    }
    if (m_failed) {
        return false;
    }

    // the format keeps the size modulo 2^32
    const quint32 trailer[] = {qToLittleEndian(m_crc), qToLittleEndian(static_cast<quint32>(m_inputSize))};
    return m_device->write(reinterpret_cast<const char *>(trailer), sizeof(trailer)) == sizeof(trailer);
}

void ParallelGzipWriter::compressBuffer(bool isLast)
{
    m_chunks.enqueue(QtConcurrent::run(&m_pool, [input = m_buffer, dictionary = m_dictionary, level = m_level, isLast]() {
        return deflateChunk(input, dictionary, level, isLast);
    }));

    m_dictionary = m_buffer.last(qMin(m_buffer.size(), WINDOW_BYTES));
    m_buffer = QByteArray();
    m_buffer.reserve(CHUNK_BYTES);

    while (m_chunks.size() > 2 * m_pool.maxThreadCount() && !m_failed) {
        m_failed = !writeNextChunk();
    }
}

bool ParallelGzipWriter::writeNextChunk()
{
    const DeflatedChunk chunk = m_chunks.dequeue().takeResult();
    if (!chunk.error.isEmpty()) {
        return false;
    }
    m_crc = crc32_combine(m_crc, chunk.crc, chunk.inputSize);
    m_inputSize += chunk.inputSize;
    return m_device->write(chunk.data) == chunk.data.size();
}

ParallelFileDeflater::ParallelFileDeflater(const QList<File> &files, int level)
    : m_files(files)
    , m_level(level)
{
    m_pool.setMaxThreadCount(QThread::idealThreadCount());
}

ParallelFileDeflater::~ParallelFileDeflater()
{
    m_pool.clear();
}

void ParallelFileDeflater::open(qsizetype index)
{
    const bool isNext = m_chunks.isEmpty() ? m_nextFile == index && m_nextOffset == 0 : m_chunks.head().file == index && m_chunks.head().offset == 0;
    if (!isNext) {
        m_pool.clear();
        m_chunks.clear();
        m_pendingSize = 0;
        m_nextFile = index;
        m_nextOffset = 0;
    }

    m_current = DeflatedChunk();
    m_currentPosition = 0;
    m_currentIsLast = false;
    m_crc = 0;
    m_compressedSize = 0;
}

qint64 ParallelFileDeflater::read(char *data, qint64 size)
{
    while (m_currentPosition == m_current.data.size()) {
        if (m_currentIsLast) {
            return 0;
        }

        compressAhead();
        PendingChunk next = m_chunks.dequeue();
        m_pendingSize -= next.size;
        m_current = next.chunk.takeResult();
        m_currentPosition = 0;
        m_currentIsLast = next.isLast;
        if (!m_current.error.isEmpty()) {
            m_error = m_current.error;
            return -1;
        }
        m_crc = crc32_combine(m_crc, m_current.crc, m_current.inputSize);
        m_compressedSize += m_current.data.size();
        m_processedSize += m_current.inputSize;
    }

    const qint64 readBytes = qMin(size, m_current.data.size() - m_currentPosition);
    std::memcpy(data, m_current.data.constData() + m_currentPosition, static_cast<size_t>(readBytes));
    m_currentPosition += readBytes;
    return readBytes;
}

quint32 ParallelFileDeflater::crc() const
{
    return m_crc;
}

qint64 ParallelFileDeflater::compressedSize() const
{
    return m_compressedSize;
}

QString ParallelFileDeflater::error() const
{
    return m_error;
}

qint64 ParallelFileDeflater::processedSize() const
{
    return m_processedSize;
}

void ParallelFileDeflater::compressAhead()
{
    const qint64 pendingSizeMax = 2 * m_pool.maxThreadCount() * CHUNK_BYTES;
    while (m_nextFile < m_files.size() && m_chunks.size() < PENDING_CHUNKS_MAX && (m_chunks.isEmpty() || m_pendingSize < pendingSizeMax)) {
        const File &file = m_files.at(m_nextFile);
        const qint64 offset = m_nextOffset;
        const qint64 size = qMin(CHUNK_BYTES, file.size - offset);
        const bool isLast = offset + size == file.size;

        auto chunk = QtConcurrent::run(&m_pool, deflateFileChunk, file.path, offset, size, m_level, isLast);
        m_chunks.enqueue({m_nextFile, offset, size, isLast, chunk});
        m_pendingSize += size;

        if (isLast) {
            m_nextFile++;
            m_nextOffset = 0;
        } else {
            m_nextOffset += size;
        }
    }
}
}
