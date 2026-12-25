/*
    SPDX-FileCopyrightText: 2026 Synaelle

    SPDX-License-Identifier: BSD-2-Clause
*/

#include "archive_kerfuffle.h"
#include "archiveentry.h"
#include "jobs.h"
#include "queries.h"
#include "testhelper.h"

#include <KPasswordDialog>

#include <QApplication>
#include <QDir>
#include <QDirIterator>
#include <QMimeDatabase>
#include <QPointer>
#include <QRandomGenerator>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

using namespace Kerfuffle;

/**
 * Creates archives large enough to be compressed in several pieces, and extracts them again.
 */
class RoundTripTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void testRoundTrip_data();
    void testRoundTrip();
    void testAddToExistingArchive_data();
    void testAddToExistingArchive();
    void testProgressWithinOneFile_data();
    void testProgressWithinOneFile();
    void testDamagedArchive_data();
    void testDamagedArchive();
    void testUnreadableFile();
    void testEncryptedZip();
    void testCancel_data();
    void testCancel();

private:
    void writeFile(const QString &path, const QByteArray &data);
    CreateJob *createJob(const QString &archivePath, const QString &source);
    void compareFolders(const QString &actual, const QString &expected);

    QTemporaryDir m_sourceDir;
    QString m_source;
};

QTEST_MAIN(RoundTripTest)

static void addFormats()
{
    QTest::addColumn<QString>("suffix");
    for (const char *suffix : {"zip", "tar", "tar.gz", "tar.zst", "tar.xz", "7z"}) {
        QTest::newRow(suffix) << QString::fromLatin1(suffix);
    }
}

void RoundTripTest::writeFile(const QString &path, const QByteArray &data)
{
    QVERIFY(QDir().mkpath(QFileInfo(path).path()));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(data), data.size());
}

