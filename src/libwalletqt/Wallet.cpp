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

#include "Wallet.h"

#include <chrono>
#include <algorithm>
#include <mutex>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "PendingTransaction.h"
#include "UnsignedTransaction.h"
#include "TransactionHistory.h"
#include "AddressBook.h"
#include "Subaddress.h"
#include "SubaddressAccount.h"
#include "model/TransactionHistoryModel.h"
#include "model/TransactionHistorySortFilterModel.h"
#include "model/AddressBookModel.h"
#include "model/SubaddressModel.h"
#include "model/SubaddressAccountModel.h"
#include "wallet/api/wallet2_api.h"

#include <QFile>
#include <QDir>
#include <QDebug>
#include <QUrl>
#include <QTimer>
#include <QThread>
#include <QtConcurrent/QtConcurrent>
#include <QList>
#include <QVector>
#include <QMutexLocker>
#include <QSaveFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QBuffer>
#include <QImage>
#include <QImageReader>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>

#include <openssl/evp.h>

#include "qt/ScopeGuard.h"

namespace {
    static const int DAEMON_BLOCKCHAIN_HEIGHT_CACHE_TTL_SECONDS = 5;
    static const int DAEMON_BLOCKCHAIN_TARGET_HEIGHT_CACHE_TTL_SECONDS = 30;
    static const int WALLET_CONNECTION_STATUS_CACHE_TTL_SECONDS = 5;

    static constexpr char ATTRIBUTE_SUBADDRESS_ACCOUNT[] ="gui.subaddress_account";

    QVariantMap messageSignatureResultToVariantMap(const Monero::Wallet::MessageSignatureResult &result)
    {
        QString type = "invalid";
        switch (result.type) {
        case Monero::Wallet::MessageSignatureType_Spend: type = "spend"; break;
        case Monero::Wallet::MessageSignatureType_View: type = "view"; break;
        default: break;
        }

        return {
            {"valid", result.valid},
            {"version", result.version},
            {"old", result.old},
            {"type", type}
        };
    }
}

Wallet::Wallet(QObject * parent)
    : Wallet(nullptr, parent)
{
}

QString Wallet::getSeed() const
{
    return QString::fromStdString(m_walletImpl->seed());
}

QString Wallet::getSeedLanguage() const
{
    return QString::fromStdString(m_walletImpl->getSeedLanguage());
}

void Wallet::setSeedLanguage(const QString &lang)
{
    m_walletImpl->setSeedLanguage(lang.toStdString());
}

Wallet::Status Wallet::status() const
{
    return static_cast<Status>(m_walletImpl->status());
}

NetworkType::Type Wallet::nettype() const
{
    return static_cast<NetworkType::Type>(m_walletImpl->nettype());
}


void Wallet::updateConnectionStatusAsync()
{
    m_scheduler.run([this] {
        QMutexLocker locker(&m_connectionStatusMutex);
        const auto cleanup = sg::make_scope_guard([this]() noexcept {
            m_connectionStatusRunning = false;
            m_connectionStatusTime.restart();
        });
        if (m_initializing || !m_initialized)
        {
            return;
        }

        qDebug() << "updateConnectionStatusAsync current status:" << m_connectionStatus;
        if (m_connectionStatus == Wallet::ConnectionStatus_Disconnected)
        {
            setConnectionStatus(ConnectionStatus_Connecting);
        }
        ConnectionStatus newStatus = static_cast<ConnectionStatus>(m_walletImpl->connected());
        qDebug() << "Newest wallet status:" << newStatus;
        if (m_initializing)
        {
            return;
        }
        if (m_connectionStatus != newStatus)
        {
            setConnectionStatus(newStatus);
            if (newStatus == ConnectionStatus_Connected)
            {
                startRefresh();
            }
        }
    });
}

Wallet::ConnectionStatus Wallet::connected(bool forceCheck)
{
    if (m_initializing)
    {
        return ConnectionStatus_Connecting;
    }
    if (!m_initialized)
    {
        return ConnectionStatus_Disconnected;
    }

    // cache connection status
    if (!m_connectionStatusRunning && (forceCheck || m_connectionStatusTime.elapsed() / 1000 > m_connectionStatusTtl || m_connectionStatusTime.elapsed() > 30000)) {
        qDebug() << "Checking connection status";
        m_connectionStatusRunning = true;
        updateConnectionStatusAsync();
    }

    return m_connectionStatus;
}

bool Wallet::disconnected() const
{
    return m_disconnected;
}

bool Wallet::initializing() const
{
    return m_initializing;
}

bool Wallet::refreshing() const
{
    return m_refreshing;
}

void Wallet::refreshingSet(bool value)
{
    if (m_refreshing.exchange(value) != value)
    {
        emit refreshingChanged();
    }
}

void Wallet::setConnectionStatus(ConnectionStatus value)
{
    if (m_connectionStatus == value)
    {
        return;
    }

    m_connectionStatus = value;
    emit connectionStatusChanged(value);

    bool disconnected = value != Wallet::ConnectionStatus_Connected;

    if (m_disconnected != disconnected)
    {
        m_disconnected = disconnected;
        emit disconnectedChanged();
    }
}

QString Wallet::getProxyAddress() const
{
    QMutexLocker locker(&m_proxyMutex);
    return m_proxyAddress;
}

void Wallet::setProxyAddress(QString address)
{
    const size_t generation = ++m_proxyGeneration;
    m_scheduler.run([this, address, generation] {
        QMutexLocker updateLock(&m_proxyUpdateMutex);
        if (generation != m_proxyGeneration.load()) return;
        {
            QMutexLocker cacheLock(&m_proxyMutex);
            if (m_proxyAddress == address) return;
        }
        // setProxy can wait for an outstanding RPC. Never hold the cache lock
        // used by the QML getter while waiting on network I/O.
        if (!m_walletImpl->setProxy(address.toStdString())) {
            qCritical() << "failed to set proxy" << address;
            return;
        }
        {
            QMutexLocker cacheLock(&m_proxyMutex);
            m_proxyAddress = address;
        }
        emit proxyAddressChanged();
    });
}

bool Wallet::synchronized() const
{
    return m_walletImpl->synchronized();
}

QString Wallet::errorString() const
{
    return QString::fromStdString(m_walletImpl->errorString());
}

bool Wallet::setPassword(const QString &password)
{
    return m_walletImpl->setPassword(password.toStdString());
}

QString Wallet::address(quint32 accountIndex, quint32 addressIndex) const
{
    return QString::fromStdString(m_walletImpl->address(accountIndex, addressIndex));
}

void Wallet::findAddressesAsync(const QString &pattern, bool atStart, bool atEnd, bool anywhere, bool ignoreCase,
                                quint32 accounts, quint32 perAccount, const QJSValue &callback)
{
    m_addressSearchCancel = false;
    m_scheduler.run(
        [this, pattern, atStart, atEnd, anywhere, ignoreCase, accounts, perAccount] {
            const Qt::CaseSensitivity cs = ignoreCase ? Qt::CaseInsensitive : Qt::CaseSensitive;
            // perAccount == 0: no end. Goes through the first `accounts` accounts side by side (address 0 of each,
            // then 1…) so a far match never needs thousands of accounts created to receive in it
            const bool endless = perAccount == 0;
            const quint64 total = quint64(accounts) * (endless ? quint64(UINT32_MAX) + 1 : quint64(perAccount));
            const int maxHits = 500;
            std::atomic<quint64> next{0}, scanned{0};
            std::atomic<int> hits{0}, active{0};
            std::mutex foundMutex;
            QList<QJsonObject> found;
            int reported = 0;  // matches already sent to the page

            // every core but one (the interface stays responsive) takes chunks of consecutive indexes;
            // each address is derived from the keys, nothing is created in the wallet
            auto work = [&]() {
                const quint64 chunk = 256;
                while (!m_addressSearchCancel && hits < maxHits)
                {
                    const quint64 from = next.fetch_add(chunk);
                    if (from >= total)
                        break;
                    const quint64 to = std::min(total, from + chunk);
                    for (quint64 k = from; k < to && !m_addressSearchCancel; ++k)
                    {
                        const quint32 major = endless ? quint32(k % accounts) : quint32(k / perAccount);
                        const quint32 minor = endless ? quint32(k / accounts) : quint32(k % perAccount);
                        const QString address = QString::fromStdString(m_walletImpl->address(major, minor));
                        const bool start = atStart && address.startsWith(pattern, cs);
                        const bool end = atEnd && address.endsWith(pattern, cs);
                        const int pos = anywhere ? int(address.indexOf(pattern, 0, cs)) : -1;
                        if (start || end || pos >= 0)
                        {
                            std::lock_guard<std::mutex> lock(foundMutex);
                            const QJsonObject hit{{"account", double(major)}, {"index", double(minor)},
                                                  {"address", address}, {"start", start}, {"end", end}, {"pos", pos}};
                            found.append(hit);
                            ++hits;
                        }
                    }
                    scanned += to - from;
                }
                --active;
            };

            if (!pattern.isEmpty() && (atStart || atEnd || anywhere) && total > 0)
            {
                const int threads = std::max(1, QThread::idealThreadCount() - 1);
                active = threads;
                std::vector<std::thread> pool;
                for (int t = 0; t < threads; ++t)
                    pool.emplace_back(work);
                // progress while the workers run
                // new matches go out with each progress tick (from this thread, like the progress), so the page
                // shows them while the search goes on
                auto reportNew = [&]() {
                    QJsonArray fresh;
                    {
                        std::lock_guard<std::mutex> lock(foundMutex);
                        for (; reported < found.size(); ++reported)
                            fresh.append(found[reported]);
                    }
                    if (!fresh.isEmpty())
                        emit addressSearchHit(QString::fromUtf8(QJsonDocument(fresh).toJson(QJsonDocument::Compact)));
                };
                while (active > 0)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    reportNew();
                    emit addressSearchProgress(double(scanned.load()), endless ? 0.0 : double(total));
                }
                reportNew();
                for (auto &th : pool)
                    th.join();
            }

            std::sort(found.begin(), found.end(), [](const QJsonObject &a, const QJsonObject &b) {
                return a["account"].toDouble() != b["account"].toDouble() ? a["account"].toDouble() < b["account"].toDouble()
                                                                          : a["index"].toDouble() < b["index"].toDouble();
            });
            QJsonArray list;
            for (int i = 0; i < found.size() && i < maxHits; ++i)
                list.append(found[i]);
            const bool cancelled = m_addressSearchCancel;
            return QJSValueList({QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact)),
                                 double(scanned.load()), cancelled});
        },
        callback);
}

