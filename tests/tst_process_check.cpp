// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/process_check.h"

#include "test_helpers.h"

#include <QDir>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

using namespace slm;

namespace {

struct ProcessGuard
{
    QProcess &process;
    ~ProcessGuard()
    {
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished(3000);
        }
    }
};

} // namespace

class ProcessCheckTest : public QObject
{
    Q_OBJECT
private slots:
    void winePrefixAndCompatDataBoundaryHandling();
    void helperProcessesRequireRelevantEvidence();
    void liveProcessDetectsWinePrefixWithBoundaries();
};

void ProcessCheckTest::winePrefixAndCompatDataBoundaryHandling()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = canonicalOrAbsolute(temp.path());
    const QString compat = root + QStringLiteral("/compatdata");
    const QString prefix123 = compat + QStringLiteral("/123");
    const QString prefix1234 = compat + QStringLiteral("/1234");
    QDir().mkpath(prefix123 + QStringLiteral("/pfx"));
    QDir().mkpath(prefix1234 + QStringLiteral("/pfx"));

    // Symlinked compatdata pointing to real compatdata (even when child pfx doesn't exist yet).
    const QString linkedCompat = root + QStringLiteral("/ntfs/steamapps/compatdata");
    QVERIFY(testutil::createSymlink(compat, linkedCompat));
    const QString linkedPrefix999 = linkedCompat + QStringLiteral("/999");

    // 1. WINEPREFIX alone matches target prefix.
    {
        ProcessSnapshot proc;
        proc.pid = 1001;
        proc.comm = QStringLiteral("sleep");
        proc.arguments = {QStringLiteral("/usr/bin/sleep"), QStringLiteral("30")};
        proc.environment = {QStringLiteral("WINEPREFIX=%1/pfx").arg(prefix123)};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {});
        QVERIFY(!usage.steamRunning);
        QVERIFY(usage.prefixInUse);
        QVERIFY(!usage.gameInUse);
        QVERIFY(usage.prefixUsers.contains(QStringLiteral("PID 1001 (sleep)")));
    }

    // 2. Trailing slash on WINEPREFIX still matches.
    {
        ProcessSnapshot proc;
        proc.pid = 1002;
        proc.arguments = {QStringLiteral("wine")};
        proc.environment = {QStringLiteral("WINEPREFIX=%1/pfx/").arg(prefix123)};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {});
        QVERIFY(usage.prefixInUse);
    }

    // 3. STEAM_COMPAT_DATA_PATH still matches both .../123 and .../123/pfx targets.
    {
        ProcessSnapshot proc;
        proc.pid = 1003;
        proc.arguments = {QStringLiteral("proton")};
        proc.environment = {QStringLiteral("STEAM_COMPAT_DATA_PATH=%1").arg(prefix123)};
        QVERIFY(inspectProcessSnapshots({proc}, {prefix123}, {}).prefixInUse);
        QVERIFY(inspectProcessSnapshots({proc}, {prefix123 + QStringLiteral("/pfx")}, {}).prefixInUse);
    }

    // 4. Sibling prefix (/1234 vs /123), traversal (/123/../1234), empty, and broad ancestors must NOT match.
    {
        QVector<ProcessSnapshot> unrelated;
        auto addEnv = [&](qint64 pid, const QString &envLine) {
            ProcessSnapshot proc;
            proc.pid = pid;
            proc.arguments = {QStringLiteral("sleep"), QStringLiteral("10")};
            proc.environment = {envLine};
            unrelated.append(proc);
        };
        addEnv(2001, QStringLiteral("WINEPREFIX=%1/pfx").arg(prefix1234));
        addEnv(2002, QStringLiteral("STEAM_COMPAT_DATA_PATH=%1").arg(prefix1234));
        addEnv(2003, QStringLiteral("WINEPREFIX=%1/../1234/pfx").arg(prefix123));
        addEnv(2004, QStringLiteral("WINEPREFIX=/"));
        addEnv(2005, QStringLiteral("WINEPREFIX=%1").arg(compat));
        addEnv(2006, QStringLiteral("STEAM_COMPAT_DATA_PATH=/"));
        addEnv(2007, QStringLiteral("WINEPREFIX="));
        addEnv(2008, QStringLiteral("WINEPREFIX=pfx")); // relative with empty cwd

        const ProcessUsage usage = inspectProcessSnapshots(unrelated, {prefix123}, {});
        QVERIFY(!usage.steamRunning);
        QVERIFY(!usage.prefixInUse);
        QVERIFY(!usage.gameInUse);
    }

    // 5. Relative WINEPREFIX resolves against the target process's cwd, not SLM's cwd.
    {
        ProcessSnapshot proc;
        proc.pid = 2009;
        proc.cwd = prefix123;
        proc.arguments = {QStringLiteral("wine")};
        proc.environment = {QStringLiteral("WINEPREFIX=pfx")};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {});
        QVERIFY(usage.prefixInUse);
    }

    // 6. Non-existent leaf under symlinked compatdata resolves through the symlink.
    {
        ProcessSnapshot proc;
        proc.pid = 2010;
        proc.arguments = {QStringLiteral("wineserver")};
        proc.environment = {QStringLiteral("WINEPREFIX=%1/999/pfx").arg(compat)};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {linkedPrefix999}, {});
        QVERIFY(usage.prefixInUse);
    }
}

