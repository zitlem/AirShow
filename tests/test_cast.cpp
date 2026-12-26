#include <gtest/gtest.h>
#include <gmock/gmock.h>

// Qt
#include <QCoreApplication>
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QTcpSocket>
#include <QHostAddress>
#include <QAbstractSocket>
#include <QtEndian>
#include <QEventLoop>
#include <QSslCertificate>
#include <QSslSocket>
#include <QTimer>
#include <QUdpSocket>
#include <QElapsedTimer>
#include <QFile>

#include <cstring>
#include <optional>
#include <gst/gst.h>

// OpenSSL — verify the Cast auth signature the way Chrome does
#include <openssl/evp.h>
#include <openssl/x509.h>

// Project headers
#include "protocol/CastHandler.h"
#include "security/SecurityManager.h"
#include "settings/AppSettings.h"
#include <QUrl>
#include <QTemporaryDir>
#include "protocol/CastCredentials.h"
#include "pipeline/MediaPipeline.h"
#include "ui/ConnectionBridge.h"
#include "cast/CastAuth.h"
#include "cast/CastReceiver.h"
#include "cast/CastReceiverHost.h"
#include "cast/CastStreamingOffer.h"
#include "cast/CastStreamingReceiver.h"
#include "cast/CastSession.h"

// Generated protobuf header (from cast_channel.proto)
#include "cast_channel.pb.h"

using extensions::api::cast_channel::CastMessage;
using extensions::api::cast_channel::DeviceAuthMessage;
using extensions::api::cast_channel::AuthResponse;

// ── Test environment: QCoreApplication ───────────────────────────────────────
// QCoreApplication must be created before any QObject (CastHandler is QObject).
// Managed as a raw pointer to control destruction order — must outlive all tests.

static int s_argc = 1;
static const char* s_argv[] = {"test_cast", nullptr};
static QCoreApplication* s_app = nullptr;

class CastTestEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        if (!QCoreApplication::instance()) {
            s_app = new QCoreApplication(s_argc, const_cast<char**>(s_argv));
        }
        // GStreamer must be initialized for MediaPipeline tests
        if (!gst_is_initialized()) {
            gst_init(nullptr, nullptr);
        }
    }
    void TearDown() override {
        // Process remaining queued events before Qt objects are destroyed
        QCoreApplication::processEvents();
    }
};

testing::Environment* const castEnv =
    testing::AddGlobalTestEnvironment(new CastTestEnvironment);

// ── Test 1: CastMessageFraming_EncodeLength ───────────────────────────────────
// Verify that serializing a CastMessage and prepending a 4-byte big-endian
// length prefix produces bytes that can be re-parsed with ParseFromArray.

TEST(CastMessageFramingTest, EncodeLength) {
    CastMessage msg;
    msg.set_protocol_version(CastMessage::CASTV2_1_0);
    msg.set_source_id("sender-0");
    msg.set_destination_id("receiver-0");
    msg.set_namespace_("urn:x-cast:com.google.cast.tp.heartbeat");
    msg.set_payload_type(CastMessage::STRING);
    msg.set_payload_utf8(R"({"type":"PING"})");

    std::string serialized;
    ASSERT_TRUE(msg.SerializeToString(&serialized));

    // Build framed message: 4-byte big-endian length + payload
    uint32_t payloadLen = static_cast<uint32_t>(serialized.size());
    uint32_t lenBe = qToBigEndian<uint32_t>(payloadLen);

    QByteArray frame;
    frame.append(reinterpret_cast<const char*>(&lenBe), 4);
    frame.append(serialized.data(), static_cast<int>(serialized.size()));

    ASSERT_GE(frame.size(), 4);

    // Extract and verify the length prefix
    uint32_t extractedLenBe;
    std::memcpy(&extractedLenBe, frame.constData(), 4);
    uint32_t extractedLen = qFromBigEndian<uint32_t>(extractedLenBe);
    EXPECT_EQ(extractedLen, payloadLen);
    EXPECT_EQ(extractedLen, static_cast<uint32_t>(msg.ByteSizeLong()));

    // Verify payload parses back to the original message
    CastMessage parsed;
    ASSERT_TRUE(parsed.ParseFromArray(frame.constData() + 4, static_cast<int>(extractedLen)));
    EXPECT_EQ(parsed.source_id(), msg.source_id());
    EXPECT_EQ(parsed.destination_id(), msg.destination_id());
    EXPECT_EQ(parsed.namespace_(), msg.namespace_());
    EXPECT_EQ(parsed.payload_utf8(), msg.payload_utf8());
}

// ── Test 2: CastMessageFraming_RoundTrip ─────────────────────────────────────
// Build a PING CastMessage, serialize with length prefix, parse back.

TEST(CastMessageFramingTest, RoundTrip) {
    CastMessage original;
    original.set_protocol_version(CastMessage::CASTV2_1_0);
    original.set_source_id("sender-0");
    original.set_destination_id("receiver-0");
    original.set_namespace_("urn:x-cast:com.google.cast.tp.heartbeat");
    original.set_payload_type(CastMessage::STRING);
    original.set_payload_utf8(R"({"type":"PING"})");

    // Serialize
    std::string bytes;
    ASSERT_TRUE(original.SerializeToString(&bytes));
    uint32_t lenBe = qToBigEndian<uint32_t>(static_cast<uint32_t>(bytes.size()));

    QByteArray frame;
    frame.append(reinterpret_cast<const char*>(&lenBe), 4);
    frame.append(bytes.data(), static_cast<int>(bytes.size()));

    // Parse length
    uint32_t parsedLen = qFromBigEndian<uint32_t>(*reinterpret_cast<const uint32_t*>(frame.constData()));
    EXPECT_EQ(parsedLen, static_cast<uint32_t>(bytes.size()));

    // Parse message
    CastMessage parsed;
    ASSERT_TRUE(parsed.ParseFromArray(frame.constData() + 4, static_cast<int>(parsedLen)));

    EXPECT_EQ(parsed.protocol_version(), CastMessage::CASTV2_1_0);
    EXPECT_EQ(parsed.source_id(), "sender-0");
    EXPECT_EQ(parsed.destination_id(), "receiver-0");
    EXPECT_EQ(parsed.namespace_(), "urn:x-cast:com.google.cast.tp.heartbeat");
    EXPECT_EQ(parsed.payload_type(), CastMessage::STRING);
    EXPECT_EQ(parsed.payload_utf8(), R"({"type":"PING"})");
}

// ── Cast auth credentials ────────────────────────────────────────────────────

static const airshow::cast::CastAuthCredentials& creds() {
    const auto& c = airshow::castCredentials();
    if (!c) ADD_FAILURE() << "built-in cast-auth.json failed to load";
    static const airshow::cast::CastAuthCredentials empty;
    return c ? *c : empty;
}

