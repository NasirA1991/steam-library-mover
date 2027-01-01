// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/copyengine.h"
#include "core/executor.h"
#include "core/fileops.h"
#include "core/journal.h"
#include <QJsonDocument>
#include "core/library.h"
#include "core/mountinfo.h"
#include "core/planner.h"
#include "core/scanner.h"
#include "core/vdf.h"

#include "core/process_check.h"

#include "test_helpers.h"

#include <QCryptographicHash>
#include <QDir>
#include <atomic>
#include <chrono>
#include <thread>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <QScopeGuard>
#include <QFile>

using namespace slm;

static bool simulateLowSpace = false;
extern "C" int __real_statvfs(const char *, struct statvfs *);
extern "C" int __wrap_statvfs(const char *path, struct statvfs *info)
{
    const int rc = __real_statvfs(path, info);
    if (rc == 0 && simulateLowSpace)
        info->f_bavail = (512 * 1024) / (info->f_frsize ? info->f_frsize : info->f_bsize);
    return rc;
}

class MoverTest : public QObject
{
    Q_OBJECT
    QTemporaryDir mountFixture;
private slots:
    void initTestCase();
    void sharedPrefixMove();
    void relativeSymlinkMove();
    void doneWithWarningsIsFinished();
    void steamStartingAtCleanupPreservesSource();
    void changedManifestDuringCommitPreservesBothCopies();
    void fullVerificationRejectsSameSizeCorruption();
    void verificationReportsProgress();
    void sameTickSourceEdit();
    void parallelVerificationChecksEveryFile();
    void parallelCopyPreservesEveryFile();
    void parallelCopyStopsOnError();
    void copyPreservesHardLinks();
    void prepopulatedHardLinkGroupsRestoreTopologyAndProtectSource();
    void executorReportsVerificationProgress();
    void sparseFileCopyPreservesHoles();
    void sparseFileCopyReportsThrottledIncrementalProgressAndCancels();
    void shaderCacheDestinationExistsIsWarning();
    void rollbackRejectsUnsafeJournal();
    void prefixMoveToRealDirectory();
    void copyProtectsPayloadNamesAndModes();
    void cancelAndRollback();
    void rollbackAfterVdfCommitWhileSourceManifestExists();
    void rollbackRefusesSourceDestinationPrefix();
    void rollbackRefusesDestinationOutsideLibraryUnderRoot();
    void resumeAllowsPrefixUnderSteamRoot();
    void cleanupJournalFailure_data();
    void cleanupJournalFailure();
    void recoverPrefix_data();
    void recoverySafety_data();
    void recoverySafety();
    void recoverPrefix();
    void journalAndLogFilesArePrivate();
    void volatileDestinationBlocks();
    void resumeReusesVerifiedAndRemovesStrayTempFiles();
    void resumeReusesVerifiedAndRemovesLinkTempFiles();
    void journalReadCapsHugeFiles();
    void executeFailsWhenSourceShrankAfterPlanning();
    void resumeRefusesReuseWhenSourceShrankBeforeCrash();
    void revalidateRejectsChangedMount();
    void keepSourceBackup();
    void compatToolMetadata();
    void pauseAndResumeCopy();
    void resumeRepairsInterruptedVerification();
    void sequentialBatchRefreshesVdf();
    void cancellationInterruptsVerification();
    void ntfsInvalidNameBlocks();
    void ntfsAcknowledged();
    void prefixValidatedAgainstResolvedFilesystem();
    void prefixUnsupportedFileTypeBlocks();
    void hardLinksOnFat32AndExfatBlockInTreeGroupsOnly_data();
    void hardLinksOnFat32AndExfatBlockInTreeGroupsOnly();
    void unsupportedFileTypeBlocks();
    void pruneFinishedKeepsRecoverableOperations();
};

void MoverTest::initTestCase()
{
    if (::geteuid() == 0)
        QSKIP("Move/rollback tests must run as a normal user");
    setProcessInspectorForTesting([](const QStringList &, const QStringList &) { return ProcessUsage{}; });
    QVERIFY(mountFixture.isValid());
    const auto mountPath = mountFixture.filePath("mountinfo");
    QVERIFY(testutil::writeFile(mountPath, "36 35 98:0 / / rw - ext4 /dev/test rw\n"));
    qputenv("SLM_MOUNTINFO_FILE", mountPath.toUtf8());
    // Keep all journal/log/backup data inside the test temporary directory.
    qputenv("SLM_STATE_DIR", QDir::tempPath().toUtf8() + "/slm-test-state-"
                                  + qgetenv("USER"));
}

void MoverTest::sharedPrefixMove()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(scan.games.size(), 1);
    QCOMPARE(scan.games.first().appId, 12345u);
    QVERIFY2(!scan.games.first().artworkPath.isEmpty(), "local Steam librarycache artwork was not found");
    QVERIFY(scan.games.first().artworkPath.endsWith(QStringLiteral("header.jpg")));
    QVERIFY2(!scan.games.first().hasBlocker(), qPrintable(scan.games.first().issues.value(0).message));

    MoveOptions options;
    options.allowNtfsNative = true;
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QStringLiteral("no blocker")
                                                : plan.blockers().first().detail));
    const Component *prefix = plan.findComponent(ComponentKind::Prefix);
    QVERIFY(prefix);
    QVERIFY(prefix->skip);
    QCOMPARE(plan.findComponent(ComponentKind::Game)->bytes, 1048582ull);

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts);
    QVERIFY2(result.ok, qPrintable(result.error));

    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/common/Test Game")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/common/Test Game/game.dat")));
    QVERIFY(QFileInfo::exists(
        steamRoot + QStringLiteral("/steamapps/compatdata/12345/pfx/system.reg")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/shadercache/12345/cache.bin")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/workshop/content/12345/mod.bin")));

    const auto vdf = VdfDocument::parse(testutil::readFile(steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf")));
    QVERIFY(vdf);
    bool sourceHas = false;
    bool destHas = false;
    const VdfNode *libraries = vdf->object(QStringLiteral("libraryfolders"));
    QVERIFY(libraries);
    for (const VdfNode &library : libraries->children) {
        if (library.childValue(QStringLiteral("path")) == sourceLibrary)
            sourceHas = library.object(QStringLiteral("apps"))
                && library.object(QStringLiteral("apps"))->child(QStringLiteral("12345"));
        if (library.childValue(QStringLiteral("path")) == destLibrary)
            destHas = library.object(QStringLiteral("apps"))
                && library.object(QStringLiteral("apps"))->child(QStringLiteral("12345"));
    }
    QVERIFY(!sourceHas);
    QVERIFY(destHas);

}


void MoverTest::relativeSymlinkMove()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const QString payload = sourceLibrary + QStringLiteral("/steamapps/common/Test Game");
    QVERIFY(QDir().mkpath(payload + QStringLiteral("/sub")));
    QFile sibling(payload + QStringLiteral("/game.dat"));
    QVERIFY(sibling.open(QIODevice::ReadOnly));
    sibling.close();
    QCOMPARE(::symlink("game.dat", (payload + QStringLiteral("/sub/link-rel")).toUtf8().constData()), 0);
    QCOMPARE(::symlink("../game.dat", (payload + QStringLiteral("/link-up")).toUtf8().constData()), 0);

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    MoveOptions options;
    options.allowNtfsNative = true;
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QStringLiteral("no blocker")
                                                : plan.blockers().first().detail));

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts);
    QVERIFY2(result.ok, qPrintable(result.error));

    const QString destPayload = destLibrary + QStringLiteral("/steamapps/common/Test Game");
    const auto rel = fsutil::readSymlinkTarget(destPayload + QStringLiteral("/sub/link-rel"));
    const auto up = fsutil::readSymlinkTarget(destPayload + QStringLiteral("/link-up"));
    QVERIFY(rel.has_value());
    QVERIFY(up.has_value());
    QCOMPARE(QString::fromUtf8(*rel), QStringLiteral("game.dat"));
    QCOMPARE(QString::fromUtf8(*up), QStringLiteral("../game.dat"));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/common/Test Game")));
}


void MoverTest::changedManifestDuringCommitPreservesBothCopies()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
    const QString root = testutil::makeFixtureSteam(temp);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const auto scan = scanSteam({root, InstallKind::Native}, mounts, &error);
    const auto plan = MovePlanner::plan(scan, 12345, temp.filePath(QStringLiteral("libraryB")),
                                        {}, mounts, &error);
    QVERIFY2(!plan.hasBlocker(), qPrintable(error));
    MoveExecutor executor;
    const auto result = executor.execute(plan, mounts, [&](const MoveProgress &p) {
        if (p.phase == Phase::UpdatingVdf)
            QVERIFY(testutil::writeFile(plan.game.manifestPath, "changed externally"));
    });
    QVERIFY(!result.ok);
    QVERIFY2(result.error.contains(QStringLiteral("changed during commit")), qPrintable(result.error));
    QCOMPARE(testutil::readFile(plan.game.manifestPath), QByteArray("changed externally"));
    const Component *game = plan.findComponent(ComponentKind::Game);
    QVERIFY(QFileInfo::exists(game->source));
    QVERIFY(QFileInfo::exists(game->destination));
}

void MoverTest::steamStartingAtCleanupPreservesSource()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
    const QString root = testutil::makeFixtureSteam(temp);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const auto scan = scanSteam({root, InstallKind::Native}, mounts, &error);
    const auto plan = MovePlanner::plan(scan, 12345, temp.filePath(QStringLiteral("libraryB")),
                                        {}, mounts, &error);
    QVERIFY2(!plan.hasBlocker(), qPrintable(error));
    MoveExecutor executor;
    const auto result = executor.execute(plan, mounts, [](const MoveProgress &p) {
        if (p.phase == Phase::RemovingSourceManifest) {
            setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
                ProcessUsage usage;
                usage.steamRunning = true;
                return usage;
            });
        }
    });
    setProcessInspectorForTesting([](const QStringList &, const QStringList &) { return ProcessUsage{}; });
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(!result.cleanupErrors.isEmpty());
    const Component *game = plan.findComponent(ComponentKind::Game);
    QVERIFY(QFileInfo::exists(game->source));
    QVERIFY(QFileInfo::exists(game->destination));
}

void MoverTest::doneWithWarningsIsFinished()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));
    QJsonObject journal;
    journal.insert(QStringLiteral("opId"), QStringLiteral("finished-with-warnings"));
    journal.insert(QStringLiteral("state"), QStringLiteral("done-with-warnings"));
    journal.insert(QStringLiteral("phase"), QStringLiteral("Done"));
    QVERIFY2(JournalStore::writeObject(
                 JournalStore::journalPath(QStringLiteral("finished-with-warnings")),
                 journal, &error), qPrintable(error));
    QVERIFY(MoveExecutor::unfinishedOperations().isEmpty());
}


void MoverTest::pruneFinishedKeepsRecoverableOperations()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));

    const auto write = [&](const QString &opId, const QString &state, const QString &updated) {
        QJsonObject journal;
        journal.insert(QStringLiteral("opId"), opId);
        journal.insert(QStringLiteral("state"), state);
        journal.insert(QStringLiteral("updatedAt"), updated);
        return JournalStore::writeObject(JournalStore::journalPath(opId), journal, &error);
    };
    for (int i = 0; i < 25; ++i) {
        const QString id = QStringLiteral("finished-%1").arg(i, 2, 10, QLatin1Char('0'));
        QVERIFY2(write(id, QStringLiteral("done"),
                       QStringLiteral("2026-11-11T12:%1:00Z").arg(i, 2, 10, QLatin1Char('0'))),
                 qPrintable(error));
    }
    QVERIFY2(write(QStringLiteral("unfinished-op"), QStringLiteral("failed"),
                   QStringLiteral("2026-11-11T11:00:00Z")), qPrintable(error));

    QCOMPARE(JournalStore::pruneFinished(5), 20);
    const QList<QJsonObject> remaining = JournalStore::listOperations();
    QCOMPARE(remaining.size(), 6);
    int unfinished = 0;
    for (const QJsonObject &journal : remaining) {
        if (journal.value(QStringLiteral("state")).toString() == QStringLiteral("failed"))
            ++unfinished;
    }
    QCOMPARE(unfinished, 1);
    QVERIFY(QFileInfo::exists(JournalStore::journalPath(QStringLiteral("finished-24"))));
    QVERIFY(!QFileInfo::exists(JournalStore::journalPath(QStringLiteral("finished-00"))));
}

