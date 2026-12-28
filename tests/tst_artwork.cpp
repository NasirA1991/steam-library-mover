// SPDX-License-Identifier: GPL-3.0-or-later
#include "gui/artworkprovider.h"

#include <QDir>
#include <QImage>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QTcpServer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <algorithm>

class ArtworkTest : public QObject
{
    Q_OBJECT
private slots:
    void cacheHitEmitsReady();
    void disableThenRefetch();
    void localArtworkEmitsReady();
    void disabledProviderDoesNothing();
    void envVarOverridesSetEnabled();
};

void ArtworkTest::cacheHitEmitsReady()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_ARTWORK_DIR", temp.path().toUtf8());
    qunsetenv("SLM_DISABLE_ARTWORK");
    const QString path = temp.path() + QStringLiteral("/42_library_600x900.jpg");
    QImage image(8, 12, QImage::Format_RGB32);
    image.fill(Qt::darkBlue);
    QVERIFY(image.save(path, "JPG"));

    ArtworkProvider provider;
    QSignalSpy spy(&provider, &ArtworkProvider::artworkReady);
    provider.request(42);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toUInt(), 42u);
    QCOMPARE(spy.at(0).at(1).toString(), path);
}

void ArtworkTest::localArtworkEmitsReady()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_ARTWORK_DIR", temp.path().toUtf8());
    qunsetenv("SLM_DISABLE_ARTWORK");
    const QString local = temp.path() + QStringLiteral("/local.jpg");
    QImage image(8, 12, QImage::Format_RGB32);
    image.fill(Qt::darkGreen);
    QVERIFY(image.save(local, "JPG"));

    ArtworkProvider provider;
    QSignalSpy spy(&provider, &ArtworkProvider::artworkReady);
    provider.request(43, local);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toUInt(), 43u);
    QCOMPARE(spy.at(0).at(1).toString(), local);
}

void ArtworkTest::disabledProviderDoesNothing()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_ARTWORK_DIR", temp.path().toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    ArtworkProvider provider;
    QVERIFY(!provider.isEnabled());
    QSignalSpy spy(&provider, &ArtworkProvider::artworkReady);
    provider.request(44);
    QCOMPARE(spy.count(), 0);
    qunsetenv("SLM_DISABLE_ARTWORK");
}

// SLM_DISABLE_ARTWORK must stay authoritative even when the settings dialog
// (default: enabled) calls setEnabled(true) on every scan.
void ArtworkTest::envVarOverridesSetEnabled()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_ARTWORK_DIR", temp.path().toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    ArtworkProvider provider;
    provider.setEnabled(true); // what MainWindow does with the default-true setting
    QVERIFY(!provider.isEnabled());
    QSignalSpy spy(&provider, &ArtworkProvider::artworkReady);
    provider.request(45);
    QCOMPARE(spy.count(), 0);
    qunsetenv("SLM_DISABLE_ARTWORK");
}

void ArtworkTest::disableThenRefetch()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_ARTWORK_DIR", temp.path().toUtf8());
    qunsetenv("SLM_DISABLE_ARTWORK");
    // Hold the request locally without making a connection to Steam.
    QTcpServer proxy;
    QVERIFY(proxy.listen(QHostAddress::LocalHost));
    ArtworkProvider provider;
    auto *manager = provider.findChild<QNetworkAccessManager *>();
    QVERIFY(manager);
    manager->setProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"),
                                    proxy.serverPort()));
    QSignalSpy ready(&provider, &ArtworkProvider::artworkReady);
    provider.request(46);
    auto *first = manager->findChild<QNetworkReply *>();
    QVERIFY(first && first->isRunning());
    provider.setEnabled(false);
    QCOMPARE(first->error(), QNetworkReply::OperationCanceledError);
    provider.setEnabled(true);
    provider.request(46);
    const auto replies = manager->findChildren<QNetworkReply *>();
    QVERIFY(std::any_of(replies.begin(), replies.end(), [first](auto *reply) {
        return reply != first && reply->isRunning();
    }));
    provider.setEnabled(false);
    QCOMPARE(ready.count(), 0);
}

QTEST_GUILESS_MAIN(ArtworkTest)
#include "tst_artwork.moc"