TEST(CastAuthTest, LoadsBuiltInCredentials) {
    const auto& c = creds();
    EXPECT_EQ(c.signatureCount(), 795u);
    EXPECT_EQ(c.signatureSize, 256);
    EXPECT_EQ(c.signatureStart, 1692057600u);
    EXPECT_EQ(c.signatureWindowSeconds, 172800u);
    EXPECT_EQ(c.deviceCertificate.size(), 943);
    ASSERT_EQ(c.intermediateCertificates.size(), 1);
    EXPECT_EQ(c.intermediateCertificates[0].size(), 907);
    EXPECT_EQ(c.peerKey.size(), 1190);
    EXPECT_FALSE(c.peerCertCommonName.isEmpty());
}

// Build an AuthResponse from the credentials, serialize and re-parse.
TEST(CastAuthTest, AuthResponseStructure) {
    const auto& c = creds();
    AuthResponse resp;
    resp.set_signature(c.signatureForTime(c.signatureStart).toStdString());
    resp.set_client_auth_certificate(c.deviceCertificate.toStdString());
    resp.set_signature_algorithm(extensions::api::cast_channel::RSASSA_PKCS1v15);
    resp.set_hash_algorithm(extensions::api::cast_channel::SHA256);

    DeviceAuthMessage authMsg;
    *authMsg.mutable_response() = resp;
    std::string bytes;
    ASSERT_TRUE(authMsg.SerializeToString(&bytes));

    DeviceAuthMessage parsed;
    ASSERT_TRUE(parsed.ParseFromString(bytes));
    ASSERT_TRUE(parsed.has_response());
    EXPECT_EQ(parsed.response().signature().size(), 256u);
    EXPECT_GT(parsed.response().client_auth_certificate().size(), 0u);
    EXPECT_EQ(parsed.response().signature_algorithm(),
              extensions::api::cast_channel::RSASSA_PKCS1v15);
    EXPECT_EQ(parsed.response().hash_algorithm(), extensions::api::cast_channel::SHA256);
}

// Signatures rotate every window starting at signatureStart, and there is no
// signature outside the table (no wrap-around).
TEST(CastAuthTest, AuthSignatureIndexRotation) {
    const auto& c = creds();
    const auto sigAt = [&](int64_t i) {
        return c.signatures.mid(qsizetype(i) * c.signatureSize, c.signatureSize);
    };

    const uint64_t t1 = c.signatureStart + 10 * c.signatureWindowSeconds + 5;
    EXPECT_EQ(c.windowIndex(t1), 10);
    EXPECT_EQ(c.signatureForTime(t1), sigAt(10));
    EXPECT_EQ(c.signatureForTime(t1 + 100), sigAt(10));                       // same window
    EXPECT_EQ(c.signatureForTime(c.windowStart(10)), sigAt(10));
    EXPECT_EQ(c.signatureForTime(t1 + c.signatureWindowSeconds), sigAt(11));  // next window
    EXPECT_NE(sigAt(10), sigAt(11));
    EXPECT_EQ(c.windowStart(11) - c.windowStart(10), c.signatureWindowSeconds);

    EXPECT_EQ(c.signatureForTime(c.endEpoch() - 1), sigAt(794));
    EXPECT_TRUE(c.signatureForTime(c.endEpoch()).isEmpty());
    EXPECT_TRUE(c.signatureForTime(c.signatureStart - 1).isEmpty());
    EXPECT_FALSE(c.isAvailableAt(c.endEpoch()));
    EXPECT_TRUE(c.isAvailableAt(c.signatureStart));
}

TEST(CastAuthTest, RejectsMalformedCredentials) {
    using airshow::cast::CastAuthCredentials;
    QString error;
    EXPECT_FALSE(CastAuthCredentials::fromJson("not json", &error));
    EXPECT_FALSE(error.isEmpty());

    // Start from a valid document and break one field at a time.
    QFile f(QStringLiteral(":/cast/cast-auth.json"));
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    const QJsonObject good = QJsonDocument::fromJson(f.readAll()).object();
    ASSERT_TRUE(CastAuthCredentials::fromJson(QJsonDocument(good).toJson()));

    auto broken = [&](const char* key, const QJsonValue& v) {
        QJsonObject o = good;
        if (v.isUndefined()) o.remove(key); else o[key] = v;
        return CastAuthCredentials::fromJson(QJsonDocument(o).toJson()).has_value();
    };
    EXPECT_FALSE(broken("format", 2));
    EXPECT_FALSE(broken("deviceCertificate", QJsonValue::Undefined));
    EXPECT_FALSE(broken("peerKey", "!!not base64!!"));
    EXPECT_FALSE(broken("signatureSize", 300));          // table not a multiple of 300
    EXPECT_FALSE(broken("signatureWindowSeconds", 0));
    EXPECT_FALSE(broken("peerCertificate", QJsonObject{}));
}

// ── CastHandler (AirShow adapter) ────────────────────────────────────────────

TEST(CastHandlerTest, StartsOnPort8009) {
    airshow::ConnectionBridge bridge;
    airshow::CastHandler handler(&bridge);

    EXPECT_FALSE(handler.isRunning());
    EXPECT_EQ(handler.name(), "cast");

    bool started = handler.start();
    EXPECT_TRUE(started);
    if (started) {
        EXPECT_TRUE(handler.isRunning());
        handler.stop();
        EXPECT_FALSE(handler.isRunning());
    }
}

// Calling start() twice is idempotent; the server does not crash on the second call.
TEST(CastHandlerTest, SelfSignedCertIdempotentStart) {
    airshow::ConnectionBridge bridge;
    airshow::CastHandler handler(&bridge);

    bool first = handler.start();
    bool second = handler.start();
    EXPECT_TRUE(first);
    EXPECT_TRUE(second);
    EXPECT_TRUE(handler.isRunning());
    handler.stop();
}

// ── Cast Streaming: OFFER parsing, stream selection, ANSWER ──────────────────