void MoverTest::fullVerificationRejectsSameSizeCorruption()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));
    QFile file(source + QStringLiteral("/game.bin"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(QByteArray(1024 * 1024, 'A')), 1024 * 1024);
    file.close();

    QString error;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, nullptr, &error),
             qPrintable(error));
    QFile corrupted(destination + QStringLiteral("/game.bin"));
    QVERIFY(corrupted.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(corrupted.write(QByteArray(1024 * 1024, 'B')), 1024 * 1024);
    corrupted.close();

    QVERIFY2(!CopyEngine::verifyTree(source, destination, true, &error), qPrintable(error));
    QVERIFY(error.contains(QStringLiteral("Checksum mismatch")));
    // Quick verification is intentionally only an explicit opt-out; it cannot
    // detect this corruption.
    QVERIFY(CopyEngine::verifyTree(source, destination, false, nullptr));
    QVERIFY(MoveOptions{}.fullVerify);
}


void MoverTest::parallelCopyPreservesEveryFile()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));

    constexpr int fileCount = 8;
    constexpr int fileSize = 1024 * 1024;
    quint64 totalBytes = 0;
    for (int i = 0; i < fileCount; ++i) {
        const QByteArray payload(fileSize, static_cast<char>('A' + i));
        QVERIFY(testutil::writeFile(source + QStringLiteral("/part-%1.bin").arg(i), payload));
        totalBytes += static_cast<quint64>(payload.size());
    }

    QString error;
    CopyEngine::HashLookup hashes;
    qint64 bytesCopied = 0;
    quint64 lastBytes = 0;
    int calls = 0;
    bool monotonic = true;
    QVERIFY2(CopyEngine::copyTree(
                 source, destination,
                 [&](quint64 bytes, const QString &) {
                     monotonic = monotonic && bytes >= lastBytes;
                     lastBytes = bytes;
                     ++calls;
                 },
                 {}, &bytesCopied, &error, {}, &hashes),
             qPrintable(error));
    QVERIFY(calls > 0);
    QVERIFY(monotonic);
    QCOMPARE(lastBytes, totalBytes);
    QCOMPARE(static_cast<quint64>(bytesCopied), totalBytes);
    QCOMPARE(hashes.size(), fileCount);

    for (int i = 0; i < fileCount; ++i) {
        const QString path = destination + QStringLiteral("/part-%1.bin").arg(i);
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray(fileSize, static_cast<char>('A' + i)));
    }

    CopyEngine::VerifyStats stats;
    QVERIFY2(CopyEngine::verifyTree(source, destination, true, &error, {}, {}, &hashes, &stats),
             qPrintable(error));
    QCOMPARE(stats.cachedFiles + stats.sourceFilesHashed, fileCount);
}

void MoverTest::parallelCopyStopsOnError()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));

    constexpr int fileCount = 8;
    constexpr int fileSize = 1024 * 1024;
    for (int i = 0; i < fileCount; ++i) {
        QVERIFY(testutil::writeFile(source + QStringLiteral("/part-%1.bin").arg(i),
                                    QByteArray(fileSize, static_cast<char>('A' + i))));
    }
    const QString blocked = source + QStringLiteral("/part-3.bin");
    QVERIFY(QFile::setPermissions(blocked, QFileDevice::Permissions()));

    QString error;
    const bool copied = CopyEngine::copyTree(source, destination, {}, {}, nullptr, &error);
    QFile::setPermissions(blocked, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    QVERIFY(!copied);
    QVERIFY(!error.isEmpty());
}

void MoverTest::copyPreservesHardLinks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));

    const QByteArray payload(1024 * 1024, 'H');
    QVERIFY(testutil::writeFile(source + QStringLiteral("/original.bin"), payload));
    QCOMPARE(::link(QFile::encodeName(source + QStringLiteral("/original.bin")).constData(),
                    QFile::encodeName(source + QStringLiteral("/linked.bin")).constData()),
             0);

    QString error;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, nullptr, &error),
             qPrintable(error));
    struct stat original {};
    struct stat linked {};
    QCOMPARE(::stat(QFile::encodeName(destination + QStringLiteral("/original.bin")).constData(),
                    &original),
             0);
    QCOMPARE(::stat(QFile::encodeName(destination + QStringLiteral("/linked.bin")).constData(),
                    &linked),
             0);
    QCOMPARE(original.st_dev, linked.st_dev);
    QCOMPARE(original.st_ino, linked.st_ino);
    QVERIFY2(CopyEngine::verifyTree(source, destination, true, &error), qPrintable(error));
}

void MoverTest::prepopulatedHardLinkGroupsRestoreTopologyAndProtectSource()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));

    const QString srcA = source + QStringLiteral("/a.bin");
    const QString srcB = source + QStringLiteral("/b.bin");
    const QString srcC = source + QStringLiteral("/c.bin");
    const QByteArray linkedPayload(4096, 'H');
    const QByteArray regularPayload(1024, 'R');
    QVERIFY(testutil::writeFile(srcA, linkedPayload));
    QCOMPARE(::link(QFile::encodeName(srcA).constData(), QFile::encodeName(srcB).constData()), 0);
    QVERIFY(testutil::writeFile(srcC, regularPayload));
    constexpr qint64 expectedUniqueBytes = 4096 + 1024;

    struct stat srcAStat {};
    QCOMPARE(::lstat(QFile::encodeName(srcA).constData(), &srcAStat), 0);

    QString error;
    qint64 copied = 0;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, &copied, &error), qPrintable(error));
    QCOMPARE(copied, expectedUniqueBytes);

    const QString dstA = destination + QStringLiteral("/a.bin");
    const QString dstB = destination + QStringLiteral("/b.bin");

    // 1. Repeat copy against intact prepopulated destination must not double-count.
    copied = 0;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, &copied, &error), qPrintable(error));
    QCOMPARE(copied, expectedUniqueBytes);
    struct stat dstAStat {};
    struct stat dstBStat {};
    QCOMPARE(::lstat(QFile::encodeName(dstA).constData(), &dstAStat), 0);
    QCOMPARE(::lstat(QFile::encodeName(dstB).constData(), &dstBStat), 0);
    QCOMPARE(dstAStat.st_dev, dstBStat.st_dev);
    QCOMPARE(dstAStat.st_ino, dstBStat.st_ino);
    QVERIFY(dstAStat.st_ino != srcAStat.st_ino);

    // 2. Removing one member restores hardlink topology without double-counting.
    QVERIFY(QFile::remove(dstB));
    copied = 0;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, &copied, &error), qPrintable(error));
    QCOMPARE(copied, expectedUniqueBytes);
    QCOMPARE(::lstat(QFile::encodeName(dstA).constData(), &dstAStat), 0);
    QCOMPARE(::lstat(QFile::encodeName(dstB).constData(), &dstBStat), 0);
    QCOMPARE(dstAStat.st_dev, dstBStat.st_dev);
    QCOMPARE(dstAStat.st_ino, dstBStat.st_ino);

    // 3. Matching-but-distinct existing destination files must be re-linked into one inode.
    QVERIFY(QFile::remove(dstB));
    QVERIFY(testutil::writeFile(dstB, linkedPayload));
    struct timespec matchTimes[2] = {srcAStat.st_mtim, srcAStat.st_mtim};
    QCOMPARE(::utimensat(AT_FDCWD, QFile::encodeName(dstB).constData(), matchTimes, 0), 0);
    QCOMPARE(::lstat(QFile::encodeName(dstA).constData(), &dstAStat), 0);
    QCOMPARE(::lstat(QFile::encodeName(dstB).constData(), &dstBStat), 0);
    QVERIFY(dstAStat.st_ino != dstBStat.st_ino);

    copied = 0;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, &copied, &error), qPrintable(error));
    QCOMPARE(copied, expectedUniqueBytes);
    QCOMPARE(::lstat(QFile::encodeName(dstA).constData(), &dstAStat), 0);
    QCOMPARE(::lstat(QFile::encodeName(dstB).constData(), &dstBStat), 0);
    QCOMPARE(dstAStat.st_dev, dstBStat.st_dev);
    QCOMPARE(dstAStat.st_ino, dstBStat.st_ino);
    QVERIFY2(CopyEngine::verifyTree(source, destination, true, &error), qPrintable(error));

    // 4. Destination files pre-hardlinked to source must be replaced with independent copies.
    QVERIFY(QFile::remove(dstA));
    QVERIFY(QFile::remove(dstB));
    QCOMPARE(::link(QFile::encodeName(srcA).constData(), QFile::encodeName(dstA).constData()), 0);
    QCOMPARE(::link(QFile::encodeName(srcB).constData(), QFile::encodeName(dstB).constData()), 0);

    copied = 0;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, &copied, &error), qPrintable(error));
    QCOMPARE(copied, expectedUniqueBytes);
    QCOMPARE(::lstat(QFile::encodeName(dstA).constData(), &dstAStat), 0);
    QCOMPARE(::lstat(QFile::encodeName(dstB).constData(), &dstBStat), 0);
    QCOMPARE(dstAStat.st_dev, dstBStat.st_dev);
    QCOMPARE(dstAStat.st_ino, dstBStat.st_ino);
    QVERIFY(dstAStat.st_dev != srcAStat.st_dev || dstAStat.st_ino != srcAStat.st_ino);
    struct stat srcAAfter {};
    struct stat srcBAfter {};
    QCOMPARE(::lstat(QFile::encodeName(srcA).constData(), &srcAAfter), 0);
    QCOMPARE(::lstat(QFile::encodeName(srcB).constData(), &srcBAfter), 0);
    QCOMPARE(srcAAfter.st_ino, srcAStat.st_ino);
    QCOMPARE(srcBAfter.st_ino, srcAStat.st_ino);
    QCOMPARE(testutil::readFile(srcA), linkedPayload);

    // 5. Overlapping destination (same directory, nested inside source, or ancestor of source) is refused.
    error.clear();
    QVERIFY(!CopyEngine::copyTree(source, source, {}, {}, nullptr, &error));
    QVERIFY(!error.isEmpty());
    error.clear();
    QVERIFY(!CopyEngine::copyTree(source, source + QStringLiteral("/nested"), {}, {}, nullptr, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(!QFileInfo::exists(source + QStringLiteral("/nested")));
    // Even with a colliding child name ("source/a.bin" inside "source"), copying
    // into an ancestor directory must be refused without touching source or parent.
    QVERIFY(testutil::writeFile(source + QStringLiteral("/source/a.bin"), QByteArray("clobber")));
    error.clear();
    QVERIFY(!CopyEngine::copyTree(source, temp.path(), {}, {}, nullptr, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(!QFileInfo::exists(temp.path() + QStringLiteral("/a.bin")));
    QCOMPARE(testutil::readFile(srcA), linkedPayload);
}

void MoverTest::executorReportsVerificationProgress()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    MoveOptions options;
    options.allowNtfsNative = true;
    options.moveShaderCache = false;
    options.moveWorkshop = false;
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QStringLiteral("no blocker")
                                                : plan.blockers().first().detail));
    const Component *game = plan.findComponent(ComponentKind::Game);
    QVERIFY(game);

    quint64 lastDone = 0;
    quint64 lastTotal = 0;
    int calls = 0;
    MoveExecutor executor;
    const MoveResult result = executor.execute(
        plan, mounts, [&](const MoveProgress &progress) {
            if (progress.phase != Phase::Verifying || progress.bytesTotal == 0)
                return;
            lastDone = progress.bytesDone;
            lastTotal = progress.bytesTotal;
            ++calls;
        });
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(calls > 0);
    QCOMPARE(lastTotal, game->bytes);
    QCOMPARE(lastDone, lastTotal);
}

