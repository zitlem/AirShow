#include <QGuiApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QQmlContext>
#include <QStandardPaths>
#ifdef Q_OS_LINUX
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#endif
#include <QNetworkInterface>
#include <QTextStream>
#include <optional>
#include <gst/gst.h>
#include "pipeline/MediaPipeline.h"
#include "ui/ReceiverWindow.h"
#include "ui/ConnectionBridge.h"
#include "settings/AppSettings.h"
#include "settings/RememberedDevices.h"
#include "security/SecurityManager.h"
#include "discovery/DiscoveryManager.h"
#include "discovery/UpnpAdvertiser.h"
#include "platform/WindowsFirewall.h"
#include "protocol/AirPlayHandler.h"
#include "protocol/CastHandler.h"
#include "protocol/DlnaHandler.h"
#include "protocol/MiracastHandler.h"
#include "protocol/AirShowHandler.h"
#include "protocol/ProtocolManager.h"
#include "web/WebInterface.h"

#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif

#ifndef _WIN32
#  include <QSocketNotifier>
#  include <csignal>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

// Directory containing the running executable ("" if unknown).
static std::filesystem::path executableDir() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n == MAX_PATH) return {};
    return std::filesystem::path(exe).parent_path();
#elif defined(__APPLE__)
    char exe[4096];
    uint32_t size = sizeof(exe);
    if (_NSGetExecutablePath(exe, &size) != 0) return {};
    std::error_code ec;
    return std::filesystem::canonical(exe, ec).parent_path();
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
#endif
}

// Packaged builds (Windows zip, macOS .app) ship their own GStreamer plugins;
// point GStreamer at them instead of a system-wide install. Must run before
// gst_init(). No-op for dev builds, where the bundled directory doesn't exist.
// (The Linux AppImage sets these variables in its own launcher hook.)
static void useBundledGStreamer() {
    const std::filesystem::path dir = executableDir();
    if (dir.empty()) return;
#ifdef _WIN32
    const std::filesystem::path plugins = dir / "lib" / "gstreamer-1.0";
#else
    const std::filesystem::path plugins = dir / ".." / "PlugIns" / "gstreamer";  // AirShow.app
#endif
    std::error_code ec;
    if (!std::filesystem::is_directory(plugins, ec)) return;

    // Scan plugins in-process: a separate gst-plugin-scanner wouldn't be able to
    // find the bundled libraries.
#ifdef _WIN32
    _wputenv_s(L"GST_PLUGIN_SYSTEM_PATH_1_0", plugins.wstring().c_str());
    _wputenv_s(L"GST_REGISTRY_FORK", L"no");
#else
    setenv("GST_PLUGIN_SYSTEM_PATH_1_0", plugins.lexically_normal().c_str(), 1);
    setenv("GST_REGISTRY_FORK", "no", 1);
#endif
}

