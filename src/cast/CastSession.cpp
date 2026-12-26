// Copyright 2026 zitlem
// SPDX-License-Identifier: Apache-2.0

#include "cast/CastSession.h"
#include "cast/CastAuth.h"
#include "cast/CastReceiverHost.h"
#include "cast/CastStreamingOffer.h"
#include "cast/CastStreamingReceiver.h"

// Generated protobuf headers (from cast_channel.proto via protobuf_generate_cpp)
#include "cast_channel.pb.h"

// Qt
#include <QSslSocket>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QByteArray>
#include <QUuid>
#include <QDateTime>
#include <QPointer>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QtEndian>
#include <QDebug>

// std
#include <cstring>

using extensions::api::cast_channel::CastMessage;
using extensions::api::cast_channel::DeviceAuthMessage;
using extensions::api::cast_channel::AuthResponse;

namespace airshow::cast {

// ── Namespace constants ────────────────────────────────────────────────────────

static constexpr const char* kNsDeviceAuth  = "urn:x-cast:com.google.cast.tp.deviceauth";
static constexpr const char* kNsConnection  = "urn:x-cast:com.google.cast.tp.connection";
static constexpr const char* kNsHeartbeat   = "urn:x-cast:com.google.cast.tp.heartbeat";
static constexpr const char* kNsReceiver    = "urn:x-cast:com.google.cast.receiver";
static constexpr const char* kNsMedia       = "urn:x-cast:com.google.cast.media";
static constexpr const char* kNsWebrtc      = "urn:x-cast:com.google.cast.webrtc";

// Chrome Mirroring app IDs accepted at LAUNCH
static constexpr const char* kAppIdChromeMirror = "0F5096E8";
static constexpr const char* kAppIdDefaultMedia = "CC1AD845";
static constexpr const char* kAppIdAudioMirror  = "85CDB22F";  // audio-only mirroring

// ── CastSession ───────────────────────────────────────────────────────────────

CastSession::CastSession(QSslSocket* socket,
                         CastReceiverHost* host,
                         const CastAuthCredentials* credentials,
                         QObject* parent)
    : QObject(parent)
    , m_socket(socket)
    , m_host(host)
    , m_credentials(credentials)
    , m_approved(host == nullptr)
{
    // Session owns the socket
    m_socket->setParent(this);

    // Generate a unique transportId for this session (used in RECEIVER_STATUS)
    m_transportId = QStringLiteral("cast-transport-") +
                    QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);

    // Wire up socket signals
    connect(m_socket, &QSslSocket::readyRead,
            this, &CastSession::onReadyRead);
    connect(m_socket, &QSslSocket::disconnected,
            this, &CastSession::onDisconnected);

    qDebug("CastSession: created with transportId=%s", qPrintable(m_transportId));
}

CastSession::~CastSession() {
    stopStreaming();
    if (m_socket && m_socket->isOpen()) {
        m_socket->disconnectFromHost();
    }
}

// ── TCP framing state machine ─────────────────────────────────────────────────

void CastSession::onReadyRead() {
    // Append all available data to accumulation buffer (non-blocking, per Pitfall 6)
    m_buffer.append(m_socket->readAll());

    // Process as many complete messages as available
    while (true) {
        if (m_readState == ReadState::READING_HEADER) {
            // Need at least 4 bytes for the length prefix
            if (m_buffer.size() < 4) break;

            // Extract big-endian uint32 length
            uint32_t lenBe;
            std::memcpy(&lenBe, m_buffer.constData(), 4);
            m_expectedLen = qFromBigEndian<uint32_t>(lenBe);
            if (m_expectedLen > kMaxMessageSize) {
                // Nothing legitimate is this large; don't buffer it (pre-auth, per peer)
                qWarning("CastSession: message length %u exceeds %u — closing connection",
                         m_expectedLen, kMaxMessageSize);
                m_buffer.clear();
                m_socket->abort();
                return;
            }
            m_buffer.remove(0, 4);
            m_readState = ReadState::READING_PAYLOAD;
        }

        if (m_readState == ReadState::READING_PAYLOAD) {
            if (m_buffer.size() < static_cast<qsizetype>(m_expectedLen)) break;

            // Extract exactly the expected payload bytes
            QByteArray payload = m_buffer.left(static_cast<qsizetype>(m_expectedLen));
            m_buffer.remove(0, static_cast<qsizetype>(m_expectedLen));
            m_readState = ReadState::READING_HEADER;

            // Parse the protobuf CastMessage
            CastMessage msg;
            if (!msg.ParseFromArray(payload.constData(), payload.size())) {
                qWarning("CastSession: failed to parse CastMessage (%lld bytes)",
                         static_cast<long long>(payload.size()));
                continue;
            }

            dispatchMessage(msg);
        }
    }
}