void MoverTest::sparseFileCopyPreservesHoles()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));

    const QString sourceFile = source + QStringLiteral("/sparse.bin");
    const int fd = ::open(QFile::encodeName(sourceFile).constData(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    QVERIFY(fd >= 0);
    const QByteArray head(4096, 'H');
    const QByteArray tail(4096, 'T');
    auto writeAt = [&](const QByteArray &data, off_t offset) {
        return ::pwrite(fd, data.constData(), static_cast<size_t>(data.size()), offset)
            == data.size();
    };
    QVERIFY(writeAt(head, 0));
    QVERIFY(writeAt(tail, 16 * 1024 * 1024));
    constexpr quint64 sparseSize = 32ull * 1024 * 1024;
    QCOMPARE(::ftruncate(fd, static_cast<off_t>(sparseSize)), 0);
    QCOMPARE(::close(fd), 0);

    struct stat sourceStat {};
    QCOMPARE(::stat(QFile::encodeName(sourceFile).constData(), &sourceStat), 0);
    if (static_cast<quint64>(sourceStat.st_blocks) * 512 >= sparseSize)
        QSKIP("The test filesystem does not report sparse extents");

    QString error;
    CopyEngine::HashLookup hashes;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, nullptr, &error, {}, &hashes),
             qPrintable(error));
    QCOMPARE(hashes.size(), 1);
    const QString copied = destination + QStringLiteral("/sparse.bin");
    QFile copiedFile(copied);
    QVERIFY(copiedFile.open(QIODevice::ReadOnly));
    QCOMPARE(static_cast<quint64>(copiedFile.size()), sparseSize);
    QVERIFY(copiedFile.seek(0));
    QCOMPARE(copiedFile.read(head.size()), head);
    QVERIFY(copiedFile.seek(16 * 1024 * 1024));
    QCOMPARE(copiedFile.read(tail.size()), tail);
    copiedFile.close();

    struct stat destStat {};
    QCOMPARE(::stat(QFile::encodeName(copied).constData(), &destStat), 0);
    QVERIFY2(static_cast<quint64>(destStat.st_blocks) * 512 < sparseSize,
             "The destination lost the sparse holes");
    CopyEngine::VerifyStats stats;
    QVERIFY2(CopyEngine::verifyTree(source, destination, true, &error, {}, {}, &hashes, &stats),
             qPrintable(error));
    QCOMPARE(stats.cachedFiles + stats.sourceFilesHashed, 1);
}

void MoverTest::sparseFileCopyReportsThrottledIncrementalProgressAndCancels()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));

    constexpr quint64 holeLead = 16ull * 1024 * 1024;
    constexpr quint64 dataLen = 24ull * 1024 * 1024;
    constexpr quint64 totalSize = 56ull * 1024 * 1024;

    const QString sourceFile = source + QStringLiteral("/sparse-progress.bin");
    const int fd = ::open(QFile::encodeName(sourceFile).constData(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    QVERIFY(fd >= 0);
    const QByteArray dataBlock(4 * 1024 * 1024, 'D');
    for (quint64 off = 0; off < dataLen; off += static_cast<quint64>(dataBlock.size())) {
        const ssize_t written = ::pwrite(fd, dataBlock.constData(),
                                         static_cast<size_t>(dataBlock.size()),
                                         static_cast<off_t>(holeLead + off));
        QCOMPARE(written, static_cast<ssize_t>(dataBlock.size()));
    }
    QCOMPARE(::ftruncate(fd, static_cast<off_t>(totalSize)), 0);
    QCOMPARE(::close(fd), 0);

    struct stat sourceStat {};
    QCOMPARE(::stat(QFile::encodeName(sourceFile).constData(), &sourceStat), 0);
    if (static_cast<quint64>(sourceStat.st_blocks) * 512 >= totalSize)
        QSKIP("The test filesystem does not report sparse extents");

    auto partFileSize = [](const QString &dir) -> qint64 {
        const QStringList entries =
            QDir(dir).entryList({QStringLiteral(".slm-part-*")}, QDir::Files | QDir::Hidden);
        if (entries.isEmpty())
            return -1;
        struct stat st {};
        if (::lstat(QFile::encodeName(dir + QLatin1Char('/') + entries.first()).constData(), &st) != 0)
            return -1;
        return static_cast<qint64>(st.st_size);
    };

    // Pace each sparse region deterministically by inspecting the active
    // temporary file's written size rather than relying on fixed poll counts:
    // - tempSize == 0 while hashing the leading hole [0, holeLead)
    // - holeLead < tempSize < holeLead + dataLen mid-way through the 24 MiB data extent
    // - tempSize == holeLead + dataLen while hashing the trailing hole
    QVector<quint64> reported;
    bool monotonic = true;
    quint64 lastBytes = 0;
    bool inLeadingHole = false;
    bool inDataExtent = false;
    bool inTrailingHole = false;
    int leadingSleeps = 0;
    bool sleptInData = false;
    bool sleptInTrailing = false;
    QString error;
    CopyEngine::HashLookup hashes;
    QVERIFY2(CopyEngine::copyTree(
                 source, destination,
                 [&](quint64 bytes, const QString &) {
                     monotonic = monotonic && bytes >= lastBytes;
                     lastBytes = bytes;
                     reported.append(bytes);
                     if (bytes > 0 && bytes < holeLead)
                         inLeadingHole = true;
                     if (bytes > holeLead && bytes < holeLead + dataLen)
                         inDataExtent = true;
                     if (bytes > holeLead + dataLen && bytes < totalSize)
                         inTrailingHole = true;
                 },
                 [&]() {
                     const qint64 tempSize = partFileSize(destination);
                     if (tempSize < 0)
                         return false;
                     if (tempSize == 0 && !inLeadingHole && leadingSleeps < 4) {
                         ++leadingSleeps;
                         std::this_thread::sleep_for(std::chrono::milliseconds(60));
                     } else if (tempSize > static_cast<qint64>(holeLead)
                                && tempSize < static_cast<qint64>(holeLead + dataLen)
                                && !sleptInData) {
                         sleptInData = true;
                         std::this_thread::sleep_for(std::chrono::milliseconds(60));
                     } else if (tempSize == static_cast<qint64>(holeLead + dataLen)
                                && !sleptInTrailing) {
                         sleptInTrailing = true;
                         std::this_thread::sleep_for(std::chrono::milliseconds(60));
                     }
                     return false;
                 },
                 nullptr, &error, {}, &hashes),
             qPrintable(error));

    if (hashes.isEmpty())
        QSKIP("Filesystem cloned the sparse file via reflink");

    QVERIFY(monotonic);
    QCOMPARE(lastBytes, totalSize);
    QVERIFY2(inLeadingHole, "Expected incremental progress inside leading hole");
    QVERIFY2(inDataExtent, "Expected incremental progress inside long data extent");
    QVERIFY2(inTrailingHole, "Expected incremental progress inside trailing hole");
    QVERIFY2(reported.size() < 64, "Expected sparse progress updates to remain throttled");

    CopyEngine::VerifyStats stats;
    QVERIFY2(CopyEngine::verifyTree(source, destination, true, &error, {}, {}, &hashes, &stats),
             qPrintable(error));
    QCOMPARE(stats.cachedFiles + stats.sourceFilesHashed, 1);

    // Cancellation inside a sparse hole must abort cleanly after reporting mid-hole progress.
    const QString cancelHoleDest = temp.path() + QStringLiteral("/cancel-hole");
    bool cancelNow = false;
    bool sawHoleProgress = false;
    int cancelLeadingSleeps = 0;
    error.clear();
    CopyEngine::HashLookup cancelHashes;
    QVERIFY(!CopyEngine::copyTree(
        source, cancelHoleDest,
        [&](quint64 bytes, const QString &) {
            if (bytes > 0 && bytes < holeLead) {
                sawHoleProgress = true;
                cancelNow = true;
            }
        },
        [&]() {
            if (cancelNow)
                return true;
            if (partFileSize(cancelHoleDest) == 0 && !sawHoleProgress && cancelLeadingSleeps < 4) {
                ++cancelLeadingSleeps;
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            return false;
        },
        nullptr, &error, {}, &cancelHashes));
    QVERIFY(sawHoleProgress);
    QVERIFY2(error.contains(QStringLiteral("Cancelled")), qPrintable(error));
    QVERIFY(!QFileInfo::exists(cancelHoleDest + QStringLiteral("/sparse-progress.bin")));
    QCOMPARE(partFileSize(cancelHoleDest), qint64(-1));

    // Cancellation inside a long sparse data extent must abort cleanly mid-extent.
    const QString cancelDataDest = temp.path() + QStringLiteral("/cancel-data");
    cancelNow = false;
    bool sawDataProgress = false;
    bool cancelSleptInData = false;
    error.clear();
    QVERIFY(!CopyEngine::copyTree(
        source, cancelDataDest,
        [&](quint64 bytes, const QString &) {
            if (bytes > holeLead && bytes < holeLead + dataLen) {
                sawDataProgress = true;
                cancelNow = true;
            }
        },
        [&]() {
            if (cancelNow)
                return true;
            const qint64 tempSize = partFileSize(cancelDataDest);
            if (tempSize > static_cast<qint64>(holeLead)
                && tempSize < static_cast<qint64>(holeLead + dataLen)
                && !cancelSleptInData) {
                cancelSleptInData = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            return false;
        },
        nullptr, &error, {}, &cancelHashes));
    QVERIFY(sawDataProgress);
    QVERIFY2(error.contains(QStringLiteral("Cancelled")), qPrintable(error));
    QVERIFY(!QFileInfo::exists(cancelDataDest + QStringLiteral("/sparse-progress.bin")));
    QCOMPARE(partFileSize(cancelDataDest), qint64(-1));
}

void MoverTest::sameTickSourceEdit()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.filePath("source");
    const QString dest = temp.filePath("dest");
    const QString file = source + "/game.bin";
    QVERIFY(testutil::writeFile(file, "old"));
    CopyEngine::HashLookup hashes;
    QString error;
    QVERIFY2(CopyEngine::copyTree(source, dest, {}, {}, nullptr, &error, {}, &hashes),
             qPrintable(error));
    QVERIFY(hashes.contains("game.bin"));
    QVERIFY(testutil::writeFile(file, "new"));
    // Model a filesystem where both timestamps stayed equal after a same-size edit.
    struct stat st {};
    QCOMPARE(::stat(QFile::encodeName(file).constData(), &st), 0);
    auto &cached = hashes["game.bin"];
    cached.mtimeSec = st.st_mtim.tv_sec;
    cached.mtimeNsec = st.st_mtim.tv_nsec;
    cached.ctimeSec = st.st_ctim.tv_sec;
    cached.ctimeNsec = st.st_ctim.tv_nsec;
    QCOMPARE(cached.inode, quint64(st.st_ino));
    QCOMPARE(cached.device, quint64(st.st_dev));
    QCOMPARE(MountTable::load().forPath(source).fsType, QStringLiteral("ext4"));
    for (int age : {0, 2}) {
        cached.readStartSec = cached.ctimeSec + age;
        error.clear();
        QVERIFY(!CopyEngine::verifyTree(source, dest, true, &error, {}, {}, &hashes));
        QVERIFY2(error.contains("Checksum mismatch"), qPrintable(error));
    }

    // A stable file on ext4 can reuse its digest at the first eligible second.
    cached.readStartSec = cached.ctimeSec + 3;
    QVERIFY(testutil::writeFile(dest + "/game.bin", "new"));
    cached.sha256 = QCryptographicHash::hash("new", QCryptographicHash::Sha256);
    CopyEngine::VerifyStats stats;
    QVERIFY2(CopyEngine::verifyTree(source, dest, true, &error, {}, {}, &hashes, &stats),
             qPrintable(error));
    QCOMPARE(stats.cachedFiles, 1);

    // The same age must never authorize a stale digest on coarse filesystems.
    QVERIFY(testutil::writeFile(dest + "/game.bin", "old"));
    cached.sha256 = QCryptographicHash::hash("old", QCryptographicHash::Sha256);
    const QByteArray previous = qgetenv("SLM_MOUNTINFO_FILE");
    const auto restore = qScopeGuard([&] { qputenv("SLM_MOUNTINFO_FILE", previous); });
    const QString mountFile = temp.filePath("mountinfo");
    qputenv("SLM_MOUNTINFO_FILE", mountFile.toUtf8());
    const QList<QByteArray> types{"ntfs", "ntfs3", "fuseblk", "exfat", "vfat", "unknown"};
    for (const auto &type : types) {
        QVERIFY(testutil::writeFile(mountFile, "36 35 98:0 / / rw - " + type + " /dev/test rw\n"));
        error.clear();
        QVERIFY(!CopyEngine::verifyTree(source, dest, true, &error, {}, {}, &hashes));
        QVERIFY2(error.contains("Checksum mismatch"), qPrintable(error));
    }
}

void MoverTest::verificationReportsProgress()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));
    const QByteArray payload(512 * 1024, 'V');
    QVERIFY(testutil::writeFile(source + QStringLiteral("/a.bin"), payload));
    QVERIFY(testutil::writeFile(source + QStringLiteral("/b.bin"), payload));

    QString error;
    CopyEngine::HashLookup hashes;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, nullptr, &error, {}, &hashes),
             qPrintable(error));
    QCOMPARE(hashes.size(), 2);
    // Model files unchanged for several seconds before copying, without sleeping.
    for (auto &hash : hashes)
        hash.readStartSec = hash.ctimeSec + 4;
    quint64 lastBytes = 0;
    int calls = 0;
    QVERIFY2(CopyEngine::verifyTree(
                 source, destination, true, &error, {},
                 [&](quint64 bytes, const QString &) {
                     lastBytes = bytes;
                     ++calls;
                 },
                 &hashes),
             qPrintable(error));
    QVERIFY(calls > 0);
    // With trusted copy-time source hashes only the destination is read.
    QCOMPARE(lastBytes, static_cast<quint64>(payload.size() * 2));
    CopyEngine::VerifyStats stats;
    QVERIFY2(CopyEngine::verifyTree(source, destination, true, &error, {}, {}, &hashes, &stats),
             qPrintable(error));
    QCOMPARE(stats.cachedFiles, 2);
    QCOMPARE(stats.sourceFilesHashed, 0);

    const QString first = source + QStringLiteral("/a.bin");
    const QString second = source + QStringLiteral("/b.bin");
    QVERIFY(QFile::setPermissions(first, QFileDevice::Permissions()));
    QVERIFY(QFile::setPermissions(second, QFileDevice::Permissions()));
    // Changing the source metadata invalidates the cached digest, so the
    // verifier must fall back to reading the source rather than trusting it.
    error.clear();
    QVERIFY(!CopyEngine::verifyTree(source, destination, true, &error, {}, {}, &hashes));
    QVERIFY(!error.isEmpty());
    QFile::setPermissions(first, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup
                                     | QFile::ReadOther);
    QFile::setPermissions(second, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup
                                      | QFile::ReadOther);
}