static void checkRequiredPlugins() {
    struct { const char* name; const char* pkg; } required[] = {
        {"appsink",       "gstreamer1.0-plugins-base"},
        {"videotestsrc",  "gstreamer1.0-plugins-base"},
        {"audiotestsrc",  "gstreamer1.0-plugins-base"},
        {"autoaudiosink", "gstreamer1.0-plugins-good"},
        {"avdec_h264",    "gstreamer1.0-libav"},
        {"h264parse",     "gstreamer1.0-plugins-bad"},
        {"avdec_aac",     "gstreamer1.0-libav"},
    };
    for (auto& p : required) {
        if (!gst_registry_check_feature_version(
                gst_registry_get(), p.name, 1, 20, 0)) {
            qFatal("Missing GStreamer plugin '%s'. Install package: %s",
                   p.name, p.pkg);
        }
    }

    // Google Cast decoders — non-fatal: without them only Cast is affected.
    // decodebin picks vp8dec/avdec_vp8 and opusdec automatically.
    if (!gst_registry_check_feature_version(gst_registry_get(), "vp8dec", 1, 20, 0) &&
        !gst_registry_check_feature_version(gst_registry_get(), "avdec_vp8", 1, 20, 0)) {
        qWarning("No VP8 decoder (vp8dec / avdec_vp8) — Google Cast video will not play");
    }
    if (!gst_registry_check_feature_version(gst_registry_get(), "opusdec", 1, 20, 0)) {
        qWarning("GStreamer plugin 'opusdec' not found — Google Cast audio will not play. "
                 "Install: gstreamer1.0-plugins-base");
    }

    // Miracast-specific plugin checks (Phase 8)
    // Fatal: MPEG-TS demux pipeline — required for all Miracast streams
    struct { const char* name; const char* pkg; } miracastRequired[] = {
        {"rtpmp2tdepay", "gstreamer1.0-plugins-good"},
        {"rtpjitterbuffer", "gstreamer1.0-plugins-good"},
        {"tsparse",      "gstreamer1.0-plugins-bad"},
        {"tsdemux",      "gstreamer1.0-plugins-bad"},
    };
    for (auto& p : miracastRequired) {
        if (!gst_registry_check_feature_version(
                gst_registry_get(), p.name, 1, 20, 0)) {
            qFatal("Missing GStreamer plugin '%s' (required for Miracast). Install package: %s",
                   p.name, p.pkg);
        }
    }

    // Non-fatal: vaapidecodebin — hardware H.264 decode; avdec_h264 is the software fallback
    if (!gst_registry_check_feature_version(gst_registry_get(), "vaapidecodebin", 1, 20, 0)) {
        qWarning("GStreamer plugin 'vaapidecodebin' not found — Miracast will use avdec_h264 software decode");
    }

    // Non-fatal: Miracast sources may send AAC or LPCM audio (we advertise both)
    if (!gst_registry_check_feature_version(gst_registry_get(), "dvdlpcmdec", 1, 20, 0)) {
        qWarning("GStreamer plugin 'dvdlpcmdec' not found — Miracast LPCM audio will be silent. "
                 "Install: gstreamer1.0-plugins-ugly");
    }
    if (!gst_registry_check_feature_version(gst_registry_get(), "aacparse", 1, 20, 0)) {
        qWarning("GStreamer plugin 'aacparse' not found — Miracast AAC audio streams may not decode correctly");
    }
}

#ifndef _WIN32
// Quit the event loop on SIGINT/SIGTERM/SIGHUP (Ctrl+C, `kill`, systemd stop,
// closing the terminal) so the normal shutdown below runs. Without it the
// process dies at once and, among other things, WifiDirectBeacon never puts
// back the user's Wi-Fi Direct settings. Self-pipe: the handler only writes a byte.
static int s_signalFds[2] = {-1, -1};

static void onQuitSignal(int) {
    const char c = 1;
    [[maybe_unused]] ssize_t n = ::write(s_signalFds[0], &c, 1);
}

static void quitOnSignals(QCoreApplication& app) {
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, s_signalFds) != 0) {
        qWarning("socketpair failed — AirShow will not shut down cleanly on SIGTERM/SIGINT");
        return;
    }
    auto* notifier = new QSocketNotifier(s_signalFds[1], QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app, [notifier, &app] {
        notifier->setEnabled(false);
        char c;
        [[maybe_unused]] ssize_t n = ::read(s_signalFds[1], &c, 1);
        qInfo("Signal received — shutting down");
        app.quit();
    });

    struct sigaction sa {};
    sa.sa_handler = onQuitSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    for (int sig : {SIGINT, SIGTERM, SIGHUP}) {
        ::sigaction(sig, &sa, nullptr);
    }
}
#endif