void Wallet::addMinedAddressAsync(quint32 account, quint32 index, const QJSValue &callback)
{
    pauseRefresh();
    m_scheduler.run(
        [this, account, index] {
            // only this index enters the scanning table; wallet2::should_expand keeps a payment to it
            // from creating the addresses or accounts before it
            watchMinedAddress(account, index);
            const bool ok = m_walletImpl->status() == Monero::Wallet::Status_Ok;
            const QString error = ok ? QString() : QString::fromStdString(m_walletImpl->errorString());
            if (!ok)
                qWarning() << "one-off subaddress" << account << index << "failed:" << error;
            m_walletImpl->store("");
            return QJSValueList({ok, error});
        },
        callback);
}

void Wallet::trimUnusedAccountsAsync(quint32 keep, const QJSValue &callback)
{
    pauseRefresh();
    m_scheduler.run(
        [this, keep] {
            const double removed = double(m_walletImpl->trimUnusedSubaddressAccounts(std::max<quint32>(keep, 1)));
            const bool ok = m_walletImpl->status() == Monero::Wallet::Status_Ok;
            const QString error = ok ? QString() : QString::fromStdString(m_walletImpl->errorString());
            if (ok && removed > 0)
                m_walletImpl->store("");
            return QJSValueList({removed, double(m_walletImpl->numSubaddressAccounts()), error});
        },
        callback);
}

void Wallet::addSubaddressesAsync(quint32 account, quint32 count, const QString &label, const QJSValue &callback)
{
    m_scheduler.run(
        [this, account, count, label] {
            const quint32 first = m_walletImpl->numSubaddresses(account);
            for (quint32 i = 0; i < count; ++i)
                m_walletImpl->addSubaddress(account, label.toStdString());
            m_walletImpl->store("");
            return QJSValueList({first, count});
        },
        callback);
}

bool Wallet::watchMinedAddress(quint32 account, quint32 index)
{
    m_walletImpl->createOneOffSubaddress(account, index);
    if (m_walletImpl->status() != Monero::Wallet::Status_Ok)
        return false;
    std::lock_guard<std::mutex> lock(m_minedMutex);
    m_mined.insert({account, index});
    return true;
}

void Wallet::forgetMinedAddress(quint32 account, quint32 index)
{
    std::lock_guard<std::mutex> lock(m_minedMutex);
    m_mined.erase({account, index});
}

quint64 Wallet::addressBalance(quint32 account, quint32 index, bool unlocked) const
{
    return m_walletImpl->subaddressBalance(account, index, unlocked);
}

std::set<std::pair<quint32, quint32>> Wallet::minedEntries() const
{
    // the change of a send from a mined address goes to 0:1 (see createTransaction), so only the list itself
    std::lock_guard<std::mutex> lock(m_minedMutex);
    return m_mined;
}

bool Wallet::addressUsed(quint32 account, quint32 index) const
{
    return m_walletImpl->subaddressUsed(account, index);
}

quint64 Wallet::minedOutsideAccounts(bool unlocked) const
{
    // balance_all only adds the existing accounts; mined addresses of missing accounts (and the change
    // at address 0 of those accounts) are added here, each index once
    const quint32 accounts = m_walletImpl->numSubaddressAccounts();
    quint64 sum = 0;
    for (const auto &m : minedEntries())
        if (m.first >= accounts)
            sum += m_walletImpl->subaddressBalance(m.first, m.second, unlocked);
    return sum;
}

std::pair<int, int> Wallet::spendSourceFor() const
{
    if (m_spendAccount >= 0)
        return {m_spendAccount, m_spendIndex};
    if (!m_minedActive)
        return {-1, -1};
    std::pair<int, int> best{-1, -1};
    quint64 bestAmount = 0;
    for (const auto &m : minedEntries())
    {
        const quint64 amount = m_walletImpl->subaddressBalance(m.first, m.second, true);
        if (best.first < 0 || amount > bestAmount)
        {
            best = {int(m.first), int(m.second)};
            bestAmount = amount;
        }
    }
    return best;
}

quint32 Wallet::changeIndex() const
{
    // 0:1, or the next address of the primary account if that one is itself a mined address
    quint32 index = 1;
    while (isMinedAddress(0, index))
        ++index;
    return index;
}

bool Wallet::isMinedAddress(quint32 account, quint32 index) const
{
    std::lock_guard<std::mutex> lock(m_minedMutex);
    return m_mined.count({account, index}) > 0;
}

quint64 Wallet::minedInAccount(quint32 account, bool unlocked) const
{
    std::vector<quint32> indexes;
    {
        std::lock_guard<std::mutex> lock(m_minedMutex);
        for (const auto &m : m_mined)
            if (m.first == account)
                indexes.push_back(m.second);
    }
    quint64 sum = 0;
    for (quint32 i : indexes)
        sum += m_walletImpl->subaddressBalance(account, i, unlocked);
    return sum;
}

std::set<uint32_t> Wallet::spendableIndexes(quint32 account) const
{
    std::set<uint32_t> indexes;
    bool anyMined = false;
    {
        std::lock_guard<std::mutex> lock(m_minedMutex);
        for (const auto &m : m_mined)
            anyMined = anyMined || m.first == account;
    }
    if (!anyMined)
        return indexes;
    for (uint32_t i : m_walletImpl->subaddressesWithBalance(account))
        if (!isMinedAddress(account, i))
            indexes.insert(i);
    // only mined funds in this account: an index with nothing, so the send fails with "not enough money"
    // instead of an empty set (which would mean every address, the mined ones included)
    if (indexes.empty())
        indexes.insert(std::numeric_limits<uint32_t>::max());
    return indexes;
}

void Wallet::setSpendSource(int account, int index)
{
    m_spendAccount = account >= 0 && index >= 0 ? account : -1;
    m_spendIndex = account >= 0 && index >= 0 ? index : -1;
}

QString Wallet::path() const
{
    return QDir::toNativeSeparators(QString::fromStdString(m_walletImpl->path()));
}

void Wallet::storeAsync(const QJSValue &callback, const QString &path /* = "" */)
{
    const auto future = m_scheduler.run(
        [this, path] {
            QMutexLocker locker(&m_asyncMutex);

            return QJSValueList{QJSValue(m_walletImpl->store(path.toStdString()))};
        },
        callback);
    if (!future.first)
    {
        QJSValue(callback).call(QJSValueList{QJSValue(false)});
    }
}

bool Wallet::init(const QString &daemonAddress, const QString &daemonUsername, const QString &daemonPassword, bool trustedDaemon, quint64 upperTransactionLimit, bool isRecovering, bool isRecoveringFromDevice, quint64 restoreHeight, const QString& proxyAddress)
{
    qDebug() << "init non async";
    if (isRecovering){
        qDebug() << "RESTORING";
        m_walletImpl->setRecoveringFromSeed(true);
    }
    if (isRecoveringFromDevice){
        qDebug() << "RESTORING FROM DEVICE";
        m_walletImpl->setRecoveringFromDevice(true);
    }
    if (isRecovering || isRecoveringFromDevice) {
        m_walletImpl->setRefreshFromBlockHeight(restoreHeight);
    }

    {
        QMutexLocker updateLock(&m_proxyUpdateMutex);

        if (!m_walletImpl->init(daemonAddress.toStdString(), upperTransactionLimit, daemonUsername.toStdString(), daemonPassword.toStdString(), false, false, proxyAddress.toStdString()))
        {
            return false;
        }

        QMutexLocker cacheLock(&m_proxyMutex);
        m_proxyAddress = proxyAddress;
    }
    emit proxyAddressChanged();

    setTrustedDaemon(trustedDaemon);
    return true;
}