void RoundTripTest::initTestCase()
{
    QVERIFY(m_sourceDir.isValid());
    m_source = m_sourceDir.path() + QLatin1String("/project");

    // random data does not compress, text does, and both cross the 1 MiB pieces
    QRandomGenerator random(1);
    QByteArray noise(5 * 1024 * 1024 + 123, Qt::Uninitialized);
    for (char &c : noise) {
        c = static_cast<char>(random.generate());
    }
    writeFile(m_source + QLatin1String("/photo.raw"), noise);
    writeFile(m_source + QLatin1String("/exactly one piece.bin"), noise.first(1024 * 1024));

    QByteArray log;
    for (int i = 0; log.size() < 9 * 1024 * 1024; ++i) {
        log += "line " + QByteArray::number(i) + " of the log, with the same words again and again\n";
    }
    writeFile(m_source + QLatin1String("/logs/server.log"), log);
    writeFile(m_source + QLatin1String("/logs/empty.log"), QByteArray());
    for (int i = 0; i < 300; ++i) {
        writeFile(m_source + QStringLiteral("/src/part %1/file %2.txt").arg(i % 7).arg(i), log.mid(i * 100, i * 10));
    }

    QVERIFY(QFile::setPermissions(m_source + QLatin1String("/logs/server.log"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
}

CreateJob *RoundTripTest::createJob(const QString &archivePath, const QString &source)
{
    CompressionOptions options;
    options.setGlobalWorkDir(QFileInfo(source).path());
    const QString mimeType = QMimeDatabase().mimeTypeForFile(archivePath, QMimeDatabase::MatchExtension).name();
    return Archive::create(archivePath, mimeType, {new Archive::Entry(this, source)}, options);
}

void RoundTripTest::compareFolders(const QString &actual, const QString &expected)
{
    const auto list = [](const QString &root) {
        QStringList paths;
        QDirIterator it(root, QDir::AllEntries | QDir::System | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            paths << QDir(root).relativeFilePath(it.next());
        }
        paths.sort();
        return paths;
    };
    const QStringList paths = list(expected);
    QCOMPARE(list(actual), paths);

    for (const QString &path : paths) {
        const QFileInfo actualInfo(actual + QLatin1Char('/') + path);
        const QFileInfo expectedInfo(expected + QLatin1Char('/') + path);
        QCOMPARE(actualInfo.isSymLink(), expectedInfo.isSymLink());
        if (expectedInfo.isSymLink()) {
            QCOMPARE(actualInfo.readSymLink(), expectedInfo.readSymLink());
            continue;
        }
        QCOMPARE(actualInfo.permissions(), expectedInfo.permissions());
        // zip keeps even seconds only
        QCOMPARE_LE(qAbs(actualInfo.lastModified().toSecsSinceEpoch() - expectedInfo.lastModified().toSecsSinceEpoch()), 1);
        if (expectedInfo.isFile()) {
            QFile actualFile(actualInfo.filePath());
            QFile expectedFile(expectedInfo.filePath());
            QVERIFY(actualFile.open(QIODevice::ReadOnly));
            QVERIFY(expectedFile.open(QIODevice::ReadOnly));
            QVERIFY2(actualFile.readAll() == expectedFile.readAll(), qPrintable(path));
        }
    }
}

void RoundTripTest::testRoundTrip_data()
{
    addFormats();
}

void RoundTripTest::testRoundTrip()
{
    QFETCH(QString, suffix);

    // only tar archives keep links as links
    const QString link = m_source + QLatin1String("/broken link");
    if (suffix.startsWith(QLatin1String("tar"))) {
        QVERIFY(QFile::link(QStringLiteral("nowhere"), link));
    }
    const auto removeLink = qScopeGuard([&link]() {
        QFile::remove(link);
    });

    QTemporaryDir dir;
    const QString archivePath = dir.filePath(QLatin1String("project.") + suffix);
    auto job = createJob(archivePath, m_source);
    TestHelper::startAndWaitForResult(job);
    QCOMPARE(job->error(), 0);

    // Extracted next to an existing folder of the same name, which must be left alone.
    const QString destination = dir.filePath(QStringLiteral("out"));
    writeFile(destination + QLatin1String("/project/mine.txt"), "mine");
    auto extractJob = Archive::batchExtract(archivePath, destination, true, true, this);
    TestHelper::startAndWaitForResult(extractJob);
    QCOMPARE(extractJob->error(), 0);

    QCOMPARE(QDir(destination).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).size(), 2);
    QCOMPARE(QDir(destination + QLatin1String("/project")).entryList(QDir::Files), QStringList{QStringLiteral("mine.txt")});
    compareFolders(destination + QLatin1String("/project (1)/project"), m_source);
}

void RoundTripTest::testAddToExistingArchive_data()
{
    addFormats();
}

void RoundTripTest::testAddToExistingArchive()
{
    QFETCH(QString, suffix);

    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("notes"));
    writeFile(source + QLatin1String("/kept.txt"), QByteArray(3 * 1024 * 1024, 'k'));
    writeFile(source + QLatin1String("/changed.txt"), "before");
    const QString archivePath = dir.filePath(QLatin1String("notes.") + suffix);
    auto firstJob = createJob(archivePath, source);
    TestHelper::startAndWaitForResult(firstJob);
    QCOMPARE(firstJob->error(), 0);

    writeFile(source + QLatin1String("/changed.txt"), QByteArray(2 * 1024 * 1024, 'c'));
    writeFile(source + QLatin1String("/added.txt"), "added");
    auto loadJob = Archive::load(archivePath, this);
    TestHelper::startAndWaitForResult(loadJob);
    CompressionOptions options;
    options.setGlobalWorkDir(dir.path());
    auto addJob = loadJob->archive()->addFiles({new Archive::Entry(this, source)}, nullptr, options);
    TestHelper::startAndWaitForResult(addJob);
    QCOMPARE(addJob->error(), 0);

    const QString destination = dir.filePath(QStringLiteral("out"));
    QVERIFY(QDir().mkdir(destination));
    auto extractJob = Archive::batchExtract(archivePath, destination, false, true, this);
    TestHelper::startAndWaitForResult(extractJob);
    QCOMPARE(extractJob->error(), 0);
    QCOMPARE(QFileInfo(destination + QLatin1String("/notes/kept.txt")).size(), 3 * 1024 * 1024);
    QCOMPARE(QFileInfo(destination + QLatin1String("/notes/changed.txt")).size(), 2 * 1024 * 1024);
    QCOMPARE(QFileInfo(destination + QLatin1String("/notes/added.txt")).size(), 5);
}

void RoundTripTest::testProgressWithinOneFile_data()
{
    QTest::addColumn<QString>("suffix");
    QTest::newRow("zip") << QStringLiteral("zip");
    QTest::newRow("tar.gz") << QStringLiteral("tar.gz");
}

void RoundTripTest::testProgressWithinOneFile()
{
    QFETCH(QString, suffix);

    QTemporaryDir dir;
    auto job = createJob(dir.filePath(QLatin1String("log.") + suffix), m_source + QLatin1String("/logs/server.log"));
    QSignalSpy spy(job, &KJob::percentChanged);
    TestHelper::startAndWaitForResult(job);
    QCOMPARE(job->error(), 0);
    QVERIFY2(spy.count() >= 5, qPrintable(QString::number(spy.count())));
}

void RoundTripTest::testDamagedArchive_data()
{
    QTest::addColumn<QString>("suffix");
    QTest::newRow("tar.gz") << QStringLiteral("tar.gz");
    QTest::newRow("tar.zst") << QStringLiteral("tar.zst");
}

void RoundTripTest::testDamagedArchive()
{
    QFETCH(QString, suffix);

    QTemporaryDir dir;
    const QString archivePath = dir.filePath(QLatin1String("project.") + suffix);
    TestHelper::startAndWaitForResult(createJob(archivePath, m_source));
    QVERIFY(QFile::resize(archivePath, QFileInfo(archivePath).size() / 2));

    const QString destination = dir.filePath(QStringLiteral("out"));
    QVERIFY(QDir().mkdir(destination));
    auto extractJob = Archive::batchExtract(archivePath, destination, true, true, this);
    TestHelper::startAndWaitForResult(extractJob);
    QVERIFY(extractJob->error() != 0);
    QVERIFY(!extractJob->errorString().isEmpty());
    // what could be read is still there, out of the hidden folder
    QCOMPARE(QDir(destination).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), QStringList{QStringLiteral("project")});
}