// ── Message dispatch ──────────────────────────────────────────────────────────

// True for messages that start or control an actual cast session. Everything
// else (auth, heartbeat, receiver-0 CONNECT/CLOSE, GET_STATUS) is what Chrome
// does for every receiver it discovers and must not trigger an approval prompt.
static bool requiresApproval(const CastMessage& msg) {
    const std::string& ns = msg.namespace_();
    if (ns == kNsDeviceAuth || ns == kNsHeartbeat) return false;
    if (ns == kNsMedia || ns == kNsWebrtc) return true;
    if (ns != kNsConnection && ns != kNsReceiver) return false;
    if (msg.payload_type() != CastMessage::STRING) return false;

    const QString type = QJsonDocument::fromJson(QByteArray::fromStdString(msg.payload_utf8()))
                             .object().value(QStringLiteral("type")).toString();
    if (ns == kNsConnection)
        return type == QStringLiteral("CONNECT") && msg.destination_id() != "receiver-0";
    return type == QStringLiteral("LAUNCH");
}

void CastSession::dispatchMessage(const CastMessage& msg) {
    if (m_rejected) return;

    if (!m_approved && requiresApproval(msg)) {
        std::string serialized;
        msg.SerializeToString(&serialized);
        if (m_heldMessages.size() >= kMaxHeldMessages ||
            m_heldBytes + serialized.size() > kMaxHeldBytes) {
            qWarning("CastSession: too many messages waiting for approval — dropping the peer");
            m_rejected = true;
            m_heldMessages.clear();
            m_heldBytes = 0;
            m_approvalTimer.stop();
            if (m_socket) m_socket->abort();
            return;
        }
        m_heldBytes += serialized.size();
        m_heldMessages.push_back(std::move(serialized));
        requestApproval();
        return;
    }

    const std::string& ns = msg.namespace_();

    if (ns == kNsDeviceAuth) {
        onDeviceAuth(msg);
    } else if (ns == kNsConnection) {
        onConnection(msg);
    } else if (ns == kNsHeartbeat) {
        onHeartbeat(msg);
    } else if (ns == kNsReceiver) {
        onReceiver(msg);
    } else if (ns == kNsMedia) {
        onMedia(msg);
    } else if (ns == kNsWebrtc) {
        onWebrtc(msg);
    } else {
        qWarning("CastSession: unknown namespace '%s' — ignoring", ns.c_str());
    }
}

void CastSession::requestApproval() {
    if (m_approvalPending) return;
    m_approvalPending = true;

    // Nobody answering must not keep the peer (and what it sent) around forever
    m_approvalTimer.setSingleShot(true);
    m_approvalTimer.disconnect(this);
    connect(&m_approvalTimer, &QTimer::timeout, this, [this] {
        qWarning("CastSession: no answer to the approval prompt — dropping the peer");
        if (m_approvalPending) onApprovalResolved(false);
    });
    m_approvalTimer.start(kApprovalTimeoutMs);

    const QString name = m_senderName.isEmpty() ? QStringLiteral("Cast Sender") : m_senderName;
    const QHostAddress peer = m_socket ? m_socket->peerAddress() : QHostAddress();
    // The session can be destroyed (sender disconnects) while the prompt is open.
    QPointer<CastSession> self(this);
    m_host->requestSessionApproval(
        this, name, peer,
        [self](bool approved) {
            if (self) self->onApprovalResolved(approved);
        });
}

