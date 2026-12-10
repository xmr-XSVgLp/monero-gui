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

#ifndef WALLET_H
#define WALLET_H

#include <atomic>
#include <mutex>
#include <set>

#include <QElapsedTimer>
#include <QObject>
#include <QMutex>
#include <QThreadPool>
#include <functional>
#include <QList>
#include <QJSValue>
#include <QVariantMap>
#include <QtConcurrent/QtConcurrent>

#include "wallet/api/wallet2_api.h" // we need to have an access to the Monero::Wallet::Status enum here;
#include "qt/FutureScheduler.h"
#include "PendingTransaction.h" // we need to have an access to the PendingTransaction::Priority enum here;
#include "UnsignedTransaction.h"
#include "NetworkType.h"
#include "PassphraseHelper.h"
#include "WalletListenerImpl.h"

namespace Monero {
struct Wallet; // forward declaration
}


class TransactionHistory;
class TransactionHistoryModel;
class TransactionHistorySortFilterModel;
class AddressBook;
class AddressBookModel;
class Subaddress;
class SubaddressModel;
class SubaddressAccount;
class SubaddressAccountModel;

Q_MOC_INCLUDE("TransactionHistory.h")
Q_MOC_INCLUDE("model/TransactionHistorySortFilterModel.h")
Q_MOC_INCLUDE("AddressBook.h")
Q_MOC_INCLUDE("model/AddressBookModel.h")
Q_MOC_INCLUDE("Subaddress.h")
Q_MOC_INCLUDE("model/SubaddressModel.h")
Q_MOC_INCLUDE("SubaddressAccount.h")
Q_MOC_INCLUDE("model/SubaddressAccountModel.h")

class Wallet : public QObject, public PassprasePrompter
{
    Q_OBJECT
    Q_PROPERTY(bool disconnected READ disconnected NOTIFY disconnectedChanged)
    Q_PROPERTY(bool initializing READ initializing NOTIFY initializingChanged)
    Q_PROPERTY(bool refreshing READ refreshing NOTIFY refreshingChanged)
    Q_PROPERTY(QString seed READ getSeed)
    Q_PROPERTY(QString seedLanguage READ getSeedLanguage)
    Q_PROPERTY(Status status READ status)
    Q_PROPERTY(NetworkType::Type nettype READ nettype)
//    Q_PROPERTY(ConnectionStatus connected READ connected)
    Q_PROPERTY(quint32 currentSubaddressAccount READ currentSubaddressAccount NOTIFY currentSubaddressAccountChanged)
    Q_PROPERTY(bool synchronized READ synchronized)
    Q_PROPERTY(QString errorString READ errorString)
    Q_PROPERTY(TransactionHistory * history READ history)
    Q_PROPERTY(TransactionHistorySortFilterModel * historyModel READ historyModel NOTIFY historyModelChanged)
    Q_PROPERTY(QString path READ path)
    Q_PROPERTY(AddressBookModel * addressBookModel READ addressBookModel)
    Q_PROPERTY(AddressBook * addressBook READ addressBook NOTIFY addressBookChanged)
    Q_PROPERTY(SubaddressModel * subaddressModel READ subaddressModel)
    Q_PROPERTY(Subaddress * subaddress READ subaddress)
    Q_PROPERTY(SubaddressAccountModel * subaddressAccountModel READ subaddressAccountModel)
    Q_PROPERTY(SubaddressAccount * subaddressAccount READ subaddressAccount)
    Q_PROPERTY(bool viewOnly READ viewOnly CONSTANT)
    Q_PROPERTY(QString secretViewKey READ getSecretViewKey)
    Q_PROPERTY(QString publicViewKey READ getPublicViewKey)
    Q_PROPERTY(QString secretSpendKey READ getSecretSpendKey)
    Q_PROPERTY(QString publicSpendKey READ getPublicSpendKey)
    Q_PROPERTY(QString daemonLogPath READ getDaemonLogPath CONSTANT)
    Q_PROPERTY(QString proxyAddress READ getProxyAddress WRITE setProxyAddress NOTIFY proxyAddressChanged)
    Q_PROPERTY(quint64 walletCreationHeight READ getWalletCreationHeight WRITE setWalletCreationHeight NOTIFY walletCreationHeightChanged)

public:


