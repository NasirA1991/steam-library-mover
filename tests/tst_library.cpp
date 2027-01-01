// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/library.h"
#include "core/planner.h"
#include "core/process_check.h"
#include "core/scanner.h"

#include "test_helpers.h"

#include <QDir>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

using namespace slm;

class LibraryTest : public QObject
{
    Q_OBJECT
private slots:
    void loadLibrariesAndEdit();
    void compatDataLink();
    void cancelledScanDiscardsResults();
    void missingLibraryDoesNotInheritMount();
    void ntfsMissingCompatdataPolicyExplainsNativeGames();
    void batchSpaceRecomputation();
};

void LibraryTest::loadLibrariesAndEdit()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steam = temp.path() + QStringLiteral("/steam");
    const QString source = temp.path() + QStringLiteral("/libA");
    const QString dest = temp.path() + QStringLiteral("/libB");
    QDir().mkpath(steam + QStringLiteral("/steamapps"));
    QDir().mkpath(source + QStringLiteral("/steamapps"));
    QDir().mkpath(dest + QStringLiteral("/steamapps"));
    const QString vdf = steam + QStringLiteral("/steamapps/libraryfolders.vdf");
    QVERIFY(testutil::writeFile(vdf, testutil::libraryFoldersText(steam, {{source, {12345}}, {dest, {}}}).toUtf8()));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    const SteamRoot root{steam, InstallKind::Native};
    const LibraryLoadResult loaded = loadLibraries(root, mounts);
    QVERIFY2(loaded.ok, qPrintable(loaded.error));
    QCOMPARE(loaded.libraries.size(), 3);
    const Library *sourceLib = [&]() -> const Library * {
        for (const Library &lib : loaded.libraries) {
            if (lib.path == canonicalOrAbsolute(source))
                return &lib;
        }
        return nullptr;
    }();
    QVERIFY(sourceLib);
    QCOMPARE(sourceLib->apps.value(12345), 1024ull);

    LibraryFoldersFile file;
    QVERIFY(file.load(vdf));
    QString error;
    QVERIFY2(file.moveApp(12345, source, dest, 1024, &error), qPrintable(error));
    QVERIFY2(file.save(&error), qPrintable(error));

    const auto reparsed = VdfDocument::parse(testutil::readFile(vdf));
    QVERIFY(reparsed);
    const VdfNode *libraries = reparsed->object(QStringLiteral("libraryfolders"));
    QVERIFY(libraries);
    bool sourceHas = false;
    bool destHas = false;
    for (const VdfNode &library : libraries->children) {
        if (library.childValue(QStringLiteral("path")) == source)
            sourceHas = library.object(QStringLiteral("apps"))->childValue(QStringLiteral("12345")) == QStringLiteral("1024");
        if (library.childValue(QStringLiteral("path")) == dest)
            destHas = library.object(QStringLiteral("apps"))->childValue(QStringLiteral("12345")) == QStringLiteral("1024");
    }
    QVERIFY(!sourceHas);
    QVERIFY(destHas);
}

void LibraryTest::cancelledScanDiscardsResults()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const SteamRoot root{testutil::makeFixtureSteam(temp), InstallKind::Native};
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    int checks = 0;
    const auto scan = scanSteam(root, mounts, &error, [&checks] { return ++checks >= 2; });
    QVERIFY(error.contains(QStringLiteral("cancelled")));
    QVERIFY(scan.libraries.isEmpty());
    QVERIFY(scan.games.isEmpty());
}

