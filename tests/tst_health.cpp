// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/health.h"
#include "core/library.h"
#include "core/mountinfo.h"
#include "core/scanner.h"

#include "core/process_check.h"

#include "test_helpers.h"

#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

#include <unistd.h>

using namespace slm;

class HealthTest : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase();
    void scanFindsStaleState();
    void quarantineMovesLockAndTemp();
    void scanHandlesUnavailableLibraryWithEmptyMount();
    void quarantineRejectsActivePrefix();
};

void HealthTest::initTestCase()
{
    if (::geteuid() == 0)
        QSKIP("Health quarantine tests must run as a normal user");
    slm::setProcessInspectorForTesting([](const QStringList &, const QStringList &) { return slm::ProcessUsage{}; });
}

void HealthTest::scanFindsStaleState()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString source = temp.path() + QStringLiteral("/libraryA");
    const QString steamapps = source + QStringLiteral("/steamapps");

    QVERIFY(testutil::writeFile(steamapps + QStringLiteral("/appmanifest_12345.acf.old.tmp"),
                                QByteArray("stale")));
    QVERIFY(testutil::writeFile(steamapps + QStringLiteral("/common/Test Game/game.lock"),
                                QByteArray("lock")));
    QVERIFY(testutil::writeFile(steamRoot + QStringLiteral("/steamapps/compatdata/12345/pfx.lock"),
                                QByteArray("lock")));
    QVERIFY(testutil::writeFile(steamapps + QStringLiteral("/common/Orphan Game/data.bin"),
                                QByteArray("orphan")));
    QVERIFY(testutil::writeFile(steamapps + QStringLiteral("/shadercache/99999/cache.bin"),
                                QByteArray("orphan")));
    QVERIFY(testutil::writeFile(steamapps + QStringLiteral("/workshop/content/99999/mod.bin"),
                                QByteArray("orphan")));
    QVERIFY(testutil::writeFile(steamRoot + QStringLiteral("/steamapps/compatdata/99999/pfx/system.reg"),
                                QByteArray("orphan")));
    QVERIFY(testutil::writeFile(steamapps + QStringLiteral("/common/.slm-backup-12345-test/game.dat"),
                                QByteArray("backup")));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const QVector<HealthFinding> findings = LibraryHealth::scan(scan, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    QSet<int> kinds;
    for (const HealthFinding &finding : findings)
        kinds.insert(static_cast<int>(finding.kind));
    QVERIFY(kinds.contains(static_cast<int>(HealthKind::StaleTempManifest)));
    QVERIFY(kinds.contains(static_cast<int>(HealthKind::StaleLockFile)));
    QVERIFY(kinds.contains(static_cast<int>(HealthKind::OrphanGameFolder)));
    QVERIFY(kinds.contains(static_cast<int>(HealthKind::OrphanShaderCache)));
    QVERIFY(kinds.contains(static_cast<int>(HealthKind::OrphanWorkshopContent)));
    QVERIFY(kinds.contains(static_cast<int>(HealthKind::OrphanPrefix)));
    QVERIFY(kinds.contains(static_cast<int>(HealthKind::SourceBackup)));
    for (const HealthFinding &finding : findings) {
        if (finding.kind == HealthKind::StaleTempManifest)
            QVERIFY(finding.quarantineable);
        if (finding.kind == HealthKind::SourceBackup)
            QVERIFY(!finding.quarantineable);
    }
}

void HealthTest::quarantineMovesLockAndTemp()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString steamapps = temp.path() + QStringLiteral("/libraryA/steamapps");
    const QString tempManifest = steamapps + QStringLiteral("/appmanifest_12345.acf.old.tmp");
    const QString lock = steamapps + QStringLiteral("/common/Test Game/game.lock");
    QVERIFY(testutil::writeFile(tempManifest, QByteArray("stale")));
    QVERIFY(testutil::writeFile(lock, QByteArray("lock")));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVector<HealthFinding> findings = LibraryHealth::scan(scan, &error);
    QVector<HealthFinding> selected;
    for (const HealthFinding &finding : findings) {
        if (finding.quarantineable)
            selected.append(finding);
    }
    QVERIFY(selected.size() >= 2);

    QVERIFY2(LibraryHealth::quarantine(scan, selected, &error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(tempManifest));
    QVERIFY(!QFileInfo::exists(lock));
    QVERIFY(QDir(steamapps + QStringLiteral("/.slm-quarantine")).exists());
    QVERIFY(QDir(steamapps + QStringLiteral("/common/Test Game/.slm-quarantine")).exists());

    findings = LibraryHealth::scan(scan, &error);
    for (const HealthFinding &finding : findings) {
        if (finding.kind == HealthKind::StaleTempManifest
            || finding.kind == HealthKind::StaleLockFile)
            QVERIFY(!finding.path.endsWith(QStringLiteral("appmanifest_12345.acf.old.tmp")));
    }
}

void HealthTest::scanHandlesUnavailableLibraryWithEmptyMount()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString missingLib = temp.path() + QStringLiteral("/unmounted");
    const QString source = temp.path() + QStringLiteral("/libraryA");
    QVERIFY(testutil::writeFile(
        steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steamRoot, {{source, {12345}}, {missingLib, {99999}}}).toUtf8()));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    // Simulate SLM-026 library.cpp behavior explicitly so this holds regardless of merge order.
    for (Library &library : scan.libraries) {
        if (library.path == canonicalOrAbsolute(missingLib))
            library.mount = MountInfo{};
    }

    const QVector<HealthFinding> findings = LibraryHealth::scan(scan, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    bool sawUnavailable = false;
    for (const HealthFinding &finding : findings) {
        if (finding.libraryPath == missingLib) {
            if (finding.kind == HealthKind::MissingGamePayload)
                sawUnavailable = true;
            QVERIFY(finding.kind != HealthKind::BrokenCompatData);
            QVERIFY(finding.kind != HealthKind::CompatDataOnWindowsFs);
        }
    }
    QVERIFY(sawUnavailable);
}

void HealthTest::quarantineRejectsActivePrefix()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString lock = temp.path() + QStringLiteral("/libraryA/steamapps/common/Test Game/game.lock");
    QVERIFY(testutil::writeFile(lock, QByteArray("lock")));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steamRoot, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const QVector<HealthFinding> findings = LibraryHealth::scan(scan, &error);
    QVector<HealthFinding> selected;
    for (const HealthFinding &finding : findings) {
        if (finding.quarantineable)
            selected.append(finding);
    }
    QVERIFY(!selected.isEmpty());

    slm::setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
        slm::ProcessUsage usage;
        usage.prefixInUse = true;
        usage.prefixUsers = {QStringLiteral("PID 4242 (wineserver)")};
        return usage;
    });
    const bool ok = LibraryHealth::quarantine(scan, selected, &error);
    slm::setProcessInspectorForTesting(
        [](const QStringList &, const QStringList &) { return slm::ProcessUsage{}; });

    QVERIFY(!ok);
    QVERIFY(error.contains(QStringLiteral("Proton/Wine")));
    QVERIFY(QFileInfo::exists(lock));
}

QTEST_MAIN(HealthTest)
#include "tst_health.moc"