void MoverTest::parallelVerificationChecksEveryFile()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QVERIFY(QDir().mkpath(source));

    constexpr int fileCount = 8;
    constexpr int fileSize = 600 * 1024;
    quint64 totalBytes = 0;
    for (int i = 0; i < fileCount; ++i) {
        const QByteArray payload(fileSize, static_cast<char>('A' + i));
        const QString path = source + QStringLiteral("/part-%1.bin").arg(i);
        QVERIFY(testutil::writeFile(path, payload));
        totalBytes += static_cast<quint64>(payload.size());
    }

    QString error;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, nullptr, &error),
             qPrintable(error));

    quint64 lastBytes = 0;
    int calls = 0;
    bool monotonic = true;
    QVERIFY2(CopyEngine::verifyTree(
                 source, destination, true, &error, {},
                 [&](quint64 bytes, const QString &) {
                     monotonic = monotonic && bytes >= lastBytes;
                     lastBytes = bytes;
                     ++calls;
                 }),
             qPrintable(error));
    QVERIFY(calls > 0);
    QVERIFY(monotonic);
    QCOMPARE(lastBytes, totalBytes);

    const QString corrupted = destination + QStringLiteral("/part-4.bin");
    QFile file(corrupted);
    QVERIFY(file.open(QIODevice::WriteOnly));
    const QByteArray replacement(fileSize, 'Z');
    QCOMPARE(file.write(replacement), static_cast<qint64>(replacement.size()));
    file.close();

    error.clear();
    QVERIFY(!CopyEngine::verifyTree(source, destination, true, &error));
    QVERIFY(error.contains(QStringLiteral("Checksum mismatch")));
}

void MoverTest::rollbackRejectsUnsafeJournal()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));
    const QString library = temp.path() + QStringLiteral("/libraryB");
    const QString outside = temp.path() + QStringLiteral("/outside");
    QVERIFY(QDir().mkpath(library + QStringLiteral("/steamapps")));
    QVERIFY(QDir().mkpath(outside));
    QVERIFY(testutil::writeFile(outside + QStringLiteral("/keep.txt"), QByteArray("keep")));
    QVERIFY(testutil::writeFile(library + QStringLiteral("/steamapps/appmanifest_1.acf"),
                                QByteArray("manifest")));
    QVERIFY(testutil::writeFile(library + QStringLiteral("/steamapps/libraryfolders.vdf"),
                                QByteArray("vdf")));
    QVERIFY(testutil::writeFile(library + QStringLiteral("/steamapps/common/game.dat"),
                                QByteArray("dest")));

    QJsonObject journal;
    journal.insert(QStringLiteral("opId"), QStringLiteral("unsafe-op"));
    journal.insert(QStringLiteral("state"), QStringLiteral("in-progress"));
    journal.insert(QStringLiteral("phase"), QStringLiteral("CopyingGame"));
    journal.insert(QStringLiteral("manifest"), library + QStringLiteral("/steamapps/appmanifest_1.acf"));
    journal.insert(QStringLiteral("vdf"), library + QStringLiteral("/steamapps/libraryfolders.vdf"));
    journal.insert(QStringLiteral("destinationLibrary"), library);
    journal.insert(QStringLiteral("backupDir"), JournalStore::backupDir(QStringLiteral("unsafe-op")));
    journal.insert(QStringLiteral("components"), QJsonArray{
        QJsonObject{{QStringLiteral("kind"), static_cast<int>(ComponentKind::Game)},
                    {QStringLiteral("source"), temp.path() + QStringLiteral("/source")},
                    {QStringLiteral("destination"), outside + QStringLiteral("/keep.txt")}},
    });
    QVERIFY(!MoveExecutor::rollbackOperation(journal, &error));
    QVERIFY(error.contains(QStringLiteral("escapes")));
    QVERIFY(QFileInfo::exists(outside + QStringLiteral("/keep.txt")));

    journal.insert(QStringLiteral("opId"), QStringLiteral("../unsafe"));
    QVERIFY(!MoveExecutor::rollbackOperation(journal, &error));
    QVERIFY(QFileInfo::exists(outside + QStringLiteral("/keep.txt")));

    // If the VDF backup cannot be restored, nothing at the destination may be
    // deleted first. The source library must remain authoritative.
    QJsonObject vdfFailure = journal;
    vdfFailure.insert(QStringLiteral("opId"), QStringLiteral("vdf-failure"));
    vdfFailure.insert(QStringLiteral("backupDir"), JournalStore::backupDir(QStringLiteral("vdf-failure")));
    vdfFailure.insert(QStringLiteral("phase"), QStringLiteral("CopyingGame"));
    vdfFailure.insert(QStringLiteral("components"), QJsonArray{
        QJsonObject{{QStringLiteral("kind"), static_cast<int>(ComponentKind::Game)},
                    {QStringLiteral("source"), temp.path() + QStringLiteral("/source")},
                    {QStringLiteral("destination"), library + QStringLiteral("/steamapps/common/game.dat")}},
    });
    QVERIFY(!MoveExecutor::rollbackOperation(vdfFailure, &error));
    QVERIFY(error.contains(QStringLiteral("backup")));
    QVERIFY(QFileInfo::exists(library + QStringLiteral("/steamapps/common/game.dat")));
}


void MoverTest::shaderCacheDestinationExistsIsWarning()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const QString sourceShader = sourceLibrary + QStringLiteral("/steamapps/shadercache/12345/cache.bin");
    const QString destShader = destLibrary + QStringLiteral("/steamapps/shadercache/12345/cache.bin");
    QVERIFY(testutil::writeFile(destShader, QByteArray("existing destination cache")));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QStringLiteral("no blocker")
                                                : plan.blockers().first().detail));
    bool found = false;
    for (const Issue &issue : plan.issues) {
        if (issue.code == QStringLiteral("shadercache-destination-exists"))
            found = true;
    }
    QVERIFY(found);
    QVERIFY(QFileInfo::exists(destShader));
    QVERIFY(QFileInfo::exists(sourceShader));
    QVERIFY(!plan.findComponent(ComponentKind::ShaderCache));
}
void MoverTest::prefixMoveToRealDirectory()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    QVERIFY(QFile::remove(destLibrary + QStringLiteral("/steamapps/compatdata")));
    QDir().mkpath(destLibrary + QStringLiteral("/steamapps/compatdata"));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QString()
                                                : plan.blockers().first().detail));
    const Component *prefix = plan.findComponent(ComponentKind::Prefix);
    QVERIFY(prefix);
    QVERIFY(!prefix->skip);

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/compatdata/12345/pfx/system.reg")));
    QVERIFY(!QFileInfo::exists(steamRoot + QStringLiteral("/steamapps/compatdata/12345")));
}