// Shaped like Chrome's mirroring OFFER: audio indexes first, one video stream
// per codec, PT 127/96 regardless of codec (openscreen "Android RTP hack").
static QJsonObject chromeStyleOffer() {
    auto stream = [](int index, const char* type, const char* codec, int pt, double ssrc,
                     const char* timeBase) {
        QJsonObject o;
        o["index"] = index;
        o["type"] = type;
        o["codecName"] = codec;
        o["rtpProfile"] = "cast";
        o["rtpPayloadType"] = pt;
        o["ssrc"] = ssrc;
        o["timeBase"] = timeBase;
        o["targetDelay"] = 400;
        o["aesKey"] = "000102030405060708090a0b0c0d0e0f";
        o["aesIvMask"] = "f0e0d0c0b0a090807060504030201000";
        return o;
    };
    QJsonObject audio = stream(0, "audio_source", "opus", 127, 3000000001.0, "1/48000");
    audio["channels"] = 2;
    audio["bitRate"] = 102000;
    QJsonArray streams{audio,
                       stream(1, "video_source", "h264", 96, 2000001, "1/90000"),
                       stream(2, "video_source", "vp8", 96, 2000002, "1/90000")};
    QJsonObject offerBody;
    offerBody["castMode"] = "mirroring";
    offerBody["supportedStreams"] = streams;
    QJsonObject msg;
    msg["type"] = "OFFER";
    msg["seqNum"] = 42;
    msg["offer"] = offerBody;
    return msg;
}

TEST(CastOfferTest, ParsesChromeStyleOffer) {
    const auto offer = airshow::cast::parseOffer(chromeStyleOffer());
    ASSERT_TRUE(offer.has_value());
    EXPECT_EQ(offer->seqNum, 42);
    ASSERT_EQ(offer->streams.size(), 3u);

    const auto& audio = offer->streams[0];
    EXPECT_EQ(audio.kind, airshow::cast::CastStream::Kind::Audio);
    EXPECT_EQ(audio.codec, "opus");
    EXPECT_EQ(audio.senderSsrc, 3000000001u);   // above INT32_MAX
    EXPECT_EQ(audio.receiverSsrc(), 3000000002u);
    EXPECT_EQ(audio.rtpTimebase, 48000);
    EXPECT_EQ(audio.channels, 2);
    EXPECT_EQ(audio.aesKey[0], 0x00);
    EXPECT_EQ(audio.aesKey[15], 0x0f);
    EXPECT_EQ(audio.aesIvMask[0], 0xf0);
    EXPECT_EQ(audio.gstCaps(), "audio/x-opus,channel-mapping-family=0,channels=2,rate=48000");
}

TEST(CastOfferTest, SelectsVp8AndOpusThenFallsBackToH264) {
    const auto offer = airshow::cast::parseOffer(chromeStyleOffer());
    ASSERT_TRUE(offer.has_value());

    auto sel = airshow::cast::selectStreams(*offer, [](const std::string&) { return true; });
    ASSERT_TRUE(sel.video && sel.audio);
    EXPECT_EQ(sel.video->codec, "vp8");
    EXPECT_EQ(sel.video->index, 2);
    EXPECT_EQ(sel.audio->index, 0);

    sel = airshow::cast::selectStreams(*offer, [](const std::string& c) { return c != "vp8"; });
    ASSERT_TRUE(sel.video);
    EXPECT_EQ(sel.video->codec, "h264");

    sel = airshow::cast::selectStreams(*offer, [](const std::string&) { return false; });
    EXPECT_TRUE(sel.empty());
}

TEST(CastOfferTest, AnswerListsAudioThenVideo) {
    const auto offer = airshow::cast::parseOffer(chromeStyleOffer());
    const auto sel = airshow::cast::selectStreams(*offer, [](const std::string&) { return true; });
    const QJsonObject reply = airshow::cast::buildAnswer(offer->seqNum, 51234, sel);

    EXPECT_EQ(reply["type"].toString(), "ANSWER");
    EXPECT_EQ(reply["seqNum"].toInt(), 42);
    EXPECT_EQ(reply["result"].toString(), "ok");
    const QJsonObject answer = reply["answer"].toObject();
    EXPECT_EQ(answer["udpPort"].toInt(), 51234);
    EXPECT_EQ(answer["sendIndexes"].toArray(), (QJsonArray{0, 2}));
    EXPECT_EQ(answer["ssrcs"].toArray(), (QJsonArray{qint64(3000000002LL), qint64(2000003)}));
}

TEST(CastOfferTest, DropsStreamsWithInvalidMandatoryFields) {
    QJsonObject msg = chromeStyleOffer();
    QJsonObject body = msg["offer"].toObject();
    QJsonArray streams = body["supportedStreams"].toArray();
    QJsonObject bad0 = streams[0].toObject(); bad0["aesKey"] = "abcd";          // too short
    QJsonObject bad1 = streams[1].toObject(); bad1["timeBase"] = "2/90000";     // numerator != 1
    streams[0] = bad0;
    streams[1] = bad1;
    body["supportedStreams"] = streams;
    msg["offer"] = body;

    const auto offer = airshow::cast::parseOffer(msg);
    ASSERT_TRUE(offer.has_value());
    ASSERT_EQ(offer->streams.size(), 1u);
    EXPECT_EQ(offer->streams[0].codec, "vp8");

    QJsonObject notOffer = chromeStyleOffer();
    notOffer["type"] = "ANSWER";
    EXPECT_FALSE(airshow::cast::parseOffer(notOffer).has_value());
}

// ── Cast Streaming: receiver loopback (we play Chrome's sender role) ─────────

namespace {

QByteArray ctrCrypt(const airshow::cast::CastStream& s, uint32_t frameId, const QByteArray& in) {
    std::array<uint8_t, 16> iv{};
    iv[8] = uint8_t(frameId >> 24); iv[9] = uint8_t(frameId >> 16);
    iv[10] = uint8_t(frameId >> 8); iv[11] = uint8_t(frameId);
    for (size_t i = 0; i < 16; ++i) iv[i] ^= s.aesIvMask[i];
    QByteArray out(in.size(), Qt::Uninitialized);
    int len = 0;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(ctx, EVP_aes_128_ctr(), nullptr, s.aesKey.data(), iv.data());
    EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len,
                      reinterpret_cast<const unsigned char*>(in.constData()), int(in.size()));
    EVP_CIPHER_CTX_free(ctx);
    return out;
}

void append16(QByteArray& b, uint16_t v) { b.append(char(v >> 8)); b.append(char(v)); }
void append32(QByteArray& b, uint32_t v) { append16(b, uint16_t(v >> 16)); append16(b, uint16_t(v)); }

// One Cast RTP packet as openscreen's RtpPacketizer writes it (R bit always set).
QByteArray castRtpPacket(const airshow::cast::CastStream& s, uint16_t seq, uint32_t frameId,
                         bool key, uint16_t pid, uint16_t maxPid, const QByteArray& chunk) {
    QByteArray b;
    b.append(char(0x80));
    b.append(char((pid == maxPid ? 0x80 : 0) | s.rtpPayloadType));
    append16(b, seq);
    append32(b, frameId * 3000);
    append32(b, s.senderSsrc);
    b.append(char((key ? 0x80 : 0) | 0x40));        // K | R, no extensions
    b.append(char(frameId & 0xFF));
    append16(b, pid);
    append16(b, maxPid);
    b.append(char((key ? frameId : frameId - 1) & 0xFF));  // reference frame id
    b.append(chunk);
    return b;
}

