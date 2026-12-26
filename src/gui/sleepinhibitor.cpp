// SPDX-License-Identifier: GPL-3.0-or-later
#include "sleepinhibitor.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>

namespace {

// These calls run on the GUI thread. Keep a hung system bus from freezing the
// window for QDBus's default ~25 s timeout; a healthy bus answers immediately.
constexpr int kInhibitCallTimeoutMs = 2000;

} // namespace

SleepInhibitor::~SleepInhibitor()
{
    release();
}

bool SleepInhibitor::inhibit(const QString &reason)
{
    release();
    m_error.clear();

    if (QDBusConnection::systemBus().isConnected()) {
        QDBusMessage message = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.login1"),
            QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"),
            QStringLiteral("Inhibit"));
        message << QStringLiteral("sleep") << QStringLiteral("Steam Library Mover") << reason
                << QStringLiteral("block");
        const QDBusReply<QDBusUnixFileDescriptor> reply(
            QDBusConnection::systemBus().call(message, QDBus::Block, kInhibitCallTimeoutMs));
        if (reply.isValid() && reply.value().isValid()) {
            m_loginFd = reply.value();
            m_active = true;
            return true;
        }
    }

    // Fallback for environments where the login1 system bus is unavailable
    // (notably some sandboxes): inhibit the desktop screensaver. It is not a
    // full sleep inhibitor, but still helps on a desktop session.
    if (QDBusConnection::sessionBus().isConnected()) {
        QDBusMessage message = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/org/freedesktop/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("Inhibit"));
        message << QStringLiteral("Steam Library Mover") << reason;
        const QDBusReply<unsigned int> reply(
            QDBusConnection::sessionBus().call(message, QDBus::Block, kInhibitCallTimeoutMs));
        if (reply.isValid()) {
            m_screenSaverCookie = reply.value();
            m_active = true;
            return true;
        }
    }

    m_error = QStringLiteral("Could not acquire a sleep inhibitor");
    return false;
}

void SleepInhibitor::release()
{
    if (m_loginFd.isValid())
        m_loginFd = QDBusUnixFileDescriptor();
    if (m_screenSaverCookie != 0) {
        QDBusMessage message = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/org/freedesktop/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("UnInhibit"));
        message << m_screenSaverCookie;
        QDBusConnection::sessionBus().call(message, QDBus::Block, kInhibitCallTimeoutMs);
        m_screenSaverCookie = 0;
    }
    m_active = false;
}
