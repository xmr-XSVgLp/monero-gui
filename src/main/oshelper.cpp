// Copyright (c) 2014-2024, The Monero Project
//
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without modification, are
// permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice, this list of
//    conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice, this list
//    of conditions and the following disclaimer in the documentation and/or other
//    materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its contributors may be
//    used to endorse or promote products derived from this software without specific
//    prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
// THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
// STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
// THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include "oshelper.h"
#include "qt/ConnectionProbe.h"

#include <algorithm>
#include <unordered_set>
#include <cstdlib>
#include <cstdio>
#include <chrono>
#include <thread>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QGuiApplication>
#include <QFileDialog>
#include <QScreen>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QWindow>
#include <QDir>
#include <QDirIterator>
#include <QStorageInfo>
#include <QDebug>
#include <QDesktopServices>
#include <QProcess>
#include <QRegularExpression>
#include <QTimer>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QUrl>
#include <QByteArray>
#include <QRandomGenerator>
#include <QThread>
#include <QDateTime>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QSslSocket>
#include <QHostAddress>
#include <QTcpSocket>
#include <QHostInfo>
#include <QSet>
#ifdef Q_OS_APPLE
#include <QEventLoop>
#include <QThread>
#include "qt/macoshelper.h"
#endif
#ifdef Q_OS_WIN
#include <shlobj.h>
#include <windows.h>
#endif
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
#include "qt/utils.h"
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QEventLoop>
#include <QTimer>
#endif

#include "QR-Code-scanner/Decoder.h"
#include "qt/ScopeGuard.h"
#include "NetworkType.h"

namespace
{

std::unordered_set<QWindow *> hideVisibleWindows()
{
    std::unordered_set<QWindow *> hidden;
    const QWindowList windows = QGuiApplication::allWindows();
    for (QWindow *window : windows)
    {
        // Qt never re-maps a hidden XEmbed tray icon window
        if (window->isVisible() && window->objectName() != QLatin1String("QSystemTrayIconSysWindow"))
        {
            hidden.emplace(window);
            window->hide();
        }
    }

#if defined(Q_OS_APPLE)
    // Let Qt submit the native hide operations before blocking the GUI thread.
    QGuiApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    // Give WindowServer time to finish removing the window.
    QThread::msleep(100);
#endif
    return hidden;
}

void showWindows(const std::unordered_set<QWindow *> &windows)
{
    for (QWindow *window : windows)
    {
        window->show();
    }
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
bool isWayland()
{
    if (QGuiApplication::platformName().contains("wayland", Qt::CaseInsensitive))
    {
        return true;
    }

    if (!qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY"))
    {
        return true;
    }

    return QString::fromLocal8Bit(qgetenv("XDG_SESSION_TYPE")).compare(QStringLiteral("wayland"), Qt::CaseInsensitive) == 0;
}

QVariant unwrapDbusVariant(const QVariant &value)
{
    if (value.canConvert<QDBusVariant>())
    {
        return value.value<QDBusVariant>().variant();
    }
    return value;
}
#endif

} // namespace

#if defined(Q_OS_WIN)
bool openFolderAndSelectItem(const QString &filePath)
{
    struct scope {
        ~scope() { ::CoTaskMemFree(pidl); }
        PIDLIST_ABSOLUTE pidl = nullptr;
    } scope;

    SFGAOF flags;
    HRESULT result = ::SHParseDisplayName(filePath.toStdWString().c_str(), nullptr, &scope.pidl, 0, &flags);
    if (result != S_OK)
    {
        qWarning() << "SHParseDisplayName failed" << result << "file path" << filePath;
        return false;
    }

    result = ::SHOpenFolderAndSelectItems(scope.pidl, 0, nullptr, 0);
    if (result != S_OK)
    {
        qWarning() << "SHOpenFolderAndSelectItems failed" << result << "file path" << filePath;
        return false;
    }

    return true;
}
#endif

OSHelper::OSHelper(QObject *parent) : QObject(parent)
{

}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
void OSHelper::resetScreenshotPortalResponse()
{
    m_screenshotPortalResponseReceived = false;
    m_screenshotPortalResponse = 1;
    m_screenshotPortalResults.clear();
}

void OSHelper::handleScreenshotPortalResponse(uint responseCode, const QVariantMap &responseResults)
{
    m_screenshotPortalResponseReceived = true;
    m_screenshotPortalResponse = responseCode;
    m_screenshotPortalResults = responseResults;
    emit screenshotPortalResponseReceived();
}

QImage OSHelper::screenshotPortal()
{
    if (m_screenshotPortalInProgress)
    {
        qWarning() << "XDG screenshot portal request is already in progress";
        return QImage();
    }

    m_screenshotPortalInProgress = true;
    const auto resetInProgress = sg::make_scope_guard([this]() {
        m_screenshotPortalInProgress = false;
    });

    QDBusConnection sessionBus = QDBusConnection::sessionBus();
    QDBusInterface portal(
        QStringLiteral("org.freedesktop.portal.Desktop"),
        QStringLiteral("/org/freedesktop/portal/desktop"),
        QStringLiteral("org.freedesktop.portal.Screenshot"),
        sessionBus);
    if (!portal.isValid())
    {
        qWarning() << "XDG screenshot portal is unavailable:" << sessionBus.lastError().message();
        return QImage();
    }

    resetScreenshotPortalResponse();

    const QString handleToken = QStringLiteral("monero_gui_%1_%2")
        .arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'))
        .arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'));
    QString sender = sessionBus.baseService();
    if (sender.startsWith(QLatin1Char(':')))
    {
        sender.remove(0, 1);
    }
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    if (sender.isEmpty())
    {
        qWarning() << "XDG screenshot portal cannot determine DBus sender name";
        return QImage();
    }

    QString requestPath = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, handleToken);
    if (!sessionBus.connect(
            QStringLiteral("org.freedesktop.portal.Desktop"),
            requestPath,
            QStringLiteral("org.freedesktop.portal.Request"),
            QStringLiteral("Response"),
            this,
            SLOT(handleScreenshotPortalResponse(uint,QVariantMap))))
    {
        qWarning() << "Failed to connect to XDG screenshot portal response";
        return QImage();
    }

    const auto disconnectRequest = sg::make_scope_guard([this, sessionBus, &requestPath]() mutable {
        sessionBus.disconnect(
            QStringLiteral("org.freedesktop.portal.Desktop"),
            requestPath,
            QStringLiteral("org.freedesktop.portal.Request"),
            QStringLiteral("Response"),
            this,
            SLOT(handleScreenshotPortalResponse(uint,QVariantMap)));
    });

    QVariantMap options;
    options.insert(QStringLiteral("interactive"), true);
    options.insert(QStringLiteral("modal"), true);
    options.insert(QStringLiteral("handle_token"), handleToken);

    QDBusPendingReply<QDBusObjectPath> reply = portal.asyncCallWithArgumentList(
        QStringLiteral("Screenshot"),
        QVariantList{QString(), options});
    reply.waitForFinished();
    if (reply.isError())
    {
        qWarning() << "XDG screenshot portal request failed:" << reply.error().message();
        return QImage();
    }

    const QString returnedRequestPath = reply.value().path();
    if (returnedRequestPath != requestPath)
    {
        sessionBus.disconnect(
            QStringLiteral("org.freedesktop.portal.Desktop"),
            requestPath,
            QStringLiteral("org.freedesktop.portal.Request"),
            QStringLiteral("Response"),
            this,
            SLOT(handleScreenshotPortalResponse(uint,QVariantMap)));

        requestPath = returnedRequestPath;
        if (!sessionBus.connect(
                QStringLiteral("org.freedesktop.portal.Desktop"),
                requestPath,
                QStringLiteral("org.freedesktop.portal.Request"),
                QStringLiteral("Response"),
                this,
                SLOT(handleScreenshotPortalResponse(uint,QVariantMap))))
        {
            qWarning() << "Failed to connect to XDG screenshot portal response";
            return QImage();
        }
    }

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(this, SIGNAL(screenshotPortalResponseReceived()), &loop, SLOT(quit()));
    QObject::connect(&timer, SIGNAL(timeout()), &loop, SLOT(quit()));
    timer.start(60000);

    if (!m_screenshotPortalResponseReceived)
    {
        loop.exec();
    }

    if (!m_screenshotPortalResponseReceived)
    {
        sessionBus.asyncCall(QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.portal.Desktop"),
            requestPath,
            QStringLiteral("org.freedesktop.portal.Request"),
            QStringLiteral("Close")));
        qWarning() << "Timed out waiting for XDG screenshot portal response";
        return QImage();
    }
    if (m_screenshotPortalResponse != 0)
    {
        qWarning() << "XDG screenshot portal request was not approved:" << m_screenshotPortalResponse;
        return QImage();
    }

