// Copyright 2026 zitlem
// SPDX-License-Identifier: Apache-2.0

#pragma once
#include <QObject>
#include <QByteArray>
#include <QElapsedTimer>
#include <QString>
#include <QTimer>
#include <QJsonObject>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class QSslSocket;

// Protobuf forward declaration (from cast_channel.pb.h generated at build time)
namespace extensions::api::cast_channel {
class CastMessage;
}

namespace airshow::cast {

class CastStreamingReceiver;
class CastReceiverHost;
struct CastAuthCredentials;

// Per-connection CASTV2 session state machine (D-06, D-07, D-13).
//
// Lifecycle:
//   1. CastReceiver creates CastSession on TLS connection accept.
//   2. CastSession owns the QSslSocket for the duration of the session.
//   3. When socket disconnects or CLOSE message is received, CastSession
//      emits finished() and schedules self-destruction.
//
// Framing: every CASTV2 message is a 4-byte big-endian uint32 length prefix
// followed by a serialized CastMessage protobuf (Pattern 1 from RESEARCH.md).
//
// Namespace dispatch routes messages to per-namespace handler methods:
//   deviceauth  ->  onDeviceAuth()   — auth challenge/response bypass
//   connection  ->  onConnection()   — CONNECT/CLOSE virtual connections
//   heartbeat   ->  onHeartbeat()    — PING/PONG keepalive
//   receiver    ->  onReceiver()     — LAUNCH/GET_STATUS/STOP
//   media       ->  onMedia()        — GET_STATUS/LOAD (host plays the URL)
//   webrtc      ->  onWebrtc()       — Cast Streaming OFFER/ANSWER, GET_CAPABILITIES
class CastSession : public QObject {
    Q_OBJECT
public:
    // host and credentials are not owned and must outlive the session.
    CastSession(QSslSocket* socket,
                CastReceiverHost* host,
                const CastAuthCredentials* credentials,
                QObject* parent = nullptr);
    ~CastSession() override;

    void disconnectSender();

    // Returns true once the sender has sent CONNECT to our transportId — i.e.
    // the session is an active cast, not just a discovery probe (DeviceAuth only).
    bool isActive() const { return m_didConnect; }

    // URL to play from a media LOAD's "media" object: contentUrl if set, else
    // contentId. Newer senders send only contentUrl (e.g. GNOME Network
    // Displays); when both are set, contentUrl is the one to play.
    static QString mediaUrl(const QJsonObject& media);

signals:
    // Emitted when the session ends (socket disconnected or CLOSE received).
    // CastReceiver connects this to its onSessionFinished slot.
    void finished();

private slots:
    void onReadyRead();
    void onDisconnected();

private:
    // TCP framing state machine
    enum class ReadState { READING_HEADER, READING_PAYLOAD };

    // Dispatch a fully assembled CastMessage to the appropriate handler.
    // Messages that start or control a cast are held until approval is granted.
    void dispatchMessage(const extensions::api::cast_channel::CastMessage& msg);

    // Ask the host once per session; held messages replay on approval.
    void requestApproval();
    void onApprovalResolved(bool approved);

    // Per-namespace handlers
    void onDeviceAuth(const extensions::api::cast_channel::CastMessage& msg);
    void onConnection(const extensions::api::cast_channel::CastMessage& msg);
    void onHeartbeat(const extensions::api::cast_channel::CastMessage& msg);
    void onReceiver(const extensions::api::cast_channel::CastMessage& msg);
    void onMedia(const extensions::api::cast_channel::CastMessage& msg);
    // MEDIA_STATUS for the current LOAD (empty list when nothing is loaded).
    void sendMediaStatus(const QString& dest, int requestId);
    // The LOAD'd stream of media session `mediaSessionId` finished or failed.
    void onMediaEnded(int mediaSessionId, bool error);
    void onWebrtc(const extensions::api::cast_channel::CastMessage& msg);

    // Tear down the Cast Streaming receiver and its playback pipeline, if running.
    void stopStreaming();

    // Send a serialized CastMessage with 4-byte big-endian length prefix.
    void sendMessage(const extensions::api::cast_channel::CastMessage& msg);

    // Build a CastMessage with STRING payload from a QJsonObject.
    // src/dst are the source_id/destination_id fields.
    extensions::api::cast_channel::CastMessage makeJsonMsg(
        const QString& src,
        const QString& dst,
        const QString& ns,
        const QByteArray& jsonPayload);

    // Build a RECEIVER_STATUS JSON payload for the given state.
    QByteArray buildReceiverStatus(int requestId) const;

    QSslSocket*                m_socket      = nullptr;
    CastReceiverHost*          m_host        = nullptr;
    const CastAuthCredentials* m_credentials = nullptr;

    // Approval state. Chrome keeps a channel open to every discovered receiver
    // (auth, CONNECT to receiver-0, GET_STATUS polling) just to populate its Cast
    // menu, so those are never gated. Approval is requested on the first message
    // that actually starts a cast (LAUNCH, CONNECT to our transportId, media,
    // webrtc); those are held in m_heldMessages and replayed in order once approved.
    bool m_approved        = false;
    bool m_approvalPending = false;
    bool m_rejected        = false;
    std::vector<std::string> m_heldMessages;  // serialized CastMessages
    size_t                   m_heldBytes = 0;
    QTimer                   m_approvalTimer;  // gives up on a prompt nobody answers
    // An unapproved peer may park at most this much before it is dropped
    static constexpr size_t  kMaxHeldMessages = 16;
    static constexpr size_t  kMaxHeldBytes    = 64 * 1024;
    static constexpr int     kApprovalTimeoutMs = 60 * 1000;

    // Set when this session reported senderConnected() to the host. Only such
    // sessions report senderDisconnected() on teardown; probe sessions (auth-only,
    // no CONNECT to transportId) never do, so they cannot wipe another
    // protocol's connected state in the host.
    bool m_didConnect = false;

    // TCP accumulation buffer (never blocking — state machine per Pitfall 6)
    QByteArray m_buffer;
    ReadState  m_readState    = ReadState::READING_HEADER;
    // Largest CastMessage accepted (Chromium/openscreen use 64 KiB)
    static constexpr uint32_t kMaxMessageSize = 65536;
    uint32_t   m_expectedLen  = 0;

    // Application state
    QString    m_transportId;   // unique per session, assigned at construction
    bool       m_appLaunched   = false;
    QString    m_launchedAppId;
    QString    m_senderName;    // populated on CONNECT message

    // Media (LOAD) state, reported in MEDIA_STATUS. Senders such as VLC re-send
    // LOAD until they see PLAYING and a stable mediaSessionId.
    int         m_mediaSessionCounter = 0;
    int         m_mediaSessionId      = 0;   // 0: nothing loaded
    QJsonObject m_media;                      // media object of the current LOAD
    QString     m_playerState         = QStringLiteral("IDLE");
    QString     m_idleReason;                 // set while IDLE after a LOAD
    double      m_mediaStart          = 0.0;  // LOAD's currentTime (where in the media we began)
    QElapsedTimer m_playClock;                // fallback when the host can't report a position
    bool        m_urlPlaying = false;         // this session has a URL playing on the host
    QString     m_mediaDest;                  // sender of the current LOAD

    // Active Cast Streaming session (created on OFFER)
    std::unique_ptr<CastStreamingReceiver> m_streaming;
};

} // namespace airshow::cast