void MoverTest::copyProtectsPayloadNamesAndModes()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.filePath(QStringLiteral("source"));
    const QString dest = temp.filePath(QStringLiteral("dest"));
    const QString name = QStringLiteral("/.slm-part-user-data");
    QVERIFY(testutil::writeFile(source + name, "saved game"));
    const QString longName = QLatin1Char('/') + QString(250, QLatin1Char('x'));
    QCOMPARE(::symlink(".slm-part-user-data", QFile::encodeName(source + longName).constData()), 0);
    QCOMPARE(::chmod(QFile::encodeName(source + name).constData(), 06755), 0);
    QString error;
    QVERIFY2(CopyEngine::copyTree(source, dest, {}, {}, nullptr, &error), qPrintable(error));
    struct stat st {};
    QCOMPARE(::stat(QFile::encodeName(dest + name).constData(), &st), 0);
    QCOMPARE(st.st_mode & 07777, 0755u);
    QVERIFY2(CopyEngine::verifyTree(source, dest, true, &error), qPrintable(error));
    QVERIFY(testutil::writeFile(dest + QStringLiteral("/.slm-part-stray"), "partial"));
    QVERIFY(!CopyEngine::verifyTree(source, dest, true, &error));
    QStringList temps;
    QVERIFY(CopyEngine::verifyTree(source, dest, true, &error, {}, {}, nullptr, nullptr, nullptr, &temps));
    QCOMPARE(temps, QStringList{QStringLiteral(".slm-part-stray")});
}

void MoverTest::cancelAndRollback()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!plan.hasBlocker());

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts, {}, []() { return true; });
    QVERIFY(result.cancelled);
    QVERIFY(QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/common/Test Game/game.dat")));
    QVERIFY(QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));

    const QList<QJsonObject> operations = MoveExecutor::unfinishedOperations();
    QVERIFY(!operations.isEmpty());
    QJsonObject invalid = operations.first();
    QJsonArray paths = invalid.value(QStringLiteral("components")).toArray();
    QJsonObject first = paths.first().toObject();
    first.insert(QStringLiteral("destination"), destLibrary + QStringLiteral("/steamapps"));
    paths[0] = first;
    invalid.insert(QStringLiteral("components"), paths);
    QVERIFY(!MoveExecutor::canResume(invalid, &error));
    QVERIFY(!MoveExecutor::rollbackOperation(invalid, &error));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps")));
    error.clear();
    QVERIFY2(MoveExecutor::rollbackOperation(operations.first(), &error), qPrintable(error));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(!QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/common/Test Game")));
    QVERIFY(QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
}

// Crash/power-loss window: libraryfolders.vdf was committed but the source
// manifest is still on disk (phase RemovingSourceManifest). SAFETY.md says
// rollback must be possible exactly while the source manifest still exists.
void MoverTest::rollbackAfterVdfCommitWhileSourceManifestExists()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));

    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, {}, mounts, &error);
    QVERIFY2(!plan.hasBlocker(), qPrintable(error));
    MoveExecutor executor;
    // Interrupt the real commit so the journal records the objects it created.
    const QString vdfPath = plan.libraryFoldersPath;
    const QByteArray original = testutil::readFile(vdfPath);
    QByteArray committed;
    const auto interrupted = executor.execute(plan, mounts, [&](const MoveProgress &p) {
        if (p.phase == Phase::UpdatingVdf) {
            committed = testutil::readFile(vdfPath);
            QVERIFY(testutil::writeFile(vdfPath, committed + "\n// unrelated Steam change\n"));
        }
    });
    QVERIFY(!interrupted.ok);
    QVERIFY(!committed.isEmpty() && committed != original);
    const auto operations = MoveExecutor::unfinishedOperations();
    QCOMPARE(operations.size(), 1);
    QJsonObject journal = operations.first();
    QCOMPARE(journal.value(QStringLiteral("phase")).toString(), phaseName(Phase::RemovingSourceManifest));
    const Component *game = plan.findComponent(ComponentKind::Game);
    const Component *manifest = plan.findComponent(ComponentKind::Manifest);
    QVERIFY(game && manifest);
    const QByteArray changed = testutil::readFile(vdfPath);
    QVERIFY(!MoveExecutor::rollbackOperation(journal, &error));
    QVERIFY2(error.contains(QStringLiteral("changed independently")), qPrintable(error));
    QCOMPARE(testutil::readFile(vdfPath), changed);
    QVERIFY(QFileInfo::exists(game->destination));
    QVERIFY(QFileInfo::exists(manifest->destination));

    QVERIFY(testutil::writeFile(vdfPath, committed));
    QVERIFY2(MoveExecutor::rollbackOperation(journal, &error), qPrintable(error));
    // Source stays authoritative and untouched; destination copy is removed;
    // the VDF backup is restored.
    QVERIFY(QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/common/Test Game/game.dat")));
    QVERIFY(!QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/common/Test Game")));
    QVERIFY(!QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QCOMPARE(testutil::readFile(vdfPath), original);

    // Same phase, but the source manifest is gone: rollback must still refuse.
    QVERIFY(QFile::remove(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    journal.insert(QStringLiteral("opId"), QStringLiteral("commit-crash-op2"));
    journal.insert(QStringLiteral("backupDir"), JournalStore::backupDir(QStringLiteral("commit-crash-op2")));
    QVERIFY(QDir().mkpath(JournalStore::backupDir(QStringLiteral("commit-crash-op2"))));
    QVERIFY(testutil::writeFile(JournalStore::backupDir(QStringLiteral("commit-crash-op2"))
                                    + QStringLiteral("/libraryfolders.vdf"),
                                QByteArray("vdf-original")));
    QVERIFY(!MoveExecutor::rollbackOperation(journal, &error));
    QVERIFY(error.contains(QStringLiteral("source manifest")));
}

// A malformed journal must never make rollback delete a component whose
// destination is also its source (e.g. a shared Proton prefix).
void MoverTest::rollbackRefusesSourceDestinationPrefix()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));

    const QString steamRoot = temp.path() + QStringLiteral("/steam");
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const QString sharedPrefix = steamRoot + QStringLiteral("/steamapps/compatdata/12345");
    QVERIFY(QDir().mkpath(steamRoot + QStringLiteral("/steamapps")));
    QVERIFY(QDir().mkpath(sourceLibrary + QStringLiteral("/steamapps")));
    QVERIFY(QDir().mkpath(destLibrary + QStringLiteral("/steamapps")));
    QVERIFY(QDir().mkpath(sharedPrefix + QStringLiteral("/pfx")));
    QVERIFY(testutil::writeFile(sharedPrefix + QStringLiteral("/pfx/system.reg"), QByteArray("prefix")));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf"),
                                QByteArray("manifest")));
    const QString vdfPath = steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf");
    QVERIFY(testutil::writeFile(vdfPath, QByteArray("vdf-current")));

    const QString opId = QStringLiteral("prefix-self-op");
    const QString backupDir = JournalStore::backupDir(opId);
    QVERIFY(QDir().mkpath(backupDir));
    QVERIFY(testutil::writeFile(backupDir + QStringLiteral("/libraryfolders.vdf"),
                                QByteArray("vdf-original")));

    QJsonObject journal;
    journal.insert(QStringLiteral("opId"), opId);
    journal.insert(QStringLiteral("state"), QStringLiteral("in-progress"));
    journal.insert(QStringLiteral("phase"), phaseName(Phase::CopyingAux));
    journal.insert(QStringLiteral("manifest"), sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf"));
    journal.insert(QStringLiteral("vdf"), vdfPath);
    journal.insert(QStringLiteral("destinationLibrary"), destLibrary);
    journal.insert(QStringLiteral("backupDir"), backupDir);
    journal.insert(QStringLiteral("components"), QJsonArray{
        QJsonObject{{QStringLiteral("kind"), static_cast<int>(ComponentKind::Prefix)},
                    {QStringLiteral("source"), sharedPrefix},
                    {QStringLiteral("destination"), sharedPrefix}, // crafted: self-referential
                    {QStringLiteral("skip"), false}},
    });

    QVERIFY2(!MoveExecutor::rollbackOperation(journal, &error), qPrintable(error));
    QVERIFY(error.contains(QStringLiteral("source"), Qt::CaseInsensitive));
    QVERIFY(QFileInfo::exists(sharedPrefix + QStringLiteral("/pfx/system.reg")));
}

// A crafted journal must not make rollback delete anything outside the
// destination library, even under the Steam root (e.g. <root>/steamapps).
void MoverTest::rollbackRefusesDestinationOutsideLibraryUnderRoot()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));

    const QString steamRoot = temp.path() + QStringLiteral("/steam");
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    QVERIFY(QDir().mkpath(steamRoot + QStringLiteral("/steamapps/common")));
    QVERIFY(QDir().mkpath(sourceLibrary + QStringLiteral("/steamapps")));
    QVERIFY(QDir().mkpath(destLibrary + QStringLiteral("/steamapps")));
    QVERIFY(testutil::writeFile(steamRoot + QStringLiteral("/steamapps/common/keep.dat"),
                                QByteArray("do not delete")));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf"),
                                QByteArray("manifest")));
    const QString vdfPath = steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf");
    QVERIFY(testutil::writeFile(vdfPath, QByteArray("vdf-current")));

    const QString opId = QStringLiteral("root-escape-op");
    const QString backupDir = JournalStore::backupDir(opId);
    QVERIFY(QDir().mkpath(backupDir));
    QVERIFY(testutil::writeFile(backupDir + QStringLiteral("/libraryfolders.vdf"),
                                QByteArray("vdf-original")));

    QJsonObject journal;
    journal.insert(QStringLiteral("opId"), opId);
    journal.insert(QStringLiteral("state"), QStringLiteral("in-progress"));
    journal.insert(QStringLiteral("phase"), phaseName(Phase::CopyingGame));
    journal.insert(QStringLiteral("manifest"), sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf"));
    journal.insert(QStringLiteral("vdf"), vdfPath);
    journal.insert(QStringLiteral("destinationLibrary"), destLibrary);
    journal.insert(QStringLiteral("backupDir"), backupDir);
    journal.insert(QStringLiteral("components"), QJsonArray{
        QJsonObject{{QStringLiteral("kind"), static_cast<int>(ComponentKind::Game)},
                    {QStringLiteral("source"), sourceLibrary + QStringLiteral("/steamapps/common/Test Game")},
                    {QStringLiteral("destination"), steamRoot + QStringLiteral("/steamapps/common")}},
    });

    QVERIFY2(!MoveExecutor::rollbackOperation(journal, &error), qPrintable(error));
    QVERIFY(QFileInfo::exists(steamRoot + QStringLiteral("/steamapps/common/keep.dat")));
}

// Moving a Proton game into a library whose compatdata is a symlink to the
// shared root compatdata legitimately puts the prefix destination under the
// Steam root (outside the destination library). Resume must accept that.
void MoverTest::resumeAllowsPrefixUnderSteamRoot()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    // Source library gets its own real compatdata with a prefix; the shared
    // root compatdata no longer has one, so the prefix must actually move.
    QVERIFY(QFile::remove(sourceLibrary + QStringLiteral("/steamapps/compatdata")));
    QVERIFY(QDir().mkpath(sourceLibrary + QStringLiteral("/steamapps/compatdata/12345/pfx")));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/compatdata/12345/pfx/system.reg"),
                                QByteArray("prefix")));
    QVERIFY(QFile::remove(steamRoot + QStringLiteral("/steamapps/compatdata/12345/pfx/system.reg")));
    QVERIFY(::rmdir(QFile::encodeName(steamRoot + QStringLiteral("/steamapps/compatdata/12345/pfx")).constData()) == 0);
    QVERIFY(::rmdir(QFile::encodeName(steamRoot + QStringLiteral("/steamapps/compatdata/12345")).constData()) == 0);

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QString()
                                                : plan.blockers().first().detail));
    const Component *prefix = plan.findComponent(ComponentKind::Prefix);
    QVERIFY(prefix);
    QVERIFY(!prefix->skip);
    QVERIFY(prefix->destination.startsWith(steamRoot));

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts, {}, []() { return true; });
    QVERIFY(result.cancelled);

    const QList<QJsonObject> operations = MoveExecutor::unfinishedOperations();
    QVERIFY(!operations.isEmpty());
    QString reason;
    QVERIFY2(MoveExecutor::canResume(operations.first(), &reason), qPrintable(reason));
}