void LibraryTest::compatDataLink()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steam = temp.path() + QStringLiteral("/steam");
    const QString library = temp.path() + QStringLiteral("/lib");
    QDir().mkpath(steam + QStringLiteral("/steamapps/compatdata/12345"));
    QDir().mkpath(library + QStringLiteral("/steamapps"));
    QVERIFY(testutil::writeFile(steam + QStringLiteral("/steamapps/libraryfolders.vdf"),
                                testutil::libraryFoldersText(steam, {{library, {}}}).toUtf8()));
    QVERIFY(testutil::createSymlink(steam + QStringLiteral("/steamapps/compatdata"),
                                    library + QStringLiteral("/steamapps/compatdata")));
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    const LibraryLoadResult loaded = loadLibraries({steam, InstallKind::Native}, mounts);
    QVERIFY(loaded.ok);
    const Library *lib = nullptr;
    for (const Library &candidate : loaded.libraries) {
        if (candidate.path == canonicalOrAbsolute(library))
            lib = &candidate;
    }
    QVERIFY(lib);
    QCOMPARE(lib->compatdata.state, CompatDataState::Symlink);
    bool exists = false;
    const QString prefix = resolvePrefixPath(*lib, 12345, &exists);
    QVERIFY(exists);
    QCOMPARE(prefix, canonicalOrAbsolute(steam + QStringLiteral("/steamapps/compatdata/12345")));
}

void LibraryTest::missingLibraryDoesNotInheritMount()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steam = testutil::makeFixtureSteam(temp);
    const QString source = temp.path() + QStringLiteral("/libraryA");
    const QString dest = temp.path() + QStringLiteral("/libraryB");
    const QString missingDir = temp.path() + QStringLiteral("/unmounted/SteamLibrary");
    const QString missingSteamapps = temp.path() + QStringLiteral("/emptyMountPoint");
    QVERIFY(QDir().mkpath(missingSteamapps));

    QVERIFY(testutil::writeFile(
        steam + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steam,
                                     {{source, {12345}},
                                      {dest, {}},
                                      {missingDir, {}},
                                      {missingSteamapps, {}}}).toUtf8()));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    const LibraryLoadResult loaded = loadLibraries({steam, InstallKind::Native}, mounts);
    QVERIFY2(loaded.ok, qPrintable(loaded.error));

    const auto findLib = [&](const QString &path) -> const Library * {
        const QString canonical = canonicalOrAbsolute(path);
        for (const Library &lib : loaded.libraries) {
            if (lib.path == canonical)
                return &lib;
        }
        return nullptr;
    };

    const Library *missing = findLib(missingDir);
    const Library *noApps = findLib(missingSteamapps);
    const Library *validDest = findLib(dest);
    QVERIFY(missing && noApps && validDest);

    QVERIFY(missing->mount.mountPoint.isEmpty());
    QVERIFY(missing->mount.fsType.isEmpty());
    QCOMPARE(missing->mount.freeBytes, 0ull);
    QCOMPARE(missing->mount.totalBytes, 0ull);
    QVERIFY(!missing->writeAccess);

    QVERIFY(noApps->mount.mountPoint.isEmpty());
    QVERIFY(noApps->mount.fsType.isEmpty());
    QCOMPARE(noApps->mount.freeBytes, 0ull);
    QCOMPARE(noApps->mount.totalBytes, 0ull);
    QVERIFY(!noApps->writeAccess);

    QVERIFY(!validDest->mount.mountPoint.isEmpty());
    QVERIFY(validDest->mount.freeBytes > 0);

    setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
        return ProcessUsage{};
    });
    const auto resetInspector = qScopeGuard([] { setProcessInspectorForTesting({}); });

    const SteamScan scan = scanSteam({steam, InstallKind::Native}, mounts);
    QString planError;
    const MovePlan plan = MovePlanner::plan(scan, 12345, missingDir, {}, mounts, &planError);
    QVERIFY2(planError.isEmpty(), qPrintable(planError));
    QVERIFY(plan.hasBlocker());
    QVERIFY(plan.freePerMount.isEmpty());
    bool hasUnavailableBlocker = false;
    for (const Issue &issue : plan.blockers()) {
        if (issue.code == QStringLiteral("destination-library-unavailable"))
            hasUnavailableBlocker = true;
    }
    QVERIFY(hasUnavailableBlocker);

    // If a destination library loses its steamapps directory after planning,
    // revalidateMountState must fail safe instead of inheriting the enclosing mount.
    const MovePlan validPlan = MovePlanner::plan(scan, 12345, dest, {}, mounts, &planError);
    if (::geteuid() != 0)
        QVERIFY2(!validPlan.hasBlocker(), qPrintable(planError));
    QVERIFY(QDir(dest + QStringLiteral("/steamapps")).removeRecursively());
    QString revalError;
    QVERIFY(!MovePlanner::revalidateMountState(validPlan, mounts, &revalError));
    QVERIFY(revalError.contains(QStringLiteral("no longer available")));
}