void CastSession::onApprovalResolved(bool approved) {
    if (m_rejected) return;   // dropped meanwhile (overflow or timeout): ignore a late answer
    m_approvalTimer.stop();
    m_approvalPending = false;
    if (!approved) {
        qDebug("CastSession: Cast session denied by host");
        m_rejected = true;
        m_heldMessages.clear();
        m_heldBytes = 0;
        emit finished();
        return;
    }

    m_approved = true;
    std::vector<std::string> held;
    held.swap(m_heldMessages);
    m_heldBytes = 0;
    for (const std::string& bytes : held) {
        CastMessage msg;
        if (msg.ParseFromString(bytes)) dispatchMessage(msg);
    }
}

// ── Namespace handlers ────────────────────────────────────────────────────────

void CastSession::onDeviceAuth(const CastMessage& msg) {
    // Auth challenge is a binary-payload DeviceAuthMessage (RESEARCH.md Pattern 3)
    if (msg.payload_type() != CastMessage::BINARY) {
        qWarning("CastSession: deviceauth message has non-binary payload — ignoring");
        return;
    }

    // Parse the challenge (we ignore the nonce — Chrome has enforce_nonce_checking=false)
    DeviceAuthMessage challenge;
    if (!challenge.ParseFromString(msg.payload_binary())) {
        qWarning("CastSession: failed to parse DeviceAuthMessage");
        return;
    }

    if (!challenge.has_challenge()) {
        qWarning("CastSession: DeviceAuthMessage has no challenge field");
        return;
    }

    qDebug("CastSession: received AuthChallenge, sending precomputed signature response");

    // The signature must match the TLS certificate this socket was handshaked
    // with, so take the window from the cert's notBefore rather than the clock
    // (a connection made just before a window boundary would otherwise mismatch).
    const QSslCertificate localCert = m_socket->sslConfiguration().localCertificate();
    const uint64_t windowSecs = localCert.isNull()
        ? static_cast<uint64_t>(QDateTime::currentSecsSinceEpoch())
        : static_cast<uint64_t>(localCert.effectiveDate().toSecsSinceEpoch());
    const QByteArray sig = m_credentials ? m_credentials->signatureForTime(windowSecs)
                                         : QByteArray();
    if (sig.isEmpty()) {
        qWarning("CastSession: no Cast auth signature for this time — "
                 "cannot authenticate sender");
        return;
    }

    AuthResponse authResponse;
    authResponse.set_signature(sig.toStdString());
    authResponse.set_client_auth_certificate(m_credentials->deviceCertificate.toStdString());
    for (const QByteArray& der : m_credentials->intermediateCertificates)
        authResponse.add_intermediate_certificate(der.toStdString());
    authResponse.set_signature_algorithm(
        extensions::api::cast_channel::RSASSA_PKCS1v15);
    // SHA256 — confirmed by RSA-decrypting the precomputed signatures: the DigestInfo
    // contains SHA256 OID (2.16.840.1.101.3.4.2.1). Chrome verifies the signature using
    // whatever hash_algorithm we declare, so this must match the actual signing algorithm.
    authResponse.set_hash_algorithm(
        extensions::api::cast_channel::SHA256);
    // Do NOT set sender_nonce — the precomputed signature can't cover it, and
    // Chrome's enforce_nonce_checking is false.

    // Wrap in DeviceAuthMessage
    DeviceAuthMessage responseMsg;
    *responseMsg.mutable_response() = authResponse;

    // Send as binary CastMessage on deviceauth namespace
    std::string responseBytes;
    responseMsg.SerializeToString(&responseBytes);

    CastMessage reply;
    reply.set_protocol_version(CastMessage::CASTV2_1_0);
    reply.set_source_id("receiver-0");
    reply.set_destination_id(msg.source_id());
    reply.set_namespace_(kNsDeviceAuth);
    reply.set_payload_type(CastMessage::BINARY);
    reply.set_payload_binary(responseBytes);

    sendMessage(reply);
}