// SAFETY.md and docs/CLI.md promise journal and log files are mode 0600.
void MoverTest::journalAndLogFilesArePrivate()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!plan.hasBlocker());

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts, {}, []() { return true; });
    QVERIFY(result.cancelled);
    QVERIFY(!result.journalPath.isEmpty());
    QVERIFY(!result.logPath.isEmpty());

    struct stat st {};
    QVERIFY(::stat(QFile::encodeName(result.journalPath).constData(), &st) == 0);
    QCOMPARE(st.st_mode & 0777, 0600);
    QVERIFY(::stat(QFile::encodeName(result.logPath).constData(), &st) == 0);
    QCOMPARE(st.st_mode & 0777, 0600);
}

// SAFETY.md: "A network filesystem destination is refused; local block-backed
// filesystems only." tmpfs/ramfs/overlay are not block-backed and lose data on
// reboot, so they must be blockers, not warnings.
void MoverTest::volatileDestinationBlocks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    MountInfo rootMount = testutil::makeMount(temp.path());
    MountInfo destMount = testutil::makeMount(destLibrary, QStringLiteral("tmpfs"), FsClass::Posix);
    const MountTable mounts = MountTable::fromMounts({rootMount, destMount});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY2(plan.hasBlocker(), qPrintable(QStringLiteral("tmpfs destination must be a blocker")));
    bool found = false;
    for (const Issue &issue : plan.issues) {
        if (issue.code == QStringLiteral("volatile-filesystem"))
            found = issue.isBlocker();
    }
    QVERIFY(found);
}

// A crash mid-copy leaves .slm-part-* temporaries in the destination. On
// resume, once the component verifies, the strays must be removed instead of
// being ignored forever.
void MoverTest::resumeReusesVerifiedAndRemovesStrayTempFiles()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!plan.hasBlocker());

    // Cancel right after the first component (the game) has been verified.
    std::atomic_bool cancelAfterVerify{false};
    MoveExecutor executor;
    const MoveResult cancelled = executor.execute(
        plan, mounts,
        [&](const MoveProgress &p) {
            if (p.phase == Phase::Verifying)
                cancelAfterVerify.store(true);
        },
        [&]() { return cancelAfterVerify.load(); });
    QVERIFY(cancelled.cancelled);

    const QString destGame = destLibrary + QStringLiteral("/steamapps/common/Test Game");
    QVERIFY(QFileInfo::exists(destGame + QStringLiteral("/game.dat")));
    const QList<QJsonObject> operations = MoveExecutor::unfinishedOperations();
    QVERIFY(!operations.isEmpty());
    const QString stray = destGame + QStringLiteral("/.slm-part-%1-stray")
        .arg(operations.first().value(QStringLiteral("opId")).toString());
    QVERIFY(testutil::writeFile(stray, QByteArray("leftover")));

    QString reason;
    QVERIFY2(MoveExecutor::canResume(operations.first(), &reason), qPrintable(reason));

    MoveExecutor resumed;
    const MoveResult result = resumed.resumeOperation(operations.first(), mounts);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(!QFileInfo::exists(stray));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
}

// A crash during symlink or hardlink creation can leave a .slm-link-* temp
// behind. Verification must ignore it like .slm-part-* (the executor removes
// both once the component verifies), instead of forcing a full recopy.
void MoverTest::resumeReusesVerifiedAndRemovesLinkTempFiles()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!plan.hasBlocker());

    std::atomic_bool cancelAfterVerify{false};
    MoveExecutor executor;
    const MoveResult cancelled = executor.execute(
        plan, mounts,
        [&](const MoveProgress &p) {
            if (p.phase == Phase::Verifying)
                cancelAfterVerify.store(true);
        },
        [&]() { return cancelAfterVerify.load(); });
    QVERIFY(cancelled.cancelled);

    const QString destGame = destLibrary + QStringLiteral("/steamapps/common/Test Game");
    QVERIFY(QFileInfo::exists(destGame + QStringLiteral("/game.dat")));
    const QList<QJsonObject> operations = MoveExecutor::unfinishedOperations();
    QVERIFY(!operations.isEmpty());
    const QString stray = destGame + QStringLiteral("/.slm-link-%1-stray")
        .arg(operations.first().value(QStringLiteral("opId")).toString());
    QCOMPARE(::symlink("missing", QFile::encodeName(stray).constData()), 0);

    QString reason;
    QVERIFY2(MoveExecutor::canResume(operations.first(), &reason), qPrintable(reason));

    MoveExecutor resumed;
    const MoveResult result = resumed.resumeOperation(operations.first(), mounts);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(!pathExistsNoFollow(stray));
    const QString log = testutil::readFile(
        JournalStore::logPath(operations.first().value(QStringLiteral("opId")).toString()));
    QVERIFY2(log.contains(QStringLiteral("Reused verified")),
             "the component must be reused, not recopied");
    QVERIFY(!log.contains(QStringLiteral("recopying")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
}

// A pathologically large journal.json must be rejected, not slurped whole.
void MoverTest::journalReadCapsHugeFiles()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));
    const QString opId = QStringLiteral("huge-journal");
    QVERIFY(QDir().mkpath(JournalStore::operationDir(opId)));
    const QString path = JournalStore::journalPath(opId);
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write(QByteArray(5 * 1024 * 1024, 'x')) == 5 * 1024 * 1024);
    file.close();
    QString readError;
    QVERIFY(JournalStore::readObject(path, &readError).isEmpty());
    QVERIFY(!readError.isEmpty());
    // And it is skipped when listing operations.
    QVERIFY(MoveExecutor::unfinishedOperations().isEmpty());
}

// A source that loses data between planning and execution must not produce a
// "successful" move of a partial game: the copied bytes are compared with the
// planned component size after verification.
void MoverTest::executeFailsWhenSourceShrankAfterPlanning()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!plan.hasBlocker());

    // The source payload loses a file after planning (user action, crash of
    // another tool, ...). Copy and verification alone would still "succeed"
    // because both trees are self-consistent.
    QVERIFY(QFile::remove(temp.path() + QStringLiteral(
        "/libraryA/steamapps/common/Test Game/game.dat")));

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts);
    QVERIFY2(!result.ok, "a shrunk source must not move successfully");
    QVERIFY(result.error.contains(QStringLiteral("changed since planning")));
    // Nothing was committed: no destination manifest, source manifest intact.
    QVERIFY(!QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(QFileInfo::exists(temp.path() + QStringLiteral(
        "/libraryA/steamapps/appmanifest_12345.acf")));
}

// A crash mid-verification followed by source data loss on both sides must not
// let resume "reuse" a component whose source no longer matches the plan: the
// source's verified byte total is compared with the planned component size.
void MoverTest::resumeRefusesReuseWhenSourceShrankBeforeCrash()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!plan.hasBlocker());

    // Cancel during the first component's verification: the game files were
    // fully copied, so a later resume would reuse them.
    std::atomic_bool cancelDuringVerify{false};
    MoveExecutor executor;
    const MoveResult cancelled = executor.execute(
        plan, mounts,
        [&](const MoveProgress &p) {
            if (p.phase == Phase::Verifying)
                cancelDuringVerify.store(true);
        },
        [&]() { return cancelDuringVerify.load(); });
    QVERIFY(cancelled.cancelled);

    // First lose just the source. Neither repair nor rollback should erase
    // the only surviving copy.
    const QString sourceGameFile = temp.path() + QStringLiteral(
        "/libraryA/steamapps/common/Test Game/game.dat");
    const QString destGameFile = destLibrary + QStringLiteral(
        "/steamapps/common/Test Game/game.dat");
    QVERIFY(QFile::remove(sourceGameFile));
    const auto interrupted = MoveExecutor::unfinishedOperations();
    QCOMPARE(interrupted.size(), 1);
    const auto repair = executor.resumeOperation(interrupted.first(), mounts);
    QVERIFY(!repair.ok);
    QVERIFY(QFileInfo::exists(destGameFile));
    QVERIFY(!MoveExecutor::rollbackOperation(interrupted.first(), &error));
    QVERIFY(QFileInfo::exists(destGameFile));

    // Now lose the same file on both sides, so the trees match again.
    QVERIFY(QFile::remove(destGameFile));

    const QList<QJsonObject> operations = MoveExecutor::unfinishedOperations();
    QVERIFY(!operations.isEmpty());
    QString reason;
    QVERIFY2(MoveExecutor::canResume(operations.first(), &reason), qPrintable(reason));
    MoveExecutor resumed;
    const MoveResult result = resumed.resumeOperation(operations.first(), mounts);
    QVERIFY2(!result.ok, "reuse must be refused when the source shrank since planning");
    QVERIFY(result.error.contains(QStringLiteral("changed since planning")));
    QVERIFY(!QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
}

void MoverTest::revalidateRejectsChangedMount()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!plan.hasBlocker());
    plan.snapshot.destinationDevice++;
    QVERIFY(!MovePlanner::revalidate(plan, mounts, &error));
    QVERIFY(error.contains(QStringLiteral("filesystem")));

    MountInfo rootMount = testutil::makeMount(temp.path());
    MountInfo destMount = testutil::makeMount(destLibrary);
    const MountTable currentMounts = MountTable::fromMounts({rootMount, destMount});
    MovePlan fresh = MovePlanner::plan(scan, 12345, destLibrary, options, currentMounts, &error);
    QVERIFY(error.isEmpty());
    MountInfo readOnlyDest = destMount;
    readOnlyDest.readOnly = true;
    const MountTable readOnlyMounts = MountTable::fromMounts({rootMount, readOnlyDest});
    QVERIFY(!MovePlanner::revalidate(fresh, readOnlyMounts, &error));
    QVERIFY(error.contains(QStringLiteral("read-only")));
}

void MoverTest::keepSourceBackup()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    MoveOptions options;
    options.allowNtfsNative = true;
    options.keepSourceBackup = true;
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QString()
                                                : plan.blockers().first().detail));

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(result.cleanupErrors.isEmpty());
    QVERIFY(result.backupPaths.size() >= 2);
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/common/Test Game/game.dat")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/common/Test Game")));
    const QStringList gameBackups =
        QDir(sourceLibrary + QStringLiteral("/steamapps/common"))
            .entryList({QStringLiteral(".slm-backup-*")}, QDir::Dirs | QDir::Hidden);
    QVERIFY(!gameBackups.isEmpty());
    QVERIFY(QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/common/")
                              + gameBackups.first() + QStringLiteral("/game.dat")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
}

void MoverTest::compatToolMetadata()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString config = QStringLiteral(
        "\"InstallConfigStore\"\n"
        "{\n"
        "\t\"Software\"\n"
        "\t{\n"
        "\t\t\"Valve\"\n"
        "\t\t{\n"
        "\t\t\t\"Steam\"\n"
        "\t\t\t{\n"
        "\t\t\t\t\"CompatToolMapping\"\n"
        "\t\t\t\t{\n"
        "\t\t\t\t\t\"12345\"\n"
        "\t\t\t\t\t{\n"
        "\t\t\t\t\t\t\"name\"\t\t\"proton_9\"\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "}\n");
    QVERIFY(testutil::writeFile(steamRoot + QStringLiteral("/config/config.vdf"),
                                config.toUtf8()));
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    QCOMPARE(scan.games.size(), 1);
    QCOMPARE(scan.games.first().runtime, RuntimeKind::Proton);
    QCOMPARE(scan.games.first().protonVersion, QStringLiteral("Proton 9.0"));
}