void ProcessCheckTest::helperProcessesRequireRelevantEvidence()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = canonicalOrAbsolute(temp.path());
    const QString prefix123 = root + QStringLiteral("/steamapps/compatdata/123");
    const QString prefix1234 = root + QStringLiteral("/steamapps/compatdata/1234");
    const QString gameDir = root + QStringLiteral("/steamapps/common/Game");
    const QString siblingGame = root + QStringLiteral("/steamapps/common/Game2");
    QDir().mkpath(prefix123 + QStringLiteral("/pfx"));
    QDir().mkpath(prefix1234 + QStringLiteral("/pfx"));
    QDir().mkpath(gameDir);
    QDir().mkpath(siblingGame);

    // Helper names alone or belonging to unrelated sessions/games must NOT block.
    QVector<ProcessSnapshot> unrelatedHelpers;
    {
        ProcessSnapshot wineserver;
        wineserver.pid = 3001;
        wineserver.comm = QStringLiteral("wineserver");
        wineserver.arguments = {QStringLiteral("/usr/bin/wineserver")};
        wineserver.environment = {QStringLiteral("WINEPREFIX=/home/user/.wine")};
        unrelatedHelpers.append(wineserver);

        ProcessSnapshot reaperDaw;
        reaperDaw.pid = 3002;
        reaperDaw.comm = QStringLiteral("reaper");
        reaperDaw.executable = QStringLiteral("/opt/REAPER/reaper");
        reaperDaw.arguments = {QStringLiteral("/opt/REAPER/reaper"),
                               QStringLiteral("/home/user/song.rpp")};
        unrelatedHelpers.append(reaperDaw);

        ProcessSnapshot otherReaper;
        otherReaper.pid = 3003;
        otherReaper.comm = QStringLiteral("reaper");
        otherReaper.arguments = {QStringLiteral("/steam/ubuntu12_32/reaper"),
                                 QStringLiteral("SteamLaunch"),
                                 QStringLiteral("AppId=1234"),
                                 QStringLiteral("--"),
                                 siblingGame + QStringLiteral("/game.exe")};
        otherReaper.environment = {QStringLiteral("STEAM_COMPAT_DATA_PATH=%1").arg(prefix1234)};
        unrelatedHelpers.append(otherReaper);

        ProcessSnapshot otherPv;
        otherPv.pid = 3004;
        otherPv.comm = QStringLiteral("pressure-vessel");
        otherPv.arguments = {QStringLiteral("/steam/pressure-vessel-wrap"),
                             QStringLiteral("--filesystem=%1:rw").arg(siblingGame),
                             QStringLiteral("--filesystem=%1").arg(prefix1234)};
        unrelatedHelpers.append(otherPv);
    }

    const ProcessUsage emptyTargets = inspectProcessSnapshots(unrelatedHelpers, {}, {});
    QVERIFY(!emptyTargets.steamRunning);
    QVERIFY(!emptyTargets.prefixInUse);
    QVERIFY(!emptyTargets.gameInUse);

    const ProcessUsage withTargets =
        inspectProcessSnapshots(unrelatedHelpers, {prefix123}, {gameDir});
    QVERIFY(!withTargets.steamRunning);
    QVERIFY(!withTargets.prefixInUse);
    QVERIFY(!withTargets.gameInUse);

    // wineserver with matching WINEPREFIX blocks prefix.
    {
        ProcessSnapshot proc;
        proc.pid = 4001;
        proc.comm = QStringLiteral("wineserver");
        proc.arguments = {QStringLiteral("/proton/bin/wineserver")};
        proc.environment = {QStringLiteral("WINEPREFIX=%1/pfx").arg(prefix123)};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {gameDir});
        QVERIFY(!usage.steamRunning);
        QVERIFY(usage.prefixInUse);
        QVERIFY(!usage.gameInUse);
    }

    // Steam reaper with matching AppId blocks even without path args.
    {
        ProcessSnapshot proc;
        proc.pid = 4002;
        proc.comm = QStringLiteral("reaper");
        proc.arguments = {QStringLiteral("/steam/ubuntu12_32/reaper"),
                          QStringLiteral("SteamLaunch"),
                          QStringLiteral("AppId=123"),
                          QStringLiteral("--"),
                          QStringLiteral("proton")};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {gameDir});
        QVERIFY(!usage.steamRunning);
        QVERIFY(usage.prefixInUse);
    }

    // pressure-vessel-wrap with matching --filesystem=<gameDir>:rw blocks game.
    {
        ProcessSnapshot proc;
        proc.pid = 4003;
        proc.comm = QStringLiteral("pressure-vessel");
        proc.arguments = {QStringLiteral("/steam/pressure-vessel-wrap"),
                          QStringLiteral("--filesystem=%1:rw").arg(gameDir)};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {gameDir});
        QVERIFY(!usage.steamRunning);
        QVERIFY(!usage.prefixInUse);
        QVERIFY(usage.gameInUse);
    }

    // pressure-vessel-adverb with matching --env-if-host=WINEPREFIX=... blocks prefix.
    {
        ProcessSnapshot proc;
        proc.pid = 4004;
        proc.comm = QStringLiteral("pressure-vessel");
        proc.arguments = {
            QStringLiteral("/steam/pressure-vessel-adverb"),
            QStringLiteral("--env-if-host=WINEPREFIX=%1/pfx").arg(prefix123),
        };
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {gameDir});
        QVERIFY(!usage.steamRunning);
        QVERIFY(usage.prefixInUse);
        QVERIFY(!usage.gameInUse);
    }

    // srt-bwrap with matching --bind prefix path blocks prefix.
    {
        ProcessSnapshot proc;
        proc.pid = 4005;
        proc.comm = QStringLiteral("srt-bwrap");
        proc.arguments = {QStringLiteral("/steam/srt-bwrap"),
                          QStringLiteral("--bind"),
                          prefix123,
                          prefix123};
        const ProcessUsage usage = inspectProcessSnapshots({proc}, {prefix123}, {gameDir});
        QVERIFY(!usage.steamRunning);
        QVERIFY(usage.prefixInUse);
        QVERIFY(!usage.gameInUse);
    }
}