void CastSession::onConnection(const CastMessage& msg) {
    if (msg.payload_type() != CastMessage::STRING) return;

    QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray::fromStdString(msg.payload_utf8()));
    if (doc.isNull()) return;

    QJsonObject json = doc.object();
    QString type = json.value(QStringLiteral("type")).toString();

    if (type == QStringLiteral("CONNECT")) {
        // Sender may include userAgent or display name
        m_senderName = json.value(QStringLiteral("userAgent")).toString();
        if (m_senderName.isEmpty()) {
            m_senderName = json.value(QStringLiteral("name")).toString();
        }
        if (m_senderName.isEmpty()) {
            m_senderName = QStringLiteral("Cast Sender");
        }

        // (CONNECTs to our transportId only reach here after approval — see
        // requiresApproval().) If connecting to our transportId (not receiver-0), announce connection
        if (msg.destination_id() == m_transportId.toStdString()) {
            qDebug("CastSession: CONNECT to transportId from '%s'",
                   qPrintable(m_senderName));
            m_didConnect = true;
            if (m_host) m_host->senderConnected(m_senderName);
        } else {
            qDebug("CastSession: CONNECT from '%s' to receiver-0",
                   qPrintable(m_senderName));
        }
    } else if (type == QStringLiteral("CLOSE")) {
        qDebug("CastSession: received CLOSE, ending session");
        stopStreaming();
        if (m_didConnect && m_host) {
            m_didConnect = false;
            m_host->senderDisconnected();
        }
        emit finished();
    }
}

void CastSession::onHeartbeat(const CastMessage& msg) {
    if (msg.payload_type() != CastMessage::STRING) return;

    QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray::fromStdString(msg.payload_utf8()));
    if (doc.isNull()) return;

    QString type = doc.object().value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("PING")) {
        // Reply PONG on the same connection (RESEARCH.md Pattern 2)
        QByteArray pong = R"({"type":"PONG"})";
        CastMessage reply = makeJsonMsg(
            QString::fromStdString(msg.destination_id()),
            QString::fromStdString(msg.source_id()),
            QStringLiteral("urn:x-cast:com.google.cast.tp.heartbeat"),
            pong);
        sendMessage(reply);
    }
}

void CastSession::onReceiver(const CastMessage& msg) {
    if (msg.payload_type() != CastMessage::STRING) return;

    QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray::fromStdString(msg.payload_utf8()));
    if (doc.isNull()) return;

    QJsonObject json = doc.object();
    QString type = json.value(QStringLiteral("type")).toString();
    int requestId = json.value(QStringLiteral("requestId")).toInt(0);

    if (type == QStringLiteral("GET_STATUS")) {
        QByteArray status = buildReceiverStatus(requestId);
        CastMessage reply = makeJsonMsg(
            QStringLiteral("receiver-0"),
            QString::fromStdString(msg.source_id()),
            QStringLiteral("urn:x-cast:com.google.cast.receiver"),
            status);
        sendMessage(reply);

    } else if (type == QStringLiteral("LAUNCH")) {
        QString appId = json.value(QStringLiteral("appId")).toString();

        if (appId == QLatin1StringView(kAppIdChromeMirror) ||
            appId == QLatin1StringView(kAppIdAudioMirror) ||
            appId == QLatin1StringView(kAppIdDefaultMedia)) {

            m_appLaunched = true;
            m_launchedAppId = appId;
            qDebug("CastSession: LAUNCH app %s, transportId=%s",
                   qPrintable(appId), qPrintable(m_transportId));

            QByteArray status = buildReceiverStatus(requestId);
            CastMessage reply = makeJsonMsg(
                QStringLiteral("receiver-0"),
                QString::fromStdString(msg.source_id()),
                QStringLiteral("urn:x-cast:com.google.cast.receiver"),
                status);
            sendMessage(reply);
        } else {
            qDebug("CastSession: LAUNCH unknown appId '%s' — sending empty status",
                   qPrintable(appId));
            QByteArray status = buildReceiverStatus(requestId);
            CastMessage reply = makeJsonMsg(
                QStringLiteral("receiver-0"),
                QString::fromStdString(msg.source_id()),
                QStringLiteral("urn:x-cast:com.google.cast.receiver"),
                status);
            sendMessage(reply);
        }

    } else if (type == QStringLiteral("STOP")) {
        m_appLaunched = false;
        m_launchedAppId.clear();
        qDebug("CastSession: STOP — app stopped");
        stopStreaming();
        m_mediaSessionId = 0;
        m_media = QJsonObject();
        m_playerState = QStringLiteral("IDLE");

        QByteArray status = buildReceiverStatus(requestId);
        CastMessage reply = makeJsonMsg(
            QStringLiteral("receiver-0"),
            QString::fromStdString(msg.source_id()),
            QStringLiteral("urn:x-cast:com.google.cast.receiver"),
            status);
        sendMessage(reply);
    }
}