    enum Status {
        Status_Ok       = Monero::Wallet::Status_Ok,
        Status_Error    = Monero::Wallet::Status_Error,
        Status_Critical = Monero::Wallet::Status_Critical
    };

    Q_ENUM(Status)

    enum ConnectionStatus {
        ConnectionStatus_Connected       = Monero::Wallet::ConnectionStatus_Connected,
        ConnectionStatus_Disconnected    = Monero::Wallet::ConnectionStatus_Disconnected,
        ConnectionStatus_WrongVersion    = Monero::Wallet::ConnectionStatus_WrongVersion,
        ConnectionStatus_Connecting
    };

    Q_ENUM(ConnectionStatus)

    enum BackgroundSyncType {
        BackgroundSync_Off            = Monero::Wallet::BackgroundSync_Off,
        BackgroundSync_ReusePassword  = Monero::Wallet::BackgroundSync_ReusePassword,
        BackgroundSync_CustomPassword = Monero::Wallet::BackgroundSync_CustomPassword
    };

    Q_ENUM(BackgroundSyncType)

    //! returns mnemonic seed
    QString getSeed() const;

    //! returns seed language
    QString getSeedLanguage() const;

    //! set seed language
    Q_INVOKABLE void setSeedLanguage(const QString &lang);

    //! returns last operation's status
    Status status() const;

    //! returns network type of the wallet.
    NetworkType::Type nettype() const;

    //! returns whether the wallet is connected, and version status
    Q_INVOKABLE ConnectionStatus connected(bool forceCheck = false);
    void updateConnectionStatusAsync();

    //! returns true if wallet was ever synchronized
    bool synchronized() const;


    //! returns last operation's error message
    QString errorString() const;

    //! changes the password using existing parameters (path, seed, seed lang)
    Q_INVOKABLE bool setPassword(const QString &password);

    //! returns wallet's public address
    Q_INVOKABLE QString address(quint32 accountIndex, quint32 addressIndex) const;
    // "Custom addresses" page: looks through accounts x perAccount addresses (created or not) for ones that
    // start, end and/or contain pattern; cb(json [{account, index, address, start, end, pos}], scanned, cancelled).
    // perAccount == 0: endless, every address index of the first `accounts` accounts (until cancelAddressSearch or 500 hits)
    Q_INVOKABLE void findAddressesAsync(const QString &pattern, bool atStart, bool atEnd, bool anywhere, bool ignoreCase,
                                        quint32 accounts, quint32 perAccount, const QJSValue &callback);
    Q_INVOKABLE void cancelAddressSearch() { m_addressSearchCancel = true; }
    // "Mined addresses" account (Wallet+): addresses watched one by one (one-off subaddresses), with no
    // account created for them. The change of a send from a mined address goes to 0:1 (primary account).
    // Their balance is added to balanceAll() and they are spent with setSpendSource. cb(ok, error)
    Q_INVOKABLE void addMinedAddressAsync(quint32 account, quint32 index, const QJSValue &callback);
    // watches a mined address again (wallet opened, cache rebuilt)
    Q_INVOKABLE bool watchMinedAddress(quint32 account, quint32 index);
    // no longer counted in the totals (removed from the mined list)
    Q_INVOKABLE void forgetMinedAddress(quint32 account, quint32 index);
    // balance received at one address (any index, existing account or not)
    Q_INVOKABLE quint64 addressBalance(quint32 account, quint32 index, bool unlocked) const;
    // the address ever received something (a mined address with history cannot leave the list)
    Q_INVOKABLE bool addressUsed(quint32 account, quint32 index) const;
    // sends come only from this address (account, index) until cleared with (-1, -1); balance() and
    // unlockedBalance() then return that address's balance, so the Send page checks work as usual
    Q_INVOKABLE void setSpendSource(int account, int index);
    Q_INVOKABLE int spendSourceAccount() const { return m_spendAccount; }
    // the mined addresses account is the selected one: balance() is the sum of the mined addresses and a
    // send uses the mined address with the most unlocked funds (a transaction comes from one account)
    Q_INVOKABLE void setMinedAccountActive(bool active) { m_minedActive = active; }
    Q_INVOKABLE bool minedAccountActive() const { return m_minedActive; }
    // a mined address belongs only to the mined addresses account: hidden from its numbered account
    Q_INVOKABLE bool isMinedAddress(quint32 account, quint32 index) const;
    // removes the trailing accounts that never received or sent anything (core fork
    // trimUnusedSubaddressAccounts), keeping at least `keep` accounts, and stores the wallet;
    // cb(removed, accountsLeft, error)
    Q_INVOKABLE void trimUnusedAccountsAsync(quint32 keep, const QJSValue &callback);
    // "Create addresses in bulk" (Receive): `count` new addresses in a row in `account`, all with `label`,
    // created straight on the wallet (Subaddress::addRow re-reads the whole list per row); cb(first, count)
    Q_INVOKABLE void addSubaddressesAsync(quint32 account, quint32 count, const QString &label, const QJSValue &callback);

