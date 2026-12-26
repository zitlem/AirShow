// test_security.cpp — Unit tests for SecurityManager and AppSettings security extensions
// Phase 07 Plan 01: Security & Hardening
//
// Coverage:
//   SEC-01: Device approval prompts and trusted device list
//   SEC-02: PIN pairing settings persistence
//   SEC-03: RFC1918 / link-local / loopback network filtering

#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QHostAddress>
#include <QTemporaryDir>
#include <QSettings>
#include <QTimer>
#include <QElapsedTimer>
#include <QEventLoop>
#include <atomic>
#include <thread>

#include "security/SecurityManager.h"
#include "settings/AppSettings.h"

// ---------------------------------------------------------------------------
// Test environment: QCoreApplication is required for QMetaObject::invokeMethod
// ---------------------------------------------------------------------------
class SecurityTestEnvironment : public ::testing::Environment {
public:
    static int    argc;
    static char** argv;
    void SetUp() override {
        // QCoreApplication is a singleton — create once for the whole suite.
        if (!QCoreApplication::instance()) {
            app = new QCoreApplication(argc, argv);
        }
        // Isolate each test run in a temporary config directory so QSettings
        // do not persist between test runs or interfere with real config files.
        QCoreApplication::setOrganizationName("TestOrg");
        QCoreApplication::setApplicationName("TestSecApp");
    }

private:
    QCoreApplication* app = nullptr;
};

int    SecurityTestEnvironment::argc   = 0;
char** SecurityTestEnvironment::argv   = nullptr;

// Helper: clear test-scoped QSettings before each test
static void clearTestSettings() {
    QSettings s;
    s.remove("security");
    s.sync();
}

// ---------------------------------------------------------------------------
// SEC-03 — isLocalNetwork() RFC1918 / link-local / loopback checks
// ---------------------------------------------------------------------------
class IsLocalNetworkTest : public ::testing::Test {};

TEST_F(IsLocalNetworkTest, RFC1918TenNet) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("10.0.0.1")));
}

TEST_F(IsLocalNetworkTest, RFC1918TenNetBroadcast) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("10.255.255.255")));
}

TEST_F(IsLocalNetworkTest, RFC1918OneSevenTwo) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("172.16.5.1")));
}

TEST_F(IsLocalNetworkTest, RFC1918OneSevenTwoEnd) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("172.31.255.255")));
}

TEST_F(IsLocalNetworkTest, RFC1918OneNineTwo) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("192.168.1.1")));
}

TEST_F(IsLocalNetworkTest, LinkLocal) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("169.254.1.1")));
}

TEST_F(IsLocalNetworkTest, LoopbackAllowed) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("127.0.0.1")));
}

TEST_F(IsLocalNetworkTest, IPv6LoopbackAllowed) {
    EXPECT_TRUE(airshow::SecurityManager::isLocalNetwork(QHostAddress("::1")));
}

TEST_F(IsLocalNetworkTest, PublicIPRejected) {
    EXPECT_FALSE(airshow::SecurityManager::isLocalNetwork(QHostAddress("8.8.8.8")));
}

TEST_F(IsLocalNetworkTest, PublicIPRejected2) {
    EXPECT_FALSE(airshow::SecurityManager::isLocalNetwork(QHostAddress("1.2.3.4")));
}

TEST_F(IsLocalNetworkTest, PublicIPRejected3) {
    EXPECT_FALSE(airshow::SecurityManager::isLocalNetwork(QHostAddress("203.0.113.1")));
}

// ---------------------------------------------------------------------------
// SEC-02 — AppSettings PIN persistence
// ---------------------------------------------------------------------------
class AppSettingsPinTest : public ::testing::Test {
protected:
    void SetUp() override { clearTestSettings(); }
    void TearDown() override { clearTestSettings(); }
};

TEST_F(AppSettingsPinTest, RequireApprovalDefault) {
    airshow::AppSettings s;
    EXPECT_TRUE(s.requireApproval());
}

TEST_F(AppSettingsPinTest, PinEnabledDefault) {
    airshow::AppSettings s;
    EXPECT_FALSE(s.pinEnabled());
}