int main(int argc, char* argv[]) {
    // --list-remembered / --forget-remembered: settings only, so they run
    // before GStreamer or a display is needed (works over SSH)
    {
        QStringList args;
        for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
        if (airshow::isRememberedDevicesCommand(args)) {
            QCoreApplication::setOrganizationName("AirShow");
            QCoreApplication::setApplicationName("AirShow");
            QCoreApplication app(argc, argv);
            airshow::AppSettings settings;
            QTextStream out(stdout);
            QTextStream err(stderr);
            return airshow::runRememberedDevicesCommand(args, settings, out, err);
        }
    }

    useBundledGStreamer();
    gst_init(&argc, &argv);
    checkRequiredPlugins();

    // Set organization/app name so QSettings uses correct native path
    QCoreApplication::setOrganizationName("AirShow");
    QCoreApplication::setApplicationName("AirShow");

    QGuiApplication app(argc, argv);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("AirShow screen mirroring receiver"));
    parser.addHelpOption();
    const QCommandLineOption noBeaconOption(
        QStringList{QStringLiteral("no-beacon")},
        QStringLiteral("Don't advertise over Wi-Fi Direct for Windows Connect (Win+K), "
                       "for this run (Linux). To turn it off permanently, set "
                       "wifiDirectBeacon=false under [miracast] in the settings file."));
    parser.addOption(noBeaconOption);
    // Read by qml/main.qml; declared here so the parser accepts it
    parser.addOption({QStringLiteral("windowed"),
                      QStringLiteral("Run in a normal window instead of full screen.")});
    parser.addOption({QStringLiteral("background"),
                      QStringLiteral("Start hidden and keep receiving when the window is closed.")});
    const QCommandLineOption approvalOption(
        QStringList{QStringLiteral("approval")},
        QStringLiteral("How to handle devices that aren't remembered, for this run: 'prompt' "
                       "asks (and remembers approved devices), 'known-only' rejects them "
                       "without asking. Default: the requireApproval setting decides."),
        QStringLiteral("prompt|known-only"));
    parser.addOption(approvalOption);
    // Handled at the top of main(); listed here for --help
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("list-remembered")},
        QStringLiteral("List the devices remembered after approval (admitted without the "
                       "approval prompt), then exit.")));
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("forget-remembered")},
        QStringLiteral("Forget a remembered device, by identifier or device name (as "
                       "--list-remembered shows), or all of them, then exit."),
        QStringLiteral("device|all")));
    parser.process(app);
    if (parser.isSet(QStringLiteral("background")))
        app.setQuitOnLastWindowClosed(false);

    std::optional<airshow::SecurityManager::ApprovalMode> approvalMode;
    if (parser.isSet(approvalOption)) {
        const QString mode = parser.value(approvalOption);
        if (mode == QLatin1String("prompt")) {
            approvalMode = airshow::SecurityManager::ApprovalMode::Prompt;
        } else if (mode == QLatin1String("known-only")) {
            approvalMode = airshow::SecurityManager::ApprovalMode::KnownOnly;
        } else {
            qCritical("--approval: '%s' is not 'prompt' or 'known-only'", qPrintable(mode));
            return 2;
        }
    }

#ifdef Q_OS_LINUX
    // A login launch and a desktop launch share the same ports. Hold the
    // lock for the receiver lifetime so only its owner removes stale sockets.
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    const QString endpoint = runtime + QStringLiteral("/airshow-activate");
    QLockFile receiverLock(endpoint + QStringLiteral(".lock"));
    receiverLock.setStaleLockTime(0);
    QLocalServer activation;
    if (!runtime.isEmpty()) {
        if (!receiverLock.tryLock()) {
            if (receiverLock.error() != QLockFile::LockFailedError) {
                qCritical("Cannot lock the AirShow runtime directory");
                return 1;
            }
            if (parser.isSet(QStringLiteral("background"))) return 0;
            QLocalSocket client;
            client.connectToServer(endpoint);
            if (client.waitForConnected(1000)) return 0;
            qWarning("Cannot activate the running AirShow receiver");
            return 1;
        }
        QLocalServer::removeServer(endpoint);
        if (!activation.listen(endpoint)) {
            qCritical("Cannot listen for AirShow activation requests");
            return 1;
        }
    }
#endif

#ifndef _WIN32
    quitOnSignals(app);