void Wallet::setDaemonLogin(const QString &daemonUsername, const QString &daemonPassword)
{
    // store daemon login
    m_daemonUsername = daemonUsername;
    m_daemonPassword = daemonPassword;
}

void Wallet::initAsync(
    const QString &daemonAddress,
    bool trustedDaemon /* = false */,
    quint64 upperTransactionLimit /* = 0 */,
    bool isRecovering /* = false */,
    bool isRecoveringFromDevice /* = false */,
    quint64 restoreHeight /* = 0 */,
    const QString &proxyAddress /* = "" */)
{
    qDebug() << "initAsync: " + daemonAddress;
    if (m_initializing.exchange(true))
    {
        return;
    }
    emit initializingChanged();
    pauseRefresh();
    setConnectionStatus(Wallet::ConnectionStatus_Connecting);
    const auto future = m_scheduler.run([this, daemonAddress, daemonUsername = m_daemonUsername, daemonPassword = m_daemonPassword, trustedDaemon, upperTransactionLimit, isRecovering, isRecoveringFromDevice, restoreHeight, proxyAddress] {
        m_initialized = false;
        try
        {
            QMutexLocker refreshLocker(&m_asyncMutex);
            QMutexLocker connectionLocker(&m_connectionStatusMutex);
            // Wait for any previous refresh or connection check before changing daemons.
            pauseRefresh();
            setConnectionStatus(Wallet::ConnectionStatus_Connecting);
            m_initialized = init(
                daemonAddress,
                daemonUsername,
                daemonPassword,
                trustedDaemon,
                upperTransactionLimit,
                isRecovering,
                isRecoveringFromDevice,
                restoreHeight,
                proxyAddress);
        }
        catch (const std::exception &exception)
        {
            qCritical() << "Failed to initialize the wallet:" << exception.what();
        }
        if (!m_initialized)
        {
            setConnectionStatus(Wallet::ConnectionStatus_Disconnected);
        }
        m_initializing = false;
        emit initializingChanged();
        if (m_initialized)
        {
            emit walletCreationHeightChanged();
            qDebug() << "init async finished: " + daemonAddress;
            connected(true);
        }
        else
        {
            qCritical() << "Failed to initialize the wallet";
        }
    });
    if (!future.first)
    {
        m_initialized = false;
        setConnectionStatus(Wallet::ConnectionStatus_Disconnected);
        m_initializing = false;
        emit initializingChanged();
    }
}

bool Wallet::isHwBacked() const
{
    return m_walletImpl->getDeviceType() != Monero::Wallet::Device_Software;
}

bool Wallet::isLedger() const
{
    return m_walletImpl->getDeviceType() == Monero::Wallet::Device_Ledger;
}

bool Wallet::isTrezor() const
{
    return m_walletImpl->getDeviceType() == Monero::Wallet::Device_Trezor;
}

QString Wallet::deviceLabel() const
{
    return QString::fromStdString(m_walletImpl->getDeviceLabel());
}

QString Wallet::deviceSessionHandle() const
{
    return QString::fromStdString(m_walletImpl->deviceSessionHandle());
}

bool Wallet::resumeDeviceSession(const QString &handle)
{
    return m_walletImpl->resumeDeviceSession(handle.toStdString());
}

//! create a view only wallet
bool Wallet::createViewOnly(const QString &path, const QString &password) const
{
    // Create path
    QDir d = QFileInfo(path).absoluteDir();
    d.mkpath(d.absolutePath());
    return m_walletImpl->createWatchOnly(path.toStdString(),password.toStdString(),m_walletImpl->getSeedLanguage());
}

bool Wallet::connectToDaemon()
{
    return m_walletImpl->connectToDaemon();
}

void Wallet::setTrustedDaemon(bool arg)
{
    m_walletImpl->setTrustedDaemon(arg);
}

bool Wallet::viewOnly() const
{
    return m_walletImpl->watchOnly();
}

// ---- Encrypted notes (<wallet>_notes) ----
//
// The notes are encrypted with AES-256-GCM. The key never leaves memory and is
// derived from the wallet secret (spend key, or view key for view-only wallets)
// and a random salt stored in the file. On Trezor wallets the device also has
// to confirm a SLIP-11 CipherKeyValue over the salt, so the file can only be
// opened with the same Trezor (and passphrase). The wallet password is checked
// every time the notes are unlocked.

namespace
{
const char kNotesFormat[] = "xmr-wallet-plus-notes";
const char kNotesLabel[] = "XMR Wallet+ notes";
const int kNotesSaltSize = 32;
const int kNotesIvSize = 12;
const int kNotesTagSize = 16;

QByteArray randomBytes(int size)
{
    QByteArray out(size, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(out.data()), size / 4);
    return out;
}

void wipe(QByteArray &data)
{
    if (!data.isEmpty())
    {
        volatile char *p = data.data();
        for (int i = 0; i < data.size(); ++i)
            p[i] = 0;
    }
    data.clear();
}

bool aesGcm(bool encrypt, const QByteArray &key, const QByteArray &iv, const QByteArray &aad,
            const QByteArray &in, QByteArray &out)
{
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return false;
    bool ok = false;
    int len = 0;
    QByteArray body = encrypt ? in : in.left(in.size() - kNotesTagSize);
    QByteArray tag = encrypt ? QByteArray(kNotesTagSize, 0) : in.right(kNotesTagSize);
    out = QByteArray(body.size() + 16, 0);
    const auto *k = reinterpret_cast<const unsigned char *>(key.constData());
    const auto *v = reinterpret_cast<const unsigned char *>(iv.constData());
    auto *o = reinterpret_cast<unsigned char *>(out.data());
    if (!encrypt && in.size() < kNotesTagSize)
        goto done;
    if ((encrypt ? EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr)
                 : EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr)) != 1)
        goto done;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, iv.size(), nullptr) != 1)
        goto done;
    if ((encrypt ? EVP_EncryptInit_ex(ctx, nullptr, nullptr, k, v)
                 : EVP_DecryptInit_ex(ctx, nullptr, nullptr, k, v)) != 1)
        goto done;
    if (!aad.isEmpty() && (encrypt
            ? EVP_EncryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char *>(aad.constData()), aad.size())
            : EVP_DecryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char *>(aad.constData()), aad.size())) != 1)
        goto done;
    {
        int total = 0;
        const auto *b = reinterpret_cast<const unsigned char *>(body.constData());
        if (!body.isEmpty() && (encrypt ? EVP_EncryptUpdate(ctx, o, &len, b, body.size())
                                        : EVP_DecryptUpdate(ctx, o, &len, b, body.size())) != 1)
            goto done;
        total = body.isEmpty() ? 0 : len;
        if (encrypt)
        {
            if (EVP_EncryptFinal_ex(ctx, o + total, &len) != 1)
                goto done;
            total += len;
            if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kNotesTagSize, tag.data()) != 1)
                goto done;
            out.truncate(total);
            out.append(tag);
        }
        else
        {
            if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kNotesTagSize, tag.data()) != 1)
                goto done;
            if (EVP_DecryptFinal_ex(ctx, o + total, &len) != 1)
                goto done;
            total += len;
            out.truncate(total);
        }
    }
    ok = true;
done:
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        wipe(out);
    return ok;
}
} // namespace

QString Wallet::notesFilePath() const
{
    const QString base = path();
    return base.isEmpty() ? QString() : base + "_notes";
}

bool Wallet::notesFileExists() const
{
    const QString file = notesFilePath();
    return !file.isEmpty() && QFile::exists(file);
}

bool Wallet::notesUnlocked() const
{
    QMutexLocker locker(&m_notesMutex);
    return !m_notesKey.isEmpty();
}

void Wallet::notesLock()
{
    QMutexLocker locker(&m_notesMutex);
    wipe(m_notesKey);
    m_notesSalt.clear();
}

void Wallet::runNotesTask(std::function<QJSValueList()> task, const QJSValueList &fallback, const QJSValue &callback)
{
    m_notesPool.setMaxThreadCount(1);
    auto *watcher = new QFutureWatcher<QJSValueList>(this);
    connect(watcher, &QFutureWatcher<QJSValueList>::finished, this, [watcher, callback] {
        const QJSValueList result = watcher->future().result();
        watcher->deleteLater();
        if (callback.isCallable())
            QJSValue(callback).call(result);
    });
    watcher->setFuture(QtConcurrent::run(&m_notesPool, [task, fallback] {
        try
        {
            return task();
        }
        catch (const std::exception &e)
        {
            qWarning() << "Notes task failed:" << e.what();
            return fallback;
        }
    }));
}

