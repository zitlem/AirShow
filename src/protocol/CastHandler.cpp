#include "protocol/CastHandler.h"
#include "protocol/CastCredentials.h"
#include "cast/CastReceiver.h"
#include "cast/CastSession.h"
#include "pipeline/MediaPipeline.h"
#include "security/SecurityManager.h"
#include "ui/ConnectionBridge.h"

#include <QDebug>
#include <QMetaObject>
#include <QPointer>

#include <gst/gst.h>

namespace airshow {

CastHandler::CastHandler(ConnectionBridge* connectionBridge, QObject* parent)
    : QObject(parent)
    , m_connectionBridge(connectionBridge)
{}

CastHandler::~CastHandler() {
    stop();
}

bool CastHandler::start() {
    if (m_receiver && m_receiver->isRunning()) return true;

    const auto& creds = castCredentials();
    if (!creds) return false;

    m_receiver = std::make_unique<cast::CastReceiver>(this, *creds);
    if (!m_receiver->start(8009)) {
        m_receiver.reset();
        return false;
    }
    qDebug("CastHandler: listening on port 8009 (TLS)");
    return true;
}

void CastHandler::endSession() {
    if (m_receiver) m_receiver->endSession();
}

void CastHandler::stop() {
    if (!m_receiver) return;
    m_receiver.reset();  // stops the server and ends all sessions
    qDebug("CastHandler: stopped");
}

bool CastHandler::isRunning() const {
    return m_receiver && m_receiver->isRunning();
}

void CastHandler::setMediaPipeline(MediaPipeline* pipeline) {
    m_pipeline = pipeline;
}

void CastHandler::setSecurityManager(SecurityManager* sm) {
    m_securityManager = sm;
}

// ── Admission ─────────────────────────────────────────────────────────────────

bool CastHandler::acceptPeer(const QHostAddress& peer) {
    // SEC-03: only RFC1918 / link-local senders.
    return SecurityManager::isLocalNetwork(peer);
}

void CastHandler::requestApproval(const QString& senderName, const QHostAddress& peer,
                                  std::function<void(bool)> done) {
    requestSessionApproval(nullptr, senderName, peer, std::move(done));
}

void CastHandler::requestSessionApproval(cast::CastSession* session, const QString& senderName,
                                         const QHostAddress& peer, std::function<void(bool)> done) {
    if (!m_securityManager) {
        done(true);
        return;
    }
    // Bound the UI wait even with a receiver that has no transport timeout.
    // If the session gives up first, retire only its own prompt.
    const auto id = m_securityManager->checkConnectionAsync(
        senderName, QStringLiteral("Cast"), peer.toString(), std::move(done), 60000);
    if (!session || id.isEmpty()) return;
    auto cancel = [security = m_securityManager, id] { security->cancelApproval(id); };
    connect(session, &cast::CastSession::finished, m_securityManager, cancel);
    connect(session, &QObject::destroyed, m_securityManager, cancel);
}

// ── Session state → HUD ───────────────────────────────────────────────────────

void CastHandler::senderConnected(const QString& senderName) {
    if (!m_connectionBridge) return;
    QMetaObject::invokeMethod(m_connectionBridge, [bridge = QPointer(m_connectionBridge), senderName]() {
        if (bridge) bridge->setConnected(true, senderName, QStringLiteral("Cast"));
    }, Qt::QueuedConnection);
}

void CastHandler::senderDisconnected() {
    if (!m_connectionBridge) return;
    QMetaObject::invokeMethod(m_connectionBridge, [bridge = QPointer(m_connectionBridge)]() {
        if (bridge) bridge->setConnected(false);
    }, Qt::QueuedConnection);
}

// ── Media → MediaPipeline ─────────────────────────────────────────────────────

bool CastHandler::canDecode(const std::string& codec) {
    auto has = [](const char* f) {
        return gst_registry_check_feature_version(gst_registry_get(), f, 1, 0, 0);
    };
    if (codec == "vp8")  return has("vp8dec") || has("avdec_vp8");
    if (codec == "vp9")  return has("vp9dec") || has("avdec_vp9");
    if (codec == "h264") return has("avdec_h264") || has("vtdec") || has("vaapih264dec") ||
                                has("d3d11h264dec");
    if (codec == "opus") return has("opusdec");
    return false;
}

// Senders (VLC) may send an IPv6 literal without brackets, which is not a valid
// URL: http://fde8::1:8010/x. Bracket it so souphttpsrc can parse the host.
QString CastHandler::bracketIpv6Host(const QString& url) {
    const int schemeEnd = url.indexOf(QStringLiteral("://"));
    if (schemeEnd < 0) return url;
    int hostStart = schemeEnd + 3;
    int hostEnd = url.indexOf(QLatin1Char('/'), hostStart);
    if (hostEnd < 0) hostEnd = url.size();
    // Skip "user:password@".
    const int at = url.left(hostEnd).lastIndexOf(QLatin1Char('@'));
    if (at >= hostStart) hostStart = at + 1;
    const QString authority = url.mid(hostStart, hostEnd - hostStart);
    if (authority.startsWith(QLatin1Char('[')) || authority.count(QLatin1Char(':')) < 2)
        return url;  // already bracketed, or hostname/IPv4[:port]
    const int lastColon = authority.lastIndexOf(QLatin1Char(':'));
    const QString host = authority.left(lastColon);
    const QString port = authority.mid(lastColon + 1);
    return url.left(hostStart) + QLatin1Char('[') + host + QStringLiteral("]:") + port +
           url.mid(hostEnd);
}

bool CastHandler::playUrl(const QString& rawUrl, bool live, double startSeconds,
                          std::function<void(bool)> onEnded) {
    const QString url = bracketIpv6Host(rawUrl);
    // Same URI pipeline as DLNA.
    if (!m_pipeline || !m_pipeline->initUriPipeline(nullptr, live)) return false;
    const uint64_t generation = m_pipeline->uriGeneration();
    m_uriGeneration = generation;
    m_startSeconds  = startSeconds > 0 ? startSeconds : 0.0;
    if (!live) m_pipeline->setUriStartPosition(static_cast<gint64>(m_startSeconds * GST_SECOND));
    // Runs on a GStreamer thread: hop to ours, and ignore a replaced stream.
    m_pipeline->setUriEndedCallback([this, generation, onEnded](bool error) {
        QMetaObject::invokeMethod(this, [this, generation, onEnded, error]() {
            if (generation == m_uriGeneration && ownsUriPipeline() && onEnded) onEnded(error);
        }, Qt::QueuedConnection);
    });
    m_pipeline->setUri(url.toStdString());
    m_pipeline->playUri();
    qDebug("CastHandler: URI pipeline started for '%s'%s", qPrintable(url),
           live ? " (live)" : "");
    return true;
}

bool CastHandler::ownsUriPipeline() const {
    return m_pipeline && m_uriGeneration != 0 &&
           m_pipeline->uriGeneration() == m_uriGeneration;
}

double CastHandler::mediaPosition() {
    if (!ownsUriPipeline()) return -1.0;
    const gint64 ns = m_pipeline->queryPosition();
    if (ns < 0) return -1.0;
    // After a seek the pipeline counts from the start of the media; otherwise the
    // stream itself began at the requested position.
    const double pos = double(ns) / double(GST_SECOND);
    return m_pipeline->uriStartSeeked() ? pos : m_startSeconds + pos;
}

void CastHandler::setPaused(bool paused) {
    if (!ownsUriPipeline()) return;
    if (paused) m_pipeline->pauseUri();
    else        m_pipeline->playUri();
}

bool CastHandler::startStream(const std::string& videoCaps, const std::string& audioCaps) {
    return m_pipeline && m_pipeline->initCastPipeline(videoCaps, audioCaps);
}

void CastHandler::pushVideoFrame(const uint8_t* data, size_t size, bool keyFrame) {
    if (m_pipeline) m_pipeline->pushCastVideoFrame(data, size, keyFrame);
}

void CastHandler::pushAudioFrame(const uint8_t* data, size_t size) {
    if (m_pipeline) m_pipeline->pushCastAudioFrame(data, size);
}

void CastHandler::stopStream() {
    if (m_pipeline) {
        m_pipeline->stopCast();
        // DLNA shares the URI pipeline: leave it alone if it has taken over.
        if (ownsUriPipeline()) m_pipeline->stopUri();
    }
    m_uriGeneration = 0;
}

} // namespace airshow