#endif

    airshow::AppSettings settings;

    // Phase 7: SecurityManager — must outlive all protocol handlers.
    // Constructed after AppSettings (dependency injection) and before any handler.
    airshow::SecurityManager securityManager(settings);
    if (approvalMode) {
        securityManager.setApprovalMode(*approvalMode);
        qInfo("Approval: %s", *approvalMode == airshow::SecurityManager::ApprovalMode::KnownOnly
                                  ? "known devices only" : "prompt for new devices");
    }

    // Windows firewall rules — first launch only (D-12/D-13/D-14)
    if (settings.isFirstLaunch()) {
        if (!airshow::WindowsFirewall::registerRules()) {
            // D-13: permission denied — show actionable message
            qCritical("Firewall rules could not be registered automatically. "
                      "Please open the following ports manually:\n"
                      "  UDP 5353 (mDNS), UDP 1900 (SSDP),\n"
                      "  TCP 7000 (AirPlay), TCP 8009 (Google Cast),\n"
                      "  TCP 7400 (AirShow), TCP 7401 (Web Interface)");
        }
        settings.setFirstLaunchComplete();
    }

    airshow::DiscoveryManager discovery(&settings);
    discovery.setWifiDirectBeaconEnabled(settings.wifiDirectBeacon() &&
                                         !parser.isSet(noBeaconOption));
    if (!discovery.start()) {
        qWarning("Discovery failed to start — receiver will not appear in device pickers");
    }

    // DLNA SSDP advertisement (DISC-03) — construct only, start AFTER DlnaHandler wired
    // Data files sit in resources/ next to the binary (dev builds, Windows zip,
    // AppImage) or in Contents/Resources inside the macOS app bundle.
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString resourceDir = QDir(appDir + "/../Resources/dlna").exists()
        ? QDir::cleanPath(appDir + "/../Resources")
        : appDir + "/resources";
    const std::string dlnaXmlPath = (resourceDir + "/dlna/MediaRenderer.xml").toStdString();
    airshow::UpnpAdvertiser upnpAdvertiser(&settings, dlnaXmlPath);

    airshow::MediaPipeline pipeline;
    airshow::ReceiverWindow window(pipeline, settings);

    if (!window.load()) {
        qCritical("Failed to start AirShow");
        return 1;
    }

#ifdef Q_OS_LINUX
    auto* root = window.engine()->rootObjects().first();
    QObject::connect(&activation, &QLocalServer::newConnection, root, [&activation, root] {
        while (auto* client = activation.nextPendingConnection())
            client->deleteLater();
        QMetaObject::invokeMethod(root, "present");
    });