void Wallet::notesUnlockAsync(const QString &password, const QJSValue &callback)
{
    runNotesTask(
        [this, password] {
            auto fail = [](const QString &error) {
                return QJSValueList{QJSValue(false), QJSValue(QString()), QJSValue(error)};
            };
            const std::string typed = password.toStdString();
            const std::string &stored = m_walletImpl->getPassword();
            unsigned char diff = typed.size() != stored.size();
            for (size_t i = 0; i < typed.size() && i < stored.size(); ++i)
                diff |= typed[i] ^ stored[i];
            if (diff)
                return fail("password");

            const QString file = notesFilePath();
            if (file.isEmpty())
                return fail("io");

            QJsonObject json;
            QByteArray salt;
            const bool exists = QFile::exists(file);
            if (exists)
            {
                QFile in(file);
                if (!in.open(QIODevice::ReadOnly))
                    return fail("io");
                json = QJsonDocument::fromJson(in.readAll()).object();
                salt = QByteArray::fromHex(json.value("salt").toString().toLatin1());
                if (json.value("format").toString() != kNotesFormat || salt.size() != kNotesSaltSize)
                    return fail("corrupt");
            }
            else
            {
                salt = randomBytes(kNotesSaltSize);
            }

            // no m_asyncMutex here: refresh() holds it for the whole sync, and reading the keys
            // does not need it (the Trezor call takes the device lock itself)
            const bool device = isHwBacked();
            QByteArray secret = QByteArray::fromHex(QByteArray::fromStdString(
                device || viewOnly() ? m_walletImpl->secretViewKey() : m_walletImpl->secretSpendKey()));
            if (secret.isEmpty())
                return fail("keys");
            if (device)
            {
                std::string error;
                const std::string answer = m_walletImpl->deviceCipherKeyValue(kNotesLabel, salt.toStdString(), error);
                if (answer.empty())
                {
                    wipe(secret);
                    return fail(error.empty() ? QString("device") : QString("device: ") + QString::fromStdString(error));
                }
                secret.append(QByteArray::fromStdString(answer));
            }
            QByteArray key = QMessageAuthenticationCode::hash(QByteArray(kNotesLabel) + " v1" + salt, secret, QCryptographicHash::Sha256);
            wipe(secret);

            QString text;
            if (exists)
            {
                const QByteArray iv = QByteArray::fromHex(json.value("iv").toString().toLatin1());
                const QByteArray data = QByteArray::fromHex(json.value("data").toString().toLatin1());
                QByteArray plain;
                if (iv.size() != kNotesIvSize || !aesGcm(false, key, iv, salt, data, plain))
                {
                    wipe(key);
                    return fail("decrypt");
                }
                text = QString::fromUtf8(plain);
                wipe(plain);
            }

            QMutexLocker notesLocker(&m_notesMutex);
            wipe(m_notesKey);
            m_notesKey = key;
            m_notesSalt = salt;
            wipe(key);
            return QJSValueList{QJSValue(true), QJSValue(text), QJSValue(QString())};
        },
        QJSValueList{QJSValue(false), QJSValue(QString()), QJSValue(QString("io"))},
        callback);
}