    //! returns wallet file's path
    QString path() const;

    //! saves wallet to the file by given path
    //! empty path stores in current location
    Q_INVOKABLE void storeAsync(const QJSValue &callback, const QString &path = "");

    //! initializes wallet asynchronously
    Q_INVOKABLE void initAsync(
        const QString &daemonAddress,
        bool trustedDaemon = false,
        quint64 upperTransactionLimit = 0,
        bool isRecovering = false,
        bool isRecoveringFromDevice = false,
        quint64 restoreHeight = 0,
        const QString &proxyAddress = "");

    // Set daemon rpc user/pass
    Q_INVOKABLE void setDaemonLogin(const QString &daemonUsername = "", const QString &daemonPassword = "");

    //! create a view only wallet
    Q_INVOKABLE bool createViewOnly(const QString &path, const QString &password) const;

    //! connects to daemon
    Q_INVOKABLE bool connectToDaemon();

    //! indicates id daemon is trusted
    Q_INVOKABLE void setTrustedDaemon(bool arg);

    //! returns balance
    Q_INVOKABLE quint64 balance() const;
    Q_INVOKABLE quint64 balance(quint32 accountIndex) const;
    Q_INVOKABLE quint64 balanceAll() const;

    //! returns unlocked balance
    Q_INVOKABLE quint64 unlockedBalance() const;
    Q_INVOKABLE quint64 unlockedBalance(quint32 accountIndex) const;
    Q_INVOKABLE quint64 unlockedBalanceAll() const;

    //! account/address management
    quint32 currentSubaddressAccount() const;
    Q_INVOKABLE void switchSubaddressAccount(quint32 accountIndex);
    Q_INVOKABLE void addSubaddressAccount(const QString& label);
    Q_INVOKABLE quint32 numSubaddressAccounts() const;
    Q_INVOKABLE quint32 numSubaddresses(quint32 accountIndex) const;
    Q_INVOKABLE void addSubaddress(const QString& label);
    Q_INVOKABLE QString getSubaddressLabel(quint32 accountIndex, quint32 addressIndex) const;
    Q_INVOKABLE void setSubaddressLabel(quint32 accountIndex, quint32 addressIndex, const QString &label);
    Q_INVOKABLE void deviceShowAddressAsync(quint32 accountIndex, quint32 addressIndex, const QString &paymentId);

    //! hw-device backed wallets
    Q_INVOKABLE bool isHwBacked() const;
    Q_INVOKABLE bool isLedger() const;
    Q_INVOKABLE bool isTrezor() const;
    //! name set on the hardware wallet (e.g. the Trezor label), empty for software wallets
    Q_INVOKABLE QString deviceLabel() const;
    // this wallet's session on its Trezor (keeps the passphrase), to come back to it after another wallet
    QString deviceSessionHandle() const;
    bool resumeDeviceSession(const QString &handle);