void CastSession::onMedia(const CastMessage& msg) {
    if (msg.payload_type() != CastMessage::STRING) return;

    QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray::fromStdString(msg.payload_utf8()));
    if (doc.isNull()) return;

    QJsonObject json = doc.object();
    QString type = json.value(QStringLiteral("type")).toString();
    int requestId = json.value(QStringLiteral("requestId")).toInt(0);

    if (type == QStringLiteral("GET_STATUS")) {
        // Report the loaded media, so the sender doesn't think nothing is playing
        // and re-send LOAD.
        sendMediaStatus(QString::fromStdString(msg.source_id()), requestId);

    } else if (type == QStringLiteral("PAUSE") || type == QStringLiteral("PLAY")) {
        // Only while something is loaded and not already stopped.
        if (m_mediaSessionId != 0 && m_playerState != QLatin1String("IDLE")) {
            const bool pause = type == QStringLiteral("PAUSE");
            if (m_host) m_host->setPaused(pause);
            m_playerState = pause ? QStringLiteral("PAUSED") : QStringLiteral("PLAYING");
        }
        sendMediaStatus(QString::fromStdString(msg.source_id()), requestId);

    } else if (type == QStringLiteral("SEEK")) {
        // A stream can't be seeked in place: senders re-LOAD at the new position.
        sendMediaStatus(QString::fromStdString(msg.source_id()), requestId);

    } else if (type == QStringLiteral("STOP")) {
        stopStreaming();
        m_playerState = QStringLiteral("IDLE");
        m_idleReason  = QStringLiteral("CANCELLED");
        sendMediaStatus(QString::fromStdString(msg.source_id()), requestId);

    } else if (type == QStringLiteral("LOAD")) {
        // Content URL from media.contentUrl, else media.contentId (D-10)
        QJsonObject mediaObj = json.value(QStringLiteral("media")).toObject();
        const QString contentId = mediaUrl(mediaObj);

        if (contentId.isEmpty()) {
            qWarning("CastSession: LOAD without contentUrl or contentId — sending INVALID_REQUEST");
            QJsonObject errorStatus;
            errorStatus[QStringLiteral("type")] = QStringLiteral("INVALID_REQUEST");
            errorStatus[QStringLiteral("requestId")] = requestId;
            errorStatus[QStringLiteral("reason")] = QStringLiteral("INVALID_PARAMS");

            QByteArray payload = QJsonDocument(errorStatus).toJson(QJsonDocument::Compact);
            CastMessage reply = makeJsonMsg(
                m_transportId,
                QString::fromStdString(msg.source_id()),
                QStringLiteral("urn:x-cast:com.google.cast.media"),
                payload);
            sendMessage(reply);
            return;
        }

        qDebug("CastSession: LOAD '%s' (%s)", qPrintable(contentId),
               qPrintable(mediaObj.value(QStringLiteral("contentType")).toString()));

        const bool live = mediaObj.value(QStringLiteral("streamType")).toString() ==
                          QLatin1String("LIVE");
        const QString dest = QString::fromStdString(msg.source_id());
        m_mediaSessionId = ++m_mediaSessionCounter;
        m_media          = mediaObj;
        m_mediaDest      = dest;
        m_mediaStart     = json.value(QStringLiteral("currentTime")).toDouble(0.0);
        const QPointer<CastSession> self(this);
        const int id = m_mediaSessionId;
        const bool started = m_host && m_host->playUrl(contentId, live, m_mediaStart,
            [self, id](bool error) { if (self) self->onMediaEnded(id, error); });
        m_urlPlaying = started;
        m_playClock.start();
        qDebug("CastSession: LOAD media session %d starts at %.1f s", m_mediaSessionId, m_mediaStart);
        if (!started) {
            qWarning("CastSession: host could not play '%s'", qPrintable(contentId));
            m_playerState = QStringLiteral("IDLE");
            m_idleReason  = QStringLiteral("ERROR");
            QJsonObject failed;
            failed[QStringLiteral("type")]      = QStringLiteral("LOAD_FAILED");
            failed[QStringLiteral("requestId")] = requestId;
            sendMessage(makeJsonMsg(m_transportId, dest,
                QStringLiteral("urn:x-cast:com.google.cast.media"),
                QJsonDocument(failed).toJson(QJsonDocument::Compact)));
            return;
        }

        // BUFFERING (answers the LOAD), then PLAYING: the stream is already
        // being fetched, and the sender waits for PLAYING before it stops
        // re-sending LOAD.
        m_playerState = QStringLiteral("BUFFERING");
        m_idleReason.clear();
        sendMediaStatus(dest, requestId);
        m_playerState = QStringLiteral("PLAYING");
        sendMediaStatus(dest, 0);
    } else {
        qDebug("CastSession: media message '%s' ignored", qPrintable(type));
    }
}