TEST_F(AppSettingsPinTest, PinDefault) {
    airshow::AppSettings s;
    EXPECT_EQ(s.pin(), QString());
}

TEST_F(AppSettingsPinTest, TrustedDevicesDefault) {
    airshow::AppSettings s;
    EXPECT_TRUE(s.trustedDevices().isEmpty());
}

TEST_F(AppSettingsPinTest, PinSettingsRoundTrip) {
    airshow::AppSettings s;
    s.setPinEnabled(true);
    EXPECT_TRUE(s.pinEnabled());
}

TEST_F(AppSettingsPinTest, PinValueRoundTrip) {
    airshow::AppSettings s;
    s.setPin("1234");
    EXPECT_EQ(s.pin(), "1234");
}

TEST_F(AppSettingsPinTest, RequireApprovalRoundTrip) {
    airshow::AppSettings s;
    s.setRequireApproval(false);
    EXPECT_FALSE(s.requireApproval());
}

TEST_F(AppSettingsPinTest, IsValidPin) {
    EXPECT_TRUE(airshow::SecurityManager::isValidPin("0000"));
    EXPECT_TRUE(airshow::SecurityManager::isValidPin("0123"));
    EXPECT_TRUE(airshow::SecurityManager::isValidPin("9999"));
    EXPECT_FALSE(airshow::SecurityManager::isValidPin(""));
    EXPECT_FALSE(airshow::SecurityManager::isValidPin("123"));
    EXPECT_FALSE(airshow::SecurityManager::isValidPin("12345"));
    EXPECT_FALSE(airshow::SecurityManager::isValidPin("12a4"));
    EXPECT_FALSE(airshow::SecurityManager::isValidPin(" 123"));
}

TEST_F(AppSettingsPinTest, PinGeneratedWhenEnabledAndMissing) {
    airshow::AppSettings s;
    s.setPinEnabled(true);
    airshow::SecurityManager mgr(s);
    EXPECT_TRUE(airshow::SecurityManager::isValidPin(s.pin()));
    EXPECT_EQ(mgr.pin(), s.pin());
}

TEST_F(AppSettingsPinTest, PinReplacedWhenMalformed) {
    airshow::AppSettings s;
    s.setPinEnabled(true);
    s.setPin("12");
    airshow::SecurityManager mgr(s);
    EXPECT_TRUE(airshow::SecurityManager::isValidPin(s.pin()));
}

TEST_F(AppSettingsPinTest, ValidPinKept) {
    airshow::AppSettings s;
    s.setPinEnabled(true);
    s.setPin("0420");
    airshow::SecurityManager mgr(s);
    EXPECT_EQ(s.pin(), "0420");
}

TEST_F(AppSettingsPinTest, PinPairedClientsRoundTrip) {
    airshow::AppSettings s;
    EXPECT_TRUE(s.pinPairedClients().isEmpty());
    s.addPinPairedClient("a2V5MQ==");
    s.addPinPairedClient("a2V5MQ==");  // no duplicates
    s.addPinPairedClient("k/+2=");
    EXPECT_EQ(s.pinPairedClients(), QStringList({"a2V5MQ==", "k/+2="}));
    s.clearPinPairedClients();
    EXPECT_TRUE(s.pinPairedClients().isEmpty());
}

TEST_F(AppSettingsPinTest, ChangingPinForgetsPairedClients) {
    airshow::AppSettings s;
    s.setPin("1111");
    s.addPinPairedClient("a2V5MQ==");
    s.setPin("1111");  // same PIN: keep pairings
    EXPECT_EQ(s.pinPairedClients().size(), 1);
    s.setPin("2222");
    EXPECT_TRUE(s.pinPairedClients().isEmpty());
}

TEST_F(AppSettingsPinTest, SecurityManagerChecksPairedClients) {
    airshow::AppSettings s;
    s.setPinEnabled(true);
    s.setPin("1234");
    airshow::SecurityManager mgr(s);
    EXPECT_FALSE(mgr.isPinPairedClient("a2V5MQ=="));
    EXPECT_FALSE(mgr.isPinPairedClient(""));
    mgr.addPinPairedClient("a2V5MQ==");
    EXPECT_TRUE(mgr.isPinPairedClient("a2V5MQ=="));
    EXPECT_FALSE(mgr.isPinPairedClient("b3RoZXI="));
}