void MoverTest::pauseAndResumeCopy()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QDir().mkpath(source);
    QVERIFY(testutil::writeFile(source + QStringLiteral("/data.bin"), QByteArray(8 * 1024 * 1024, 'p')));

    std::atomic_bool paused{true};
    std::atomic_bool cancelled{false};
    bool ok = false;
    QString error;
    std::thread worker([&]() {
        ok = CopyEngine::copyTree(
            source, destination, {},
            [&]() { return cancelled.load(std::memory_order_relaxed); }, nullptr, &error,
            [&]() { return paused.load(std::memory_order_relaxed); });
    });
    QTest::qWait(250);
    QVERIFY2(!QFileInfo::exists(destination + QStringLiteral("/data.bin")),
             "copy started while paused");
    paused.store(false, std::memory_order_relaxed);
    worker.join();
    QVERIFY2(ok, qPrintable(error));
    QVERIFY(QFileInfo::exists(destination + QStringLiteral("/data.bin")));
}

void MoverTest::cancellationInterruptsVerification()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString source = temp.path() + QStringLiteral("/source");
    const QString destination = temp.path() + QStringLiteral("/destination");
    QDir().mkpath(source);
    QVERIFY(testutil::writeFile(source + QStringLiteral("/game.bin"),
                                QByteArray(2 * 1024 * 1024, 'V')));
    QString error;
    QVERIFY2(CopyEngine::copyTree(source, destination, {}, {}, nullptr, &error), qPrintable(error));
    std::atomic_bool cancelled{true};
    QVERIFY(!CopyEngine::verifyTree(source, destination, true, &error,
                                    [&]() { return cancelled.load(std::memory_order_relaxed); }));
    QVERIFY(error.contains(QStringLiteral("Cancelled"), Qt::CaseInsensitive));
}

void MoverTest::resumeRepairsInterruptedVerification()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const QString destPayload = destLibrary + QStringLiteral("/steamapps/common/Test Game");
    const QString destFile = destPayload + QStringLiteral("/game.dat");
    const QByteArray original = testutil::readFile(
        sourceLibrary + QStringLiteral("/steamapps/common/Test Game/game.dat"));
    QVERIFY(!original.isEmpty());

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    MoveOptions options;
    options.allowNtfsNative = true;
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!plan.hasBlocker());

    MoveExecutor executor;
    bool cancelAtVerify = false;
    const MoveResult interrupted = executor.execute(
        plan, mounts,
        [&](const MoveProgress &progress) {
            if (progress.phase == Phase::Verifying)
                cancelAtVerify = true;
        },
        [&]() { return cancelAtVerify; });
    QVERIFY(interrupted.cancelled);
    QVERIFY(QFileInfo::exists(destFile));

    const QList<QJsonObject> operations = MoveExecutor::unfinishedOperations();
    QVERIFY(!operations.isEmpty());
    const QJsonObject journal = operations.first();
    QVERIFY(journal.value(QStringLiteral("phase")).toString() == phaseName(Phase::Verifying));
    QVERIFY2(MoveExecutor::canResume(journal, &error), qPrintable(error));

    QJsonObject committed = journal;
    committed.insert(QStringLiteral("phase"), phaseName(Phase::WritingManifest));
    QVERIFY(!MoveExecutor::canResume(committed, &error));
    QVERIFY(error.contains(QStringLiteral("commit")));

    QJsonObject wrongBackup = journal;
    wrongBackup.insert(QStringLiteral("backupDir"),
                       slm::JournalStore::backupDir(QStringLiteral("another-operation")));
    QVERIFY(!MoveExecutor::canResume(wrongBackup, &error));
    QVERIFY(error.contains(QStringLiteral("backup")));

    // Corrupt one destination file. Resuming must detect this, remove the bad
    // component, copy it again, and still complete the transaction.
    QFile corrupted(destFile);
    QVERIFY(corrupted.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(corrupted.write(QByteArray(original.size(), 'Z')), original.size());
    corrupted.close();

    const MoveResult resumed = executor.resumeOperation(journal, mounts);
    QVERIFY2(resumed.ok, qPrintable(resumed.error));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QCOMPARE(testutil::readFile(destFile), original);
}

void MoverTest::sequentialBatchRefreshesVdf()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    // Add a second game and manifest to the source library.
    QDir().mkpath(sourceLibrary + QStringLiteral("/steamapps/common/Test Game 2"));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/common/Test Game 2/game.dat"),
                                QByteArray(2048, 'B')));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf"),
                                testutil::manifestText(12346, "Test Game 2", "Test Game 2", 4, 2048)
                                    .toUtf8()));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(scan.findGame(12345));
    QVERIFY(scan.findGame(12346));

    MoveOptions options;
    options.allowNtfsNative = true;
    MovePlan first = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!first.hasBlocker());
    MoveExecutor executor;
    MoveResult result = executor.execute(first, mounts);
    QVERIFY2(result.ok, qPrintable(result.error));

    MovePlan second = MovePlanner::plan(scan, 12346, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!second.hasBlocker());
    QVERIFY(MovePlanner::refreshVdfSnapshot(second, &error));
    result = executor.execute(second, mounts);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/common/Test Game 2/game.dat")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf")));
}

void MoverTest::ntfsInvalidNameBlocks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/common/Test Game/bad:name"),
                                QByteArray("bad")));

    MountInfo rootMount = testutil::makeMount(temp.path());
    MountInfo destMount = testutil::makeMount(destLibrary, QStringLiteral("ntfs3"), FsClass::Ntfs);
    const MountTable mounts = MountTable::fromMounts({rootMount, destMount});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());

    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    bool found = false;
    for (const Issue &issue : plan.issues) {
        if (issue.code == QStringLiteral("ntfs-invalid-name"))
            found = true;
    }
    QVERIFY(found);
}

void MoverTest::unsupportedFileTypeBlocks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const QString fifo = sourceLibrary + QStringLiteral("/steamapps/common/Test Game/pipe");
    QCOMPARE(::mkfifo(QFile::encodeName(fifo).constData(), 0600), 0);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, MoveOptions{}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(plan.hasBlocker());
    QVERIFY(std::any_of(plan.issues.cbegin(), plan.issues.cend(), [](const Issue &issue) {
        return issue.code == QStringLiteral("unsupported-file-type");
    }));
}

void MoverTest::ntfsAcknowledged()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    MountInfo rootMount = testutil::makeMount(temp.path());
    MountInfo destMount = testutil::makeMount(destLibrary, QStringLiteral("ntfs3"), FsClass::Ntfs);
    const MountTable mounts = MountTable::fromMounts({rootMount, destMount});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY(error.isEmpty());

    MoveOptions options;
    options.allowNtfsNative = false;
    const MovePlan unacknowledged = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(unacknowledged.hasBlocker());
    bool ack = false;
    for (const Issue &issue : unacknowledged.issues) {
        if (issue.code == QStringLiteral("windows-filesystem-ack"))
            ack = true;
    }
    QVERIFY(ack);
    QVERIFY(hasWindowsFilesystemWarning(unacknowledged));

    options.allowNtfsNative = true;
    const MovePlan acknowledged = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(!acknowledged.hasBlocker());
    Q_UNUSED(sourceLibrary);
}

void MoverTest::prefixValidatedAgainstResolvedFilesystem()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp, false);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");

    // Source has its own real Linux compatdata with a Proton dosdevices colon
    // symlink (valid on ext4, invalid on NTFS). Destination is synthetic ntfs3
    // with compatdata symlinked to the Linux Steam root.
    const QString sourcePrefix = sourceLibrary + QStringLiteral("/steamapps/compatdata/12345");
    QVERIFY(QDir().mkpath(sourcePrefix + QStringLiteral("/pfx/dosdevices")));
    QVERIFY(testutil::writeFile(sourcePrefix + QStringLiteral("/pfx/system.reg"), "prefix"));
    QVERIFY(testutil::createSymlink(QStringLiteral("../drive_c"),
                                    sourcePrefix + QStringLiteral("/pfx/dosdevices/c:")));
    const QString sharedCompat = steamRoot + QStringLiteral("/steamapps/compatdata");
    QVERIFY(QDir().mkpath(sharedCompat));
    QVERIFY(testutil::createSymlink(sharedCompat,
                                    destLibrary + QStringLiteral("/steamapps/compatdata")));

    MountInfo rootMount = testutil::makeMount(temp.path());
    MountInfo destMount = testutil::makeMount(destLibrary, QStringLiteral("ntfs3"), FsClass::Ntfs);
    const MountTable mounts = MountTable::fromMounts({rootMount, destMount});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                ? QString()
                                                : plan.blockers().first().code + QLatin1Char(':')
                                                    + plan.blockers().first().detail));
    const Component *prefix = plan.findComponent(ComponentKind::Prefix);
    QVERIFY(prefix);
    QVERIFY(!prefix->skip);
    QCOMPARE(prefix->destination, sharedCompat + QStringLiteral("/12345"));

    MoveExecutor executor;
    const MoveResult result = executor.execute(plan, mounts);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(pathExistsNoFollow(sharedCompat + QStringLiteral("/12345/pfx/dosdevices/c:")));
}

void MoverTest::prefixUnsupportedFileTypeBlocks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp, false);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");

    const QString sourcePrefix = sourceLibrary + QStringLiteral("/steamapps/compatdata/12345/pfx");
    QVERIFY(QDir().mkpath(sourcePrefix));
    QVERIFY(testutil::writeFile(sourcePrefix + QStringLiteral("/system.reg"), "prefix"));
    const QString fifo = sourcePrefix + QStringLiteral("/wine-ipc.fifo");
    QCOMPARE(::mkfifo(QFile::encodeName(fifo).constData(), 0600), 0);

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, MoveOptions{}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(plan.hasBlocker());
    QVERIFY(std::any_of(plan.issues.cbegin(), plan.issues.cend(), [](const Issue &issue) {
        return issue.code == QStringLiteral("unsupported-file-type")
            && issue.detail.contains(QStringLiteral("wine-ipc.fifo"));
    }));
}

void MoverTest::hardLinksOnFat32AndExfatBlockInTreeGroupsOnly_data()
{
    QTest::addColumn<QString>("fsType");
    QTest::addColumn<int>("fsClass");
    QTest::addColumn<bool>("inTreeGroup");
    QTest::addColumn<bool>("expectBlocked");

    QTest::newRow("exfat-in-tree") << QStringLiteral("exfat") << static_cast<int>(FsClass::Exfat)
                                   << true << true;
    QTest::newRow("fat32-in-tree") << QStringLiteral("vfat") << static_cast<int>(FsClass::Fat32)
                                   << true << true;
    QTest::newRow("exfat-lone-outside") << QStringLiteral("exfat") << static_cast<int>(FsClass::Exfat)
                                        << false << false;
    QTest::newRow("fat32-lone-outside") << QStringLiteral("vfat") << static_cast<int>(FsClass::Fat32)
                                        << false << false;
    QTest::newRow("ntfs-in-tree") << QStringLiteral("ntfs3") << static_cast<int>(FsClass::Ntfs)
                                  << true << false;
}