QByteArray senderReport(uint32_t ssrc) {
    QByteArray b;
    b.append(char(0x80)); b.append(char(200)); append16(b, 6);
    append32(b, ssrc);
    append32(b, 0xE5000000); append32(b, 0x12345678);  // NTP
    append32(b, 0); append32(b, 0); append32(b, 0);    // RTP ts, packet & octet count
    return b;
}

struct Feedback { int checkpoint = -2; std::vector<std::pair<int, int>> losses; };

// Extract the Cast Feedback (PSFB FMT 15) from a compound RTCP packet.
std::optional<Feedback> parseFeedback(const QByteArray& pkt) {
    const auto* d = reinterpret_cast<const uint8_t*>(pkt.constData());
    size_t off = 0, n = size_t(pkt.size());
    while (off + 4 <= n) {
        const size_t len = (size_t((d[off + 2] << 8) | d[off + 3]) + 1) * 4;
        if (d[off + 1] == 206 && (d[off] & 0x1F) == 15 && off + 20 <= n &&
            memcmp(d + off + 12, "CAST", 4) == 0) {
            Feedback fb;
            fb.checkpoint = d[off + 16];
            for (int i = 0; i < d[off + 17]; ++i) {
                const uint8_t* l = d + off + 20 + 4 * i;
                fb.losses.push_back({l[0], (l[1] << 8) | l[2]});
            }
            return fb;
        }
        off += len;
    }
    return std::nullopt;
}

template <typename Pred> bool spinUntil(Pred pred, int ms = 2000) {
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    return pred();
}

} // namespace

TEST(CastStreamingReceiverTest, LoopbackDeliversDecryptedFramesAndNacksLoss) {
    const auto offer = airshow::cast::parseOffer(chromeStyleOffer());
    const auto sel = airshow::cast::selectStreams(*offer, [](const std::string&) { return true; });
    const airshow::cast::CastStream video = *sel.video;
    const airshow::cast::CastStream audio = *sel.audio;

    std::vector<QByteArray> gotVideo, gotAudio;
    std::vector<bool> gotKey;
    airshow::cast::CastStreamingReceiver receiver;
    receiver.setFrameCallback([&](airshow::cast::CastStream::Kind k, const uint8_t* d, size_t n, bool key) {
        QByteArray f(reinterpret_cast<const char*>(d), qsizetype(n));
        if (k == airshow::cast::CastStream::Kind::Video) { gotVideo.push_back(f); gotKey.push_back(key); }
        else gotAudio.push_back(f);
    });
    ASSERT_TRUE(receiver.start({audio, video}));
    const quint16 port = receiver.localPort();
    ASSERT_NE(port, 0);

    QUdpSocket sender;
    ASSERT_TRUE(sender.bind(QHostAddress::LocalHost, 0));
    std::vector<QByteArray> rtcp;
    auto pump = [&] {
        while (sender.hasPendingDatagrams()) {
            QByteArray b(int(sender.pendingDatagramSize()), Qt::Uninitialized);
            sender.readDatagram(b.data(), b.size());
            rtcp.push_back(b);
        }
    };
    auto send = [&](const QByteArray& b) { sender.writeDatagram(b, QHostAddress::LocalHost, port); };

    // Three 2500-byte video frames, 1000-byte chunks → packet IDs 0..2.
    std::vector<QByteArray> plain;
    for (int i = 0; i < 3; ++i) {
        QByteArray f(2500, Qt::Uninitialized);
        for (int j = 0; j < f.size(); ++j) f[j] = char((i * 31 + j * 7) & 0xFF);
        plain.push_back(f);
    }
    uint16_t seq = 1000;
    auto packets = [&](uint32_t frameId) {
        const QByteArray enc = ctrCrypt(video, frameId, plain[frameId]);
        std::vector<QByteArray> out;
        for (uint16_t pid = 0; pid <= 2; ++pid)
            out.push_back(castRtpPacket(video, seq++, frameId, frameId == 0, pid, 2,
                                        enc.mid(pid * 1000, 1000)));
        return out;
    };

    send(senderReport(video.senderSsrc));
    const auto f0 = packets(0), f1 = packets(1), f2 = packets(2);
    for (const auto& p : f0) send(p);
    send(f1[0]); send(f1[2]);                  // f1 packet 1 "lost"
    for (const auto& p : f2) send(p);

    ASSERT_TRUE(spinUntil([&] { return gotVideo.size() == 1; }));
    // Receiver must NACK frame 1 / packet 1 with checkpoint 0.
    ASSERT_TRUE(spinUntil([&] {
        pump();
        for (const auto& b : rtcp)
            if (auto fb = parseFeedback(b))
                if (fb->checkpoint == 0 && !fb->losses.empty() &&
                    fb->losses[0] == std::make_pair(1, 1)) return true;
        return false;
    })) << "no NACK for frame 1 packet 1";

    send(f1[1]);                               // retransmission
    ASSERT_TRUE(spinUntil([&] { return gotVideo.size() == 3; }));
    EXPECT_EQ(gotVideo[0], plain[0]);
    EXPECT_EQ(gotVideo[1], plain[1]);
    EXPECT_EQ(gotVideo[2], plain[2]);
    EXPECT_TRUE(gotKey[0]);
    EXPECT_FALSE(gotKey[1]);

    // Checkpoint advances to frame 2.
    rtcp.clear();
    ASSERT_TRUE(spinUntil([&] {
        pump();
        for (const auto& b : rtcp)
            if (auto fb = parseFeedback(b)) if (fb->checkpoint == 2) return true;
        return false;
    })) << "checkpoint did not advance";

    // Audio: a single-packet frame on the audio SSRC.
    const QByteArray opus("opus-frame-bytes");
    send(castRtpPacket(audio, 1, 0, true, 0, 0, ctrCrypt(audio, 0, opus)));
    ASSERT_TRUE(spinUntil([&] { return gotAudio.size() == 1; }));
    EXPECT_EQ(gotAudio[0], opus);
    EXPECT_EQ(receiver.framesDelivered(airshow::cast::CastStream::Kind::Video), 3u);
}

// ── Test 15: Integration — CastHandler_IntegrationStartStop ──────────────────
// Integration test: start CastHandler, verify isRunning()==true and name()=="cast",
// verify port 8009 is bound by attempting a QTcpSocket connection to localhost:8009,
// then stop and verify isRunning()==false.