    const QVariant uriValue = unwrapDbusVariant(m_screenshotPortalResults.value(QStringLiteral("uri")));
    const QUrl uri(uriValue.toString());
    if (!uri.isLocalFile())
    {
        qWarning() << "XDG screenshot portal returned an unsupported URI:" << uri;
        return QImage();
    }

    const QString imagePath = uri.toLocalFile();
    QImage image(imagePath);
    QFile::remove(imagePath);
    if (image.isNull())
    {
        qWarning() << "Failed to load XDG screenshot portal image:" << uri;
    }
    return image;
}
#endif

QImage OSHelper::screenshot()
{
    const std::unordered_set<QWindow *> hidden = hideVisibleWindows();
    const auto unhide = sg::make_scope_guard([&hidden]() {
        showWindows(hidden);
    });

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    if (isWayland())
    {
        return screenshotPortal();
    }
#endif

    return QGuiApplication::primaryScreen()->grabWindow(0).toImage();
}

void OSHelper::createDesktopEntry() const
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    registerXdgMime();
#endif
}

QString OSHelper::downloadLocation() const
{
    return QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
}

QList<QString> OSHelper::grabQrCodesFromScreen()
{
    QList<QString> codes;

    try
    {
        const QImage image = screenshot();
        if (image.isNull())
        {
            return codes;
        }

        const std::vector<std::string> decoded = QrDecoder().decode(image);
        std::for_each(decoded.begin(), decoded.end(), [&codes](const std::string &code) {
            codes.push_back(QString::fromStdString(code));
        });
    }
    catch (const std::exception &e)
    {
        qWarning() << "QR screen capture: decoder exception:" << e.what();
    }

    return codes;
}

bool OSHelper::openFile(const QString &filePath) const
{
    QString canonicalFilePath = QFileInfo(filePath).canonicalFilePath();
    QUrl url = QUrl::fromLocalFile(canonicalFilePath);
    if (!url.isValid())
    {
        qWarning() << "Malformed file path" << canonicalFilePath << url.errorString();
        return false;
    }
    return QDesktopServices::openUrl(url);
}

bool OSHelper::openContainingFolder(const QString &filePath) const
{
    QString canonicalFilePath = QFileInfo(filePath).canonicalFilePath();
#if defined(Q_OS_WIN)
    if (openFolderAndSelectItem(QDir::toNativeSeparators(canonicalFilePath)))
    {
        return true;
    }
#elif defined(Q_OS_APPLE)
    if (MacOSHelper::openFolderAndSelectItem(QUrl::fromLocalFile(canonicalFilePath)))
    {
        return true;
    }
#endif

    QUrl url = QUrl::fromLocalFile(QFileInfo(filePath).canonicalPath());
    if (!url.isValid())
    {
        qWarning() << "Malformed file path" << canonicalFilePath << url.errorString();
        return false;
    }
    return QDesktopServices::openUrl(url);
}

QString OSHelper::openSaveFileDialog(const QString &title, const QString &folder, const QString &filename) const
{
    const QString hint = (folder.isEmpty() ? "" : folder + QDir::separator()) + filename;
    return QFileDialog::getSaveFileName(nullptr, title, hint);
}

bool OSHelper::isCapsLock() const
{
#if defined(Q_OS_WIN)
    return (GetKeyState(VK_CAPITAL) & 0x0001) != 0;
#elif defined(Q_OS_APPLE)
    return MacOSHelper::isCapsLock();
#else
    return false;
#endif
}

// Price history of the Swaps page: ~/Monero/xmr-wallet-plus/precios-swaps.csv
QString OSHelper::swapsLogPath() const
{
    return QDir::homePath() + "/Monero/xmr-wallet-plus/precios-swaps.csv";
}

// Appends lines to a CSV file, creating its folder and writing the header first when the file is new.
bool OSHelper::appendCsv(const QString &path, const QString &header, const QString &lines) const
{
    QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath()))
    {
        qWarning() << "appendCsv: cannot create" << info.absolutePath();
        return false;
    }
    const bool isNew = !info.exists() || info.size() == 0;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
    {
        qWarning() << "appendCsv: cannot open" << path;
        return false;
    }
    if (isNew)
        file.write(header.toUtf8() + "\n");
    file.write(lines.toUtf8());
    return true;
}

// Whole text file, or "" when it does not exist (Trading data price series).
QString OSHelper::readTextFile(const QString &path) const
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    return QString::fromUtf8(file.readAll());
}

// Replaces a text file (written to a temporary file first, so a crash never leaves half a file).
bool OSHelper::writeTextFile(const QString &path, const QString &text) const
{
    QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath()))
    {
        qWarning() << "writeTextFile: cannot create" << info.absolutePath();
        return false;
    }
    const QString tmp = path + ".tmp";
    QFile file(tmp);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
    {
        qWarning() << "writeTextFile: cannot open" << tmp;
        return false;
    }
    file.write(text.toUtf8());
    file.close();
    QFile::remove(path);
    return QFile::rename(tmp, path);
}

void OSHelper::setMenuBarItem(bool visible, const QString &title, const QStringList &lines, const QString &openLabel)
{
#ifdef Q_OS_MACOS
    static const QImage icon = QImage(":/images/logos/menubar-icon.png");
    MacOSHelper::setStatusItem(visible, title, lines, openLabel, icon, [this] { emit menuBarOpenRequested(); });
#else
    Q_UNUSED(visible);
    Q_UNUSED(title);
    Q_UNUSED(lines);
    Q_UNUSED(openLabel);
#endif
}

void OSHelper::pinToDesktop(QObject *window)
{
#ifdef Q_OS_MACOS
    MacOSHelper::pinToDesktop(qobject_cast<QWindow *>(window));
#else
    Q_UNUSED(window);
#endif
}

// System notification (price alerts). macOS only: native (app icon), osascript as fallback; elsewhere it is a no-op.
void OSHelper::notify(const QString &title, const QString &message) const
{
#ifdef Q_OS_MACOS
    if (MacOSHelper::notify(title, message))
        return;
    auto quote = [](QString s) { return "\"" + s.replace("\\", "\\\\").replace("\"", "\\\"") + "\""; };
    QProcess::startDetached("/usr/bin/osascript",
        {"-e", "display notification " + quote(message) + " with title " + quote(title) + " sound name \"Glass\""});
#else
    Q_UNUSED(title);
    Q_UNUSED(message);
#endif
}

// Opens a folder itself in Finder / Explorer (creating it if needed).
bool OSHelper::openFolder(const QString &dirPath) const
{
    QDir().mkpath(dirPath);
    QUrl url = QUrl::fromLocalFile(QDir(dirPath).absolutePath());
    if (!url.isValid())
    {
        qWarning() << "Malformed folder path" << dirPath;
        return false;
    }
    return QDesktopServices::openUrl(url);
}

void OSHelper::armShutdownWatchdog(int seconds) const
{
    // closing waits for requests in flight (wallet refresh, prices, Nym lookups), which through
    // the mixnet can take long; after this many seconds the process ends anyway
    std::thread([seconds]() {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        qWarning() << "Shutdown took longer than" << seconds << "s, exiting now";
        std::fflush(nullptr);
        std::_Exit(0);
    }).detach();
}



QString OSHelper::temporaryPath() const
{
    return QDir::tempPath();
}