#endif

    // Phase 7: Wire SecurityManager to ConnectionBridge (approval dialog state) and
    // expose it as a QML context property so QML can call resolveApproval().
    QObject::connect(&securityManager, &airshow::SecurityManager::requestApproval,
                     window.connectionBridge(),
                     &airshow::ConnectionBridge::showApprovalRequest);
    QObject::connect(&securityManager, &airshow::SecurityManager::approvalFinished,
                     window.connectionBridge(), &airshow::ConnectionBridge::clearApprovalRequest);
    window.engine()->rootContext()->setContextProperty(
        QStringLiteral("securityManager"), &securityManager);

    // Protocol manager owns all protocol handlers
    airshow::ProtocolManager protocolManager(&pipeline);
    QObject::connect(window.connectionBridge(), &airshow::ConnectionBridge::endSessionRequested,
                     [&protocolManager](const QString& protocol) {
        protocolManager.endSession(protocol.toLower().toStdString());
    });

    // DLNA handler (Phase 5) — must be created before upnpAdvertiser.start()
    // so the SOAP callback cookie points to a live handler.
    {
        auto dlnaHandler = std::make_unique<airshow::DlnaHandler>(window.connectionBridge());
        auto* dlnaRawPtr = dlnaHandler.get(); // raw ptr for UpnpAdvertiser before ownership transfer

        // Phase 7: Wire SecurityManager for SOAP action approval + RFC1918 filter
        dlnaRawPtr->setSecurityManager(&securityManager);

        // Route SOAP actions from UpnpAdvertiser to DlnaHandler (D-02)
        upnpAdvertiser.setDlnaHandler(dlnaRawPtr);

        protocolManager.addHandler(std::move(dlnaHandler));
    }

    // AirPlay handler (Phase 4)
    {
        std::string deviceId = discovery.deviceId();
        std::string keyfilePath = (QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                                   + "/airplay.key").toStdString();
        // Ensure the directory exists
        QDir().mkpath(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation));

        auto airplay = std::make_unique<airshow::AirPlayHandler>(
            window.connectionBridge(),   // ConnectionBridge* for HUD updates
            &discovery,                  // DiscoveryManager* for pk TXT record update
            deviceId,
            keyfilePath);
        // Phase 7: Wire SecurityManager for connection approval + PIN pairing
        airplay->setSecurityManager(&securityManager);
        protocolManager.addHandler(std::move(airplay));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
        // This ensures AirPlayHandler::m_pipeline is non-null before start() is called.
        // Verified in ProtocolManager.cpp. Without this, all frame injection
        // via appsrc silently fails (AIRP-01, AIRP-02, AIRP-03 all break).
    }

    // Google Cast handler (Phase 6)
    {
        auto castHandler = std::make_unique<airshow::CastHandler>(
            window.connectionBridge());
        // Phase 7: Wire SecurityManager for async approval + RFC1918 filter
        castHandler->setSecurityManager(&securityManager);
        protocolManager.addHandler(std::move(castHandler));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
    }

    // Miracast (MS-MICE) handler (Phase 8) — Windows wireless display mirroring (MIRA-01)
    {
        auto miracastHandler = std::make_unique<airshow::MiracastHandler>(
            window.connectionBridge());
        // Phase 7: Wire SecurityManager for connection approval + RFC1918 filter
        miracastHandler->setSecurityManager(&securityManager);
        // QML video item pointer: nullptr here — the real pointer is stored in
        // MediaPipeline::m_qmlVideoItem (set by ReceiverWindow::load).
        // MiracastHandler passes m_qmlVideoItem to initMiracastPipeline() at session time.
        miracastHandler->setQmlVideoItem(nullptr);
        protocolManager.addHandler(std::move(miracastHandler));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
    }

    // AirShow custom protocol handler (Phase 9) -- companion sender on port 7400
    {
        auto airshowHandler = std::make_unique<airshow::AirShowHandler>(
            window.connectionBridge());
        airshowHandler->setSecurityManager(&securityManager);
        protocolManager.addHandler(std::move(airshowHandler));
        // NOTE: addHandler() calls handler->setMediaPipeline(m_pipeline) internally.
    }

    // Start DLNA advertisement now that DlnaHandler is wired via setDlnaHandler (D-02)
    if (!upnpAdvertiser.start()) {
        qWarning("DLNA advertisement failed — renderer will not appear in DLNA controllers");
    }

    if (!protocolManager.startAll()) {
        qWarning("One or more protocol handlers failed to start");
    }

    // Web interface on port 7401 — serves landing page with QR code + sender app download
    airshow::WebInterface webInterface(&settings);
    // Check for a bundled sender APK in the app directory
    QString apkPath = QCoreApplication::applicationDirPath() + "/sender.apk";
    webInterface.setApkPath(apkPath);
    if (!webInterface.start()) {
        qWarning("Web interface failed to start on port 7401 — "
                 "landing page will not be available");
    } else {
        // Log the URLs for user convenience
        QStringList ips = QNetworkInterface::allInterfaces()
            .first().addressEntries().isEmpty()
            ? QStringList{} : QStringList{};
        for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
            if (iface.flags().testFlag(QNetworkInterface::IsLoopBack)) continue;
            if (!iface.flags().testFlag(QNetworkInterface::IsUp)) continue;
            for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
                if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol &&
                    !entry.ip().isLoopback()) {
                    qInfo("Web interface: http://%s:7401",
                          qPrintable(entry.ip().toString()));
                }
            }
        }
    }

    // From here protocol threads must not block on a prompt: handler teardown
    // joins them (AirPlay's httpd thread waits in checkConnection()).
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [&] {
        securityManager.beginShutdown();
    });
    int result = app.exec();
    securityManager.beginShutdown();
    webInterface.stop();
    protocolManager.stopAll();
    // No pipeline may deliver frames once the window's video item is gone
    pipeline.setVideoFrameCallback(nullptr);
    pipeline.stop();
    discovery.stop();
    upnpAdvertiser.stop();
    return result;
}