TEST(CastHandlerIntegrationTest, CastHandler_IntegrationStartStop) {
    airshow::ConnectionBridge bridge;
    airshow::MediaPipeline pipeline;

    airshow::CastHandler handler(&bridge);
    handler.setMediaPipeline(&pipeline);

    EXPECT_FALSE(handler.isRunning());
    EXPECT_EQ(handler.name(), "cast");

    bool started = handler.start();
    ASSERT_TRUE(started) << "CastHandler::start() must return true";
    EXPECT_TRUE(handler.isRunning());
    EXPECT_EQ(handler.name(), "cast");

    // Verify port 8009 is bound: QTcpSocket should connect successfully
    {
        QTcpSocket socket;
        socket.connectToHost(QHostAddress::LocalHost, 8009);
        bool connected = socket.waitForConnected(2000);  // 2 second timeout
        // The socket connects to the TLS port; TLS handshake is not required for
        // TCP-layer port availability check. Either a connected state or an SSL
        // error (which only fires after connect) confirms the port is open.
        bool portBound = connected || (socket.state() == QAbstractSocket::ConnectedState)
                         || (socket.error() == QAbstractSocket::SslHandshakeFailedError)
                         || (socket.error() == QAbstractSocket::RemoteHostClosedError);
        EXPECT_TRUE(portBound) << "Port 8009 should be bound after start(). Socket error: "
                               << socket.errorString().toStdString();
        socket.disconnectFromHost();
    }

    handler.stop();
    EXPECT_FALSE(handler.isRunning());
}

// ── Test 16: Integration — CastHandler_RejectsDoubleStart ────────────────────
// Calling start() twice must be idempotent: both calls return true,
// isRunning() remains true, and there is no crash or resource leak.

TEST(CastHandlerIntegrationTest, CastHandler_RejectsDoubleStart) {
    airshow::ConnectionBridge bridge;
    airshow::CastHandler handler(&bridge);

    bool first  = handler.start();
    bool second = handler.start();  // idempotent — should return true, not crash

    EXPECT_TRUE(first)  << "First start() call must return true";
    EXPECT_TRUE(second) << "Second start() call must return true (idempotent)";
    EXPECT_TRUE(handler.isRunning()) << "isRunning() must be true after double start";

    handler.stop();
    EXPECT_FALSE(handler.isRunning());
}

// ── PeerCertMatchesPrecomputedSignature ──────────────────────────────────────
// The check Chrome performs during device auth: the precomputed signature for
// the TLS certificate's window must verify (RSA PKCS#1 v1.5, SHA-256) against
// the DER of the certificate the receiver actually presents, using the device certificate's
// public key. Any change to the peer cert (serial, CN, validity, key, signing
// digest) breaks this and makes every Cast sender reject the receiver.

TEST(CastHandlerIntegrationTest, PeerCertMatchesPrecomputedSignature) {
    airshow::ConnectionBridge bridge;
    airshow::CastHandler handler(&bridge);
    ASSERT_TRUE(handler.start());

    QSslSocket socket;
    socket.setPeerVerifyMode(QSslSocket::VerifyNone);
    QEventLoop loop;
    QObject::connect(&socket, &QSslSocket::encrypted, &loop, &QEventLoop::quit);
    QObject::connect(&socket, &QSslSocket::errorOccurred, &loop, &QEventLoop::quit);
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    socket.connectToHostEncrypted(QStringLiteral("127.0.0.1"), 8009);
    loop.exec();  // server and client share this thread — don't use waitForEncrypted()
    ASSERT_TRUE(socket.isEncrypted()) << qPrintable(socket.errorString());

    const QSslCertificate peer = socket.peerCertificate();
    ASSERT_FALSE(peer.isNull());
    const QByteArray peerDer = peer.toDer();

    const auto& c = creds();
    const QByteArray sig = c.signatureForTime(
        static_cast<uint64_t>(peer.effectiveDate().toSecsSinceEpoch()));
    ASSERT_FALSE(sig.isEmpty()) << "no signature for the certificate's window";

    const auto* crtPtr = reinterpret_cast<const unsigned char*>(c.deviceCertificate.constData());
    X509* authCrt = d2i_X509(nullptr, &crtPtr, long(c.deviceCertificate.size()));
    ASSERT_NE(authCrt, nullptr);
    EVP_PKEY* authKey = X509_get_pubkey(authCrt);
    ASSERT_NE(authKey, nullptr);

    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    ASSERT_EQ(EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, authKey), 1);
    const int verified = EVP_DigestVerify(
        ctx, reinterpret_cast<const unsigned char*>(sig.constData()), size_t(sig.size()),
        reinterpret_cast<const unsigned char*>(peerDer.constData()),
        static_cast<size_t>(peerDer.size()));
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(authKey);
    X509_free(authCrt);

    EXPECT_EQ(verified, 1) << "precomputed Cast auth signature does not match the TLS peer cert";

    socket.disconnectFromHost();
    handler.stop();
}

// 8-bit frame IDs on the wire wrap every 256 frames; the receiver must expand
// them (and use the expanded ID in the AES IV) for a long-running stream.
TEST(CastStreamingReceiverTest, FrameIdsExpandAcrossWrap) {
    const auto offer = airshow::cast::parseOffer(chromeStyleOffer());
    const auto sel = airshow::cast::selectStreams(*offer, [](const std::string&) { return true; });
    const airshow::cast::CastStream audio = *sel.audio;

    int delivered = 0;
    bool allMatch = true;
    airshow::cast::CastStreamingReceiver receiver;
    receiver.setFrameCallback([&](airshow::cast::CastStream::Kind, const uint8_t* d, size_t n, bool) {
        const QByteArray expected = QByteArray::number(delivered);
        allMatch = allMatch && QByteArray(reinterpret_cast<const char*>(d), qsizetype(n)) == expected;
        ++delivered;
    });
    ASSERT_TRUE(receiver.start({audio}));

    QUdpSocket sender;
    ASSERT_TRUE(sender.bind(QHostAddress::LocalHost, 0));
    for (uint32_t id = 0; id < 300; ++id) {
        const QByteArray plain = QByteArray::number(id);
        sender.writeDatagram(castRtpPacket(audio, uint16_t(id), id, true, 0, 0,
                                           ctrCrypt(audio, id, plain)),
                             QHostAddress::LocalHost, receiver.localPort());
        if (id % 20 == 0) spinUntil([&] { return delivered == int(id) + 1; }, 500);
    }
    ASSERT_TRUE(spinUntil([&] { return delivered == 300; }));
    EXPECT_TRUE(allMatch);
}

// ── CastReceiver standalone (no AirShow classes) ─────────────────────────────
// Runs the Cast module against a minimal host: device auth must produce a
// signature that verifies against the presented TLS cert, and casting
// messages must wait for the host's approval.