TEST_F(AppSettingsPinTest, NoPinGeneratedWhenDisabled) {
    airshow::AppSettings s;
    airshow::SecurityManager mgr(s);
    EXPECT_EQ(s.pin(), QString());
}

// ---------------------------------------------------------------------------
// SEC-01 — AppSettings trusted device list persistence
// ---------------------------------------------------------------------------
class AppSettingsTrustedDeviceTest : public ::testing::Test {
protected:
    void SetUp() override { clearTestSettings(); }
    void TearDown() override { clearTestSettings(); }
};

TEST_F(AppSettingsTrustedDeviceTest, TrustedDevicePersists) {
    {
        airshow::AppSettings s;
        s.addTrustedDevice("AA:BB:CC:DD:EE:FF");
    }
    // New instance reads from same QSettings backing store
    airshow::AppSettings s2;
    EXPECT_TRUE(s2.trustedDevices().contains("AA:BB:CC:DD:EE:FF"));
}

TEST_F(AppSettingsTrustedDeviceTest, ClearTrustedDevices) {
    airshow::AppSettings s;
    s.addTrustedDevice("AA:BB:CC:DD:EE:FF");
    s.addTrustedDevice("11:22:33:44:55:66");
    s.clearTrustedDevices();
    EXPECT_TRUE(s.trustedDevices().isEmpty());
}

TEST_F(AppSettingsTrustedDeviceTest, RemoveTrustedDevice) {
    airshow::AppSettings s;
    s.addTrustedDevice("AA:BB:CC");
    s.addTrustedDevice("DD:EE:FF");
    s.removeTrustedDevice("AA:BB:CC");
    EXPECT_FALSE(s.trustedDevices().contains("AA:BB:CC"));
    EXPECT_TRUE(s.trustedDevices().contains("DD:EE:FF"));
}

TEST_F(AppSettingsTrustedDeviceTest, AddTrustedDeviceNoDuplicate) {
    airshow::AppSettings s;
    s.addTrustedDevice("AA:BB:CC");
    s.addTrustedDevice("AA:BB:CC");
    EXPECT_EQ(s.trustedDevices().size(), 1);
}

// ---------------------------------------------------------------------------
// SEC-01 — SecurityManager::checkConnection() approval logic
// ---------------------------------------------------------------------------
class SecurityManagerCheckTest : public ::testing::Test {
protected:
    void SetUp() override {
        clearTestSettings();
        settings = std::make_unique<airshow::AppSettings>();
        // Use a short timeout for tests (100 ms) to keep test suite fast
        manager  = std::make_unique<airshow::SecurityManager>(*settings);
        manager->setApprovalTimeoutMs(100);
    }
    void TearDown() override {
        manager.reset();
        settings.reset();
        clearTestSettings();
    }

    std::unique_ptr<airshow::AppSettings>   settings;
    std::unique_ptr<airshow::SecurityManager> manager;
};

TEST_F(SecurityManagerCheckTest, RequireApprovalFalseSkipsPrompt) {
    settings->setRequireApproval(false);
    // Should return immediately (true) without emitting requestApproval
    bool result = manager->checkConnection("Device", "AirPlay", "some-id");
    EXPECT_TRUE(result);
}

TEST_F(SecurityManagerCheckTest, TrustedDeviceSkipsPrompt) {
    settings->setRequireApproval(true);
    settings->addTrustedDevice("AA:BB:CC");
    bool result = manager->checkConnection("Device", "AirPlay", "AA:BB:CC");
    EXPECT_TRUE(result);
}

TEST_F(SecurityManagerCheckTest, TimeoutAutoDenies) {
    settings->setRequireApproval(true);
    // "unknown-device" is not in trusted list and nobody will release the semaphore
    bool result = manager->checkConnection("Unknown", "AirPlay", "unknown-device");
    EXPECT_FALSE(result);
}