    //! Trezor customization (Wallet+ > Trezor page); results arrive via the signals below
    Q_INVOKABLE void deviceFeaturesAsync();
    //! keys: label, autoLockMs, haptic, wallpaper (file path or qrc url), wallpaperReset
    Q_INVOKABLE void deviceApplySettingsAsync(const QVariantMap &settings);
    Q_INVOKABLE void deviceSetBrightnessAsync();

    //! returns if view only wallet
    Q_INVOKABLE bool viewOnly() const;

    //! encrypted notes stored next to the wallet as <name>_notes
    Q_INVOKABLE QString notesFilePath() const;
    Q_INVOKABLE bool notesFileExists() const;
    Q_INVOKABLE bool notesUnlocked() const;
    //! checks the wallet password, derives the key (asks the Trezor to confirm on hw wallets)
    //! and decrypts the file; callback(ok, text, error)
    Q_INVOKABLE void notesUnlockAsync(const QString &password, const QJSValue &callback);
    //! encrypts and writes the notes with the key from notesUnlockAsync; callback(ok, error)
    Q_INVOKABLE void notesSaveAsync(const QString &text, const QJSValue &callback);
    Q_INVOKABLE void notesLock();

    Q_INVOKABLE void refreshHeightAsync();

    //! export/import key images
    Q_INVOKABLE bool exportKeyImages(const QString& path, bool all = false);
    Q_INVOKABLE bool importKeyImages(const QString& path);

    //! export/import outputs
    Q_INVOKABLE bool exportOutputs(const QString& path, bool all = false);
    Q_INVOKABLE bool importOutputs(const QString& path);

    //! scan transactions
    Q_INVOKABLE bool scanTransactions(const QVector<QString> &txids);

    Q_INVOKABLE void setupBackgroundSync(const BackgroundSyncType background_sync_type, const QString &wallet_password);
    Q_INVOKABLE BackgroundSyncType getBackgroundSyncType() const;
    Q_INVOKABLE bool isBackgroundWallet() const;
    Q_INVOKABLE bool isBackgroundSyncing() const;

    //! scan in the background with just the view key (wipe the spend key)
    Q_INVOKABLE void startBackgroundSync();

    //! bring the spend key back and process background synced txs
    Q_INVOKABLE void stopBackgroundSync(const QString &password);

    //! refreshes the wallet
    Q_INVOKABLE bool refresh(bool historyAndSubaddresses = true);

    // pause/resume refresh
    Q_INVOKABLE void startRefresh();
    Q_INVOKABLE void pauseRefresh();

    //! creates async transaction
    Q_INVOKABLE void createTransactionAsync(
        const QVector<QString> &destinationAddresses,
        const QString &payment_id,
        const QVector<QString> &destinationAmounts,
        quint32 mixin_count,
        PendingTransaction::Priority priority,
        quint64 requestId);

    //! creates transaction with all outputs
    Q_INVOKABLE PendingTransaction * createTransactionAll(const QString &dst_addr, const QString &payment_id,
                                                       quint32 mixin_count, PendingTransaction::Priority priority);

    //! creates async transaction with all outputs
    Q_INVOKABLE void createTransactionAllAsync(const QString &dst_addr, const QString &payment_id,
                                               quint32 mixin_count, PendingTransaction::Priority priority,
                                               quint64 requestId);

    //! creates sweep unmixable transaction
    Q_INVOKABLE PendingTransaction * createSweepUnmixableTransaction();

    //! creates async sweep unmixable transaction
    Q_INVOKABLE void createSweepUnmixableTransactionAsync(quint64 requestId);

    //! Sign a transfer from file
    Q_INVOKABLE UnsignedTransaction * loadTxFile(const QString &fileName);

    //! Submit a transfer from file
    Q_INVOKABLE bool submitTxFile(const QString &fileName) const;

    //! asynchronous transaction commit
    Q_INVOKABLE void commitTransactionAsync(PendingTransaction * t);

    //! deletes transaction and frees memory
    Q_INVOKABLE void disposeTransaction(PendingTransaction * t);

    //! deletes unsigned transaction and frees memory
    Q_INVOKABLE void disposeTransaction(UnsignedTransaction * t);