void RoundTripTest::testUnreadableFile()
{
    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("secret.txt"));
    writeFile(source, "secret");
    QVERIFY(QFile::setPermissions(source, QFileDevice::Permissions()));
    if (QFileInfo(source).isReadable()) {
        QSKIP("Permissions do not apply to this user.");
    }

    auto job = createJob(dir.filePath(QStringLiteral("secret.zip")), source);
    TestHelper::startAndWaitForResult(job);
    QVERIFY(job->error() != 0);
    QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("secret.zip"))));
}

void RoundTripTest::testEncryptedZip()
{
    QTemporaryDir dir;
    const QString archivePath = dir.filePath(QStringLiteral("project.zip"));
    CompressionOptions options;
    options.setGlobalWorkDir(QFileInfo(m_source).path());
    options.setEncryptionMethod(QStringLiteral("AES256"));
    auto job = Archive::create(archivePath, QStringLiteral("application/zip"), {new Archive::Entry(this, m_source)}, options);
    job->enableEncryption(QStringLiteral("right"), false);
    TestHelper::startAndWaitForResult(job);
    QCOMPARE(job->error(), 0);

    auto extractJob = Archive::batchExtract(archivePath, dir.filePath(QStringLiteral("out")), false, true, this);
    QVERIFY(QDir().mkdir(dir.filePath(QStringLiteral("out"))));
    // Answers the password dialog like a person would, first wrong and then right.
    QStringList passwords{QStringLiteral("wrong"), QStringLiteral("right")};
    connect(extractJob, &Job::userQuery, this, [&passwords](Query *query) {
        QTimer::singleShot(0, qApp, [&passwords]() {
            auto dialog = qobject_cast<KPasswordDialog *>(QApplication::activeModalWidget());
            QVERIFY(dialog);
            dialog->setPassword(passwords.takeFirst());
            dialog->accept();
        });
        query->execute();
    });
    TestHelper::startAndWaitForResult(extractJob);
    QCOMPARE(extractJob->error(), 0);
    QVERIFY(passwords.isEmpty());
    compareFolders(dir.filePath(QStringLiteral("out/project")), m_source);
}

void RoundTripTest::testCancel_data()
{
    addFormats();
}

void RoundTripTest::testCancel()
{
    QFETCH(QString, suffix);

    const QString workingDir = QDir::currentPath();
    QTemporaryDir dir;
    const QString archivePath = dir.filePath(QLatin1String("project.") + suffix);
    TestHelper::startAndWaitForResult(createJob(archivePath, m_source));

    const QString destination = dir.filePath(QStringLiteral("out"));
    QVERIFY(QDir().mkdir(destination));
    // a fast computer may be done before it is told to stop, which deletes the job
    QPointer<BatchExtractJob> extractJob = Archive::batchExtract(archivePath, destination, true, true, this);
    extractJob->start();
    QTest::qWait(5);
    if (extractJob) {
        extractJob->kill();
    }
    // no hidden folder is left behind
    QTRY_VERIFY(QDir(destination).entryList({QStringLiteral(".ark-*")}, QDir::AllEntries | QDir::Hidden).isEmpty());

    const QString cancelledPath = dir.filePath(QLatin1String("cancelled.") + suffix);
    QPointer<CreateJob> cancelledJob = createJob(cancelledPath, m_source);
    cancelledJob->start();
    QTest::qWait(5);
    if (cancelledJob && cancelledJob->kill()) {
        QTRY_VERIFY(QDir(dir.path()).entryList({QStringLiteral("cancelled*")}, QDir::AllEntries | QDir::Hidden).isEmpty());
    }

    // The extraction was still stopping while the other job changed the current directory.
    QTest::qWait(300);
    QCOMPARE(QDir::currentPath(), workingDir);
    QVERIFY(!QFileInfo::exists(QStringLiteral("project")));
}

#include "roundtriptest.moc"