TEST_F(SecurityManagerCheckTest, ResolveApprovalGrants) {
    settings->setRequireApproval(true);
    // Use a longer timeout for the approval grant test so the event loop has
    // time to dispatch the queued signal before the semaphore times out.
    manager->setApprovalTimeoutMs(2000);

    // Connect: when requestApproval fires on the Qt thread, immediately resolve it
    QObject::connect(manager.get(), &airshow::SecurityManager::requestApproval,
                     manager.get(), [&](const QString& requestId, const QString&, const QString&) {
                         manager->resolveApproval(requestId, true);
                     }, Qt::DirectConnection);

    // Run checkConnection on a background std::thread so the Qt event loop is
    // free to dispatch the QueuedConnection signal to resolveApproval.
    std::atomic<bool> threadResult{false};
    std::atomic<bool> threadDone{false};
    std::thread worker([&]() {
        threadResult = manager->checkConnection("MyDevice", "DLNA", "device-xyz");
        threadDone   = true;
    });

    // Pump the event loop while waiting for the background thread to finish.
    // The background thread emits requestApproval via QueuedConnection; the Qt
    // event loop delivers it here, resolveApproval() releases the semaphore,
    // and checkConnection() returns true on the background thread.
    while (!threadDone.load()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    worker.join();

    EXPECT_TRUE(threadResult.load());
}

// ---------------------------------------------------------------------------
// Main — register environment (provides QCoreApplication)
// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    // Capture argc/argv only after InitGoogleTest has removed its own flags:
    // QCoreApplication keeps a reference to argc and reads argv[0..argc-1], so a
    // stale count past the compacted argv crashes it (seen on Windows).
    SecurityTestEnvironment::argc = argc;
    SecurityTestEnvironment::argv = argv;
    ::testing::AddGlobalTestEnvironment(new SecurityTestEnvironment);
    return RUN_ALL_TESTS();
}

// Asynchronous approval (Cast, Miracast) remembers approved devices like the
// sync path: approving adds the identifier to the trusted list, so the next
// connection from the same device is admitted without a prompt.
TEST_F(SecurityManagerCheckTest, AsyncApprovalIsRemembered) {
    settings->setRequireApproval(true);
    QString requestId;
    int prompts = 0;
    QObject::connect(manager.get(), &airshow::SecurityManager::requestApproval,
                     manager.get(), [&](const QString& id, const QString&, const QString&) {
                         requestId = id;
                         ++prompts;
                     }, Qt::DirectConnection);

    int result = -1;
    manager->checkConnectionAsync("Laptop", "Miracast", "miracast:abc123",
                                  [&](bool approved) { result = approved; });
    ASSERT_EQ(prompts, 1);
    manager->resolveApproval(requestId, true);
    EXPECT_EQ(result, 1);
    EXPECT_TRUE(settings->trustedDevices().contains("miracast:abc123"));

    // Second connection: admitted at once, no prompt
    result = -1;
    manager->checkConnectionAsync("Laptop", "Miracast", "miracast:abc123",
                                  [&](bool approved) { result = approved; });
    EXPECT_EQ(prompts, 1);
    EXPECT_EQ(result, 1);
}

TEST_F(SecurityManagerCheckTest, AsyncDenialIsNotRemembered) {
    settings->setRequireApproval(true);
    QString requestId;
    QObject::connect(manager.get(), &airshow::SecurityManager::requestApproval,
                     manager.get(), [&](const QString& id, const QString&, const QString&) {
                         requestId = id;
                     }, Qt::DirectConnection);
    int result = -1;
    manager->checkConnectionAsync("Phone", "Miracast", "miracast:749678291932594a",
                                  [&](bool approved) { result = approved; });
    manager->resolveApproval(requestId, false);
    EXPECT_EQ(result, 0);
    EXPECT_TRUE(settings->trustedDevices().isEmpty());
}

// ---------------------------------------------------------------------------
// airshow --list-remembered / --forget-remembered
// ---------------------------------------------------------------------------
#include "settings/RememberedDevices.h"
#include <QTextStream>