    Q_INVOKABLE void estimateTransactionFeeAsync(
        const QVector<QString> &destinationAddresses,
        const QVector<quint64> &amounts,
        PendingTransaction::Priority priority,
        const QJSValue &callback);

    //! returns transaction history
    TransactionHistory * history() const;

    //! returns transaction history model
    TransactionHistorySortFilterModel *historyModel() const;

    //! returns Address book
    AddressBook *addressBook() const;

    //! returns adress book model
    AddressBookModel *addressBookModel() const;

    //! returns subaddress
    Subaddress *subaddress();

    //! returns subadress model
    SubaddressModel *subaddressModel();

    //! returns subaddress account
    SubaddressAccount *subaddressAccount() const;

    //! returns subadress account model
    SubaddressAccountModel *subaddressAccountModel() const;

    //! generate payment id
    Q_INVOKABLE QString generatePaymentId() const;

    //! integrated address
    Q_INVOKABLE QString integratedAddress(const QString &paymentId) const;

    //! signing a message
    Q_INVOKABLE QString signMessage(const QString &message, bool filename = false, const QString &address = QString()) const;

    //! verify a signed message
    Q_INVOKABLE bool verifySignedMessage(const QString &message, const QString &address, const QString &signature, bool filename = false) const;

    //! verify a signed message and return the signature version and key type
    Q_INVOKABLE QVariantMap verifySignedMessageWithDetails(const QString &message, const QString &address, const QString &signature, bool filename = false) const;

    //! Parse URI
    Q_INVOKABLE bool parse_uri(const QString &uri, QString &address, QString &payment_id, uint64_t &amount, QString &tx_description, QString &recipient_name, QVector<QString> &unknown_parameters, QString &error);
    //! Make URI
    Q_INVOKABLE QString make_uri(const QString &address, const QString &amount = "", const QString &tx_description = "", const QString &recipient_name = "") const;

    //! Namespace your cacheAttribute keys to avoid collisions
    Q_INVOKABLE bool setCacheAttribute(const QString &key, const QString &val);
    Q_INVOKABLE QString getCacheAttribute(const QString &key) const;

    Q_INVOKABLE bool setUserNote(const QString &txid, const QString &note);
    Q_INVOKABLE QString getUserNote(const QString &txid) const;
    Q_INVOKABLE QString getTxKey(const QString &txid) const;
    Q_INVOKABLE void getTxKeyAsync(const QString &txid, const QJSValue &callback);
    Q_INVOKABLE QString checkTxKey(const QString &txid, const QString &tx_key, const QString &address);
    Q_INVOKABLE QString getTxProof(const QString &txid, const QString &address, const QString &message) const;
    Q_INVOKABLE void getTxProofAsync(const QString &txid, const QString &address, const QString &message, const QJSValue &callback);
    Q_INVOKABLE QString checkTxProof(const QString &txid, const QString &address, const QString &message, const QString &signature);
    Q_INVOKABLE QString getSpendProof(const QString &txid, const QString &message) const;
    Q_INVOKABLE void getSpendProofAsync(const QString &txid, const QString &message, const QJSValue &callback);
    Q_INVOKABLE QString checkSpendProof(const QString &txid, const QString &message, const QString &signature) const;
    Q_INVOKABLE QString getReserveProof(bool all, quint32 account_index, const QString &amount, const QString &message) const;
    Q_INVOKABLE QString checkReserveProof(const QString &address, const QString &message, const QString &signature) const;
    // Rescan spent outputs
    Q_INVOKABLE bool rescanSpent();

    // check if fork rules should be used
    Q_INVOKABLE bool useForkRules(quint8 version, quint64 earlyBlocks = 0) const;

    //! Get wallet keys
    QString getSecretViewKey() const {return QString::fromStdString(m_walletImpl->secretViewKey());}
    QString getPublicViewKey() const {return QString::fromStdString(m_walletImpl->publicViewKey());}
    QString getSecretSpendKey() const {return QString::fromStdString(m_walletImpl->secretSpendKey());}
    QString getPublicSpendKey() const {return QString::fromStdString(m_walletImpl->publicSpendKey());}