namespace {

class FakeHost : public airshow::cast::CastReceiverHost {
public:
    std::vector<QString> approvalRequests;
    std::function<void(bool)> pendingApproval;
    int connected = 0;
    std::vector<QString> played;   // URLs from playUrl()
    bool playOk = true;
    std::vector<bool> pauses;      // setPaused() calls

    void requestApproval(const QString& name, const QHostAddress&,
                         std::function<void(bool)> done) override {
        approvalRequests.push_back(name);
        pendingApproval = std::move(done);  // resolve later, like a UI prompt
    }
    void senderConnected(const QString&) override { ++connected; }
    void senderDisconnected() override { --connected; }
    bool canDecode(const std::string&) override { return false; }
    std::function<void(bool)> mediaEnded;
    bool playUrl(const QString& url, bool, double, std::function<void(bool)> ended) override {
        played.push_back(url);
        mediaEnded = std::move(ended);
        return playOk;
    }
    void setPaused(bool p) override { pauses.push_back(p); }
    bool startStream(const std::string&, const std::string&) override { return false; }
    void pushVideoFrame(const uint8_t*, size_t, bool) override {}
    void pushAudioFrame(const uint8_t*, size_t) override {}
    int stops = 0;
    void stopStream() override { ++stops; }
};

void sendCast(QSslSocket& sock, const CastMessage& msg) {
    std::string bytes;
    msg.SerializeToString(&bytes);
    const uint32_t lenBe = qToBigEndian<uint32_t>(uint32_t(bytes.size()));
    sock.write(reinterpret_cast<const char*>(&lenBe), 4);
    sock.write(bytes.data(), qint64(bytes.size()));
}

CastMessage jsonMsg(const char* dst, const char* ns, const char* json) {
    CastMessage m;
    m.set_protocol_version(CastMessage::CASTV2_1_0);
    m.set_source_id("sender-0");
    m.set_destination_id(dst);
    m.set_namespace_(ns);
    m.set_payload_type(CastMessage::STRING);
    m.set_payload_utf8(json);
    return m;
}

// Pull complete framed messages out of the socket buffer.
std::vector<CastMessage> readCast(QSslSocket& sock, QByteArray& buf) {
    buf.append(sock.readAll());
    std::vector<CastMessage> out;
    while (buf.size() >= 4) {
        const uint32_t len = qFromBigEndian<uint32_t>(
            *reinterpret_cast<const uint32_t*>(buf.constData()));
        if (uint32_t(buf.size()) < 4 + len) break;
        CastMessage m;
        if (m.ParseFromArray(buf.constData() + 4, int(len))) out.push_back(m);
        buf.remove(0, 4 + qsizetype(len));
    }
    return out;
}

} // namespace

