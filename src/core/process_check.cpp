// SPDX-License-Identifier: GPL-3.0-or-later
#include "process_check.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSet>

#include <algorithm>

#include <unistd.h>

namespace slm {

namespace {

ProcessInspector g_testInspector;

QString baseName(const QString &value)
{
    return QFileInfo(value).fileName();
}

QString stripDeleted(const QString &value)
{
    QString result = value;
    if (result.endsWith(QStringLiteral(" (deleted)")))
        result.chop(10);
    return result;
}

QString normalizeProcessPath(const QString &rawPath, const QString &cwd = {})
{
    QString path = stripDeleted(rawPath);
    if (path.isEmpty())
        return {};
    if (!path.startsWith(QLatin1Char('/'))) {
        const QString cleanCwd = stripDeleted(cwd);
        if (!cleanCwd.startsWith(QLatin1Char('/')))
            return {};
        path = cleanCwd + QLatin1Char('/') + path;
    }
    const QFileInfo info(path);
    if (info.exists()) {
        const QString canonical = info.canonicalFilePath();
        if (!canonical.isEmpty())
            return canonical;
    }
    const QString cleaned = QDir::cleanPath(path);
    QString cursor = cleaned;
    QStringList tail;
    while (!cursor.isEmpty() && cursor != QStringLiteral("/")) {
        const QFileInfo cursorInfo(cursor);
        if (cursorInfo.exists()) {
            const QString canonical = cursorInfo.canonicalFilePath();
            if (!canonical.isEmpty()) {
                QString resolved = canonical;
                for (auto it = tail.crbegin(); it != tail.crend(); ++it) {
                    if (!resolved.endsWith(QLatin1Char('/')))
                        resolved += QLatin1Char('/');
                    resolved += *it;
                }
                return QDir::cleanPath(resolved);
            }
            break;
        }
        const QFileInfo parentInfo(cursor);
        const QString name = parentInfo.fileName();
        const QString parent = parentInfo.path();
        if (name.isEmpty() || parent == cursor)
            break;
        tail.append(name);
        cursor = parent;
    }
    return cleaned;
}

bool isRuntimeHelperName(const QString &name)
{
    const QString lower = name.toLower();
    if (lower == QStringLiteral("wineserver")
        || lower == QStringLiteral("wineserver32")
        || lower == QStringLiteral("wineserver64")
        || lower == QStringLiteral("reaper")
        || lower == QStringLiteral("pressure-vessel")
        || lower == QStringLiteral("srt-bwrap")
        || lower == QStringLiteral("pv-adverb")
        || lower == QStringLiteral("pv-bwrap")
        || lower == QStringLiteral("proton")
        || lower == QStringLiteral("wine")
        || lower == QStringLiteral("wine64")) {
        return true;
    }
    return lower.startsWith(QStringLiteral("pressure-vessel-"))
        || lower.startsWith(QStringLiteral("wine-"))
        || lower.startsWith(QStringLiteral("wine64-"));
}

bool isReaperName(const QString &name)
{
    return name.compare(QStringLiteral("reaper"), Qt::CaseInsensitive) == 0;
}

bool pathMatchesPrefix(const QString &candidate, const QString &targetPrefix)
{
    if (candidate.isEmpty() || targetPrefix.isEmpty())
        return false;
    if (pathIsWithin(candidate, targetPrefix))
        return true;
    // When watching .../compatdata/<appid>/pfx directly, STEAM_COMPAT_DATA_PATH
    // points at its parent directory .../compatdata/<appid>.
    const QFileInfo targetInfo(targetPrefix);
    if (targetInfo.fileName() == QStringLiteral("pfx")) {
        const QString parent = QDir::cleanPath(targetInfo.path());
        if (!parent.isEmpty() && parent != QStringLiteral("/") && candidate == parent)
            return true;
    }
    return false;
}

QSet<QString> extractTargetAppIds(const QStringList &canonicalPrefixes)
{
    QSet<QString> appIds;
    for (const QString &prefix : canonicalPrefixes) {
        QFileInfo info(prefix);
        if (info.fileName() == QStringLiteral("pfx"))
            info = QFileInfo(info.path());
        const QString appId = info.fileName();
        if (appId.isEmpty())
            continue;
        bool allDigits = true;
        for (const QChar ch : appId) {
            if (!ch.isDigit()) {
                allDigits = false;
                break;
            }
        }
        if (!allDigits)
            continue;
        if (QFileInfo(info.path()).fileName() == QStringLiteral("compatdata"))
            appIds.insert(appId);
    }
    return appIds;
}

bool reaperMatchesAppId(const QStringList &arguments, const QSet<QString> &targetAppIds)
{
    if (targetAppIds.isEmpty())
        return false;
    bool sawSteamLaunch = false;
    QString launchedAppId;
    for (const QString &arg : arguments) {
        if (arg == QStringLiteral("SteamLaunch")) {
            sawSteamLaunch = true;
        } else if (arg.startsWith(QStringLiteral("AppId="), Qt::CaseInsensitive)) {
            launchedAppId = arg.mid(6).trimmed();
        }
    }
    return sawSteamLaunch && !launchedAppId.isEmpty() && targetAppIds.contains(launchedAppId);
}

QString extractPathFromArgument(const QString &argument, bool allowOptionValues)
{
    if (argument.startsWith(QLatin1Char('/')))
        return argument;
    if (!allowOptionValues)
        return {};
    const int eq = argument.indexOf(QLatin1Char('='));
    if (eq <= 0)
        return {};
    const QString key = argument.left(eq);
    QString rhs = argument.mid(eq + 1);
    if (rhs.startsWith(QLatin1Char('/'))) {
        if (key == QStringLiteral("--filesystem")) {
            if (rhs.endsWith(QStringLiteral(":ro")) || rhs.endsWith(QStringLiteral(":rw")))
                rhs.chop(3);
            else if (rhs.endsWith(QStringLiteral(":create")))
                rhs.chop(7);
        }
        return rhs;
    }
    const int eq2 = rhs.indexOf(QLatin1Char('='));
    if (eq2 > 0) {
        const QString rhs2 = rhs.mid(eq2 + 1);
        if (rhs2.startsWith(QLatin1Char('/')))
            return rhs2;
    }
    return {};
}

QStringList readNullSeparated(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray data = file.readAll();
    QStringList result;
    const QList<QByteArray> parts = data.split('\0');
    for (const QByteArray &part : parts) {
        if (!part.isEmpty())
            result.append(QString::fromUtf8(part));
    }
    return result;
}

void evaluateProcess(const ProcessSnapshot &process, const QStringList &canonicalPrefixes,
                     const QStringList &canonicalGameDirs, const QSet<QString> &targetAppIds,
                     ProcessUsage *usage)
{
    const QString first = process.arguments.value(0);
    const QString firstBase = baseName(first);
    const QString executable = normalizeProcessPath(process.executable);
    const QString executableBase = baseName(executable);
    const QString cwd = normalizeProcessPath(process.cwd);
    const QString comm = process.comm.trimmed();
    const QString displayName = !firstBase.isEmpty() ? firstBase
        : (!comm.isEmpty() ? comm : executableBase);
    const QString userLabel = QStringLiteral("PID %1 (%2)").arg(process.pid).arg(displayName);

    // Match only the executable or the kernel-recorded process name. Scanning
    // every argument makes `less steam` or `grep steam` look like Steam.
    const bool steamProcess = isSteamProcessName(executableBase)
        || isSteamProcessName(comm)
        || isSteamProcessName(firstBase);
    if (steamProcess) {
        usage->steamRunning = true;
        usage->steamPids.append(process.pid);
        usage->steamNames.append(displayName);
    }

    // Helper names alone (wineserver, reaper, pressure-vessel) do not prove a
    // Steam game or target prefix is active; require matching game/prefix evidence.
    const bool runtimeHelper = isRuntimeHelperName(executableBase)
        || isRuntimeHelperName(comm)
        || isRuntimeHelperName(firstBase);
    const bool reaperProcess = isReaperName(executableBase)
        || isReaperName(comm)
        || isReaperName(firstBase);

    bool prefixMatch = false;
    bool gameMatch = false;

    const auto matchesAnyPrefix = [&](const QString &candidate) {
        for (const QString &prefix : canonicalPrefixes) {
            if (pathMatchesPrefix(candidate, prefix))
                return true;
        }
        return false;
    };
    const auto matchesAnyGame = [&](const QString &candidate) {
        if (candidate.isEmpty())
            return false;
        for (const QString &gameDir : canonicalGameDirs) {
            if (!gameDir.isEmpty() && pathIsWithin(candidate, gameDir))
                return true;
        }
        return false;
    };

    if (!canonicalPrefixes.isEmpty() || !canonicalGameDirs.isEmpty()) {
        static const QString kCompatDataKey = QStringLiteral("STEAM_COMPAT_DATA_PATH=");
        static const QString kWinePrefixKey = QStringLiteral("WINEPREFIX=");
        static const QString kCompatInstallKey = QStringLiteral("STEAM_COMPAT_INSTALL_PATH=");

        for (const QString &entry : process.environment) {
            if (!prefixMatch && !canonicalPrefixes.isEmpty()) {
                if (entry.startsWith(kCompatDataKey)) {
                    const QString value =
                        normalizeProcessPath(entry.mid(kCompatDataKey.size()), cwd);
                    if (matchesAnyPrefix(value))
                        prefixMatch = true;
                } else if (entry.startsWith(kWinePrefixKey)) {
                    const QString value =
                        normalizeProcessPath(entry.mid(kWinePrefixKey.size()), cwd);
                    if (matchesAnyPrefix(value))
                        prefixMatch = true;
                }
            }
            if (!gameMatch && !canonicalGameDirs.isEmpty()
                && entry.startsWith(kCompatInstallKey)) {
                const QString value =
                    normalizeProcessPath(entry.mid(kCompatInstallKey.size()), cwd);
                if (matchesAnyGame(value))
                    gameMatch = true;
            }
            if ((prefixMatch || canonicalPrefixes.isEmpty())
                && (gameMatch || canonicalGameDirs.isEmpty())) {
                break;
            }
        }
    }

    if (!prefixMatch && !canonicalPrefixes.isEmpty()) {
        if (matchesAnyPrefix(executable) || matchesAnyPrefix(cwd))
            prefixMatch = true;
        if (!prefixMatch && runtimeHelper) {
            for (const QString &argument : process.arguments) {
                const QString candidate =
                    normalizeProcessPath(extractPathFromArgument(argument, true), cwd);
                if (matchesAnyPrefix(candidate)) {
                    prefixMatch = true;
                    break;
                }
            }
        }
        if (!prefixMatch && reaperProcess && reaperMatchesAppId(process.arguments, targetAppIds))
            prefixMatch = true;
    }

    if (!gameMatch && !canonicalGameDirs.isEmpty()) {
        if (matchesAnyGame(executable) || matchesAnyGame(cwd))
            gameMatch = true;
        if (!gameMatch) {
            for (const QString &argument : process.arguments) {
                const QString candidate =
                    normalizeProcessPath(extractPathFromArgument(argument, runtimeHelper), cwd);
                if (matchesAnyGame(candidate)) {
                    gameMatch = true;
                    break;
                }
            }
        }
    }

    if (prefixMatch) {
        usage->prefixInUse = true;
        usage->prefixUsers.append(userLabel);
    }
    if (gameMatch) {
        usage->gameInUse = true;
        usage->gameUsers.append(userLabel);
    }
}

} // namespace

bool isSteamProcessName(const QString &name)
{
    static const QSet<QString> names = {
        QStringLiteral("steam"),
        QStringLiteral("steamwebhelper"),
        QStringLiteral("steamerrorreporter"),
        QStringLiteral("steam-runtime"),
        QStringLiteral("steam-runtime-launcher-service"),
    };
    return names.contains(name.toLower());
}

void setProcessInspectorForTesting(ProcessInspector inspector)
{
    g_testInspector = std::move(inspector);
}

ProcessUsage inspectProcessSnapshots(const QVector<ProcessSnapshot> &processes,
                                     const QStringList &prefixes,
                                     const QStringList &gameDirs)
{
    ProcessUsage usage;
    QStringList canonicalPrefixes;
    for (const QString &prefix : prefixes) {
        const QString normalized = normalizeProcessPath(prefix);
        if (!normalized.isEmpty())
            canonicalPrefixes.append(normalized);
    }
    QStringList canonicalGameDirs;
    for (const QString &dir : gameDirs) {
        const QString normalized = normalizeProcessPath(dir);
        if (!normalized.isEmpty())
            canonicalGameDirs.append(normalized);
    }
    const QSet<QString> targetAppIds = extractTargetAppIds(canonicalPrefixes);

    for (const ProcessSnapshot &process : processes)
        evaluateProcess(process, canonicalPrefixes, canonicalGameDirs, targetAppIds, &usage);

    std::sort(usage.steamPids.begin(), usage.steamPids.end());
    usage.steamPids.erase(std::unique(usage.steamPids.begin(), usage.steamPids.end()),
                          usage.steamPids.end());
    usage.steamNames.removeDuplicates();
    usage.prefixUsers.removeDuplicates();
    usage.gameUsers.removeDuplicates();
    return usage;
}

ProcessUsage inspectProcesses(const QStringList &prefixes, const QStringList &gameDirs,
                              const std::function<bool()> &cancel)
{
    if (g_testInspector)
        return g_testInspector(prefixes, gameDirs);

    const qint64 self = QCoreApplication::applicationPid();
    QDir proc(QStringLiteral("/proc"));
    const QStringList entries = proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    QSet<qint64> seenPids;
    QVector<ProcessSnapshot> snapshots;

    for (const QString &entry : entries) {
        if (cancel && cancel())
            break;
        bool pidOk = false;
        const qint64 pid = entry.toLongLong(&pidOk);
        if (!pidOk || pid <= 0 || pid == self || seenPids.contains(pid))
            continue;
        seenPids.insert(pid);

        const QString procPath = QStringLiteral("/proc/%1").arg(pid);
        const QStringList arguments = readNullSeparated(procPath + QStringLiteral("/cmdline"));
        if (arguments.isEmpty())
            continue; // kernel thread or unreadable

        ProcessSnapshot snapshot;
        snapshot.pid = pid;
        snapshot.arguments = arguments;

        const QFileInfo exeInfo(procPath + QStringLiteral("/exe"));
        snapshot.executable = exeInfo.isSymLink() ? exeInfo.symLinkTarget() : QString();
        if (snapshot.executable.isEmpty())
            snapshot.executable = QFile::symLinkTarget(procPath + QStringLiteral("/exe"));

        const QFileInfo cwdInfo(procPath + QStringLiteral("/cwd"));
        snapshot.cwd = cwdInfo.isSymLink() ? cwdInfo.symLinkTarget() : QString();
        if (snapshot.cwd.isEmpty())
            snapshot.cwd = QFile::symLinkTarget(procPath + QStringLiteral("/cwd"));

        QFile commFile(procPath + QStringLiteral("/comm"));
        if (commFile.open(QIODevice::ReadOnly))
            snapshot.comm = QString::fromUtf8(commFile.read(256)).trimmed();

        snapshot.environment = readNullSeparated(procPath + QStringLiteral("/environ"));
        snapshots.append(std::move(snapshot));
    }

    return inspectProcessSnapshots(snapshots, prefixes, gameDirs);
}

QString steamShutdownCommand(InstallKind kind)
{
    switch (kind) {
    case InstallKind::Flatpak:
        return QStringLiteral("flatpak run com.valvesoftware.Steam -shutdown");
    case InstallKind::Snap:
        return QStringLiteral("snap run steam -shutdown");
    case InstallKind::Native:
    default:
        return QStringLiteral("steam -shutdown");
    }
}

QString steamLaunchCommand(InstallKind kind)
{
    switch (kind) {
    case InstallKind::Flatpak:
        return QStringLiteral("flatpak run com.valvesoftware.Steam");
    case InstallKind::Snap:
        return QStringLiteral("snap run steam");
    case InstallKind::Native:
    default:
        return QStringLiteral("steam");
    }
}

QString nativeSteamProgram()
{
    const QStringList candidates = {QStringLiteral("/usr/bin/steam"),
                                    QStringLiteral("/usr/local/bin/steam"),
                                    QStringLiteral("/bin/steam")};
    for (const QString &candidate : candidates) {
        if (QFileInfo::exists(candidate))
            return candidate;
    }
    return QStringLiteral("steam");
}

bool startSteam(InstallKind kind, QString *error)
{
    QString program = nativeSteamProgram();
    QStringList arguments;
    if (kind == InstallKind::Flatpak) {
        program = QStringLiteral("flatpak");
        arguments = {QStringLiteral("run"), QStringLiteral("com.valvesoftware.Steam")};
    } else if (kind == InstallKind::Snap) {
        program = QStringLiteral("snap");
        arguments = {QStringLiteral("run"), QStringLiteral("steam")};
    }
    if (!QProcess::startDetached(program, arguments)) {
        if (error)
            *error = QStringLiteral("Could not start Steam with '%1'").arg(program);
        return false;
    }
    if (error)
        error->clear();
    return true;
}

bool requestSteamShutdown(InstallKind kind, QString *error,
                          const std::function<bool()> &cancel)
{
    QString program = nativeSteamProgram();
    QStringList arguments{QStringLiteral("-shutdown")};
    if (kind == InstallKind::Flatpak) {
        program = QStringLiteral("flatpak");
        arguments = {QStringLiteral("run"), QStringLiteral("com.valvesoftware.Steam"),
                     QStringLiteral("-shutdown")};
    } else if (kind == InstallKind::Snap) {
        program = QStringLiteral("snap");
        arguments = {QStringLiteral("run"), QStringLiteral("steam"), QStringLiteral("-shutdown")};
    }

    if (cancel && cancel()) {
        if (error)
            *error = QStringLiteral("Steam shutdown request cancelled");
        return false;
    }
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start();
    if (!process.waitForStarted(5000)) {
        if (error)
            *error = QStringLiteral("Cannot start '%1': %2").arg(program, process.errorString());
        return false;
    }
    QElapsedTimer elapsed;
    elapsed.start();
    bool interrupted = false;
    while (process.state() != QProcess::NotRunning && elapsed.elapsed() < 30000) {
        interrupted = cancel && cancel();
        if (interrupted)
            break;
        if (process.waitForFinished(100) || process.error() != QProcess::Timedout)
            break;
    }
    if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(2000);
        if (error)
            *error = interrupted ? QStringLiteral("Steam shutdown request cancelled")
                                 : QStringLiteral("Steam shutdown command timed out. Quit Steam manually.");
        return false;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        if (error) {
            *error = QStringLiteral("Steam shutdown command failed (exit %1): %2")
                         .arg(process.exitCode())
                         .arg(QString::fromUtf8(process.readAllStandardOutput()).trimmed());
        }
        return false;
    }
    return true;
}

} // namespace slm