    quint64 getWalletCreationHeight() const {return m_walletImpl->getRefreshFromBlockHeight();}
    void setWalletCreationHeight(quint64 height);

    QString getDaemonLogPath() const;
    QString getWalletLogPath() const;

    // Rings
    Q_INVOKABLE QString getRing(const QString &key_image);
    Q_INVOKABLE QString getRings(const QString &txid);
    Q_INVOKABLE bool setRing(const QString &key_image, const QString &ring, bool relative);

    // key reuse mitigation options
    Q_INVOKABLE void segregatePreForkOutputs(bool segregate);
    Q_INVOKABLE void segregationHeight(quint64 height);
    Q_INVOKABLE void keyReuseMitigation2(bool mitigation);

    // Passphrase entry for hardware wallets
    Q_INVOKABLE void onPassphraseEntered(const QString &passphrase, bool enter_on_device, bool entry_abort=false);
    virtual void onWalletPassphraseNeeded(bool on_device) override;

    // Pairing code entry for Trezor Safe 7 and newer
    Q_INVOKABLE void onPairingCodeEntered(const QString &code, bool entry_abort=false);
    virtual void onWalletPairingCodeNeeded() override;

    // TODO: setListenter() when it implemented in API
signals:
    // findAddressesAsync progress (from the worker thread, delivered queued)
    void addressSearchProgress(double scanned, double total) const;  // total 0: endless search
    void addressSearchHit(const QString &json) const;  // json array of the matches found since the last tick
    // emitted on every event happened with wallet
    // (money sent/received, new block)
    void updated();

    // emitted when refresh process finished (could take a long time)
    // signalling only after we
    void refreshed();

    void moneySpent(const QString &txId, quint64 amount);
    void moneyReceived(const QString &txId, quint64 amount);
    void unconfirmedMoneyReceived(const QString &txId, quint64 amount);
    void newBlock(quint64 height, quint64 targetHeight);
    void backgroundSyncSetup() const;
    void backgroundSyncStarted() const;
    void backgroundSyncStopped() const;
    void addressBookChanged() const;
    void historyModelChanged() const;
    void walletCreationHeightChanged();
    void deviceButtonRequest(quint64 buttonCode);
    void deviceButtonPressed();
    void walletPassphraseNeeded(bool onDevice);
    void walletPairingCodeNeeded();
    void transactionCommitted(bool status, PendingTransaction *t, const QStringList& txid);
    void heightRefreshed(quint64 walletHeight, quint64 daemonHeight, quint64 targetHeight) const;
    void deviceShowAddressShowed();
    void deviceFeaturesReceived(const QString &json, const QString &error);
    void deviceSettingsApplied(bool ok, const QString &error);
    void deviceBrightnessDone(bool ok, const QString &error);

    // emitted when transaction is created async
    void transactionCreated(
        PendingTransaction *transaction,
        const QVector<QString> &addresses,
        const QString &paymentId,
        quint32 mixinCount,
        quint64 requestId);

    void connectionStatusChanged(int status) const;
    void currentSubaddressAccountChanged() const;
    void disconnectedChanged() const;
    void initializingChanged() const;
    void proxyAddressChanged() const;
    void refreshingChanged() const;

private:
    Wallet(QObject * parent = nullptr);
    Wallet(Monero::Wallet *w, QObject * parent = 0);
    ~Wallet();

    //! returns current wallet's block height
    //! (can be less than daemon's blockchain height when wallet sync in progress)
    quint64 blockChainHeight() const;

    //! returns daemon's blockchain height
    quint64 daemonBlockChainHeight() const;

    //! returns daemon's blockchain target height
    quint64 daemonBlockChainTargetHeight() const;

    //! initializes wallet
    bool init(
        const QString &daemonAddress,
        const QString &daemonUsername,
        const QString &daemonPassword,
        bool trustedDaemon,
        quint64 upperTransactionLimit,
        bool isRecovering,
        bool isRecoveringFromDevice,
        quint64 restoreHeight,
        const QString& proxyAddress);

