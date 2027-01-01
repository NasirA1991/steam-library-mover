// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/mountinfo.h"
#include "core/scancache.h"
#include "core/scanner.h"

#include "test_helpers.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

using namespace slm;

class ScanCacheTest : public QObject
{
    Q_OBJECT
private slots:
    void roundTrip();
    void unavailableLibrariesClearStaleMountCapacity();
};

void ScanCacheTest::roundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(scan.games.size(), 1);
    QVERIFY(ScanCache::save(scan, &error));
    QVERIFY2(error.isEmpty(), qPrintable(error));

    SteamScan loaded;
    QVERIFY2(ScanCache::load(scan.root, &loaded, &error), qPrintable(error));
    QCOMPARE(loaded.root.path, scan.root.path);
    QCOMPARE(loaded.libraries.size(), scan.libraries.size());
    QCOMPARE(loaded.games.size(), scan.games.size());
    QCOMPARE(loaded.games.first().appId, scan.games.first().appId);
    QCOMPARE(loaded.games.first().name, scan.games.first().name);
    QCOMPARE(loaded.games.first().libraryPath, scan.games.first().libraryPath);
    QCOMPARE(loaded.games.first().sizeOnDisk, scan.games.first().sizeOnDisk);
    QCOMPARE(loaded.games.first().runtime, scan.games.first().runtime);
    QCOMPARE(loaded.libraryFoldersRaw, scan.libraryFoldersRaw);
    QCOMPARE(loaded.libraries.first().mount.freeBytes, scan.libraries.first().mount.freeBytes);
}

void ScanCacheTest::unavailableLibrariesClearStaleMountCapacity()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    const QString missingLibrary = temp.path() + QStringLiteral("/unmounted/SteamLibrary");
    QVERIFY(testutil::writeFile(
        steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steamRoot,
                                     {{sourceLibrary, {12345}},
                                      {destLibrary, {}},
                                      {missingLibrary, {}}}).toUtf8()));
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});

    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const Library *missingBeforeSave = scan.findLibrary(missingLibrary);
    QVERIFY(missingBeforeSave);
    QVERIFY(missingBeforeSave->mount.mountPoint.isEmpty());
    QVERIFY(ScanCache::save(scan, &error));

    // Unavailable library round-trips with empty mount and no capacity.
    SteamScan loaded;
    QVERIFY2(ScanCache::load(scan.root, &loaded, &error), qPrintable(error));
    const Library *loadedMissing = loaded.findLibrary(missingLibrary);
    QVERIFY(loadedMissing);
    QVERIFY(loadedMissing->mount.mountPoint.isEmpty());
    QVERIFY(loadedMissing->mount.fsType.isEmpty());
    QCOMPARE(loadedMissing->mount.freeBytes, 0ull);
    QCOMPARE(loadedMissing->mount.totalBytes, 0ull);
    QVERIFY(!loadedMissing->writeAccess);

    // Available libraries retain cached metadata without probing disk on load.
    const Library *loadedSource = loaded.findLibrary(sourceLibrary);
    QVERIFY(loadedSource);
    QVERIFY(!loadedSource->mount.mountPoint.isEmpty());
    QVERIFY(loadedSource->mount.freeBytes > 0);

    // Removing destLibrary on disk after save must not cause ScanCache::load()
    // to perform GUI-thread filesystem probes; the UI suppresses cached space
    // until the background scan refreshes live state.
    QVERIFY(QDir(destLibrary + QStringLiteral("/steamapps")).removeRecursively());
    SteamScan loadedAfterUnmount;
    QVERIFY2(ScanCache::load(scan.root, &loadedAfterUnmount, &error), qPrintable(error));
    QVERIFY(loadedAfterUnmount.findLibrary(destLibrary) != nullptr);

    // Empty mountPoint with stale byte fields in a v2 cache is sanitized in memory.
    const QString path = ScanCache::cachePath(scan.root);
    QJsonDocument doc = QJsonDocument::fromJson(testutil::readFile(path));
    QVERIFY(doc.isObject());
    QJsonObject rootObj = doc.object();
    QJsonArray libs = rootObj.value(QStringLiteral("libraries")).toArray();
    for (int i = 0; i < libs.size(); ++i) {
        QJsonObject libObj = libs.at(i).toObject();
        if (libObj.value(QStringLiteral("path")).toString() == canonicalOrAbsolute(missingLibrary)) {
            QJsonObject corruptMount;
            corruptMount.insert(QStringLiteral("mountPoint"), QString());
            corruptMount.insert(QStringLiteral("fsType"), QStringLiteral("ext4"));
            corruptMount.insert(QStringLiteral("totalBytes"), 2000000000000.0);
            corruptMount.insert(QStringLiteral("freeBytes"), 1000000000000.0);
            libObj.insert(QStringLiteral("mount"), corruptMount);
            libObj.insert(QStringLiteral("writeAccess"), true);
            libs[i] = libObj;
        }
    }
    rootObj.insert(QStringLiteral("libraries"), libs);
    QVERIFY(testutil::writeFile(path, QJsonDocument(rootObj).toJson(QJsonDocument::Compact)));

    SteamScan sanitized;
    QVERIFY2(ScanCache::load(scan.root, &sanitized, &error), qPrintable(error));
    const Library *sanitizedMissing = sanitized.findLibrary(missingLibrary);
    QVERIFY(sanitizedMissing);
    QVERIFY(sanitizedMissing->mount.mountPoint.isEmpty());
    QVERIFY(sanitizedMissing->mount.fsType.isEmpty());
    QCOMPARE(sanitizedMissing->mount.freeBytes, 0ull);
    QCOMPARE(sanitizedMissing->mount.totalBytes, 0ull);
    QVERIFY(!sanitizedMissing->writeAccess);

    // Legacy v1 caches (which could hold enclosing-mount capacity for missing
    // libraries) are rejected cleanly so startup performs a fresh scan.
    rootObj.insert(QStringLiteral("version"), 1);
    QVERIFY(testutil::writeFile(path, QJsonDocument(rootObj).toJson(QJsonDocument::Compact)));
    SteamScan legacy;
    QString legacyError;
    QVERIFY(!ScanCache::load(scan.root, &legacy, &legacyError));
    QVERIFY(legacyError.contains(QStringLiteral("version")));
}

QTEST_GUILESS_MAIN(ScanCacheTest)
#include "tst_scancache.moc"