void CastSession::onMediaEnded(int mediaSessionId, bool error) {
    if (mediaSessionId != m_mediaSessionId || m_playerState == QLatin1String("IDLE")) return;
    m_playerState = QStringLiteral("IDLE");
    m_idleReason  = error ? QStringLiteral("ERROR") : QStringLiteral("FINISHED");
    sendMediaStatus(m_mediaDest, 0);
}

void CastSession::sendMediaStatus(const QString& dest, int requestId) {
    QJsonArray list;
    if (m_mediaSessionId != 0) {
        QJsonObject st;
        st[QStringLiteral("mediaSessionId")] = m_mediaSessionId;
        st[QStringLiteral("playerState")]    = m_playerState;
        if (m_playerState == QLatin1String("IDLE") && !m_idleReason.isEmpty())
            st[QStringLiteral("idleReason")] = m_idleReason;
        // Where playback is in the media: senders (VLC) place their clock by this.
        double pos = m_host ? m_host->mediaPosition() : -1.0;
        if (pos < 0)
            pos = m_mediaStart + (m_playClock.isValid() ? m_playClock.elapsed() / 1000.0 : 0.0);
        st[QStringLiteral("currentTime")]    = pos;
        st[QStringLiteral("playbackRate")]   = 1;
        st[QStringLiteral("supportedMediaCommands")] = 1;  // PAUSE only; seeking is a re-LOAD
        st[QStringLiteral("volume")] = QJsonObject{{QStringLiteral("level"), 1.0},
                                                   {QStringLiteral("muted"), false}};
        st[QStringLiteral("media")] = m_media;
        list.append(st);
    }
    QJsonObject reply;
    reply[QStringLiteral("type")]      = QStringLiteral("MEDIA_STATUS");
    reply[QStringLiteral("requestId")] = requestId;
    reply[QStringLiteral("status")]    = list;
    sendMessage(makeJsonMsg(m_transportId, dest,
        QStringLiteral("urn:x-cast:com.google.cast.media"),
        QJsonDocument(reply).toJson(QJsonDocument::Compact)));
}

// ── Cast Streaming (OFFER / ANSWER) ───────────────────────────────────────────