    PendingTransaction *createTransaction(
        const QVector<QString> &destinationAddresses,
        const QString &payment_id,
        const QVector<QString> &destinationAmounts,
        quint32 mixin_count,
        PendingTransaction::Priority priority);

    bool disconnected() const;
    bool initializing() const;
    bool refreshing() const;
    void refreshingSet(bool value);
    void setConnectionStatus(ConnectionStatus value);
    QString getProxyAddress() const;
    void setProxyAddress(QString address);
    void startRefreshThread();

private:
    friend class WalletManager;
    friend class WalletListenerImpl;
    //! libwallet's
    Monero::Wallet * m_walletImpl;
    // history lifetime managed by wallet;
    TransactionHistory * m_history;
    // Used for UI history view
    mutable TransactionHistoryModel * m_historyModel;
    mutable TransactionHistorySortFilterModel * m_historySortFilterModel;
    AddressBook * m_addressBook;
    mutable AddressBookModel * m_addressBookModel;
    mutable QElapsedTimer m_daemonBlockChainHeightTime;
    mutable quint64 m_daemonBlockChainHeight;
    int     m_daemonBlockChainHeightTtl;
    mutable QElapsedTimer m_daemonBlockChainTargetHeightTime;
    mutable quint64 m_daemonBlockChainTargetHeight;
    int     m_daemonBlockChainTargetHeightTtl;
    mutable ConnectionStatus m_connectionStatus;
    int     m_connectionStatusTtl;
    mutable QElapsedTimer m_connectionStatusTime;
    bool m_disconnected;
    std::atomic<bool> m_initialized;
    std::atomic<bool> m_initializing;
    uint32_t m_currentSubaddressAccount;
    std::atomic<bool> m_addressSearchCancel{false};
    // mined addresses whose balance is outside every account (see addMinedAddressAsync)
    quint64 minedOutsideAccounts(bool unlocked) const;
    // balance of the mined addresses inside an existing account (taken out of that account's balance)
    quint64 minedInAccount(quint32 account, bool unlocked) const;
    // address indexes a normal send from `account` may use (all funded ones but the mined); empty = all
    std::set<uint32_t> spendableIndexes(quint32 account) const;
    // address of the primary account that takes the change of a send from a mined address (normally 0:1)
    quint32 changeIndex() const;
    mutable std::mutex m_minedMutex;
    std::set<std::pair<quint32, quint32>> m_mined;
    std::atomic<int> m_spendAccount{-1}, m_spendIndex{-1};
    std::atomic<bool> m_minedActive{false};
    // the mined addresses
    std::set<std::pair<quint32, quint32>> minedEntries() const;
    // spend source for a send: the explicit one, or (mined account selected) the richest mined address
    std::pair<int, int> spendSourceFor() const;
    Subaddress * m_subaddress;
    mutable SubaddressModel * m_subaddressModel;
    SubaddressAccount * m_subaddressAccount;
    mutable SubaddressAccountModel * m_subaddressAccountModel;
    QMutex m_asyncMutex;
    QMutex m_connectionStatusMutex;
    std::atomic<bool> m_connectionStatusRunning;
    std::atomic<bool> m_heightRefreshRunning{false};
    QString m_daemonUsername;
    QString m_daemonPassword;
    QString m_proxyAddress;
    mutable QMutex m_proxyMutex;
    QMutex m_proxyUpdateMutex;
    std::atomic<size_t> m_proxyGeneration{0};
    std::atomic<bool> m_refreshNow;
    std::atomic<bool> m_refreshEnabled;
    std::atomic<bool> m_refreshing;
    std::atomic<bool> m_refreshThreadStarted;
    WalletListenerImpl *m_walletListener;
    mutable QMutex m_notesMutex;
    QByteArray m_notesKey;
    QByteArray m_notesSalt;
    // own thread: the shared pool can be full of slow network requests
    QThreadPool m_notesPool;
    void runNotesTask(std::function<QJSValueList()> task, const QJSValueList &fallback, const QJSValue &callback);
    // the wallet's own threads (its sync loop holds one all the time), apart from the network requests
    QThreadPool m_pool;
    FutureScheduler m_scheduler;
};



#endif // WALLET_H