class RememberedDevicesTest : public ::testing::Test {
protected:
    void SetUp() override { clearTestSettings(); }
    void TearDown() override { clearTestSettings(); }

    int run(const QStringList& args) {
        out.clear();
        err.clear();
        QTextStream o(&out), e(&err);
        const int rc = airshow::runRememberedDevicesCommand(args, settings, o, e);
        o.flush();
        e.flush();
        return rc;
    }

    airshow::AppSettings settings;
    QString out, err;
};

TEST_F(RememberedDevicesTest, RecognizesCommands) {
    using airshow::isRememberedDevicesCommand;
    EXPECT_TRUE(isRememberedDevicesCommand({"--list-remembered"}));
    EXPECT_TRUE(isRememberedDevicesCommand({"--forget-remembered", "all"}));
    EXPECT_TRUE(isRememberedDevicesCommand({"--forget-remembered=all"}));
    EXPECT_FALSE(isRememberedDevicesCommand({"--no-beacon"}));
    EXPECT_FALSE(isRememberedDevicesCommand({}));
}

TEST_F(RememberedDevicesTest, ListsWithNames) {
    EXPECT_EQ(run({"--list-remembered"}), 0);
    EXPECT_EQ(out, "No remembered devices.\n");

    settings.addTrustedDevice("miracast:abc", "Laptop", "Miracast");
    settings.addTrustedDevice("192.168.1.5");  // older entry: no name
    EXPECT_EQ(run({"--list-remembered"}), 0);
    EXPECT_EQ(out, "miracast:abc  Laptop (Miracast)\n192.168.1.5\n");
}

TEST_F(RememberedDevicesTest, ForgetsByIdentifierOrName) {
    settings.addTrustedDevice("miracast:abc", "Laptop", "Miracast");
    settings.addTrustedDevice("miracast:749678291932594a", "Phone", "Miracast");
    settings.addTrustedDevice("AA:BB:CC:DD:EE:FF", "Phone", "AirPlay");

    EXPECT_EQ(run({"--forget-remembered", "miracast:abc"}), 0);
    EXPECT_EQ(out, "Forgot Laptop (Miracast): miracast:abc\n");
    EXPECT_FALSE(settings.trustedDevices().contains("miracast:abc"));
    EXPECT_TRUE(settings.trustedDeviceName("miracast:abc").isEmpty());

    // A name forgets every device with it (case-insensitive)
    EXPECT_EQ(run({"--forget-remembered=phone"}), 0);
    EXPECT_TRUE(settings.trustedDevices().isEmpty());
}

TEST_F(RememberedDevicesTest, ForgetAllAndErrors) {
    settings.addTrustedDevice("a", "A", "DLNA");
    settings.addTrustedDevice("b");
    EXPECT_EQ(run({"--forget-remembered", "nope"}), 1);
    EXPECT_TRUE(err.contains("No remembered device 'nope'"));
    EXPECT_EQ(settings.trustedDevices().size(), 2);

    EXPECT_EQ(run({"--forget-remembered"}), 2);  // missing argument

    EXPECT_EQ(run({"--forget-remembered", "all"}), 0);
    EXPECT_EQ(out, "Forgot 2 devices.\n");
    EXPECT_TRUE(settings.trustedDevices().isEmpty());
    EXPECT_TRUE(settings.trustedDeviceName("a").isEmpty());
}

// Approving through the prompt stores the device's name and protocol for listing
TEST_F(SecurityManagerCheckTest, ApprovalStoresDeviceName) {
    settings->setRequireApproval(true);
    QString requestId;
    QObject::connect(manager.get(), &airshow::SecurityManager::requestApproval,
                     manager.get(), [&](const QString& id, const QString&, const QString&) {
                         requestId = id;
                     }, Qt::DirectConnection);
    manager->checkConnectionAsync("Daniel's Laptop", "Miracast", "miracast:749678",
                                  [](bool) {});
    manager->resolveApproval(requestId, true);
    EXPECT_EQ(settings->trustedDeviceName("miracast:749678"), "Daniel's Laptop");
    EXPECT_EQ(settings->trustedDeviceProtocol("miracast:749678"), "Miracast");
}