void CastSession::onWebrtc(const CastMessage& msg) {
    if (msg.payload_type() != CastMessage::STRING) return;

    const QJsonObject json = QJsonDocument::fromJson(
        QByteArray::fromStdString(msg.payload_utf8())).object();
    const QString type = json.value(QStringLiteral("type")).toString();
    const int seqNum   = json.value(QStringLiteral("seqNum")).toInt(-1);
    const QString src  = QString::fromStdString(msg.destination_id());
    const QString dst  = QString::fromStdString(msg.source_id());

    auto reply = [&](const QJsonObject& body) {
        sendMessage(makeJsonMsg(src, dst, QString::fromLatin1(kNsWebrtc),
                                QJsonDocument(body).toJson(QJsonDocument::Compact)));
    };

    if (type == QStringLiteral("GET_CAPABILITIES")) {
        // We don't implement remoting; Chrome treats this as "mirroring only".
        reply(buildErrorReply(QStringLiteral("CAPABILITIES_RESPONSE"), seqNum, -1,
                                    QStringLiteral("Remoting is not supported")));
        return;
    }
    if (type != QStringLiteral("OFFER")) {
        qDebug("CastSession: ignoring webrtc message '%s'", qPrintable(type));
        return;
    }

    const auto offer = parseOffer(json);
    if (!offer) {
        qWarning("CastSession: malformed OFFER");
        return;
    }
    const CastSelection selection = m_host
        ? selectStreams(*offer, [this](const std::string& c) { return m_host->canDecode(c); })
        : CastSelection{};
    qDebug("CastSession: OFFER seqNum=%d with %zu stream(s); selected video=%s audio=%s",
           offer->seqNum, offer->streams.size(),
           selection.video ? selection.video->codec.c_str() : "none",
           selection.audio ? selection.audio->codec.c_str() : "none");
    if (selection.empty()) {
        reply(buildErrorReply(QStringLiteral("ANSWER"), offer->seqNum, -1,
                                    QStringLiteral("No supported streams")));
        return;
    }

    // A new OFFER (e.g. resolution change) replaces the current stream.
    stopStreaming();

    std::vector<CastStream> streams;
    if (selection.audio) streams.push_back(*selection.audio);
    if (selection.video) streams.push_back(*selection.video);

    m_streaming = std::make_unique<CastStreamingReceiver>();
    if (m_socket) m_streaming->setExpectedSender(m_socket->peerAddress());
    CastReceiverHost* host = m_host;
    m_streaming->setFrameCallback(
        [host](CastStream::Kind kind, const uint8_t* data, size_t size, bool key) {
            if (kind == CastStream::Kind::Video) host->pushVideoFrame(data, size, key);
            else                                 host->pushAudioFrame(data, size);
        });

    if (!m_streaming->start(streams) ||
        !m_host->startStream(selection.video ? selection.video->gstCaps() : std::string(),
                             selection.audio ? selection.audio->gstCaps() : std::string())) {
        qWarning("CastSession: could not start Cast Streaming receiver/playback");
        stopStreaming();
        reply(buildErrorReply(QStringLiteral("ANSWER"), offer->seqNum, -1,
                                    QStringLiteral("Receiver failed to start")));
        return;
    }

    reply(buildAnswer(offer->seqNum, m_streaming->localPort(), selection));
    qDebug("CastSession: sent ANSWER (udpPort=%u)", m_streaming->localPort());
}

void CastSession::stopStreaming() {
    // Only stop what this session started: the host's playback may be in use by
    // another protocol.
    if (!m_streaming && !m_urlPlaying) return;
    m_streaming.reset();
    m_urlPlaying = false;
    if (m_host) m_host->stopStream();
}

// ── Session teardown ──────────────────────────────────────────────────────────

void CastSession::disconnectSender() {
    // abort() emits disconnected, which stops playback and releases the HUD.
    m_socket->abort();
}