TEST(CastReceiverTest, StandaloneHostAuthAndApproval) {
    const auto& c = creds();
    FakeHost host;
    airshow::cast::CastReceiver receiver(&host, c);
    constexpr uint16_t kPort = 18009;
    ASSERT_TRUE(receiver.start(kPort));

    QSslSocket sock;
    sock.setPeerVerifyMode(QSslSocket::VerifyNone);
    sock.connectToHostEncrypted(QStringLiteral("127.0.0.1"), kPort);
    ASSERT_TRUE(spinUntil([&] { return sock.isEncrypted(); }, 5000)) << qPrintable(sock.errorString());

    QByteArray buf;
    std::vector<CastMessage> got;
    auto pump = [&] { for (auto& m : readCast(sock, buf)) got.push_back(m); };

    // Device auth: no approval needed, response signs the presented cert.
    DeviceAuthMessage challenge;
    challenge.mutable_challenge();
    CastMessage auth;
    auth.set_protocol_version(CastMessage::CASTV2_1_0);
    auth.set_source_id("sender-0");
    auth.set_destination_id("receiver-0");
    auth.set_namespace_("urn:x-cast:com.google.cast.tp.deviceauth");
    auth.set_payload_type(CastMessage::BINARY);
    auth.set_payload_binary(challenge.SerializeAsString());
    sendCast(sock, auth);
    ASSERT_TRUE(spinUntil([&] { pump(); return !got.empty(); }));

    DeviceAuthMessage response;
    ASSERT_TRUE(response.ParseFromString(got[0].payload_binary()));
    ASSERT_TRUE(response.has_response());
    const AuthResponse& r = response.response();
    EXPECT_EQ(QByteArray::fromStdString(r.client_auth_certificate()), c.deviceCertificate);
    ASSERT_EQ(r.intermediate_certificate_size(), 1);
    EXPECT_EQ(QByteArray::fromStdString(r.intermediate_certificate(0)),
              c.intermediateCertificates[0]);

    const QByteArray peerDer = sock.peerCertificate().toDer();
    const auto* crtPtr = reinterpret_cast<const unsigned char*>(c.deviceCertificate.constData());
    X509* authCrt = d2i_X509(nullptr, &crtPtr, long(c.deviceCertificate.size()));
    ASSERT_NE(authCrt, nullptr);
    EVP_PKEY* authKey = X509_get_pubkey(authCrt);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, authKey);
    EXPECT_EQ(EVP_DigestVerify(ctx,
                               reinterpret_cast<const unsigned char*>(r.signature().data()),
                               r.signature().size(),
                               reinterpret_cast<const unsigned char*>(peerDer.constData()),
                               size_t(peerDer.size())), 1);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(authKey);
    X509_free(authCrt);

    // Status polling is not gated.
    got.clear();
    sendCast(sock, jsonMsg("receiver-0", "urn:x-cast:com.google.cast.receiver",
                           R"({"type":"GET_STATUS","requestId":1})"));
    ASSERT_TRUE(spinUntil([&] { pump(); return !got.empty(); }));
    EXPECT_TRUE(host.approvalRequests.empty());

    // LAUNCH waits for the host's approval, then is answered.
    got.clear();
    sendCast(sock, jsonMsg("receiver-0", "urn:x-cast:com.google.cast.receiver",
                           R"({"type":"LAUNCH","appId":"0F5096E8","requestId":2})"));
    ASSERT_TRUE(spinUntil([&] { return bool(host.pendingApproval); }));
    spinUntil([&] { pump(); return !got.empty(); }, 200);
    EXPECT_TRUE(got.empty()) << "LAUNCH answered before approval";
    EXPECT_EQ(host.approvalRequests.size(), 1u);

    host.pendingApproval(true);
    ASSERT_TRUE(spinUntil([&] { pump(); return !got.empty(); }));
    const QJsonObject status = QJsonDocument::fromJson(
        QByteArray::fromStdString(got[0].payload_utf8())).object();
    EXPECT_EQ(status["requestId"].toInt(), 2);
    const QJsonArray apps = status["status"].toObject()["applications"].toArray();
    ASSERT_EQ(apps.size(), 1);
    const std::string transportId = apps[0].toObject()["transportId"].toString().toStdString();

    // CONNECT to the app's transport → host told a sender connected; disconnect undoes it.
    sendCast(sock, jsonMsg(transportId.c_str(), "urn:x-cast:com.google.cast.tp.connection",
                           R"({"type":"CONNECT"})"));
    ASSERT_TRUE(spinUntil([&] { return host.connected == 1; }));

    // LOAD is answered BUFFERING (to the request), then PLAYING, with one stable
    // mediaSessionId; GET_STATUS then reports the loaded media. Senders (VLC)
    // re-send LOAD until they see this.
    const auto statusOf = [](const CastMessage& m) {
        return QJsonDocument::fromJson(QByteArray::fromStdString(m.payload_utf8())).object();
    };
    got.clear();
    sendCast(sock, jsonMsg(transportId.c_str(), "urn:x-cast:com.google.cast.media",
        R"({"type":"LOAD","requestId":5,"media":{"contentId":"http://10.0.0.2:8010/s","contentType":"video/x-matroska","streamType":"LIVE"}})"));
    ASSERT_TRUE(spinUntil([&] { pump(); return got.size() >= 2; }));
    ASSERT_EQ(host.played.size(), 1u);
    const QJsonObject buffering = statusOf(got[0]);
    const QJsonObject playing   = statusOf(got[1]);
    EXPECT_EQ(buffering["requestId"].toInt(), 5);
    EXPECT_EQ(buffering["status"].toArray()[0].toObject()["playerState"].toString(), "BUFFERING");
    EXPECT_EQ(playing["status"].toArray()[0].toObject()["playerState"].toString(), "PLAYING");
    const int mediaSessionId = playing["status"].toArray()[0].toObject()["mediaSessionId"].toInt();
    EXPECT_NE(mediaSessionId, 0);
    EXPECT_EQ(buffering["status"].toArray()[0].toObject()["mediaSessionId"].toInt(), mediaSessionId);

    got.clear();
    sendCast(sock, jsonMsg(transportId.c_str(), "urn:x-cast:com.google.cast.media",
                           R"({"type":"GET_STATUS","requestId":6})"));
    ASSERT_TRUE(spinUntil([&] { pump(); return !got.empty(); }));
    const QJsonObject polled = statusOf(got[0]);
    EXPECT_EQ(polled["requestId"].toInt(), 6);
    ASSERT_EQ(polled["status"].toArray().size(), 1);
    EXPECT_EQ(polled["status"].toArray()[0].toObject()["playerState"].toString(), "PLAYING");
    EXPECT_EQ(polled["status"].toArray()[0].toObject()["mediaSessionId"].toInt(), mediaSessionId);
    EXPECT_EQ(polled["status"].toArray()[0].toObject()["media"].toObject()["contentId"].toString(),
              "http://10.0.0.2:8010/s");

    // PAUSE / PLAY drive the host and report the new state.
    for (const bool pause : {true, false}) {
        got.clear();
        sendCast(sock, jsonMsg(transportId.c_str(), "urn:x-cast:com.google.cast.media",
            pause ? R"({"type":"PAUSE","requestId":8})" : R"({"type":"PLAY","requestId":9})"));
        ASSERT_TRUE(spinUntil([&] { pump(); return !got.empty(); }));
        EXPECT_EQ(statusOf(got[0])["status"].toArray()[0].toObject()["playerState"].toString(),
                  pause ? "PAUSED" : "PLAYING");
    }
    EXPECT_EQ(host.pauses, (std::vector<bool>{true, false}));

    // End of stream is reported as IDLE / FINISHED, so a sender can advance.
    got.clear();
    ASSERT_TRUE(host.mediaEnded);
    host.mediaEnded(false);
    ASSERT_TRUE(spinUntil([&] { pump(); return !got.empty(); }));
    const QJsonObject ended = statusOf(got[0])["status"].toArray()[0].toObject();
    EXPECT_EQ(ended["playerState"].toString(), "IDLE");
    EXPECT_EQ(ended["idleReason"].toString(), "FINISHED");

    // A LOAD the host can't play is reported as LOAD_FAILED.
    host.playOk = false;
    got.clear();
    sendCast(sock, jsonMsg(transportId.c_str(), "urn:x-cast:com.google.cast.media",
        R"({"type":"LOAD","requestId":7,"media":{"contentId":"http://10.0.0.2:8010/t"}})"));
    ASSERT_TRUE(spinUntil([&] { pump(); return !got.empty(); }));
    EXPECT_EQ(statusOf(got[0])["type"].toString(), "LOAD_FAILED");

    // Closing the receiver window with active media must stop playback and
    // disconnect the sender, while leaving the TLS listener available.
    host.playOk = true;
    sendCast(sock, jsonMsg(transportId.c_str(), "urn:x-cast:com.google.cast.media",
        R"({"type":"LOAD","requestId":10,"media":{"contentId":"http://10.0.0.2:8010/u"}})"));
    ASSERT_TRUE(spinUntil([&] { return host.played.size() == 3; }));
    const int stops = host.stops;
    receiver.endSession();
    ASSERT_TRUE(spinUntil([&] { return sock.state() == QAbstractSocket::UnconnectedState; }));
    EXPECT_EQ(host.connected, 0);
    EXPECT_EQ(host.stops, stops + 1);
    EXPECT_TRUE(receiver.isRunning());

    receiver.stop();
}

// LOAD: newer senders (GNOME Network Displays) send only media.contentUrl;
// contentUrl wins when both are present, contentId is the fallback.
TEST(CastSessionTest, MediaUrlFromLoad) {
    using airshow::cast::CastSession;
    const auto media = [](const char* json) {
        return QJsonDocument::fromJson(json).object();
    };
    EXPECT_EQ(CastSession::mediaUrl(media(R"({"contentUrl":"http://10.0.0.2:8080/","streamType":"LIVE"})")),
              QStringLiteral("http://10.0.0.2:8080/"));
    EXPECT_EQ(CastSession::mediaUrl(media(R"({"contentId":"http://a/b.mp4"})")),
              QStringLiteral("http://a/b.mp4"));
    EXPECT_EQ(CastSession::mediaUrl(media(R"({"contentId":"abc123","contentUrl":"http://a/c.mp4"})")),
              QStringLiteral("http://a/c.mp4"));
    EXPECT_TRUE(CastSession::mediaUrl(media(R"({"streamType":"LIVE"})")).isEmpty());
}

TEST(CastHandlerTest, BracketsBareIpv6Hosts) {
    using airshow::CastHandler;
    EXPECT_EQ(CastHandler::bracketIpv6Host("http://fde8::1:8010/x"), "http://[fde8::1]:8010/x");
    EXPECT_EQ(CastHandler::bracketIpv6Host("http://[fde8::1]:8010/x"), "http://[fde8::1]:8010/x");
    EXPECT_EQ(CastHandler::bracketIpv6Host("http://u:p@10.0.0.2:80/x"), "http://u:p@10.0.0.2:80/x");
    EXPECT_EQ(CastHandler::bracketIpv6Host("http://u:p@fde8::1:80/x"), "http://u:p@[fde8::1]:80/x");
}

// ── URL playback on a real pipeline ──────────────────────────────────────────

namespace {

// A 3 s clip with a picture and a silent audio track, or just one of the two.
QString makeClip(const QTemporaryDir& dir, bool video = true, bool audio = true) {
    const QString path = dir.filePath("clip.mkv");
    std::string desc =
        "matroskamux name=mux ! filesink location=\"" + path.toStdString() + "\" ";
    if (video)
        desc += "videotestsrc num-buffers=90 ! video/x-raw,width=64,height=48,framerate=30/1 "
                "! jpegenc ! mux. ";
    if (audio)
        desc += "audiotestsrc wave=silence num-buffers=130 ! audio/x-raw,rate=44100 "
                "! audioconvert ! mux.";
    GstElement* p = gst_parse_launch(desc.c_str(), nullptr);
    if (!p) return {};
    gst_element_set_state(p, GST_STATE_PLAYING);
    GstBus* bus = gst_element_get_bus(p);
    GstMessage* m = gst_bus_timed_pop_filtered(bus, 20 * GST_SECOND,
        GstMessageType(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    const bool ok = m && GST_MESSAGE_TYPE(m) == GST_MESSAGE_EOS;
    if (m) gst_message_unref(m);
    gst_object_unref(bus);
    gst_element_set_state(p, GST_STATE_NULL);
    gst_object_unref(p);
    return ok ? QUrl::fromLocalFile(path).toString() : QString();
}

} // namespace

TEST(CastHandlerTest, SeeksToTheStartPositionAndReportsTheEnd) {
    gst_init(nullptr, nullptr);
    QTemporaryDir dir;
    const QString url = makeClip(dir);
    ASSERT_FALSE(url.isEmpty());

    airshow::MediaPipeline pipeline;
    airshow::CastHandler handler(nullptr);
    handler.setMediaPipeline(&pipeline);

    int ended = 0;
    bool failed = true;
    ASSERT_TRUE(handler.playUrl(url, false, 2.0, [&](bool error) { ++ended; failed = error; }));
    ASSERT_TRUE(spinUntil([&] { return pipeline.uriStartSeeked(); }));
    // Counted from the start of the media, not added to the start position twice.
    ASSERT_TRUE(spinUntil([&] { return handler.mediaPosition() >= 2.0; }));
    EXPECT_LT(handler.mediaPosition(), 3.5);
    ASSERT_TRUE(spinUntil([&] { return ended > 0; }));
    EXPECT_FALSE(failed);
    EXPECT_EQ(ended, 1);
    handler.stopStream();
}

TEST(CastHandlerTest, ReportsAStreamItCannotOpen) {
    gst_init(nullptr, nullptr);
    airshow::MediaPipeline pipeline;
    airshow::CastHandler handler(nullptr);
    handler.setMediaPipeline(&pipeline);

    int ended = 0;
    bool failed = false;
    ASSERT_TRUE(handler.playUrl("file:///nonexistent/clip.mkv", false, 0,
                                [&](bool error) { ++ended; failed = error; }));
    ASSERT_TRUE(spinUntil([&] { return ended > 0; }));
    EXPECT_TRUE(failed);
}

// DLNA shares the URI pipeline: ending a cast must not stop what DLNA started.
TEST(CastHandlerTest, LeavesAPipelineSomeoneElseTookOver) {
    gst_init(nullptr, nullptr);
    QTemporaryDir dir;
    const QString url = makeClip(dir);
    ASSERT_FALSE(url.isEmpty());

    airshow::MediaPipeline pipeline;
    airshow::CastHandler handler(nullptr);
    handler.setMediaPipeline(&pipeline);
    ASSERT_TRUE(handler.playUrl(url, false, 0, [](bool) {}));

    ASSERT_TRUE(pipeline.initUriPipeline(nullptr));
    pipeline.setUri(url.toStdString());
    pipeline.playUri();
    handler.stopStream();
    EXPECT_LT(handler.mediaPosition(), 0);
    EXPECT_TRUE(spinUntil([&] { return pipeline.queryPosition() > GST_SECOND; }));
}

// DLNA is used for music, and Cast can LOAD audio: neither may wait for a picture.
TEST(CastHandlerTest, PlaysAStreamWithOnlyAudioOrOnlyVideo) {
    gst_init(nullptr, nullptr);
    for (const bool video : {false, true}) {
        QTemporaryDir dir;
        const QString url = makeClip(dir, video, !video);
        ASSERT_FALSE(url.isEmpty());

        airshow::MediaPipeline pipeline;
        airshow::CastHandler handler(nullptr);
        handler.setMediaPipeline(&pipeline);
        ASSERT_TRUE(handler.playUrl(url, false, 0, [](bool) {}));
        EXPECT_TRUE(spinUntil([&] { return handler.mediaPosition() >= 1.0; }))
            << (video ? "video only" : "audio only");
        handler.stopStream();
    }
}

TEST(CastReceiverTest, SessionEndingDismissesItsUnansweredPrompt) {
    airshow::AppSettings settings;
    airshow::SecurityManager security(settings);
    security.setApprovalMode(airshow::SecurityManager::ApprovalMode::Prompt);
    airshow::ConnectionBridge bridge;
    QObject::connect(&security, &airshow::SecurityManager::requestApproval,
                     &bridge, &airshow::ConnectionBridge::showApprovalRequest);
    QObject::connect(&security, &airshow::SecurityManager::approvalFinished,
                     &bridge, &airshow::ConnectionBridge::clearApprovalRequest);
    airshow::CastHandler handler(&bridge);
    handler.setSecurityManager(&security);
    airshow::cast::CastSession session(new QSslSocket, &handler, nullptr);
    bool called = false;
    handler.requestSessionApproval(&session, "Sender", QHostAddress("127.0.0.2"),
                                   [&](bool) { called = true; });
    ASSERT_TRUE(bridge.isApprovalPending());
    const QString id = bridge.pendingRequestId();
    // Same signal as CastSession's transport timeout.
    emit session.finished();
    EXPECT_FALSE(bridge.isApprovalPending());
    security.resolveApproval(id, false);
    EXPECT_FALSE(called);
}
