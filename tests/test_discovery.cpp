// Wave 0 test stubs for Phase 2 Discovery & Protocol Abstraction
// Tests match VALIDATION.md per-task verification map.
// ctest -R filter names used in VALIDATION.md:
//   test_airplay_mdns, test_cast_mdns, test_dlna_ssdp, test_receiver_name, test_firewall

#include <gtest/gtest.h>
#include <QtCore/QCoreApplication>
#include <QSettings>
#include "settings/AppSettings.h"

#include <fstream>
#include <sstream>
#include "platform/WindowsFirewall.h"
#include "discovery/WifiDirectBeacon.h"
#include "discovery/LanInterface.h"

class DiscoveryTest : public ::testing::Test {};

// DISC-01: AirPlay mDNS advertisement
TEST_F(DiscoveryTest, test_airplay_mdns) {
    GTEST_SKIP() << "Avahi backend integration test — requires avahi-daemon on LAN";
}

// DISC-02: Google Cast mDNS advertisement
TEST_F(DiscoveryTest, test_cast_mdns) {
    GTEST_SKIP() << "Avahi backend integration test — requires avahi-daemon on LAN";
}

// DISC-03: DLNA SSDP advertisement
TEST_F(DiscoveryTest, test_dlna_ssdp) {
    // Verify MediaRenderer.xml template exists and has correct DLNA device type
    // Full advertisement test requires libupnp at runtime — SKIPPED in CI
    const std::string xmlPath =
        std::string(BUILD_DIR) + "/resources/dlna/MediaRenderer.xml";
    std::ifstream xmlFile(xmlPath);
    if (!xmlFile.is_open()) {
        GTEST_SKIP() << "MediaRenderer.xml not found at " << xmlPath
                     << " — run cmake --build first";
    }
    std::ostringstream buf;
    buf << xmlFile.rdbuf();
    const std::string xml = buf.str();
    EXPECT_NE(xml.find("urn:schemas-upnp-org:device:MediaRenderer:1"),
              std::string::npos)
        << "MediaRenderer.xml must declare MediaRenderer:1 device type";
    EXPECT_NE(xml.find("AVTransport"), std::string::npos)
        << "MediaRenderer.xml must include AVTransport service";
    EXPECT_NE(xml.find("RenderingControl"), std::string::npos)
        << "MediaRenderer.xml must include RenderingControl service";
}

// DISC-04: Receiver name persistence via QSettings
TEST_F(DiscoveryTest, test_receiver_name) {
    // Use a temporary QSettings scope so test does not pollute real settings
    QCoreApplication::setOrganizationName("AirShowTest");
    QCoreApplication::setApplicationName("AirShowTest");
    {
        QSettings s;
        s.remove("receiver/name");  // ensure clean state
        s.sync();
    }

    airshow::AppSettings settings;
    // Default should be the system hostname (not empty)
    QString defaultName = settings.receiverName();
    EXPECT_FALSE(defaultName.isEmpty()) << "Default receiver name must not be empty";

    // Set a custom name
    settings.setReceiverName("TestReceiver");
    EXPECT_EQ(settings.receiverName(), "TestReceiver");

    // Clean up
    {
        QSettings s;
        s.remove("receiver/name");
        s.sync();
    }
    QCoreApplication::setOrganizationName("AirShow");
    QCoreApplication::setApplicationName("AirShow");
}

// DISC-05: Windows firewall rule registration
TEST_F(DiscoveryTest, test_firewall) {
    // On Linux/macOS: registerRules() is a no-op that always returns true (D-14)
    // On Windows: requires COM/UAC — integration test only, skipped in CI
#ifdef _WIN32
    GTEST_SKIP() << "WindowsFirewall registerRules() requires COM/UAC on Windows — CI skip";
#else
    // Linux/macOS: verify no-op returns true
    EXPECT_TRUE(airshow::WindowsFirewall::registerRules())
        << "WindowsFirewall::registerRules() must return true on Linux/macOS (D-14)";
    EXPECT_TRUE(airshow::WindowsFirewall::rulesAlreadyRegistered())
        << "WindowsFirewall::rulesAlreadyRegistered() must return true on Linux/macOS (D-14)";
#endif
}

// MS-MICE Vendor Extension carried in Wi-Fi Direct probe responses. Windows only
// lists a Miracast-over-Infrastructure sink that sends it ([MS-MICE] 2.2.8).
// Same layout as the payload verified against a Windows 11 source.
TEST(WifiDirectBeaconTest, MiceVendorExtensionBytes) {
    const QByteArray ext = airshow::WifiDirectBeacon::buildMiceVendorExtension(
        QStringLiteral("airshow-host12"));
    EXPECT_EQ(ext.toHex(),
              QByteArray("000137"                 // Microsoft vendor ID
                         "2001" "0001" "05"       // Capability: MICE supported, version 1
                         "2002" "000e") +         // Host Name, 14 bytes
                  QByteArray("airshow-host12").toHex());
}

TEST(WifiDirectBeaconTest, WfdIesBytes) {
    EXPECT_EQ(airshow::WifiDirectBeacon::buildWfdIes(7236).toHex(),
              QByteArray("00" "0006" "0011" "1c44" "012c"   // device info: primary sink, available
                         "01" "0006" "000000000000"         // associated BSSID: none
                         "06" "0007" "00000000000000"));    // coupled sink: none
}

// SSDP must go out on the LAN adapter, not on whichever the OS lists first.
static airshow::LanCandidate adapter(const char* name, const char* ip,
                                     const char* mac = "A4:B1:C1:00:00:01",
                                     QNetworkInterface::InterfaceType type =
                                         QNetworkInterface::Ethernet) {
    return {QString::fromLatin1(name), QString::fromLatin1(mac),
            QHostAddress(QString::fromLatin1(ip)), type};
}

TEST(LanInterfaceTest, PrefersDefaultRouteOverAdapterListedFirst) {
    const QList<airshow::LanCandidate> list{
        adapter("Ethernet 2", "192.168.56.1", "0A:00:27:00:00:04"),
        adapter("Wi-Fi", "10.20.30.119", "A4:B1:C1:00:00:02", QNetworkInterface::Wifi)};
    EXPECT_EQ(airshow::chooseLanInterface(list, QHostAddress("10.20.30.119")), "Wi-Fi");
}

TEST(LanInterfaceTest, SkipsVirtualAdaptersWhenTheRouteIsAVpn) {
    const QList<airshow::LanCandidate> list{
        adapter("Ethernet 2", "192.168.56.1", "0A:00:27:00:00:04"),
        adapter("VMware Network Adapter VMnet8", "192.168.80.1", "00:50:56:C0:00:08"),
        adapter("Tailscale", "100.103.50.84", "", QNetworkInterface::Unknown),
        adapter("Ethernet", "192.168.1.20")};
    EXPECT_EQ(airshow::chooseLanInterface(list, QHostAddress("100.103.50.84")), "Ethernet");
}

TEST(LanInterfaceTest, UsesDefaultRouteOnAVirtualSwitch) {
    const QList<airshow::LanCandidate> list{
        adapter("vEthernet (External)", "192.168.1.30", "00:15:5D:00:00:01")};
    EXPECT_EQ(airshow::chooseLanInterface(list, QHostAddress("192.168.1.30")),
              "vEthernet (External)");
}

TEST(LanInterfaceTest, EmptyWhenNothingFacesALan) {
    const QList<airshow::LanCandidate> list{
        adapter("Ethernet 2", "192.168.56.1", "0A:00:27:00:00:04")};
    EXPECT_TRUE(airshow::chooseLanInterface(list, QHostAddress()).isEmpty());
}