void CastSession::onDisconnected() {
    qDebug("CastSession: socket disconnected");
    stopStreaming();
    // Only clear connected state if this session was the one that set it.
    // Probe sessions (auth challenge only, no CONNECT to transportId) must not
    // wipe another protocol's active connection in the host.
    if (m_didConnect && m_host) {
        m_didConnect = false;
        m_host->senderDisconnected();
    }
    emit finished();
}

// ── Message serialization helpers ────────────────────────────────────────────

void CastSession::sendMessage(const CastMessage& msg) {
    std::string serialized;
    if (!msg.SerializeToString(&serialized)) {
        qWarning("CastSession: failed to serialize CastMessage");
        return;
    }

    // Prepend 4-byte big-endian length prefix
    uint32_t len = static_cast<uint32_t>(serialized.size());
    uint32_t lenBe = qToBigEndian<uint32_t>(len);

    QByteArray frame;
    frame.reserve(4 + static_cast<int>(len));
    frame.append(reinterpret_cast<const char*>(&lenBe), 4);
    frame.append(serialized.c_str(), static_cast<int>(len));

    m_socket->write(frame);
}

CastMessage CastSession::makeJsonMsg(const QString& src,
                                      const QString& dst,
                                      const QString& ns,
                                      const QByteArray& jsonPayload) {
    CastMessage msg;
    msg.set_protocol_version(CastMessage::CASTV2_1_0);
    msg.set_source_id(src.toStdString());
    msg.set_destination_id(dst.toStdString());
    msg.set_namespace_(ns.toStdString());
    msg.set_payload_type(CastMessage::STRING);
    msg.set_payload_utf8(jsonPayload.toStdString());
    return msg;
}

QByteArray CastSession::buildReceiverStatus(int requestId) const {
    QJsonObject status;
    status[QStringLiteral("type")] = QStringLiteral("RECEIVER_STATUS");
    status[QStringLiteral("requestId")] = requestId;

    QJsonObject statusInner;
    statusInner[QStringLiteral("isActiveInput")] = true;
    statusInner[QStringLiteral("isStandBy")] = false;

    QJsonObject volume;
    volume[QStringLiteral("level")] = 1.0;
    volume[QStringLiteral("muted")] = false;
    statusInner[QStringLiteral("volume")] = volume;

    QJsonArray applications;
    if (m_appLaunched && !m_launchedAppId.isEmpty()) {
        QJsonObject app;
        app[QStringLiteral("appId")] = m_launchedAppId;
        app[QStringLiteral("displayName")] =
            (m_launchedAppId == QLatin1StringView(kAppIdDefaultMedia))
                ? QStringLiteral("Default Media Receiver")
                : QStringLiteral("Chrome Mirroring");
        app[QStringLiteral("transportId")] = m_transportId;
        app[QStringLiteral("sessionId")] = m_transportId;
        app[QStringLiteral("isIdleScreen")] = false;

        // Namespaces this app supports
        QJsonArray namespaces;
        QJsonObject nsWebrtc;
        nsWebrtc[QStringLiteral("name")] = QStringLiteral("urn:x-cast:com.google.cast.webrtc");
        namespaces.append(nsWebrtc);
        QJsonObject nsMedia;
        nsMedia[QStringLiteral("name")] = QStringLiteral("urn:x-cast:com.google.cast.media");
        namespaces.append(nsMedia);
        QJsonObject nsConn;
        nsConn[QStringLiteral("name")] = QStringLiteral("urn:x-cast:com.google.cast.tp.connection");
        namespaces.append(nsConn);

        app[QStringLiteral("namespaces")] = namespaces;
        applications.append(app);
    }
    statusInner[QStringLiteral("applications")] = applications;
    status[QStringLiteral("status")] = statusInner;

    return QJsonDocument(status).toJson(QJsonDocument::Compact);
}

// static
QString CastSession::mediaUrl(const QJsonObject& media) {
    const QString url = media.value(QStringLiteral("contentUrl")).toString();
    return url.isEmpty() ? media.value(QStringLiteral("contentId")).toString() : url;
}

} // namespace airshow::cast
