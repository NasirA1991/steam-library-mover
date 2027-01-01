// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/journal.h"

#include "test_helpers.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

using namespace slm;

namespace {

struct CliResult
{
    int exitCode = -1;
    QString stdOut;
    QString stdErr;
};

CliResult runCli(const QStringList &arguments, const QString &stateDir,
                 const QString &mountInfoPath, const QString &lockFile)
{
    QProcess process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.remove(QStringLiteral("SLM_STEAM_ROOT"));
    env.insert(QStringLiteral("SLM_STATE_DIR"), stateDir);
    env.insert(QStringLiteral("SLM_MOUNTINFO_FILE"), mountInfoPath);
    env.insert(QStringLiteral("SLM_LOCK_FILE"), lockFile);
    process.setProcessEnvironment(env);
    process.start(QString::fromUtf8(SLM_CLI_BINARY), arguments);

    CliResult result;
    if (!process.waitForStarted(5000)) {
        result.stdErr = process.errorString();
        return result;
    }
    if (!process.waitForFinished(15000)) {
        process.kill();
        process.waitForFinished(3000);
        result.stdErr = QStringLiteral("CLI timed out");
        return result;
    }
    result.exitCode = process.exitCode();
    result.stdOut = QString::fromUtf8(process.readAllStandardOutput());
    result.stdErr = QString::fromUtf8(process.readAllStandardError());
    return result;
}

} // namespace

class CliTest : public QObject
{
    Q_OBJECT
private slots:
    void recoverListPrintsIntegerAndLegacyStringAppIds();
    void listAndDoctorHandleUnavailableLibrary();
};

void CliTest::recoverListPrintsIntegerAndLegacyStringAppIds()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString stateDir = temp.path() + QStringLiteral("/state");
    const QString mountInfo = testutil::writeMountInfoFile(temp.path());
    const QString lockFile = temp.path() + QStringLiteral("/instance.lock");
    QVERIFY(!mountInfo.isEmpty());

    qputenv("SLM_STATE_DIR", stateDir.toUtf8());
    QString error;
    QVERIFY2(JournalStore::ensure(&error), qPrintable(error));

    const QString intOpId = QStringLiteral("20261231T010000Z-int11111");
    QJsonObject intJournal;
    intJournal.insert(QStringLiteral("opId"), intOpId);
    intJournal.insert(QStringLiteral("state"), QStringLiteral("in-progress"));
    intJournal.insert(QStringLiteral("appId"), static_cast<qint64>(123456));
    intJournal.insert(QStringLiteral("name"), QStringLiteral("Integer App"));
    intJournal.insert(QStringLiteral("phase"), QStringLiteral("CopyingGame"));
    QVERIFY2(JournalStore::writeObject(JournalStore::journalPath(intOpId), intJournal, &error),
             qPrintable(error));

    const QString strOpId = QStringLiteral("20261231T010001Z-str22222");
    QJsonObject strJournal;
    strJournal.insert(QStringLiteral("opId"), strOpId);
    strJournal.insert(QStringLiteral("state"), QStringLiteral("failed"));
    strJournal.insert(QStringLiteral("appId"), QStringLiteral("654321"));
    strJournal.insert(QStringLiteral("name"), QStringLiteral("Legacy String App"));
    strJournal.insert(QStringLiteral("phase"), QStringLiteral("Verifying"));
    QVERIFY2(JournalStore::writeObject(JournalStore::journalPath(strOpId), strJournal, &error),
             qPrintable(error));

    const CliResult result = runCli(
        {QStringLiteral("recover"), QStringLiteral("--list"), QStringLiteral("--steam-root"),
         steamRoot},
        stateDir, mountInfo, lockFile);
    QVERIFY2(result.exitCode == 0, qPrintable(result.stdErr));
    QVERIFY2(result.stdOut.contains(QStringLiteral(
                 "20261231T010000Z-int11111  in-progress  app 123456  Integer App  phase CopyingGame")),
             qPrintable(result.stdOut));
    QVERIFY2(result.stdOut.contains(QStringLiteral(
                 "20261231T010001Z-str22222  failed  app 654321  Legacy String App  phase Verifying")),
             qPrintable(result.stdOut));
}

void CliTest::listAndDoctorHandleUnavailableLibrary()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString source = temp.path() + QStringLiteral("/libraryA");
    const QString missingLib = temp.path() + QStringLiteral("/unmounted-drive");
    QVERIFY(testutil::writeFile(
        steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steamRoot, {{source, {12345}}, {missingLib, {99999}}}).toUtf8()));

    const QString stateDir = temp.path() + QStringLiteral("/state");
    const QString mountInfo = testutil::writeMountInfoFile(temp.path());
    const QString lockFile = temp.path() + QStringLiteral("/instance.lock");
    QVERIFY(!mountInfo.isEmpty());

    const CliResult listText = runCli(
        {QStringLiteral("list"), QStringLiteral("--steam-root"), steamRoot},
        stateDir, mountInfo, lockFile);
    QVERIFY2(listText.exitCode == 0, qPrintable(listText.stdErr));
    QVERIFY2(listText.stdOut.contains(
                 QStringLiteral("  %1  [unavailable, 1 apps]").arg(missingLib)),
             qPrintable(listText.stdOut));
    QVERIFY(!listText.stdOut.contains(QStringLiteral("[, ")));

    const CliResult listJson = runCli(
        {QStringLiteral("list"), QStringLiteral("--json"), QStringLiteral("--steam-root"),
         steamRoot},
        stateDir, mountInfo, lockFile);
    QVERIFY2(listJson.exitCode == 0, qPrintable(listJson.stdErr));
    const QJsonDocument doc = QJsonDocument::fromJson(listJson.stdOut.toUtf8());
    QVERIFY2(doc.isObject(), qPrintable(listJson.stdOut));
    const QJsonArray libraries = doc.object().value(QStringLiteral("libraries")).toArray();
    bool sawUnavailableJson = false;
    for (const QJsonValue &entryValue : libraries) {
        const QJsonObject entry = entryValue.toObject();
        if (entry.value(QStringLiteral("rawPath")).toString() == missingLib) {
            QCOMPARE(entry.value(QStringLiteral("available")).toBool(true), false);
            QCOMPARE(entry.value(QStringLiteral("fs")).toString(), QString());
            sawUnavailableJson = true;
        }
    }
    QVERIFY(sawUnavailableJson);

    const CliResult doctorText = runCli(
        {QStringLiteral("doctor"), QStringLiteral("--steam-root"), steamRoot},
        stateDir, mountInfo, lockFile);
    QVERIFY2(doctorText.exitCode == 0, qPrintable(doctorText.stdErr));
    QVERIFY2(doctorText.stdOut.contains(
                 QStringLiteral("%1  fs=unavailable  compatdata=unavailable").arg(missingLib)),
             qPrintable(doctorText.stdOut));
}

QTEST_GUILESS_MAIN(CliTest)
#include "tst_cli.moc"
