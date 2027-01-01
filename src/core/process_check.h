// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "types.h"

#include <QStringList>
#include <QVector>

#include <functional>

namespace slm {

struct ProcessUsage
{
    bool steamRunning = false;
    QVector<qint64> steamPids;
    QStringList steamNames;
    bool prefixInUse = false;
    QStringList prefixUsers;
    bool gameInUse = false;
    QStringList gameUsers;
    QStringList warnings;
};

struct ProcessSnapshot
{
    qint64 pid = 0;
    QString comm;
    QString executable;
    QString cwd;
    QStringList arguments;
    QStringList environment;
};

ProcessUsage inspectProcessSnapshots(const QVector<ProcessSnapshot> &processes,
                                     const QStringList &prefixes,
                                     const QStringList &gameDirs);

ProcessUsage inspectProcesses(const QStringList &prefixes, const QStringList &gameDirs,
                              const std::function<bool()> &cancel = {});

// Test-only seam. Production code never installs an inspector.
using ProcessInspector = std::function<ProcessUsage(const QStringList &, const QStringList &)>;
void setProcessInspectorForTesting(ProcessInspector inspector);
bool requestSteamShutdown(InstallKind kind, QString *error = nullptr,
                          const std::function<bool()> &cancel = {});
QString steamShutdownCommand(InstallKind kind);
QString steamLaunchCommand(InstallKind kind);
bool startSteam(InstallKind kind, QString *error = nullptr);

bool isSteamProcessName(const QString &name);

} // namespace slm