// --approval known-only: remembered devices are admitted, others rejected
// without a prompt (no requestApproval, so no session hook runs)
TEST_F(SecurityManagerCheckTest, KnownOnlyRejectsUnknownWithoutPrompt) {
    settings->setRequireApproval(false);  // overridden by the mode
    manager->setApprovalMode(airshow::SecurityManager::ApprovalMode::KnownOnly);
    settings->addTrustedDevice("miracast:known", "Laptop", "Miracast");
    int prompts = 0;
    QObject::connect(manager.get(), &airshow::SecurityManager::requestApproval,
                     manager.get(), [&](const QString&, const QString&, const QString&) {
                         ++prompts;
                     }, Qt::DirectConnection);

    int result = -1;
    manager->checkConnectionAsync("Laptop", "Miracast", "miracast:known",
                                  [&](bool ok) { result = ok; });
    EXPECT_EQ(result, 1);
    manager->checkConnectionAsync("Stranger", "Miracast", "miracast:other",
                                  [&](bool ok) { result = ok; });
    EXPECT_EQ(result, 0);
    EXPECT_FALSE(manager->checkConnection("Stranger", "DLNA", "10.0.0.9"));
    EXPECT_TRUE(manager->checkConnection("Laptop", "Miracast", "miracast:known"));
    EXPECT_EQ(prompts, 0);
}

// --approval prompt asks even when the requireApproval setting is off
TEST_F(SecurityManagerCheckTest, PromptModeOverridesSetting) {
    settings->setRequireApproval(false);
    manager->setApprovalMode(airshow::SecurityManager::ApprovalMode::Prompt);
    int prompts = 0;
    QObject::connect(manager.get(), &airshow::SecurityManager::requestApproval,
                     manager.get(), [&](const QString&, const QString&, const QString&) {
                         ++prompts;
                     }, Qt::DirectConnection);
    manager->checkConnectionAsync("Phone", "Miracast", "wifi-direct:aa", [](bool) {});
    EXPECT_EQ(prompts, 1);
}

TEST_F(SecurityManagerCheckTest, TimeoutDismissesPromptAndRejectsLateApproval) {
    settings->setRequireApproval(true);
    QString shown, finished;
    QObject::connect(manager.get(), &airshow::SecurityManager::requestApproval,
                     [&](const QString& id) { shown = id; });
    QObject::connect(manager.get(), &airshow::SecurityManager::approvalFinished,
                     [&](const QString& id) { finished = id; });
    bool allowed = true;
    std::thread worker([&] {
        allowed = manager->checkConnection("Phone", "AirPlay", "expired");
    });
    QElapsedTimer timer;
    timer.start();
    while (shown.isEmpty() && timer.elapsed() < 1000)
        QCoreApplication::processEvents();
    worker.join();
    EXPECT_FALSE(allowed);
    ASSERT_FALSE(shown.isEmpty());
    // Simulate a click already queued ahead of the timeout notification.
    manager->resolveApproval(shown, true);
    QCoreApplication::processEvents();
    EXPECT_EQ(finished, shown);
    EXPECT_FALSE(settings->trustedDevices().contains("expired"));
}

TEST_F(SecurityManagerCheckTest, AsyncTimeoutDeniesOnceAndDiscardsCallback) {
    settings->setRequireApproval(true);
    QEventLoop loop;
    QString finished;
    QObject::connect(manager.get(), &airshow::SecurityManager::approvalFinished,
                     [&](const QString& id) { finished = id; loop.quit(); });
    QList<bool> answers;
    const auto id = manager->checkConnectionAsync("Phone", "Cast", "expired",
        [&](bool answer) { answers.append(answer); }, 10);
    QTimer::singleShot(1000, &loop, &QEventLoop::quit);
    loop.exec();
    EXPECT_FALSE(id.isEmpty());
    EXPECT_EQ(finished, id);
    manager->resolveApproval(id, true);
    EXPECT_EQ(answers, QList<bool>{false});
    EXPECT_FALSE(settings->trustedDevices().contains("expired"));
}