void LibraryTest::ntfsMissingCompatdataPolicyExplainsNativeGames()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steam = testutil::makeFixtureSteam(temp, /*withPrefix=*/false);
    const QString source = temp.path() + QStringLiteral("/libraryA");
    const QString dest = temp.path() + QStringLiteral("/libraryB");
    QVERIFY(testutil::writeFile(source + QStringLiteral("/steamapps/common/Test Game/run.sh"),
                                QByteArray("#!/bin/sh\necho hi\n")));

    MountInfo baseMount = testutil::makeMount(temp.path(), QStringLiteral("ext4"), FsClass::Posix);
    MountInfo ntfsMount = testutil::makeMount(dest, QStringLiteral("ntfs3"), FsClass::Ntfs);
    ntfsMount.mountId = 2;
    const MountTable mounts = MountTable::fromMounts({baseMount, ntfsMount});

    setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
        return ProcessUsage{};
    });
    const auto resetInspector = qScopeGuard([] { setProcessInspectorForTesting({}); });

    const SteamScan scan = scanSteam({steam, InstallKind::Native}, mounts);
    MoveOptions opts;
    opts.allowNtfsNative = true;
    const MovePlan plan = MovePlanner::plan(scan, 12345, dest, opts, mounts);
    QVERIFY(plan.hasBlocker());

    bool sawCompatdataNeeded = false;
    bool sawNoPrefix = false;
    for (const Issue &issue : plan.issues) {
        if (issue.code == QStringLiteral("compatdata-needed")) {
            sawCompatdataNeeded = true;
            QVERIFY(issue.isBlocker());
            QVERIFY2(issue.detail.contains(QStringLiteral("native"), Qt::CaseInsensitive),
                     qPrintable(issue.detail));
            QVERIFY2(issue.detail.contains(QStringLiteral("Proton"), Qt::CaseInsensitive),
                     qPrintable(issue.detail));
        } else if (issue.code == QStringLiteral("no-prefix")) {
            sawNoPrefix = true;
        }
    }
    QVERIFY(sawCompatdataNeeded);
    QVERIFY(sawNoPrefix);
}