namespace {

// "host:port" -> (host, port)
std::pair<QString, quint16> splitHostPort(const QString &address, quint16 fallbackPort)
{
    const int colon = address.lastIndexOf(':');
    if (colon <= 0)
        return {address, fallbackPort};
    bool ok = false;
    const quint16 port = address.mid(colon + 1).toUShort(&ok);
    return {address.left(colon), ok ? port : fallbackPort};
}

using connection_probe::HttpResult;
using connection_probe::httpRequest;

// Monero P2P ping (the same COMMAND_PING monerod sends to check a peer) through the proxy
QJsonObject moneroPing(const QNetworkProxy &proxy, const QString &host, quint16 port, int timeoutMs)
{
    QJsonObject o{{"host", host}, {"ok", false}};
    QElapsedTimer timer;
    timer.start();
    QTcpSocket socket;
    socket.setProxy(proxy);
    socket.connectToHost(host, port);
    if (!socket.waitForConnected(timeoutMs))
    {
        o["error"] = socket.errorString();
        return o;
    }
    o["connectMs"] = timer.elapsed();
    // levin header (33 bytes, little endian) + empty portable-storage section
    const QByteArray body = QByteArray::fromHex("01110101010102010100");
    QByteArray packet;
    const auto put = [&packet](quint64 v, int bytes) { for (int i = 0; i < bytes; ++i) packet.append(char((v >> (8 * i)) & 0xff)); };
    put(0x0101010101012101ULL, 8); // signature
    put(body.size(), 8);          // body size
    put(1, 1);                    // expects an answer
    put(1003, 4);                 // COMMAND_PING
    put(0, 4);                    // return code
    put(1, 4);                    // request
    put(1, 4);                    // protocol version
    packet += body;
    const qint64 sent = timer.elapsed();
    socket.write(packet);
    QByteArray answer;
    while (timer.elapsed() < timeoutMs && answer.size() < 33 + 8)
    {
        if (!socket.waitForReadyRead(std::max<qint64>(1, timeoutMs - timer.elapsed())))
            break;
        answer += socket.readAll();
    }
    if (answer.size() >= 33 && answer.startsWith(packet.left(8)))
    {
        o["ok"] = true;
        o["pingMs"] = timer.elapsed() - sent;
    }
    else
        o["error"] = answer.isEmpty() ? (socket.state() == QAbstractSocket::ConnectedState ? QString("no answer") : socket.errorString())
                                      : QString("unexpected answer");
    return o;
}

} // namespace

quint64 OSHelper::keepCallback(const QJSValue &callback)
{
    const quint64 id = ++m_callbackSeq;
    m_callbacks.insert(id, callback);
    return id;
}

void OSHelper::cancelConnectionTest()
{
    if (m_connectionTestCancellation) m_connectionTestCancellation->store(true);
}