void ProcessCheckTest::liveProcessDetectsWinePrefixWithBoundaries()
{
    const QString sleepExe = QStandardPaths::findExecutable(QStringLiteral("sleep"));
    if (sleepExe.isEmpty())
        QSKIP("sleep executable not found");

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString prefix123 = temp.path() + QStringLiteral("/compatdata/123");
    const QString prefix12 = temp.path() + QStringLiteral("/compatdata/12");
    QDir().mkpath(prefix123 + QStringLiteral("/pfx"));
    QDir().mkpath(prefix12 + QStringLiteral("/pfx"));

    QProcess child;
    ProcessGuard guard{child};
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("STEAM_COMPAT_DATA_PATH"));
    env.insert(QStringLiteral("WINEPREFIX"), prefix123 + QStringLiteral("/pfx"));
    child.setProcessEnvironment(env);
    child.start(sleepExe, {QStringLiteral("30")});
    QVERIFY2(child.waitForStarted(5000), qPrintable(child.errorString()));

    setProcessInspectorForTesting({});

    const ProcessUsage matchUsage = inspectProcesses({prefix123}, {});
    QVERIFY(matchUsage.prefixInUse);
    const QString expectedPid = QStringLiteral("PID %1 ").arg(child.processId());
    bool foundPid = false;
    for (const QString &user : matchUsage.prefixUsers) {
        if (user.startsWith(expectedPid)) {
            foundPid = true;
            break;
        }
    }
    QVERIFY2(foundPid, qPrintable(matchUsage.prefixUsers.join(QStringLiteral(", "))));

    // Boundary check: /compatdata/12 must NOT match /compatdata/123/pfx.
    const ProcessUsage siblingUsage = inspectProcesses({prefix12}, {});
    QVERIFY(!siblingUsage.prefixInUse);
}

QTEST_GUILESS_MAIN(ProcessCheckTest)
#include "tst_process_check.moc"