void LibraryTest::batchSpaceRecomputation()
{
    constexpr quint64 kMiB = 1024ull * 1024ull;

    auto makePlan = [&](quint32 appId, const QString &name, quint64 gameBytes, quint64 destFree,
                        quint64 prefixBytes = 0, quint64 prefixFree = 0) {
        MovePlan plan;
        plan.game.appId = appId;
        plan.game.name = name;
        plan.destLibraryPath = QStringLiteral("/mnt/dest/SteamLibrary");
        plan.bytesPerMount.insert(QStringLiteral("/mnt/dest"), gameBytes);
        plan.requiredPerMount.insert(QStringLiteral("/mnt/dest"),
                                     gameBytes + MovePlanner::reserveBytesFor(gameBytes));
        plan.freePerMount.insert(QStringLiteral("/mnt/dest"), destFree);
        if (prefixBytes > 0) {
            plan.bytesPerMount.insert(QStringLiteral("/home"), prefixBytes);
            plan.requiredPerMount.insert(QStringLiteral("/home"),
                                         prefixBytes + MovePlanner::reserveBytesFor(prefixBytes));
            plan.freePerMount.insert(QStringLiteral("/home"), prefixFree);
        }
        plan.totalBytes = gameBytes + prefixBytes;
        return plan;
    };

    // Two 200 MiB games each fit individually (456 <= 600), fail together with per-game reserves
    // (456 + 456 = 912 > 600).
    QVector<MovePlan> plans{
        makePlan(1, QStringLiteral("One"), 200 * kMiB, 600 * kMiB),
        makePlan(2, QStringLiteral("Two"), 200 * kMiB, 600 * kMiB),
    };
    plans[1].issues.append({Severity::Blocker, QStringLiteral("prefix-conflict"),
                            QStringLiteral("Conflict"), QStringLiteral("/home/pfx")});

    QMap<QString, quint64> bytesPerMount;
    QMap<QString, quint64> requiredPerMount;
    const QVector<Issue> bothBlockers =
        MovePlanner::recomputeBatchSpaceIssues(plans, &bytesPerMount, &requiredPerMount);
    QCOMPARE(bothBlockers.size(), 1);
    QCOMPARE(bothBlockers.first().code, QStringLiteral("insufficient-space"));
    QCOMPARE(bytesPerMount.value(QStringLiteral("/mnt/dest")), 400 * kMiB);
    QCOMPARE(requiredPerMount.value(QStringLiteral("/mnt/dest")), 912 * kMiB);

    // Deselecting game 1 clears insufficient-space on game 2 while preserving prefix-conflict.
    QVector<MovePlan> onlyTwo{plans.at(1)};
    const QVector<Issue> twoBlockers = MovePlanner::recomputeBatchSpaceIssues(onlyTwo);
    QVERIFY(twoBlockers.isEmpty());
    QVERIFY(onlyTwo.first().hasBlocker());
    QCOMPARE(onlyTwo.first().blockers().size(), 1);
    QCOMPARE(onlyTwo.first().blockers().first().code, QStringLiteral("prefix-conflict"));

    // Small games: each 10 MiB game fits on 500 MiB free (10 + 256 = 266 <= 500) and would fit
    // with a single batch reserve (20 + 256 = 276 <= 500), but MUST fail with summed per-game
    // reserves (266 + 266 = 532 > 500), even if requiredPerMount was omitted.
    MovePlan small1 = makePlan(10, QStringLiteral("Small One"), 10 * kMiB, 500 * kMiB);
    MovePlan small2 = makePlan(11, QStringLiteral("Small Two"), 10 * kMiB, 500 * kMiB);
    small2.requiredPerMount.clear();
    QVector<MovePlan> smallBatch{small1, small2};
    QMap<QString, quint64> smallReq;
    const QVector<Issue> smallBlockers =
        MovePlanner::recomputeBatchSpaceIssues(smallBatch, nullptr, &smallReq);
    QCOMPARE(smallBlockers.size(), 1);
    QCOMPARE(smallBlockers.first().code, QStringLiteral("insufficient-space"));
    QCOMPARE(smallReq.value(QStringLiteral("/mnt/dest")), 532 * kMiB);

    QVector<MovePlan> oneSmall{smallBatch.at(1)};
    QVERIFY(MovePlanner::recomputeBatchSpaceIssues(oneSmall).isEmpty());

    // Multi-mount: /mnt/dest has room (100+256 each = 712 <= 1000), while /home prefix mount
    // overflows with combined per-game reserves (50+256 each = 612 > 500).
    QVector<MovePlan> multiMount{
        makePlan(3, QStringLiteral("Three"), 100 * kMiB, 1000 * kMiB, 50 * kMiB, 500 * kMiB),
        makePlan(4, QStringLiteral("Four"), 100 * kMiB, 1000 * kMiB, 50 * kMiB, 500 * kMiB),
    };
    const QVector<Issue> multiBlockers = MovePlanner::recomputeBatchSpaceIssues(multiMount);
    QCOMPARE(multiBlockers.size(), 1);
    QVERIFY(multiBlockers.first().message.contains(QStringLiteral("/home")));

    QVector<MovePlan> singleMulti{multiMount.at(1)};
    QVERIFY(MovePlanner::recomputeBatchSpaceIssues(singleMulti).isEmpty());
}

QTEST_GUILESS_MAIN(LibraryTest)
#include "tst_library.moc"