void OSHelper::nymVpnTest(const QString &socksAddress, const QString &daemonAddress, const QJSValue &callback, const QString &nodeSocks)
{
    cancelConnectionTest();
    auto cancellation = std::make_shared<std::atomic<bool>>(false);
    m_connectionTestCancellation = cancellation;
    // only one test runs at a time: the callback of the previous one is no longer needed
    m_callbacks.remove(m_connectionTestCallback);
    const quint64 callbackId = keepCallback(callback);
    m_connectionTestCallback = callbackId;
    // the worker thread never touches the QJSValue (copying it off the main thread corrupted the
    // JS engine's storage and crashed the app): it posts the JSON and the id back to the main thread
    QThread *thread = QThread::create([this, socksAddress, daemonAddress, nodeSocks, callbackId, cancellation]() {
        const auto cancelled = [cancellation] { return cancellation->load(); };
        const auto report = [this, callbackId, cancellation](const QJsonObject &o) {
            if (cancellation->load()) return;
            const QString json = QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
            const bool last = o.value("key").toString() == "done";
            QMetaObject::invokeMethod(this, [this, callbackId, json, last, cancellation]() {
                if (cancellation->load()) return;
                QJSValue cb = m_callbacks.value(callbackId);
                if (last)
                    m_callbacks.remove(callbackId);
                if (cb.isCallable())
                    cb.call(QJSValueList({json}));
            }, Qt::QueuedConnection);
        };
        const auto socks = splitHostPort(socksAddress, 1080);
        const QNetworkProxy proxy = socksAddress.isEmpty() ? QNetworkProxy(QNetworkProxy::NoProxy)
                                                           : QNetworkProxy(QNetworkProxy::Socks5Proxy, socks.first, socks.second);

        // 1. the local SOCKS5 proxy answers (none: direct connection)
        if (socksAddress.isEmpty())
            report({{"key", "socks"}, {"ok", true}, {"direct", true}});
        else
        {
            QElapsedTimer t;
            t.start();
            QTcpSocket s;
            s.setProxy(QNetworkProxy::NoProxy);
            s.connectToHost(socks.first, socks.second);
            const bool ok = s.waitForConnected(3000);
            report({{"key", "socks"}, {"ok", ok}, {"ms", t.elapsed()}, {"error", ok ? QString() : s.errorString()}});
            if (!ok)
            {
                report({{"key", "done"}});
                return;
            }
        }

        if (cancelled()) return;
        // 2. public IP seen from outside (through the proxy)
        if (QSslSocket::supportsSsl())
        {
            QJsonObject ip{{"key", "ip"}, {"ok", false}};
            // one provider after another: several of them refuse Tor exits (ipinfo.io answers 403)
            struct IpService { const char *host, *path, *ipKey; };
            const IpService services[] = {
                {"ipwho.is", "/", "ip"},
                {"ipinfo.io", "/json", "ip"},
                {"check.torproject.org", "/api/ip", "IP"},
                {"api.ipify.org", "/?format=json", "ip"},
            };
            QStringList errors;
            for (const IpService &svc : services)
            {
                if (cancelled()) return;
                const HttpResult r = httpRequest(proxy, true, svc.host, 443, "GET", svc.path, QByteArray(), 30000, true, cancelled);
                const QJsonObject k = QJsonDocument::fromJson(r.body).object();
                const QString addr = k[svc.ipKey].toString();
                if (r.ok && !addr.isEmpty())
                {
                    ip["ok"] = true;
                    ip["ip"] = addr;
                    QString place = QStringList({k["city"].toString(), k["country"].toString()}).filter(QRegularExpression(".")).join(", ");
                    if (k.contains("IsTor"))
                        place = k["IsTor"].toBool() ? QString("Tor") : QString();
                    ip["place"] = place;
                    ip["source"] = QString(svc.host);
                    break;
                }
                errors << QString("%1: %2").arg(svc.host, r.error.isEmpty() ? QString("unexpected answer") : r.error);
            }
            if (!ip["ok"].toBool())
                ip["error"] = errors.join(" · ");
            report(ip);
        }
        else
            report({{"key", "ip"}, {"ok", false}, {"error", QString("TLS not available")}});

        if (cancelled()) return;
        // 3. web latency: three small HTTPS requests through the mixnet (connect + TLS + answer each)
        if (!QSslSocket::supportsSsl())
        {
            report({{"key", "latency"}, {"ok", false}, {"error", QString("TLS not available")}});
            report({{"key", "speed"}, {"ok", false}, {"error", QString("TLS not available")}});
        }
        else
        {
            QJsonArray times;
            int failed = 0;
            QString error;
            for (int i = 0; i < 3; ++i)
            {
                if (cancelled()) return;
                const HttpResult r = httpRequest(proxy, true, "speed.cloudflare.com", 443, "GET", "/__down?bytes=0", QByteArray(), 30000, false, cancelled);
                if (r.ok)
                    times.append(r.totalMs);
                else
                {
                    ++failed;
                    error = r.error;
                }
            }
            report({{"key", "latency"}, {"ok", !times.isEmpty()}, {"times", times}, {"failed", failed}, {"error", error}});
        }

        if (cancelled()) return;
        // 4. Bounded sample, measured end-to-end (including connection setup).
        if (QSslSocket::supportsSsl())
        {
            const qint64 requestedBytes = 1000000;
            const HttpResult r = httpRequest(proxy, true, "speed.cloudflare.com", 443, "GET", "/__down?bytes=1000000", QByteArray(), 240000, false, cancelled);
            const bool validResponse = r.status >= 200 && r.status < 300;
            const qint64 bytes = validResponse ? r.bodyBytes : 0;
            const bool complete = r.ok && bytes == requestedBytes;
            report({{"key", "speed"}, {"ok", complete}, {"bytes", bytes}, {"requestedBytes", requestedBytes},
                    {"partial", !complete && bytes > 0}, {"httpStatus", r.status}, {"ms", r.totalMs},
                    {"kBps", double(bytes) / 1000.0 * 1000.0 / double(std::max<qint64>(1, r.totalMs))},
                    {"error", r.error.isEmpty() && !complete ? QString("unexpected download size") : r.error}});
        }

        if (cancelled()) return;
        // 5. Monero P2P through the mixnet: ping two seed nodes on port 18080 sequentially
        {
            // Official Monero seed peers. The former two test endpoints no longer
            // answered COMMAND_PING even without a proxy (October 2026).
            const QStringList seeds({"192.99.8.110", "37.187.74.171"});
            QList<QJsonObject> results;
            for (const QString &seed : seeds) {
                if (cancelled()) return;
                results.append(moneroPing(proxy, seed, 18080, 45000));
            }
            QJsonArray peers;
            int ok = 0;
            for (const QJsonObject &o : results)
            {
                peers.append(o);
                if (o["ok"].toBool())
                    ++ok;
            }
            report({{"key", "p2p"}, {"ok", ok > 0}, {"reached", ok}, {"total", int(seeds.size())}, {"peers", peers}});
        }

        if (cancelled()) return;
        // 6. the node: the local one directly, a remote one through nodeSocks (https:// or :443 = TLS);
        //    no address = this network does not carry the node
        if (!daemonAddress.trimmed().isEmpty())
        {
            QString target = daemonAddress.trimmed();
            bool nodeTls = false;
            if (target.startsWith("https://")) { nodeTls = true; target = target.mid(8); }
            else if (target.startsWith("http://")) target = target.mid(7);
            target = target.section('/', 0, 0);
            const auto daemon = splitHostPort(target, 18081);
            if (daemon.second == 443) nodeTls = true;
            const QString host = daemon.first == "localhost" ? QString("127.0.0.1") : daemon.first;
            const auto ns = splitHostPort(nodeSocks, 1080);
            const QNetworkProxy nodeProxy = nodeSocks.isEmpty() ? QNetworkProxy(QNetworkProxy::NoProxy)
                                                                : QNetworkProxy(QNetworkProxy::Socks5Proxy, ns.first, ns.second);
            const int nodeTimeout = nodeSocks.isEmpty() ? 5000 : 60000;
            const HttpResult info = httpRequest(nodeProxy, nodeTls, host, daemon.second,
                                                "POST", "/get_info", "{}", nodeTimeout, true, cancelled);
            QJsonObject o{{"key", "node"}, {"ok", info.ok}};
            if (!info.ok)
                o["error"] = info.error;
            else
            {
                const QJsonObject j = QJsonDocument::fromJson(info.body).object();
                for (const char *k : {"height", "target_height", "outgoing_connections_count", "incoming_connections_count", "synchronized", "busy_syncing"})
                    o[k] = j[k];
                // remote nodes keep get_connections restricted: only asked of the local node
                const HttpResult conns = nodeSocks.isEmpty()
                    ? httpRequest(nodeProxy, nodeTls, host, daemon.second, "POST", "/json_rpc",
                                  "{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"method\":\"get_connections\"}", 5000, true, cancelled)
                    : HttpResult{};
                if (conns.ok)
                {
                    QJsonObject states;
                    double downloadKBps = 0;
                    for (const QJsonValue &c : QJsonDocument::fromJson(conns.body).object()["result"].toObject()["connections"].toArray())
                    {
                        downloadKBps += c.toObject()["current_download"].toDouble();
                        const QString state = c.toObject()["state"].toString();
                        states[state] = states[state].toInt() + 1;
                    }
                    o["states"] = states;
                    o["downloadKBps"] = downloadKBps;
                }
            }
            report(o);
        }
        report({{"key", "done"}});
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void OSHelper::nodeRpc(const QString &address, const QString &socksAddress, const QString &path,
                       const QString &body, int timeoutMs, const QJSValue &callback)
{
    const quint64 callbackId = keepCallback(callback);
    QThread *thread = QThread::create([this, address, socksAddress, path, body, timeoutMs, callbackId]() {
        QString target = address.trimmed();
        bool tls = false;
        if (target.startsWith("https://"))
        {
            tls = true;
            target = target.mid(8);
        }
        else if (target.startsWith("http://"))
            target = target.mid(7);
        target = target.section('/', 0, 0);
        const auto hostPort = splitHostPort(target, 18081);
        if (hostPort.second == 443)
            tls = true;
        const auto socks = splitHostPort(socksAddress, 1080);
        const QNetworkProxy proxy = socksAddress.isEmpty() ? QNetworkProxy(QNetworkProxy::NoProxy)
                                                           : QNetworkProxy(QNetworkProxy::Socks5Proxy, socks.first, socks.second);
        const QString host = hostPort.first == "localhost" ? QString("127.0.0.1") : hostPort.first;
        HttpResult r;
        if (tls && !QSslSocket::supportsSsl())
            r.error = "TLS not available";
        else
            r = httpRequest(proxy, tls, host, hostPort.second, body.isEmpty() ? "GET" : "POST", path.toUtf8(), body.toUtf8(), timeoutMs, true);
        const bool ok = r.ok;
        const qint64 ms = r.totalMs;
        const QString answer = QString::fromUtf8(r.body);
        const QString error = r.error;
        QMetaObject::invokeMethod(this, [this, callbackId, ok, ms, answer, error]() {
            QJSValue cb = m_callbacks.take(callbackId);
            if (cb.isCallable())
                cb.call(QJSValueList({ok, double(ms), answer, error}));
        }, Qt::QueuedConnection);
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

QVariantMap OSHelper::filePermissions(const QString &path) const
{
    QVariantMap m;
    const QFileInfo info(path);
    m["exists"] = info.exists();
    if (!info.exists())
        return m;
    const QFileDevice::Permissions p = info.permissions();
    const int mode = ((p & QFileDevice::ReadOwner) ? 0400 : 0) | ((p & QFileDevice::WriteOwner) ? 0200 : 0) | ((p & QFileDevice::ExeOwner) ? 0100 : 0)
                   | ((p & QFileDevice::ReadGroup) ? 040 : 0) | ((p & QFileDevice::WriteGroup) ? 020 : 0) | ((p & QFileDevice::ExeGroup) ? 010 : 0)
                   | ((p & QFileDevice::ReadOther) ? 04 : 0) | ((p & QFileDevice::WriteOther) ? 02 : 0) | ((p & QFileDevice::ExeOther) ? 01 : 0);
    m["isDir"] = info.isDir();
    m["mode"] = QString::number(mode, 8);
    m["groupOrOthers"] = (mode & 077) != 0;
    m["size"] = double(info.size());
    m["modified"] = info.lastModified();
    return m;
}

bool OSHelper::restrictPermissions(const QString &path) const
{
    const QFileInfo info(path);
    if (!info.exists())
        return false;
    QFileDevice::Permissions p = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser;
    if (info.isDir())
        p |= QFileDevice::ExeOwner | QFileDevice::ExeUser;
    return QFile::setPermissions(path, p);
}

QString OSHelper::backupFile(const QString &path, const QString &folder) const
{
    const QFileInfo info(path);
    if (!info.isFile() || folder.isEmpty())
        return QString();
    QString dir = folder;
    if (dir.startsWith("file://"))
        dir = QUrl(dir).toLocalFile();
    const QString name = info.fileName();
    const int dot = name.lastIndexOf('.');
    const QString base = dot > 0 ? name.left(dot) : name;
    const QString ext = dot > 0 ? name.mid(dot) : QString();
    const QString target = QDir(dir).filePath(base + "-" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmm") + ext);
    if (QFile::exists(target) || !QFile::copy(path, target))
        return QString();
    QFile::setPermissions(target, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser);
    return target;
}

QVariantMap OSHelper::backupWallet(const QString &walletPath, const QString &folder) const
{
    QVariantMap result;
    result["ok"] = false;
    const QFileInfo keys(walletPath + ".keys");
    if (!keys.isFile() || folder.isEmpty())
        return result;
    QString dir = folder;
    if (dir.startsWith("file://"))
        dir = QUrl(dir).toLocalFile();
    const QString name = QFileInfo(walletPath).fileName();
    const QString target = QDir(dir).filePath("xmr_" + name);
    if (!QDir().mkpath(target))
        return result;
    QFile::setPermissions(target, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                                  | QFileDevice::ReadUser | QFileDevice::WriteUser | QFileDevice::ExeUser);

    // same names as the originals, so the wallet opens straight from the backup folder (no .address.txt: plain text)
    QStringList copied;
    for (const QString &suffix : {QString(".keys"), QString(), QString("_notes")}) {
        const QString source = walletPath + suffix;
        if (!QFileInfo(source).isFile())
            continue;
        const QString dest = QDir(target).filePath(name + suffix);
        // the wallet is already open from this folder: never delete it to copy it onto itself
        if (QFileInfo(source).canonicalFilePath() == QFileInfo(dest).canonicalFilePath()) {
            result["error"] = "same";
            return result;
        }
        if (QFile::exists(dest))
            QFile::remove(dest);
        if (!QFile::copy(source, dest))
            return result;
        QFile::setPermissions(dest, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser);
        copied.append(name + suffix);
    }
    // the wallet's seed accounts (wallets_passphrase/<name>.cuenta-N with cache and notes) go with it
    const QDir accounts(QFileInfo(walletPath).absolutePath() + "/wallets_passphrase");
    const QStringList accountFiles = accounts.entryList({name + ".cuenta-*"}, QDir::Files);
    if (!accountFiles.isEmpty()) {
        const QString accountsTarget = QDir(target).filePath("wallets_passphrase");
        QDir().mkpath(accountsTarget);
        QFile::setPermissions(accountsTarget, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                                              | QFileDevice::ReadUser | QFileDevice::WriteUser | QFileDevice::ExeUser);
        for (const QString &file : accountFiles) {
            const QString dest = QDir(accountsTarget).filePath(file);
            if (QFileInfo(accounts.filePath(file)).canonicalFilePath() == QFileInfo(dest).canonicalFilePath())
                continue;
            if (QFile::exists(dest))
                QFile::remove(dest);
            if (!QFile::copy(accounts.filePath(file), dest))
                return result;
            QFile::setPermissions(dest, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser);
            copied.append("wallets_passphrase/" + file);
        }
    }
    result["ok"] = true;
    result["dir"] = target;
    result["files"] = copied;
    return result;
}

QVariantList OSHelper::removableVolumes() const
{
    QVariantList list;
    const QString home = QDir::homePath();
    for (const QStorageInfo &volume : QStorageInfo::mountedVolumes()) {
        if (!volume.isValid() || !volume.isReady() || volume.isRoot() || volume.isReadOnly())
            continue;
        const QString root = volume.rootPath();
        if (home.startsWith(root + "/"))
            continue;
#if defined(Q_OS_APPLE)
        if (!root.startsWith("/Volumes/"))
            continue;
#elif defined(Q_OS_WIN)
        if (QDir(root) == QDir(QDir::rootPath()))
            continue;
#else
        if (!root.startsWith("/media/") && !root.startsWith("/run/media/") && !root.startsWith("/mnt/"))
            continue;
#endif
        QVariantMap v;
        v["root"] = root;
        v["name"] = volume.displayName().isEmpty() ? QFileInfo(root).fileName() : volume.displayName();
        v["free"] = double(volume.bytesAvailable());
        v["total"] = double(volume.bytesTotal());
        list.append(v);
    }
    return list;
}

QVariantList OSHelper::removableWallets() const
{
    QVariantList list;
    for (const QVariant &v : removableVolumes()) {
        const QVariantMap volume = v.toMap();
        const QString xmr = QDir(volume["root"].toString()).filePath("XMR");
        if (!QFileInfo(xmr).isDir())
            continue;
        // XMR/*.keys and XMR/<folder>/*.keys (the backups are XMR/xmr_<name>/<name>.keys)
        QStringList keysFiles;
        QDirIterator top(xmr, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot);
        while (top.hasNext()) {
            const QFileInfo info(top.next());
            if (info.isFile() && info.suffix() == "keys")
                keysFiles << info.filePath();
            else if (info.isDir() && !info.fileName().startsWith('.')) {
                QDirIterator sub(info.filePath(), {"*.keys"}, QDir::Files);
                while (sub.hasNext())
                    keysFiles << sub.next();
            }
        }
        for (const QString &keys : keysFiles) {
            const QFileInfo info(keys);
            if (info.fileName().startsWith("._"))    // macOS metadata files on FAT/exFAT drives
                continue;
            const QString wallet = info.path() + "/" + info.completeBaseName();
            const auto networkTypeAndAddress = getNetworkTypeAndAddressFromFile(wallet);
            QVariantMap w;
            w["path"] = QDir::toNativeSeparators(wallet);
            w["fileName"] = info.completeBaseName();
            w["volume"] = volume["name"];
            w["modified"] = double(info.lastModified().toSecsSinceEpoch());
            w["networktype"] = int(networkTypeAndAddress.first);
            w["address"] = networkTypeAndAddress.second;
            list.append(w);
        }
    }
    return list;
}

QStringList OSHelper::resourceImages(const QString &folder) const
{
    QStringList urls;
    const QDir dir(QStringLiteral(":/") + folder);
    const QStringList files = dir.entryList({"*.jpg", "*.jpeg", "*.png", "*.JPG", "*.JPEG", "*.PNG"},
                                            QDir::Files, QDir::Name | QDir::IgnoreCase);
    for (const QString &file : files)
        urls << QStringLiteral("qrc:/") + folder + QStringLiteral("/") + file;
    return urls;
}

bool OSHelper::isWritableDirectory(const QString &path) const
{
    const QFileInfo info(path);
    return info.exists() && info.isDir() && info.isWritable();
}

QString OSHelper::randomPassword(int numBytes) const
{
    numBytes = qBound(16, numBytes, 128);

    QByteArray buf(numBytes, Qt::Uninitialized);
    auto *rng = QRandomGenerator::system();
    for (int i = 0; i < numBytes; ++i)
        buf[i] = char(rng->generate() & 0xFF);

    return QString::fromLatin1(buf.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

bool OSHelper::installed() const
{
#ifdef Q_OS_WIN
    static constexpr const wchar_t installKey[] =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Monero GUI Wallet_is1";
    static constexpr const wchar_t installValue[] = L"InstallLocation";

    DWORD size;
    LSTATUS status =
        ::RegGetValueW(HKEY_LOCAL_MACHINE, installKey, installValue, RRF_RT_REG_SZ, nullptr, nullptr, &size);
    if (status == ERROR_FILE_NOT_FOUND)
    {
        return false;
    }
    if (status != ERROR_SUCCESS)
    {
        qCritical() << "RegGetValueW failed (get size)" << status;
        return false;
    }

    std::wstring installLocation;
    installLocation.resize(size / sizeof(std::wstring::value_type));
    size = installLocation.size() * sizeof(std::wstring::value_type);
    status = ::RegGetValueW(
        HKEY_LOCAL_MACHINE,
        installKey,
        installValue,
        RRF_RT_REG_SZ,
        nullptr,
        &installLocation[0],
        &size);
    if (status != ERROR_SUCCESS)
    {
        qCritical() << "RegGetValueW Failed (read)" << status;
        return false;
    }

    const QDir installDir(QString(reinterpret_cast<const QChar *>(&installLocation[0])));
    return installDir == QDir(QCoreApplication::applicationDirPath());
#else
    return false;
#endif
}

std::pair<quint8, QString> OSHelper::getNetworkTypeAndAddressFromFile(const QString &wallet)
{
    quint8 networkType = NetworkType::MAINNET;
    QString address = QString("");
    // attempt to retreive wallet address
    if(QFile::exists(wallet + ".address.txt")){
        QFile file(wallet + ".address.txt");
        if (!file.open(QFile::ReadOnly | QFile::Text))
            return std::make_pair(networkType, address);
        QString _address = QString(file.readAll());
        if(!_address.isEmpty()){
            address = _address;
            if(address.startsWith("5") || address.startsWith("7")){
                networkType = NetworkType::STAGENET;
            } else if(address.startsWith("9") || address.startsWith("A")){
                networkType = NetworkType::TESTNET;
            }
        }

        file.close();
    }
    return std::make_pair(networkType, address);
}

quint8 OSHelper::getNetworkTypeFromFile(const QString &keysPath, quint8 fallbackNetworkType) const
{
    QString walletPath = keysPath;
    if(keysPath.endsWith(".keys")){
        walletPath = keysPath.mid(0,keysPath.length()-5);
    }
    const auto networkTypeAndAddress = getNetworkTypeAndAddressFromFile(walletPath);
    return networkTypeAndAddress.second.isEmpty() ? fallbackNetworkType : networkTypeAndAddress.first;
}

int OSHelper::openSeedTemplate() const
{
    static const QTemporaryDir directory(QDir::tempPath() + "/monero-seed-template-XXXXXX");
    if (!directory.isValid())
    {
        qWarning() << "Failed to create seed template directory" << directory.errorString();
        return -2;
    }

    const QString path = directory.filePath("seed_template.pdf");
    if (!QFile::exists(path) && !QFile::copy(":/wizard/template.pdf", path))
    {
        qWarning() << "Failed to copy seed template";
        return -2;
    }

    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file))
    {
        qWarning() << "Failed to read seed template" << file.errorString();
        return -2;
    }
    if (hash.result().toHex() != seedTemplateHash)
    {
        qWarning() << "Seed template integrity check failed";
        return -1;
    }
    file.close();

    return openFile(path) ? 0 : -2;
}

// ---- offline GeoIP (DB-IP "IP to Country Lite", CC BY 4.0) ----

QString OSHelper::geoIpFile() const
{
    // a base downloaded with actualizar-geoip.sh wins (newer); else the one packaged in the app
    const QString user = QDir::homePath() + "/Monero/xmr-wallet-plus/geoip/dbip-country-lite.csv";
    if (QFileInfo::exists(user))
        return user;
#if defined(Q_OS_APPLE)
    return QCoreApplication::applicationDirPath() + "/../Resources/geoip/dbip-country-lite.csv";
#else
    return QCoreApplication::applicationDirPath() + "/geoip/dbip-country-lite.csv";
#endif
}

void OSHelper::loadGeoIp()
{
    m_geoIpLoading = true;
    m_geoIpLastTry = QDateTime::currentMSecsSinceEpoch();
    const QString path = geoIpFile();
    QThread *thread = QThread::create([this, path]() {
        auto r4 = std::make_shared<GeoRanges4>();
        auto r6 = std::make_shared<GeoRanges6>();
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            while (!file.atEnd()) {
                const QByteArray line = file.readLine().trimmed();
                const QList<QByteArray> f = line.split(',');
                if (f.size() < 3 || f[2].size() != 2)
                    continue;
                const quint16 cc = quint16((quint8(f[2][0]) << 8) | quint8(f[2][1]));
                QHostAddress a, b;
                if (!a.setAddress(QString::fromLatin1(f[0])) || !b.setAddress(QString::fromLatin1(f[1])))
                    continue;
                if (a.protocol() == QAbstractSocket::IPv4Protocol) {
                    const quint32 s4 = a.toIPv4Address(), e4 = b.toIPv4Address();
                    // the file is sorted: merge touching ranges of the same country
                    if (!r4->cc.empty() && r4->cc.back() == cc && r4->end.back() + 1 == s4) {
                        r4->end.back() = e4;
                        continue;
                    }
                    r4->start.push_back(s4); r4->end.push_back(e4); r4->cc.push_back(cc);
                } else {
                    const Q_IPV6ADDR x = a.toIPv6Address(), y = b.toIPv6Address();
                    quint64 s6 = 0, e6 = 0;
                    for (int i = 0; i < 8; ++i) { s6 = (s6 << 8) | x[i]; e6 = (e6 << 8) | y[i]; }
                    if (!r6->cc.empty() && r6->cc.back() == cc && (r6->end.back() == e6 || r6->end.back() + 1 == s6)) {
                        r6->end.back() = std::max(r6->end.back(), e6);
                        continue;
                    }
                    r6->start.push_back(s6); r6->end.push_back(e6); r6->cc.push_back(cc);
                }
            }
        }
        QMetaObject::invokeMethod(this, [this, r4, r6]() {
            m_geo4 = std::move(*r4);
            m_geo6 = std::move(*r6);
            m_geoIpLoading = false;
            m_geoIpReady = !m_geo4.cc.empty() || !m_geo6.cc.empty();
            qDebug() << "GeoIP ranges loaded:" << m_geo4.cc.size() << "IPv4," << m_geo6.cc.size() << "IPv6";
            emit geoIpReadyChanged();
        }, Qt::QueuedConnection);
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

QString OSHelper::ipCountry(const QString &ip)
{
    if (!m_geoIpReady) {
        // load on first use; when the file is missing, look again at most once a minute
        if (!m_geoIpLoading && QDateTime::currentMSecsSinceEpoch() - m_geoIpLastTry > 60000) {
            if (QFileInfo::exists(geoIpFile()))
                loadGeoIp();
            else
                m_geoIpLastTry = QDateTime::currentMSecsSinceEpoch();
        }
        return QString();
    }
    QHostAddress address;
    if (!address.setAddress(ip))
        return QString();
    // IPv4-mapped IPv6 (::ffff:a.b.c.d) as IPv4
    bool mapped = false;
    const quint32 mapped4 = address.toIPv4Address(&mapped);
    quint16 cc = 0;
    if (mapped) {
        auto it = std::upper_bound(m_geo4.start.begin(), m_geo4.start.end(), mapped4);
        if (it != m_geo4.start.begin()) {
            const size_t i = size_t(it - m_geo4.start.begin()) - 1;
            if (mapped4 <= m_geo4.end[i])
                cc = m_geo4.cc[i];
        }
    } else if (address.protocol() == QAbstractSocket::IPv6Protocol) {
        const Q_IPV6ADDR x = address.toIPv6Address();
        quint64 v = 0;
        for (int i = 0; i < 8; ++i) v = (v << 8) | x[i];
        auto it = std::upper_bound(m_geo6.start.begin(), m_geo6.start.end(), v);
        if (it != m_geo6.start.begin()) {
            const size_t i = size_t(it - m_geo6.start.begin()) - 1;
            if (v <= m_geo6.end[i])
                cc = m_geo6.cc[i];
        }
    }
    if (!cc)
        return QString();
    const char code[3] = { char(cc >> 8), char(cc & 0xff), 0 };
    return QString::fromLatin1(code);
}

namespace {

// MRL spy-node ban list: single IPv4 hosts and subnets, addresses in host order
struct BanList
{
    QSet<quint32> hosts;
    std::vector<std::pair<quint32, quint32>> subnets; // (network, mask)
    int entries = 0;
    QString title;
    bool contains(quint32 ip) const
    {
        if (hosts.contains(ip))
            return true;
        for (const auto &s : subnets)
            if ((ip & s.second) == s.first)
                return true;
        return false;
    }
};

BanList loadBanList(const QString &path)
{
    BanList b;
    QFile f(path);
    if (path.isEmpty() || !f.open(QIODevice::ReadOnly | QIODevice::Text))
        return b;
    while (!f.atEnd())
    {
        QString line = QString::fromLatin1(f.readLine());
        const int hash = line.indexOf('#');
        if (hash >= 0)
        {
            if (b.title.isEmpty() && hash == 0)
                b.title = line.mid(1).trimmed();
            line.truncate(hash);
        }
        line = line.trimmed();
        if (line.isEmpty())
            continue;
        const int slash = line.indexOf('/');
        const QHostAddress a(slash < 0 ? line : line.left(slash));
        if (a.protocol() != QAbstractSocket::IPv4Protocol)
            continue;
        const quint32 ip = a.toIPv4Address();
        if (slash < 0)
        {
            b.hosts.insert(ip);
            ++b.entries;
            continue;
        }
        bool ok = false;
        const int bits = line.mid(slash + 1).toInt(&ok);
        if (!ok || bits < 0 || bits > 32)
            continue;
        const quint32 mask = bits == 0 ? 0 : 0xffffffffu << (32 - bits);
        b.subnets.push_back({ip & mask, mask});
        ++b.entries;
    }
    return b;
}

// epee portable storage (the format of Monero's P2P messages), just what a handshake needs
enum : quint8 { PS_UINT64 = 5, PS_UINT32 = 6, PS_UINT16 = 7, PS_UINT8 = 8, PS_STRING = 10, PS_OBJECT = 12, PS_ARRAY = 0x80 };

void psLe(QByteArray &out, quint64 v, int bytes)
{
    for (int i = 0; i < bytes; ++i, v >>= 8)
        out.append(char(v & 0xff));
}

void psVarint(QByteArray &out, quint64 v)
{
    if (v <= 63)
        psLe(out, v << 2, 1);
    else if (v <= 16383)
        psLe(out, (v << 2) | 1, 2);
    else if (v <= 1073741823)
        psLe(out, (v << 2) | 2, 4);
    else
        psLe(out, (v << 2) | 3, 8);
}

void psName(QByteArray &out, const char *name, quint8 type)
{
    out.append(char(qstrlen(name)));
    out.append(name);
    out.append(char(type));
}

void psUint(QByteArray &out, const char *name, quint8 type, quint64 v)
{
    psName(out, name, type);
    psLe(out, v, type == PS_UINT64 ? 8 : type == PS_UINT32 ? 4 : type == PS_UINT16 ? 2 : 1);
}

void psBlob(QByteArray &out, const char *name, const QByteArray &blob)
{
    psName(out, name, PS_STRING);
    psVarint(out, quint64(blob.size()));
    out.append(blob);
}

struct PsReader
{
    const QByteArray &d;
    int pos = 0;
    bool ok = true;
    bool need(quint64 n)
    {
        if (!ok || n > quint64(d.size() - pos))
            ok = false;
        return ok;
    }
    quint64 le(int n)
    {
        if (!need(n))
            return 0;
        quint64 v = 0;
        for (int i = n - 1; i >= 0; --i)
            v = (v << 8) | quint8(d[pos + i]);
        pos += n;
        return v;
    }
    quint64 varint()
    {
        if (!need(1))
            return 0;
        return le(1 << (quint8(d[pos]) & 3)) >> 2;
    }
};

QVariant psValue(PsReader &r, quint8 type, int depth);

QVariantMap psSection(PsReader &r, int depth)
{
    QVariantMap m;
    if (depth > 8)
    {
        r.ok = false;
        return m;
    }
    const quint64 count = r.varint();
    for (quint64 i = 0; r.ok && i < count; ++i)
    {
        const int len = int(r.le(1));
        if (!r.need(quint64(len)))
            break;
        const QString name = QString::fromLatin1(r.d.mid(r.pos, len));
        r.pos += len;
        const quint8 type = quint8(r.le(1));
        if (!r.ok)
            break;
        m.insert(name, psValue(r, type, depth));
    }
    return m;
}

QVariant psScalar(PsReader &r, quint8 type, int depth)
{
    switch (type)
    {
    case 1: case 5: case 9: return QVariant::fromValue(r.le(8)); // int64, uint64, double (raw)
    case 2: case 6: return QVariant::fromValue(r.le(4));
    case 3: case 7: return QVariant::fromValue(r.le(2));
    case 4: case 8: case 11: return QVariant::fromValue(r.le(1));
    case PS_STRING:
    {
        const quint64 n = r.varint();
        if (!r.need(n))
            return QVariant();
        const QByteArray s = r.d.mid(r.pos, int(n));
        r.pos += int(n);
        return s;
    }
    case PS_OBJECT: return psSection(r, depth + 1);
    }
    r.ok = false;
    return QVariant();
}

QVariant psValue(PsReader &r, quint8 type, int depth)
{
    if (!(type & PS_ARRAY))
        return psScalar(r, type, depth);
    QVariantList list;
    const quint64 n = r.varint();
    if (n > 100000)
    {
        r.ok = false;
        return list;
    }
    for (quint64 i = 0; r.ok && i < n; ++i)
        list.append(psScalar(r, type & 0x7f, depth));
    return list;
}

QByteArray levinPacket(quint32 command, const QByteArray &body)
{
    QByteArray p;
    psLe(p, 0x0101010101012101ULL, 8);   // levin signature
    psLe(p, quint64(body.size()), 8);
    p.append(char(1));                   // expects a response
    psLe(p, command, 4);
    psLe(p, 0, 4);                       // return code
    psLe(p, 1, 4);                       // request
    psLe(p, 1, 4);                       // protocol version
    return p + body;
}

// mainnet COMMAND_HANDSHAKE (1001) as a node at height 1 that takes no incoming connections
QByteArray handshakeRequest()
{
    QByteArray b;
    psLe(b, 0x01011101, 4);
    psLe(b, 0x01020101, 4);
    b.append(char(1));
    psVarint(b, 2);
    psName(b, "node_data", PS_OBJECT);
    psVarint(b, 6);
    psBlob(b, "network_id", QByteArray::fromHex("1230f171610441611731008216a1a110"));
    psUint(b, "peer_id", PS_UINT64, QRandomGenerator::system()->generate64());
    psUint(b, "my_port", PS_UINT32, 0);
    psUint(b, "rpc_port", PS_UINT16, 0);
    psUint(b, "rpc_credits_per_hash", PS_UINT32, 0);
    psUint(b, "support_flags", PS_UINT32, 1);
    psName(b, "payload_data", PS_OBJECT);
    psVarint(b, 6);
    psUint(b, "current_height", PS_UINT64, 1);
    psUint(b, "cumulative_difficulty", PS_UINT64, 1);
    psUint(b, "cumulative_difficulty_top64", PS_UINT64, 0);
    psBlob(b, "top_id", QByteArray::fromHex("418015bb9ae982a1975da7d79277c2705727a56894ba0fb246adaabb1f4632e3"));
    psUint(b, "top_version", PS_UINT8, 1);
    psUint(b, "pruning_seed", PS_UINT32, 0);
    return levinPacket(1001, b);
}

} // namespace

QString OSHelper::banListPath()
{
#if defined(Q_OS_APPLE)
    const QString packaged = QCoreApplication::applicationDirPath() + "/../Resources/ban_list.txt";
#else
    const QString packaged = QCoreApplication::applicationDirPath() + "/ban_list.txt";
#endif
    if (QFileInfo::exists(packaged))
        return QFileInfo(packaged).canonicalFilePath();
    // a build that has not been packaged yet uses the copy actualizar-banlist.sh downloads
    const QString user = QDir::homePath() + "/Monero/xmr-wallet-plus/ban_list.txt";
    return QFileInfo::exists(user) ? user : QString();
}

QVariantMap OSHelper::banListInfo() const
{
    const QString path = banListPath();
    const BanList b = loadBanList(path);
    return {{"path", path}, {"entries", b.entries}, {"title", b.title}};
}

void OSHelper::nodeBanCheck(const QString &address, const QString &socksAddress, int timeoutMs, const QJSValue &callback)
{
    const quint64 callbackId = keepCallback(callback);
    QThread *thread = QThread::create([this, address, socksAddress, timeoutMs, callbackId]() {
        QVariantMap r;
        r["ok"] = false;
        auto finish = [this, callbackId, &r]() {
            const QString json = QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(r)).toJson(QJsonDocument::Compact));
            QMetaObject::invokeMethod(this, [this, callbackId, json]() {
                QJSValue cb = m_callbacks.take(callbackId);
                if (cb.isCallable())
                    cb.call(QJSValueList({json}));
            }, Qt::QueuedConnection);
        };
        const BanList banList = loadBanList(banListPath());
        if (banList.entries == 0)
        {
            r["error"] = "no ban list";
            return finish();
        }
        QString target = address.trimmed();
        target.remove(QRegularExpression("^https?://"));
        target = target.section('/', 0, 0);
        const QString host = splitHostPort(target, 18081).first;
        if (host.endsWith(".onion") || host.endsWith(".i2p"))
        {
            r["error"] = "hidden service";
            return finish();
        }

        // the node itself on the list? Hostnames are only resolved here when there is no proxy (no DNS leak)
        QList<QHostAddress> ips;
        QHostAddress literal;
        if (literal.setAddress(host))
            ips << literal;
        else if (socksAddress.isEmpty())
            ips = QHostInfo::fromName(host).addresses();
        for (const QHostAddress &ip : ips)
            if (ip.protocol() == QAbstractSocket::IPv4Protocol && banList.contains(ip.toIPv4Address()))
                r["selfBanned"] = true;

        const auto socks = splitHostPort(socksAddress, 1080);
        QTcpSocket s;
        s.setProxy(socksAddress.isEmpty() ? QNetworkProxy(QNetworkProxy::NoProxy)
                                          : QNetworkProxy(QNetworkProxy::Socks5Proxy, socks.first, socks.second));
        QElapsedTimer t;
        t.start();
        auto left = [&]() { return int(qMax<qint64>(1, timeoutMs - t.elapsed())); };
        s.connectToHost(host, 18080);
        if (!s.waitForConnected(left()))
        {
            r["error"] = "p2p port closed: " + s.errorString();
            return finish();
        }
        s.write(handshakeRequest());
        s.waitForBytesWritten(left());

        QByteArray buf, body;
        while (t.elapsed() < timeoutMs)
        {
            if (buf.size() >= 33)
            {
                PsReader h{buf};
                const quint64 sig = h.le(8), cb = h.le(8);
                h.le(1);
                const quint32 command = quint32(h.le(4));
                h.le(4);
                const quint32 flags = quint32(h.le(4));
                if (sig != 0x0101010101012101ULL || cb > 4 * 1024 * 1024)
                {
                    r["error"] = "not a monero p2p port";
                    break;
                }
                if (quint64(buf.size()) >= 33 + cb)
                {
                    if (command == 1001 && (flags & 2))
                    {
                        body = buf.mid(33, int(cb));
                        break;
                    }
                    buf.remove(0, int(33 + cb)); // some other message first: skip it
                    continue;
                }
            }
            if (!s.waitForReadyRead(left()))
                break;
            buf += s.readAll();
        }
        s.abort();
        if (body.isEmpty())
        {
            if (!r.contains("error"))
                r["error"] = "no handshake answer";
            return finish();
        }

        PsReader pr{body};
        pr.le(9); // portable storage signature and version
        const QVariantMap root = psSection(pr, 0);
        int peers = 0, banned = 0;
        for (const QVariant &e : root.value("local_peerlist_new").toList())
        {
            const QVariantMap adr = e.toMap().value("adr").toMap();
            if (adr.value("type").toULongLong() != 1) // IPv4 only, like the list
                continue;
            const quint32 raw = quint32(adr.value("addr").toMap().value("m_ip").toULongLong());
            // m_ip travels in network byte order: the first octet is the lowest byte
            const quint32 ip = ((raw & 0xff) << 24) | ((raw & 0xff00) << 8) | ((raw >> 8) & 0xff00) | (raw >> 24);
            ++peers;
            if (banList.contains(ip))
                ++banned;
        }
        r["ok"] = pr.ok || peers > 0;
        r["peers"] = peers;
        r["banned"] = banned;
        r["height"] = root.value("payload_data").toMap().value("current_height").toULongLong();
        finish();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void OSHelper::nodeP2pProbe(const QString &host, const QString &socksAddress, const QVariantList &ports,
                            int timeoutMs, const QJSValue &callback)
{
    const quint64 callbackId = keepCallback(callback);
    QThread *thread = QThread::create([this, host, socksAddress, ports, timeoutMs, callbackId]() {
        QVariantMap r;
        r["ok"] = false;
        auto finish = [this, callbackId, &r]() {
            const QString json = QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(r)).toJson(QJsonDocument::Compact));
            QMetaObject::invokeMethod(this, [this, callbackId, json]() {
                QJSValue cb = m_callbacks.take(callbackId);
                if (cb.isCallable())
                    cb.call(QJSValueList({json}));
            }, Qt::QueuedConnection);
        };
        const auto socks = splitHostPort(socksAddress, 1080);
        QStringList errors;
        for (const QVariant &p : ports)
        {
            const quint16 port = quint16(p.toUInt());
            const int budget = qMax(1000, timeoutMs / qMax(1, int(ports.size())));
            QTcpSocket s;
            s.setProxy(socksAddress.isEmpty() ? QNetworkProxy(QNetworkProxy::NoProxy)
                                              : QNetworkProxy(QNetworkProxy::Socks5Proxy, socks.first, socks.second));
            QElapsedTimer t;
            t.start();
            auto left = [&]() { return int(qMax<qint64>(1, budget - t.elapsed())); };
            s.connectToHost(host, port);
            if (!s.waitForConnected(left()))
            {
                errors << QString("%1: %2").arg(port).arg(s.errorString());
                continue;
            }
            s.write(handshakeRequest());
            s.waitForBytesWritten(left());
            QByteArray buf;
            bool answered = false;
            quint64 height = 0;
            while (t.elapsed() < budget)
            {
                if (buf.size() >= 33)
                {
                    PsReader h{buf};
                    const quint64 sig = h.le(8), cb = h.le(8);
                    h.le(1);
                    const quint32 command = quint32(h.le(4));
                    h.le(4);
                    const quint32 flags = quint32(h.le(4));
                    if (sig != 0x0101010101012101ULL || cb > 4 * 1024 * 1024)
                        break;
                    if (quint64(buf.size()) >= 33 + cb)
                    {
                        if (command == 1001 && (flags & 2))
                        {
                            PsReader pr{buf.mid(33, int(cb))};
                            pr.le(9);
                            height = psSection(pr, 0).value("payload_data").toMap().value("current_height").toULongLong();
                            answered = true;
                            break;
                        }
                        buf.remove(0, int(33 + cb));
                        continue;
                    }
                }
                if (!s.waitForReadyRead(left()))
                    break;
                buf += s.readAll();
            }
            s.abort();
            if (answered)
            {
                r["ok"] = true;
                r["port"] = port;
                r["height"] = height;
                return finish();
            }
            errors << QString("%1: %2").arg(port).arg("no Monero P2P answer");
        }
        r["error"] = errors.join(" · ");
        finish();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

namespace {

// files that belong to the wallet "<dir>/<base>" (cache, keys, address, notes, chosen icon, background sync, MMS)
QStringList walletFiles(const QString &walletPath)
{
    QStringList files;
    for (const char *suffix : {"", ".keys", ".address.txt", "_notes", ".json", ".background", ".background.keys", ".mms"})
        if (QFileInfo(walletPath + suffix).isFile())
            files << walletPath + suffix;
    return files;
}

// the wallet has a folder of its own: named like it and with no other wallet's keys inside
bool walletOwnsFolder(const QString &walletPath)
{
    const QFileInfo info(walletPath);
    const QDir dir = info.dir();
    if (dir.dirName() != info.fileName())
        return false;
    const QStringList keys = dir.entryList({"*.keys"}, QDir::Files);
    for (const QString &k : keys)
        if (k != info.fileName() + ".keys" && k != info.fileName() + ".background.keys")
            return false;
    return true;
}

} // namespace

QVariantMap OSHelper::renameWallet(const QString &walletPath, const QString &newName) const
{
    QVariantMap r;
    r["ok"] = false;
    const QString path = QDir::fromNativeSeparators(walletPath).remove(QRegularExpression("\\.keys$"));
    const QString name = newName.trimmed();
    if (name.isEmpty() || name.contains('/') || name.contains('\\') || name.startsWith('.') || name.contains(':'))
    {
        r["error"] = "invalid name";
        return r;
    }
    const QFileInfo info(path);
    if (!QFileInfo(path + ".keys").isFile())
    {
        r["error"] = "not found";
        return r;
    }
    if (name == info.fileName())
    {
        r["ok"] = true;
        r["path"] = path;
        return r;
    }
    const bool ownFolder = walletOwnsFolder(path);
    QDir parent = info.dir();
    if (ownFolder)
        parent.cdUp();
    const QString targetDir = ownFolder ? parent.filePath(name) : info.dir().path();
    const QString target = QDir(targetDir).filePath(name);
    if ((ownFolder && QFileInfo::exists(targetDir)) || QFileInfo::exists(target + ".keys") || QFileInfo::exists(target))
    {
        r["error"] = "exists";
        return r;
    }
    // rename the files inside the current folder first, then the folder; undo on failure
    const QStringList files = walletFiles(path);
    QList<QPair<QString, QString>> done;
    const QString newInFolder = info.dir().filePath(name);
    for (const QString &f : files)
    {
        const QString to = newInFolder + f.mid(path.size());
        if (!QFile::rename(f, to))
        {
            for (const auto &d : done)
                QFile::rename(d.second, d.first);
            r["error"] = "rename failed: " + QFileInfo(f).fileName();
            return r;
        }
        done << qMakePair(f, to);
    }
    if (ownFolder && !QDir().rename(info.dir().path(), targetDir))
    {
        for (const auto &d : done)
            QFile::rename(d.second, d.first);
        r["error"] = "folder rename failed";
        return r;
    }
    r["ok"] = true;
    r["path"] = target;
    return r;
}

QVariantMap OSHelper::trashWallet(const QString &walletPath) const
{
    QVariantMap r;
    r["ok"] = false;
    const QString path = QDir::fromNativeSeparators(walletPath).remove(QRegularExpression("\\.keys$"));
    if (!QFileInfo(path + ".keys").isFile())
    {
        r["error"] = "not found";
        return r;
    }
    // to the Trash, never deleted: the user can still put it back from Finder
    if (walletOwnsFolder(path))
    {
        QString folder = QFileInfo(path).dir().path();
        if (!QFile::moveToTrash(folder))
        {
            r["error"] = "could not move the folder to the Trash";
            return r;
        }
    }
    else
    {
        for (const QString &f : walletFiles(path))
        {
            QString file = f;
            if (!QFile::moveToTrash(file))
            {
                r["error"] = "could not move " + QFileInfo(f).fileName() + " to the Trash";
                return r;
            }
        }
    }
    r["ok"] = true;
    return r;
}