void Wallet::notesSaveAsync(const QString &text, const QJSValue &callback)
{
    runNotesTask(
        [this, text] {
            QByteArray key, salt;
            {
                QMutexLocker locker(&m_notesMutex);
                key = m_notesKey;
                salt = m_notesSalt;
            }
            if (key.isEmpty())
                return QJSValueList{QJSValue(false), QJSValue(QString("locked"))};

            const QByteArray iv = randomBytes(kNotesIvSize);
            QByteArray plain = text.toUtf8();
            QByteArray data;
            const bool ok = aesGcm(true, key, iv, salt, plain, data);
            wipe(plain);
            wipe(key);
            if (!ok)
                return QJSValueList{QJSValue(false), QJSValue(QString("encrypt"))};

            QJsonObject json;
            json["format"] = kNotesFormat;
            json["version"] = 1;
            json["cipher"] = "aes-256-gcm";
            json["device"] = isHwBacked();
            json["salt"] = QString::fromLatin1(salt.toHex());
            json["iv"] = QString::fromLatin1(iv.toHex());
            json["data"] = QString::fromLatin1(data.toHex());

            QSaveFile out(notesFilePath());
            if (!out.open(QIODevice::WriteOnly)
                || out.write(QJsonDocument(json).toJson(QJsonDocument::Indented)) < 0
                || !out.commit())
                return QJSValueList{QJSValue(false), QJSValue(QString("io"))};
            QFile::setPermissions(notesFilePath(), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            return QJSValueList{QJSValue(true), QJSValue(QString())};
        },
        QJSValueList{QJSValue(false), QJSValue(QString("io"))},
        callback);
}

quint64 Wallet::balance() const
{
    if (m_spendAccount >= 0)
        return addressBalance(m_spendAccount, m_spendIndex, false);
    if (m_minedActive)
    {
        quint64 sum = 0;
        for (const auto &m : minedEntries())
            sum += m_walletImpl->subaddressBalance(m.first, m.second, false);
        return sum;
    }
    return balance(m_currentSubaddressAccount);
}

quint64 Wallet::balance(quint32 accountIndex) const
{
    return m_walletImpl->balance(accountIndex) - minedInAccount(accountIndex, false);
}

quint64 Wallet::balanceAll() const
{
    return m_walletImpl->balanceAll() + minedOutsideAccounts(false);
}

quint64 Wallet::unlockedBalance() const
{
    if (m_spendAccount >= 0)
        return addressBalance(m_spendAccount, m_spendIndex, true);
    // mined account selected: what one send can use (the richest mined address)
    if (m_minedActive)
    {
        const auto source = spendSourceFor();
        return source.first >= 0 ? addressBalance(source.first, source.second, true) : 0;
    }
    return unlockedBalance(m_currentSubaddressAccount);
}

quint64 Wallet::unlockedBalance(quint32 accountIndex) const
{
    return m_walletImpl->unlockedBalance(accountIndex) - minedInAccount(accountIndex, true);
}

quint64 Wallet::unlockedBalanceAll() const
{
    return m_walletImpl->unlockedBalanceAll() + minedOutsideAccounts(true);
}

quint32 Wallet::currentSubaddressAccount() const
{
    return m_currentSubaddressAccount;
}
void Wallet::switchSubaddressAccount(quint32 accountIndex)
{
    if (accountIndex < numSubaddressAccounts())
    {
        m_currentSubaddressAccount = accountIndex;
        if (!setCacheAttribute(ATTRIBUTE_SUBADDRESS_ACCOUNT, QString::number(m_currentSubaddressAccount)))
        {
            qWarning() << "failed to set " << ATTRIBUTE_SUBADDRESS_ACCOUNT << " cache attribute";
        }
        m_subaddress->refresh(m_currentSubaddressAccount);
        m_history->refresh(m_currentSubaddressAccount);
        emit currentSubaddressAccountChanged();
    }
}
void Wallet::addSubaddressAccount(const QString& label)
{
    m_walletImpl->addSubaddressAccount(label.toStdString());
    switchSubaddressAccount(numSubaddressAccounts() - 1);
}
quint32 Wallet::numSubaddressAccounts() const
{
    return m_walletImpl->numSubaddressAccounts();
}
quint32 Wallet::numSubaddresses(quint32 accountIndex) const
{
    return m_walletImpl->numSubaddresses(accountIndex);
}
void Wallet::addSubaddress(const QString& label)
{
    m_walletImpl->addSubaddress(currentSubaddressAccount(), label.toStdString());
}
QString Wallet::getSubaddressLabel(quint32 accountIndex, quint32 addressIndex) const
{
    return QString::fromStdString(m_walletImpl->getSubaddressLabel(accountIndex, addressIndex));
}
void Wallet::setSubaddressLabel(quint32 accountIndex, quint32 addressIndex, const QString &label)
{
    m_walletImpl->setSubaddressLabel(accountIndex, addressIndex, label.toStdString());
    emit currentSubaddressAccountChanged();
}
void Wallet::deviceShowAddressAsync(quint32 accountIndex, quint32 addressIndex, const QString &paymentId)
{
    m_scheduler.run([this, accountIndex, addressIndex, paymentId] {
        m_walletImpl->deviceShowAddress(accountIndex, addressIndex, paymentId.toStdString());
        emit deviceShowAddressShowed();
    });
}

namespace {
// Trezor homescreens (Safe 5 / Safe 7) must be a baseline JPEG of exactly the display size and at most maxBytes
// (64 KiB on the Safe 7, 16 KiB on the Safe 5).
// Trezor Safe 3 (128x64 OLED): TOIF "TOIG" = 4-bit grayscale, two pixels per byte (right pixel in the high
// nibble), raw deflate. Its screen is 1-bit, so the image is dithered to black and white first, like trezorctl.
// Stored (uncompressed) deflate blocks: no window size to respect and 4 KB fits easily.
QByteArray trezorToig(const QImage &image)
{
    const QImage mono = image.convertToFormat(QImage::Format_Grayscale8)
                             .convertToFormat(QImage::Format_Mono, Qt::MonoOnly | Qt::DiffuseDither);
    const int w = mono.width(), h = mono.height();
    QByteArray pixels;
    pixels.reserve((w + 1) / 2 * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; x += 2)
        {
            const int left = qGray(mono.pixel(x, y)) >= 128 ? 0x0F : 0;
            const int right = x + 1 < w && qGray(mono.pixel(x + 1, y)) >= 128 ? 0x0F : 0;
            pixels.append(char((right << 4) | left));
        }

    QByteArray deflate;
    for (int pos = 0; pos < pixels.size() || pos == 0; pos += 65535)
    {
        const int len = qMin(65535, int(pixels.size()) - pos);
        const bool last = pos + len >= pixels.size();
        deflate.append(char(last ? 1 : 0));
        deflate.append(char(len & 0xFF)).append(char(len >> 8));
        deflate.append(char(~len & 0xFF)).append(char((~len >> 8) & 0xFF));
        deflate.append(pixels.mid(pos, len));
        if (last)
            break;
    }

    QByteArray toif("TOIG");
    toif.append(char(w & 0xFF)).append(char(w >> 8));
    toif.append(char(h & 0xFF)).append(char(h >> 8));
    const quint32 n = deflate.size();
    toif.append(char(n & 0xFF)).append(char((n >> 8) & 0xFF)).append(char((n >> 16) & 0xFF)).append(char(n >> 24));
    return toif + deflate;
}

bool prepareTrezorHomescreen(const QString &source, int width, int height, int maxBytes, QByteArray &jpeg, QString &error)
{
    QString path = source;
    if (path.startsWith("qrc:"))
        path = QStringLiteral(":") + QUrl(path).path();
    else if (path.startsWith("file:"))
        path = QUrl(path).toLocalFile();

    QImageReader reader(path);
    reader.setAutoTransform(true);
    QImage image = reader.read();
    if (image.isNull())
    {
        error = QStringLiteral("image: ") + reader.errorString();
        return false;
    }

    image = image.scaled(width, height, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    image = image.copy((image.width() - width) / 2, (image.height() - height) / 2, width, height)
                 .convertToFormat(QImage::Format_RGB888);

    // small monochrome screen (Safe 3): TOIG instead of JPEG
    if (width <= 128 && height <= 64)
    {
        jpeg = trezorToig(image);
        return true;
    }

    for (int quality = 92; quality >= 20; quality -= 6)
    {
        QByteArray data;
        QBuffer buffer(&data);
        buffer.open(QIODevice::WriteOnly);
        if (!image.save(&buffer, "JPG", quality))
        {
            error = QStringLiteral("image: JPEG encoding failed");
            return false;
        }
        if (data.size() <= maxBytes)
        {
            jpeg = data;
            return true;
        }
    }
    error = QStringLiteral("image: too detailed to fit in %1 KB").arg(maxBytes / 1024);
    return false;
}
}

void Wallet::deviceFeaturesAsync()
{
    m_scheduler.run([this] {
        std::string error;
        const std::string json = m_walletImpl->deviceFeatures(error);
        emit deviceFeaturesReceived(QString::fromStdString(json), QString::fromStdString(error));
    });
}

void Wallet::deviceApplySettingsAsync(const QVariantMap &settings)
{
    m_scheduler.run([this, settings] {
        QString error;
        const bool setLabel = settings.contains("label");
        const std::string label = settings.value("label").toString().toStdString();
        const qint64 autoLockMs = settings.contains("autoLockMs") ? settings.value("autoLockMs").toLongLong() : -1;
        const int haptic = settings.contains("haptic") ? (settings.value("haptic").toBool() ? 1 : 0) : -1;

        bool setHomescreen = false;
        QByteArray jpeg;
        if (settings.value("wallpaperReset").toBool())
        {
            setHomescreen = true;
        }
        else if (settings.contains("wallpaper"))
        {
            const int width = settings.value("width", 380).toInt();
            const int height = settings.value("height", 520).toInt();
            const int maxBytes = settings.value("maxBytes", 65536).toInt();
            if (!prepareTrezorHomescreen(settings.value("wallpaper").toString(), width, height, maxBytes, jpeg, error))
            {
                emit deviceSettingsApplied(false, error);
                return;
            }
            setHomescreen = true;
        }

        std::string err;
        const bool ok = m_walletImpl->deviceApplySettings(setLabel, label, autoLockMs, haptic, setHomescreen,
                                                          std::string(jpeg.constData(), jpeg.size()), err);
        emit deviceSettingsApplied(ok, QString::fromStdString(err));
    });
}

void Wallet::deviceSetBrightnessAsync()
{
    m_scheduler.run([this] {
        std::string err;
        const bool ok = m_walletImpl->deviceSetBrightness(err);
        emit deviceBrightnessDone(ok, QString::fromStdString(err));
    });
}

void Wallet::refreshHeightAsync()
{
    if (m_heightRefreshRunning.exchange(true))
        return;
    const auto scheduled = m_scheduler.run([this] {
        const auto cleanup = sg::make_scope_guard([this]() noexcept { m_heightRefreshRunning = false; });
        const quint64 walletHeight = blockChainHeight();
        const quint64 daemonHeight = daemonBlockChainHeight();
        const quint64 targetHeight = daemonBlockChainTargetHeight();
        emit heightRefreshed(walletHeight, daemonHeight, targetHeight);
    });
    if (!scheduled.first)
        m_heightRefreshRunning = false;
}

quint64 Wallet::blockChainHeight() const
{
    return m_walletImpl->blockChainHeight();
}

quint64 Wallet::daemonBlockChainHeight() const
{
    // cache daemon blockchain height for some time (60 seconds by default)

    if (m_daemonBlockChainHeight == 0
            || m_daemonBlockChainHeightTime.elapsed() / 1000 > m_daemonBlockChainHeightTtl) {
        m_daemonBlockChainHeight = m_walletImpl->daemonBlockChainHeight();
        m_daemonBlockChainHeightTime.restart();
    }
    return m_daemonBlockChainHeight;
}

quint64 Wallet::daemonBlockChainTargetHeight() const
{
    if (m_daemonBlockChainTargetHeight <= 1
            || m_daemonBlockChainTargetHeightTime.elapsed() / 1000 > m_daemonBlockChainTargetHeightTtl) {
        m_daemonBlockChainTargetHeight = m_walletImpl->daemonBlockChainTargetHeight();

        // Target height is set to 0 if daemon is synced.
        // Use current height from daemon when target height < current height
        if (m_daemonBlockChainTargetHeight < m_daemonBlockChainHeight){
            m_daemonBlockChainTargetHeight = m_daemonBlockChainHeight;
        }
        m_daemonBlockChainTargetHeightTime.restart();
    }

    return m_daemonBlockChainTargetHeight;
}

bool Wallet::exportKeyImages(const QString& path, bool all)
{
    return m_walletImpl->exportKeyImages(path.toStdString(), all);
}

bool Wallet::importKeyImages(const QString& path)
{
    return m_walletImpl->importKeyImages(path.toStdString());
}

bool Wallet::exportOutputs(const QString& path, bool all) {
    return m_walletImpl->exportOutputs(path.toStdString(), all);
}

bool Wallet::importOutputs(const QString& path) {
    return m_walletImpl->importOutputs(path.toStdString());
}

bool Wallet::scanTransactions(const QVector<QString> &txids)
{
    std::vector<std::string> c;
    for (const auto &v : txids)
    {
        c.push_back(v.toStdString());
    }
    return m_walletImpl->scanTransactions(c);
}

void Wallet::setupBackgroundSync(const Wallet::BackgroundSyncType background_sync_type, const QString &wallet_password)
{
    qDebug() << "Setting up background sync";
    bool refreshEnabled = m_refreshEnabled;
    pauseRefresh();

    // run inside scheduler because of lag when stopping/starting refresh
    m_scheduler.run([this, refreshEnabled, background_sync_type, wallet_password] {
        m_walletImpl->setupBackgroundSync(
            static_cast<Monero::Wallet::BackgroundSyncType>(background_sync_type),
            wallet_password.toStdString(),
            Monero::optional<std::string>());
        if (refreshEnabled)
            startRefresh();
        emit backgroundSyncSetup();
    });
}

Wallet::BackgroundSyncType Wallet::getBackgroundSyncType() const
{
    return static_cast<BackgroundSyncType>(m_walletImpl->getBackgroundSyncType());
}

bool Wallet::isBackgroundWallet() const
{
    return m_walletImpl->isBackgroundWallet();
}

bool Wallet::isBackgroundSyncing() const
{
    return m_walletImpl->isBackgroundSyncing();
}

void Wallet::startBackgroundSync()
{
    qDebug() << "Starting background sync";
    bool refreshEnabled = m_refreshEnabled;
    pauseRefresh();

    // run inside scheduler because of lag when stopping/starting refresh
    m_scheduler.run([this, refreshEnabled] {
        m_walletImpl->startBackgroundSync();
        if (refreshEnabled)
            startRefresh();
        emit backgroundSyncStarted();
    });
}

void Wallet::stopBackgroundSync(const QString &password)
{
    qDebug() << "Stopping background sync";
    bool refreshEnabled = m_refreshEnabled;
    pauseRefresh();

    // run inside scheduler because of lag when stopping/starting refresh
    m_scheduler.run([this, password, refreshEnabled] {
        m_walletImpl->stopBackgroundSync(password.toStdString());
        if (refreshEnabled)
            startRefresh();
        emit backgroundSyncStopped();
    });
}

bool Wallet::refresh(bool historyAndSubaddresses /* = true */)
{
    refreshingSet(true);
    const auto cleanup = sg::make_scope_guard([this]() noexcept {
        refreshingSet(false);
    });

    {
        QMutexLocker locker(&m_asyncMutex);

        if (m_initializing)
        {
            return false;
        }

        bool result = m_walletImpl->refresh();
        if (historyAndSubaddresses)
        {
            m_history->refresh(currentSubaddressAccount());
            m_subaddress->refresh(currentSubaddressAccount());
            m_subaddressAccount->getAll();
        }
        if (result)
            emit updated();
        return result;
    }
}

void Wallet::startRefresh()
{
    qDebug() << "Starting refresh";
    m_refreshEnabled = true;
    m_refreshNow = true;

    if (!m_refreshThreadStarted.exchange(true))
    {
        try
        {
            startRefreshThread();
        }
        catch (...)
        {
            m_refreshThreadStarted.store(false);
            throw;
        }
    }
}

void Wallet::pauseRefresh()
{
    qDebug() << "Pausing refresh";
    m_refreshEnabled = false;
}

PendingTransaction *Wallet::createTransaction(
    const QVector<QString> &destinationAddresses,
    const QString &payment_id,
    const QVector<QString> &destinationAmounts,
    quint32 mixin_count,
    PendingTransaction::Priority priority)
{
    std::vector<std::string> destinations;
    for (const auto &address : destinationAddresses) {
        destinations.push_back(address.toStdString());
    }
    std::vector<uint64_t> amounts;
    for (const auto &amount : destinationAmounts) {
        amounts.push_back(Monero::Wallet::amountFromString(amount.toStdString()));
    }
    // a mined address being spent: only its outputs (change goes to address 0 of its account)
    const auto source = spendSourceFor();
    const int spendAccount = source.first, spendIndex = source.second;
    std::set<uint32_t> subaddr_indices = spendAccount >= 0 ? std::set<uint32_t>{quint32(spendIndex)}
                                                           : spendableIndexes(currentSubaddressAccount());
    // the change of a mined address goes back to 0:1, so its account never has to exist
    if (spendAccount >= 0)
        m_walletImpl->setChangeSubaddress(0, changeIndex());
    Monero::PendingTransaction *ptImpl = m_walletImpl->createTransactionMultDest(
        destinations,
        payment_id.toStdString(),
        amounts,
        mixin_count,
        static_cast<Monero::PendingTransaction::Priority>(priority),
        spendAccount >= 0 ? quint32(spendAccount) : currentSubaddressAccount(),
        subaddr_indices);
    m_walletImpl->setChangeSubaddress(-1, -1);
    PendingTransaction *result = new PendingTransaction(ptImpl, 0);
    return result;
}

void Wallet::createTransactionAsync(
    const QVector<QString> &destinationAddresses,
    const QString &payment_id,
    const QVector<QString> &destinationAmounts,
    quint32 mixin_count,
    PendingTransaction::Priority priority,
    quint64 requestId)
{
    m_scheduler.run([this, destinationAddresses, payment_id, destinationAmounts, mixin_count, priority, requestId] {
        PendingTransaction *tx = createTransaction(destinationAddresses, payment_id, destinationAmounts, mixin_count, priority);
        emit transactionCreated(tx, destinationAddresses, payment_id, mixin_count, requestId);
    });
}

PendingTransaction *Wallet::createTransactionAll(const QString &dst_addr, const QString &payment_id,
                                                 quint32 mixin_count, PendingTransaction::Priority priority)
{
    const auto source = spendSourceFor();
    const int spendAccount = source.first, spendIndex = source.second;
    std::set<uint32_t> subaddr_indices = spendAccount >= 0 ? std::set<uint32_t>{quint32(spendIndex)}
                                                           : spendableIndexes(currentSubaddressAccount());
    if (spendAccount >= 0)
        m_walletImpl->setChangeSubaddress(0, changeIndex());
    Monero::PendingTransaction * ptImpl = m_walletImpl->createTransaction(
                dst_addr.toStdString(), payment_id.toStdString(), Monero::optional<uint64_t>(), mixin_count,
                static_cast<Monero::PendingTransaction::Priority>(priority),
                spendAccount >= 0 ? quint32(spendAccount) : currentSubaddressAccount(), subaddr_indices);
    m_walletImpl->setChangeSubaddress(-1, -1);
    PendingTransaction * result = new PendingTransaction(ptImpl, this);
    return result;
}

void Wallet::createTransactionAllAsync(const QString &dst_addr, const QString &payment_id,
                               quint32 mixin_count,
                               PendingTransaction::Priority priority,
                               quint64 requestId)
{
    m_scheduler.run([this, dst_addr, payment_id, mixin_count, priority, requestId] {
        PendingTransaction *tx = createTransactionAll(dst_addr, payment_id, mixin_count, priority);
        emit transactionCreated(tx, {dst_addr}, payment_id, mixin_count, requestId);
    });
}

PendingTransaction *Wallet::createSweepUnmixableTransaction()
{
    Monero::PendingTransaction * ptImpl = m_walletImpl->createSweepUnmixableTransaction();
    PendingTransaction * result = new PendingTransaction(ptImpl, 0);
    return result;
}

void Wallet::createSweepUnmixableTransactionAsync(quint64 requestId)
{
    m_scheduler.run([this, requestId] {
        PendingTransaction *tx = createSweepUnmixableTransaction();
        emit transactionCreated(tx, {""}, "", 0, requestId);
    });
}

UnsignedTransaction * Wallet::loadTxFile(const QString &fileName)
{
    qDebug() << "Trying to sign " << fileName;
    Monero::UnsignedTransaction * ptImpl = m_walletImpl->loadUnsignedTx(fileName.toStdString());
    UnsignedTransaction * result = new UnsignedTransaction(ptImpl, m_walletImpl, this);
    return result;
}

bool Wallet::submitTxFile(const QString &fileName) const
{
    qDebug() << "Trying to submit " << fileName;
    return m_walletImpl->submitTransaction(fileName.toStdString());
}

void Wallet::commitTransactionAsync(PendingTransaction *t)
{
    m_scheduler.run([this, t] {
        auto txIdList = t->txid();  // retrieve before commit
        emit transactionCommitted(t->commit(), t, txIdList);
    });
}

void Wallet::disposeTransaction(PendingTransaction *t)
{
    m_walletImpl->disposeTransaction(t->m_pimpl);
    delete t;
}

void Wallet::disposeTransaction(UnsignedTransaction *t)
{
    delete t;
}

void Wallet::estimateTransactionFeeAsync(
    const QVector<QString> &destinationAddresses,
    const QVector<quint64> &amounts,
    PendingTransaction::Priority priority,
    const QJSValue &callback)
{
    m_scheduler.run(
        [this, destinationAddresses, amounts, priority] {
            if (destinationAddresses.size() != amounts.size())
            {
                return QJSValueList({""});
            }

            std::vector<std::pair<std::string, uint64_t>> destinations;
            destinations.reserve(destinationAddresses.size());
            for (size_t index = 0; index < destinationAddresses.size(); ++index)
            {
                destinations.emplace_back(std::make_pair(destinationAddresses[index].toStdString(), amounts[index]));
            }

            const uint64_t fee = m_walletImpl->estimateTransactionFee(
                destinations,
                static_cast<Monero::PendingTransaction::Priority>(priority));
            return QJSValueList({QString::fromStdString(Monero::Wallet::displayAmount(fee))});
        },
        callback);
}

TransactionHistory *Wallet::history() const
{
    return m_history;
}

TransactionHistorySortFilterModel *Wallet::historyModel() const
{
    if (!m_historyModel) {
        Wallet * w = const_cast<Wallet*>(this);
        m_historyModel = new TransactionHistoryModel(w);
        m_historyModel->setTransactionHistory(this->history());
        m_historySortFilterModel = new TransactionHistorySortFilterModel(w);
        m_historySortFilterModel->setSourceModel(m_historyModel);
        m_historySortFilterModel->setSortRole(TransactionHistoryModel::TransactionBlockHeightRole);
        m_historySortFilterModel->sort(0, Qt::DescendingOrder);
    }

    return m_historySortFilterModel;
}

AddressBook *Wallet::addressBook() const
{
    return m_addressBook;
}

AddressBookModel *Wallet::addressBookModel() const
{

    if (!m_addressBookModel) {
        Wallet * w = const_cast<Wallet*>(this);
        m_addressBookModel = new AddressBookModel(w,m_addressBook);
    }

    return m_addressBookModel;
}

Subaddress *Wallet::subaddress()
{
    return m_subaddress;
}

SubaddressModel *Wallet::subaddressModel()
{
    if (!m_subaddressModel) {
        m_subaddressModel = new SubaddressModel(this, m_subaddress);
    }
    return m_subaddressModel;
}

SubaddressAccount *Wallet::subaddressAccount() const
{
    return m_subaddressAccount;
}

SubaddressAccountModel *Wallet::subaddressAccountModel() const
{
    if (!m_subaddressAccountModel) {
        Wallet * w = const_cast<Wallet*>(this);
        m_subaddressAccountModel = new SubaddressAccountModel(w,m_subaddressAccount);
    }
    return m_subaddressAccountModel;
}

QString Wallet::generatePaymentId() const
{
    return QString::fromStdString(Monero::Wallet::genPaymentId());
}

QString Wallet::integratedAddress(const QString &paymentId) const
{
    return QString::fromStdString(m_walletImpl->integratedAddress(paymentId.toStdString()));
}

QString Wallet::getCacheAttribute(const QString &key) const {
    return QString::fromStdString(m_walletImpl->getCacheAttribute(key.toStdString()));
}

bool Wallet::setCacheAttribute(const QString &key, const QString &val)
{
    return m_walletImpl->setCacheAttribute(key.toStdString(), val.toStdString());
}

bool Wallet::setUserNote(const QString &txid, const QString &note)
{
  return m_walletImpl->setUserNote(txid.toStdString(), note.toStdString());
}

QString Wallet::getUserNote(const QString &txid) const
{
  return QString::fromStdString(m_walletImpl->getUserNote(txid.toStdString()));
}

QString Wallet::getTxKey(const QString &txid) const
{
  return QString::fromStdString(m_walletImpl->getTxKey(txid.toStdString()));
}

void Wallet::getTxKeyAsync(const QString &txid, const QJSValue &callback)
{
    m_scheduler.run([this, txid] {
        return QJSValueList({txid, getTxKey(txid)});
    }, callback);
}

QString Wallet::checkTxKey(const QString &txid, const QString &tx_key, const QString &address)
{
    uint64_t received;
    bool in_pool;
    uint64_t confirmations;
    bool success = m_walletImpl->checkTxKey(txid.toStdString(), tx_key.toStdString(), address.toStdString(), received, in_pool, confirmations);
    std::string result = std::string(success ? "true" : "false") + "|" + QString::number(received).toStdString() + "|" + std::string(in_pool ? "true" : "false") + "|" + QString::number(confirmations).toStdString();
    return QString::fromStdString(result);
}

QString Wallet::getTxProof(const QString &txid, const QString &address, const QString &message) const
{
    std::string result = m_walletImpl->getTxProof(txid.toStdString(), address.toStdString(), message.toStdString());
    if (result.empty())
        result = "error|" + m_walletImpl->errorString();
    return QString::fromStdString(result);
}

void Wallet::getTxProofAsync(const QString &txid, const QString &address, const QString &message, const QJSValue &callback)
{
    m_scheduler.run([this, txid, address, message] {
        return QJSValueList({txid, getTxProof(txid, address, message)});
    }, callback);
}

QString Wallet::checkTxProof(const QString &txid, const QString &address, const QString &message, const QString &signature)
{
    bool good;
    uint64_t received;
    bool in_pool;
    uint64_t confirmations;
    bool success = m_walletImpl->checkTxProof(txid.toStdString(), address.toStdString(), message.toStdString(), signature.toStdString(), good, received, in_pool, confirmations);
    std::string result = std::string(success ? "true" : "false") + "|" + std::string(good ? "true" : "false") + "|" + QString::number(received).toStdString() + "|" + std::string(in_pool ? "true" : "false") + "|" + QString::number(confirmations).toStdString();
    return QString::fromStdString(result);
}

Q_INVOKABLE QString Wallet::getSpendProof(const QString &txid, const QString &message) const
{
    std::string result = m_walletImpl->getSpendProof(txid.toStdString(), message.toStdString());
    if (result.empty())
        result = "error|" + m_walletImpl->errorString();
    return QString::fromStdString(result);
}

void Wallet::getSpendProofAsync(const QString &txid, const QString &message, const QJSValue &callback)
{
    m_scheduler.run([this, txid, message] {
        return QJSValueList({txid, getSpendProof(txid, message)});
    }, callback);
}

Q_INVOKABLE QString Wallet::checkSpendProof(const QString &txid, const QString &message, const QString &signature) const
{
    bool good;
    bool success = m_walletImpl->checkSpendProof(txid.toStdString(), message.toStdString(), signature.toStdString(), good);
    std::string result = std::string(success ? "true" : "false") + "|" + std::string(!success ? m_walletImpl->errorString() : good ? "true" : "false");
    return QString::fromStdString(result);
}

Q_INVOKABLE QString Wallet::getReserveProof(bool all, quint32 account_index, const QString &amount, const QString &message) const
{
    qDebug("Generating reserve proof");
    const quint64 amountAtomic = Monero::Wallet::amountFromString(amount.toStdString());
    std::string result = m_walletImpl->getReserveProof(all, account_index, amountAtomic, message.toStdString());
    if (result.empty())
        result = "error|" + m_walletImpl->errorString();
    return QString::fromStdString(result);
}

Q_INVOKABLE QString Wallet::checkReserveProof(const QString &address, const QString &message, const QString &signature) const
{
    bool good = false;
    uint64_t total = 0;
    uint64_t spent = 0;
    bool success = m_walletImpl->checkReserveProof(address.toStdString(), message.toStdString(), signature.toStdString(), good, total, spent);
    std::string result = std::string(success ? "true" : "false") + "|" + std::string(good ? "true" : "false") + "|" + QString::number(total).toStdString() + "|" + QString::number(spent).toStdString() + "|" + QString::number(total - spent).toStdString();
    return QString::fromStdString(result);
}

QString Wallet::signMessage(const QString &message, bool filename, const QString &address) const
{
  const std::string signingAddress = address.toStdString();
  if (filename) {
    QFile file(message);
    uchar *data = NULL;

    try {
      if (!file.open(QIODevice::ReadOnly))
        return "";
      quint64 size = file.size();
      if (size == 0) {
        file.close();
        return QString::fromStdString(m_walletImpl->signMessage(std::string(), signingAddress));
      }
      data = file.map(0, size);
      if (!data) {
        file.close();
        return "";
      }
      std::string signature = m_walletImpl->signMessage(std::string(reinterpret_cast<const char*>(data), size), signingAddress);
      file.unmap(data);
      file.close();
      return QString::fromStdString(signature);
    }
    catch (const std::exception &e) {
      if (data)
        file.unmap(data);
      file.close();
      return "";
    }
  }
  else {
    return QString::fromStdString(m_walletImpl->signMessage(message.toStdString(), signingAddress));
  }
}

bool Wallet::verifySignedMessage(const QString &message, const QString &address, const QString &signature, bool filename) const
{
  return verifySignedMessageWithDetails(message, address, signature, filename).value("valid").toBool();
}

QVariantMap Wallet::verifySignedMessageWithDetails(const QString &message, const QString &address, const QString &signature, bool filename) const
{
  if (filename) {
    QFile file(message);
    uchar *data = NULL;

    try {
      if (!file.open(QIODevice::ReadOnly))
        return messageSignatureResultToVariantMap({});
      quint64 size = file.size();
      if (size == 0) {
        file.close();
        return messageSignatureResultToVariantMap(m_walletImpl->verifySignedMessageWithDetails(std::string(), address.toStdString(), signature.toStdString()));
      }
      data = file.map(0, size);
      if (!data) {
        file.close();
        return messageSignatureResultToVariantMap({});
      }
      const QVariantMap result = messageSignatureResultToVariantMap(m_walletImpl->verifySignedMessageWithDetails(std::string(reinterpret_cast<const char*>(data), size), address.toStdString(), signature.toStdString()));
      file.unmap(data);
      file.close();
      return result;
    }
    catch (const std::exception &e) {
      if (data)
        file.unmap(data);
      file.close();
      return messageSignatureResultToVariantMap({});
    }
  }
  else {
    return messageSignatureResultToVariantMap(m_walletImpl->verifySignedMessageWithDetails(message.toStdString(), address.toStdString(), signature.toStdString()));
  }
}
bool Wallet::parse_uri(const QString &uri, QString &address, QString &payment_id, uint64_t &amount, QString &tx_description, QString &recipient_name, QVector<QString> &unknown_parameters, QString &error)
{
   std::string s_address, s_payment_id, s_tx_description, s_recipient_name, s_error;
   std::vector<std::string> s_unknown_parameters;
   bool res= m_walletImpl->parse_uri(uri.toStdString(), s_address, s_payment_id, amount, s_tx_description, s_recipient_name, s_unknown_parameters, s_error);
   if(res)
   {
       address = QString::fromStdString(s_address);
       payment_id = QString::fromStdString(s_payment_id);
       tx_description = QString::fromStdString(s_tx_description);
       recipient_name = QString::fromStdString(s_recipient_name);
       for( const auto &p : s_unknown_parameters )
           unknown_parameters.append(QString::fromStdString(p));
   }
   error = QString::fromStdString(s_error);
   return res;
}

QString Wallet::make_uri(const QString &address, const QString &amount, const QString &tx_description, const QString &recipient_name) const
{
    std::string error;
    const quint64 amountAtomic = Monero::Wallet::amountFromString(amount.toStdString());
    return QString::fromStdString(m_walletImpl->make_uri(address.toStdString(), "", amountAtomic, tx_description.toStdString(), recipient_name.toStdString(), error));
}

bool Wallet::rescanSpent()
{
    QMutexLocker locker(&m_asyncMutex);

    return m_walletImpl->rescanSpent();
}

bool Wallet::useForkRules(quint8 required_version, quint64 earlyBlocks) const
{
    if(m_connectionStatus == Wallet::ConnectionStatus_Disconnected)
        return false;
    try {
        return m_walletImpl->useForkRules(required_version,earlyBlocks);
    } catch (const std::exception &e) {
        qDebug() << e.what();
        return false;
    }
}

void Wallet::setWalletCreationHeight(quint64 height)
{
    m_walletImpl->setRefreshFromBlockHeight(height);
    emit walletCreationHeightChanged();
}

QString Wallet::getDaemonLogPath() const
{
    return QString::fromStdString(m_walletImpl->getDefaultDataDir()) + "/bitmonero.log";
}

QString Wallet::getRing(const QString &key_image)
{
    std::vector<uint64_t> cring;
    if (!m_walletImpl->getRing(key_image.toStdString(), cring))
        return "";
    QString ring = "";
    for (uint64_t out: cring)
    {
        if (!ring.isEmpty())
            ring = ring + " ";
	QString s;
	s.setNum(out);
        ring = ring + s;
    }
    return ring;
}

QString Wallet::getRings(const QString &txid)
{
    std::vector<std::pair<std::string, std::vector<uint64_t>>> crings;
    if (!m_walletImpl->getRings(txid.toStdString(), crings))
        return "";
    QString ring = "";
    for (const auto &cring: crings)
    {
        if (!ring.isEmpty())
            ring = ring + "|";
        ring = ring + QString::fromStdString(cring.first) + " absolute";
        for (uint64_t out: cring.second)
        {
            ring = ring + " ";
	    QString s;
	    s.setNum(out);
            ring = ring + s;
        }
    }
    return ring;
}

bool Wallet::setRing(const QString &key_image, const QString &ring, bool relative)
{
    std::vector<uint64_t> cring;
    QStringList strOuts = ring.split(" ");
    foreach(QString str, strOuts)
    {
        uint64_t out;
	bool ok;
	out = str.toULong(&ok);
	if (ok)
            cring.push_back(out);
    }
    return m_walletImpl->setRing(key_image.toStdString(), cring, relative);
}

void Wallet::segregatePreForkOutputs(bool segregate)
{
    m_walletImpl->segregatePreForkOutputs(segregate);
}

void Wallet::segregationHeight(quint64 height)
{
    m_walletImpl->segregationHeight(height);
}

void Wallet::keyReuseMitigation2(bool mitigation)
{
    m_walletImpl->keyReuseMitigation2(mitigation);
}

void Wallet::onWalletPassphraseNeeded(bool on_device)
{
    emit this->walletPassphraseNeeded(on_device);
}

void Wallet::onWalletPairingCodeNeeded()
{
    emit this->walletPairingCodeNeeded();
}

void Wallet::onPairingCodeEntered(const QString &code, bool entry_abort)
{
    if (m_walletListener != nullptr)
    {
        m_walletListener->onPairingCodeEntered(code, entry_abort);
    }
}

void Wallet::onPassphraseEntered(const QString &passphrase, bool enter_on_device, bool entry_abort)
{
    if (m_walletListener != nullptr)
    {
        m_walletListener->onPassphraseEntered(passphrase, enter_on_device, entry_abort);
    }
}

Wallet::Wallet(Monero::Wallet *w, QObject *parent)
    : QObject(parent)
    , m_walletImpl(w)
    , m_history(new TransactionHistory(m_walletImpl->history(), this))
    , m_historyModel(nullptr)
    , m_historySortFilterModel(nullptr)
    , m_addressBook(new AddressBook(m_walletImpl->addressBook(), this))
    , m_addressBookModel(nullptr)
    , m_daemonBlockChainHeight(0)
    , m_daemonBlockChainHeightTtl(DAEMON_BLOCKCHAIN_HEIGHT_CACHE_TTL_SECONDS)
    , m_daemonBlockChainTargetHeight(0)
    , m_daemonBlockChainTargetHeightTtl(DAEMON_BLOCKCHAIN_TARGET_HEIGHT_CACHE_TTL_SECONDS)
    , m_connectionStatus(Wallet::ConnectionStatus_Disconnected)
    , m_connectionStatusTtl(WALLET_CONNECTION_STATUS_CACHE_TTL_SECONDS)
    , m_disconnected(true)
    , m_initialized(false)
    , m_initializing(false)
    , m_currentSubaddressAccount(0)
    , m_subaddress(new Subaddress(m_walletImpl->subaddress(), this))
    , m_subaddressModel(nullptr)
    , m_subaddressAccount(new SubaddressAccount(m_walletImpl->subaddressAccount(), this))
    , m_subaddressAccountModel(nullptr)
    , m_refreshNow(false)
    , m_refreshEnabled(false)
    , m_refreshing(false)
    , m_refreshThreadStarted(false)
    , m_scheduler(this, &m_pool)
{
    m_pool.setMaxThreadCount(8);
    m_walletListener = new WalletListenerImpl(this);
    m_walletImpl->setListener(m_walletListener);
    m_currentSubaddressAccount = getCacheAttribute(ATTRIBUTE_SUBADDRESS_ACCOUNT).toUInt();
    // start cache timers
    m_connectionStatusTime.start();
    m_daemonBlockChainHeightTime.start();
    m_daemonBlockChainTargetHeightTime.start();
    m_connectionStatusRunning = false;
    m_daemonUsername = "";
    m_daemonPassword = "";

}

Wallet::~Wallet()
{
    qDebug("~Wallet: Closing wallet");
    // The wallet is usually deleted on a worker thread (closeWalletAsync, background close). Its children
    // die in creation order, so the history model went first and its destroyed() signal was queued to the
    // proxy on the main thread, which was deleted right after: a crash on quit (SIGSEGV in
    // QSortFilterProxyModelPrivate::_q_sourceModelDestroyed). Deleting the proxy first drops that connection.
    delete m_historySortFilterModel;
    m_historySortFilterModel = nullptr;
    delete m_historyModel;
    m_historyModel = nullptr;
    m_notesPool.waitForDone();
    notesLock();

    pauseRefresh();
    m_walletImpl->stop();
    m_scheduler.shutdownWaitForFinished();

    //Monero::WalletManagerFactory::getWalletManager()->closeWallet(m_walletImpl);
    if (m_walletImpl->path().empty())
        qDebug("Discarding unsaved in-memory wallet");
    else if(status() == Status_Critical)
        qDebug("Not storing wallet cache");
    else if( m_walletImpl->store(""))
        qDebug("Wallet cache stored successfully");
    else
        qDebug("Error storing wallet cache");
    delete m_walletImpl;
    m_walletImpl = NULL;
    delete m_walletListener;
    m_walletListener = NULL;
    qDebug("m_walletImpl deleted");
}

void Wallet::startRefreshThread()
{
    const auto future = m_scheduler.run([this] {
        constexpr const std::chrono::seconds refreshInterval{10};
        constexpr const std::chrono::milliseconds intervalResolution{100};

        auto last = std::chrono::steady_clock::now();
        while (!m_scheduler.stopping())
        {
            if (m_refreshEnabled)
            {
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed = now - last;
                if (elapsed >= refreshInterval || m_refreshNow)
                {
                    refresh(false);
                    last = std::chrono::steady_clock::now();
                    m_refreshNow = false;
                }
            }

            std::this_thread::sleep_for(intervalResolution);
        }
    });
    if (!future.first)
    {
        throw std::runtime_error("failed to start auto refresh thread");
    }
}