void MoverTest::hardLinksOnFat32AndExfatBlockInTreeGroupsOnly()
{
    QFETCH(QString, fsType);
    QFETCH(int, fsClass);
    QFETCH(bool, inTreeGroup);
    QFETCH(bool, expectBlocked);

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const QString gameDir = sourceLibrary + QStringLiteral("/steamapps/common/Test Game");

    if (inTreeGroup) {
        const QString first = gameDir + QStringLiteral("/linked-a.bin");
        const QString second = gameDir + QStringLiteral("/linked-b.bin");
        QVERIFY(testutil::writeFile(first, "shared-data"));
        QCOMPARE(::link(QFile::encodeName(first).constData(),
                        QFile::encodeName(second).constData()),
                 0);
    } else {
        const QString outside = temp.path() + QStringLiteral("/outside-shared.bin");
        const QString loneInside = gameDir + QStringLiteral("/lone-linked.bin");
        QVERIFY(testutil::writeFile(outside, "shared-outside"));
        QCOMPARE(::link(QFile::encodeName(outside).constData(),
                        QFile::encodeName(loneInside).constData()),
                 0);
    }

    MountInfo rootMount = testutil::makeMount(temp.path());
    MountInfo destMount = testutil::makeMount(destLibrary, fsType, static_cast<FsClass>(fsClass));
    const MountTable mounts = MountTable::fromMounts({rootMount, destMount});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    MoveOptions options;
    options.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, destLibrary, options, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    const auto it = std::find_if(plan.issues.cbegin(), plan.issues.cend(), [](const Issue &issue) {
        return issue.isBlocker() && issue.code == QStringLiteral("hardlinks-unsupported");
    });
    QCOMPARE(it != plan.issues.cend(), expectBlocked);
    if (expectBlocked) {
        QVERIFY(it->detail.contains(QStringLiteral("linked-a.bin"))
                || it->detail.contains(QStringLiteral("linked-b.bin")));
    } else {
        QVERIFY2(!plan.hasBlocker(), qPrintable(plan.blockers().isEmpty()
                                                    ? QString()
                                                    : plan.blockers().first().detail));
    }
}

void MoverTest::cleanupJournalFailure_data()
{
    QTest::addColumn<bool>("beforeCleanup");
    QTest::newRow("cleanup-phase") << true;
    QTest::newRow("completion") << false;
}

void MoverTest::cleanupJournalFailure()
{
    QFETCH(bool, beforeCleanup);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
    const QString root = testutil::makeFixtureSteam(temp);
    const auto mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const auto scan = scanSteam({root, InstallKind::Native}, mounts, &error);
    const auto plan = MovePlanner::plan(scan, 12345, temp.filePath(QStringLiteral("libraryB")),
                                        {}, mounts, &error);
    QVERIFY2(!plan.hasBlocker(), qPrintable(error));
    const auto blockJournal = [] {
        const auto operations = JournalStore::listOperations();
        if (operations.size() != 1)
            return;
        const auto path = JournalStore::journalPath(operations.first().value(QStringLiteral("opId")).toString());
        if (QFile::rename(path, path + QStringLiteral(".saved")))
            QDir().mkdir(path);
    };
    MoveExecutor executor;
    const auto result = executor.execute(plan, mounts, [&](const MoveProgress &p) {
        if (p.phase != Phase::RemovingSourceManifest)
            return;
        if (beforeCleanup)
            blockJournal();
        else
            setProcessInspectorForTesting([blockJournal](const QStringList &, const QStringList &) {
                blockJournal();
                return ProcessUsage{};
            });
    });
    setProcessInspectorForTesting([](const QStringList &, const QStringList &) { return ProcessUsage{}; });
    QVERIFY(result.ok);
    QVERIFY(result.error.contains(QStringLiteral("journal")));
    QCOMPARE(result.cleanupErrors.size(), beforeCleanup ? 2 : 1);
    const Component *game = plan.findComponent(ComponentKind::Game);
    QCOMPARE(QFileInfo::exists(game->source), beforeCleanup);
    QVERIFY(QFileInfo::exists(game->destination));
}

void MoverTest::recoverPrefix_data()
{
    QTest::addColumn<bool>("fresh");
    QTest::addColumn<bool>("resume");
    QTest::newRow("legacy-resume") << true << true;
    QTest::newRow("legacy-rollback") << true << false;
    QTest::newRow("fresh-resume") << true << true;
    QTest::newRow("fresh-rollback") << true << false;
    QTest::newRow("directory-resume") << false << true;
    QTest::newRow("directory-rollback") << false << false;
}

void MoverTest::recoverPrefix()
{
    QFETCH(bool, fresh);
    QFETCH(bool, resume);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString root = testutil::makeFixtureSteam(temp);
    const QString dest = temp.path() + QStringLiteral("/libraryB");
    const QString compat = dest + QStringLiteral("/steamapps/compatdata");
    QVERIFY(QFile::remove(compat));
    if (!fresh)
        QVERIFY(QDir().mkpath(compat));
    const auto mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const auto scan = scanSteam({root, InstallKind::Native}, mounts, &error);
    const auto plan = MovePlanner::plan(scan, 12345, dest, {}, mounts, &error);
    QVERIFY2(!plan.hasBlocker(), qPrintable(error));
    const auto *prefix = plan.findComponent(ComponentKind::Prefix);
    QVERIFY(prefix && !prefix->skip);
    MoveExecutor executor;
    bool cancel = false;
    const auto result = executor.execute(plan, mounts, [&](const MoveProgress &progress) {
        cancel = progress.phase == Phase::Verifying;
    }, [&]() { return cancel; });
    QVERIFY(result.cancelled);
    QCOMPARE(QFileInfo::exists(compat), !fresh);
    QVERIFY(QFileInfo::exists(plan.game.manifestPath));
    const auto ops = MoveExecutor::unfinishedOperations();
    QCOMPARE(ops.size(), 1);
    auto journal = ops.first();
    if (QByteArray(QTest::currentDataTag()).startsWith("legacy")) {
        // Captured from v0.2.1 cancelling this fixture at verification.
        auto data = testutil::readFile(QFINDTESTDATA("fixtures/journal-0.2.1.json"));
        data.replace("@ROOT@", temp.path().toUtf8());
        data.replace("@OP@", journal.value(QStringLiteral("opId")).toString().toUtf8());
        journal = QJsonDocument::fromJson(data).object();
    }
    if (fresh) {
        QVERIFY(QFile::link(temp.filePath(QStringLiteral("missing")), compat));
        QVERIFY(!MoveExecutor::canResume(journal, &error));
        QVERIFY(!MoveExecutor::rollbackOperation(journal, &error));
        QVERIFY(QFile::remove(compat));
    }
    QVERIFY(!MoveExecutor::rollbackOperation(journal, &error, [] { return true; }));
    QVERIFY2(error.contains(QStringLiteral("cancelled")), qPrintable(error));
    QVERIFY(QFileInfo::exists(plan.findComponent(ComponentKind::Game)->destination));
    QVERIFY2(MoveExecutor::canResume(journal, &error), qPrintable(error));
    if (resume) {
        const auto moved = executor.resumeOperation(journal, mounts);
        QVERIFY2(moved.ok, qPrintable(moved.error));
    } else {
        QVERIFY2(MoveExecutor::rollbackOperation(journal, &error), qPrintable(error));
    }
    QCOMPARE(QFileInfo::exists(plan.game.manifestPath), !resume);
    QCOMPARE(QFileInfo::exists(prefix->source), !resume);
    QCOMPARE(QFileInfo::exists(prefix->destination), resume);
}

void MoverTest::recoverySafety_data()
{
    QTest::addColumn<QString>("scenario");
    for (const auto *name : {"late-save", "late-edit", "late-cleanup", "rollback-unowned",
                             "resume-unowned", "rollback-extra", "resume-extra", "resume-temp", "rollback-temp", "shared-changed",
                             "rollback-replaced", "resume-replaced", "legacy-extra", "legacy-rollback-extra",
                             "source-link", "dest-link", "already-copied", "still-needed"})
        QTest::newRow(name) << QString::fromLatin1(name);
}

void MoverTest::recoverySafety()
{
    QFETCH(QString, scenario);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
    const auto root = testutil::makeFixtureSteam(temp);
    const auto dest = temp.filePath("libraryB");
    const auto mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    const bool redirected = scenario.endsWith("-link");
    if (redirected) {
        const auto base = scenario == "dest-link" ? dest : temp.filePath("libraryA");
        const auto common = base + "/steamapps/common";
        const auto real = base + "/real-games";
        if (QFileInfo::exists(common))
            QVERIFY(QDir().rename(common, real));
        else
            QVERIFY(QDir().mkpath(real));
        QVERIFY(QFile::link(real, common));
    }
    QString error;
    const auto scan = scanSteam({root, InstallKind::Native}, mounts, &error);
    const auto plan = MovePlanner::plan(scan, 12345, dest, {}, mounts, &error);
    if (redirected) {
        QVERIFY(plan.hasBlocker());
        return;
    }
    QVERIFY2(!plan.hasBlocker(), qPrintable(error));
    MoveExecutor executor;
    const auto *game = plan.findComponent(ComponentKind::Game);
    QVERIFY(game);
    if (scenario.startsWith("late-")) {
        const bool cleanup = scenario == "late-cleanup";
        const auto file = game->source + (scenario == "late-edit" ? "/readme.txt" : "/save");
        const QByteArray data("edited");
        bool written = false;
        const auto result = executor.execute(plan, mounts, [&](const MoveProgress &p) {
            if (p.phase == (cleanup ? Phase::RemovingSourceManifest : Phase::Syncing))
                written = testutil::writeFile(file, data);
        });
        QVERIFY(written);
        QCOMPARE(testutil::readFile(file), data);
        QCOMPARE(result.ok, cleanup);
        QCOMPARE(QFileInfo::exists(plan.game.manifestPath), !cleanup);
        if (cleanup)
            QVERIFY(!result.cleanupErrors.isEmpty());
        return;
    }
    bool stop = scenario.endsWith("unowned") || scenario == "shared-changed" || scenario == "still-needed";
    const auto interrupted = executor.execute(plan, mounts, [&](const MoveProgress &p) {
        if (p.phase == Phase::Syncing)
            stop = true;
    }, [&] { return stop; });
    QVERIFY(interrupted.cancelled);
    const auto operations = MoveExecutor::unfinishedOperations();
    QCOMPARE(operations.size(), 1);
    const auto journal = operations.first();
    if (scenario == "shared-changed") {
        const auto compat = dest + "/steamapps/compatdata";
        QVERIFY(QFile::remove(compat));
        QVERIFY(QDir().mkpath(compat));
        QVERIFY(!MoveExecutor::canResume(journal, &error));
        QVERIFY(!executor.resumeOperation(journal, mounts).ok);
        QVERIFY(QFileInfo::exists(plan.game.manifestPath));
    } else if (scenario == "already-copied" || scenario == "still-needed") {
        simulateLowSpace = true;
        const auto reset = qScopeGuard([] { simulateLowSpace = false; });
        const auto resumed = executor.resumeOperation(journal, mounts);
        QCOMPARE(resumed.ok, scenario == "already-copied");
    } else {
        QCOMPARE(QFileInfo::exists(game->destination), !scenario.endsWith("unowned"));
        auto recovery = journal;
        if (scenario.startsWith("legacy")) {
            recovery.remove("created");
            recovery.insert("version", 1);
        }
        const bool replaced = scenario.endsWith("replaced");
        if (replaced)
            QVERIFY(QDir().rename(game->destination, game->destination + ".old"));
        const auto file = game->destination + (replaced ? "/game.dat"
            : scenario.endsWith("temp") ? "/.slm-part-save" : "/other-save");
        QVERIFY(testutil::writeFile(file, "unrelated"));
        if (scenario.contains("rollback"))
            QVERIFY(!MoveExecutor::rollbackOperation(recovery, &error));
        else
            QVERIFY(!executor.resumeOperation(recovery, mounts).ok);
        QCOMPARE(testutil::readFile(file), QByteArray("unrelated"));
        QVERIFY(QFileInfo::exists(plan.game.manifestPath));
    }
}

QTEST_GUILESS_MAIN(MoverTest)
#include "tst_mover.moc"
