#pragma once
#include <QString>
#include <QStringList>

namespace airshow {

// QSettings wrapper for application-level settings.
// Requires QCoreApplication::setOrganizationName() and setApplicationName()
// to be called before construction (done in main.cpp).
//
// Uses QSettings::NativeFormat (platform default):
//   Windows: HKCU\Software\AirShow\AirShow
//   macOS:   ~/Library/Preferences/com.airshow.AirShow.plist
//   Linux:   ~/.config/AirShow/AirShow.conf
class AppSettings {
public:
    AppSettings();

    // --- Receiver identity -----------------------------------------------

    // Returns stored receiver name, or system hostname as default (D-10).
    QString receiverName() const;

    // Persist a new receiver name. Caller must then call
    // discoveryManager->rename() to re-register advertisements (D-11).
    void setReceiverName(const QString& name);

    // Returns true if this is the first launch (used for Windows firewall, D-12).
    bool isFirstLaunch() const;

    // Mark first-launch as complete. Call after firewall rules are registered.
    void setFirstLaunchComplete();

    // --- Miracast ---------------------------------------------------------

    // Whether to advertise the receiver over Wi-Fi Direct so it appears in
    // Windows Connect (Win+K) (Linux only, see WifiDirectBeacon). Default: true.
    // The --no-beacon command-line switch turns it off for one run without
    // changing this setting.
    // Key: "miracast/wifiDirectBeacon"
    bool wifiDirectBeacon() const;
    void setWifiDirectBeacon(bool v);

    // --- Security settings (Phase 7 / D-11) ------------------------------

    // Whether incoming connections require explicit user approval (default: true).
    // Key: "security/requireApproval"
    bool requireApproval() const;
    void setRequireApproval(bool v);

    // Whether PIN-based pairing is enabled (default: false).
    // Key: "security/pinEnabled"
    bool pinEnabled() const;
    void setPinEnabled(bool v);

    // The 4-digit PIN string displayed to users for pairing (default: "").
    // Key: "security/pin"
    // Changing it forgets every PIN-paired client, so they must enter the new PIN.
    QString pin() const;
    void setPin(const QString& v);

    // Ed25519 public keys (base64) of AirPlay clients that paired with the PIN.
    // Returning clients must present one of these to skip the PIN.
    // Key: "security/pinPairedClients"
    QStringList pinPairedClients() const;
    void addPinPairedClient(const QString& pk);
    void clearPinPairedClients();

    // List of stable device identifiers that have been approved for connection
    // without re-prompting (MAC for AirPlay, UUID for Cast, IP+UA for DLNA).
    // Key: "security/trustedDevices"
    QStringList trustedDevices() const;

    // Append deviceId to trusted list if not already present. deviceName and
    // protocol, if given, are kept with it for listing (airshow
    // --list-remembered); the identifier alone is often not readable.
    // Key: "security/trustedDeviceNames/<deviceId, percent-encoded>" = [name, protocol]
    void addTrustedDevice(const QString& deviceId, const QString& deviceName = {},
                          const QString& protocol = {});

    // Name and protocol stored with a trusted device (empty if none: devices
    // trusted by older versions, or added without them).
    QString trustedDeviceName(const QString& deviceId) const;
    QString trustedDeviceProtocol(const QString& deviceId) const;

    // Remove a specific device from the trusted list.
    void removeTrustedDevice(const QString& deviceId);

    // Clear all trusted devices.
    void clearTrustedDevices();

private:
    // Returns the platform default receiver name.
    static QString defaultReceiverName();
};

} // namespace airshow
