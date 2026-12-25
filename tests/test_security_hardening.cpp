// Regression tests for the network-input hardening: AirShow framing and
// approval, Miracast-independent pieces (Cast channel framing and held messages,
// Cast Streaming memory bounds, shutdown release of blocked approvals). Miracast RTSP framing is covered in test_miracast.
//
// Run under AddressSanitizer/UBSan for the best coverage:
//   cmake -S . -B build/asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
//     -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
//     -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
//   ninja -C build/asan test_security_hardening && build/asan/tests/test_security_hardening

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QDateTime>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSslSocket>
#include <QStandardPaths>
#include <QSettings>
#include <QTcpSocket>
#include <QThread>
#include <QUdpSocket>
#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>

#if defined(__SANITIZE_ADDRESS__)
#  define AIRSHOW_ASAN 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define AIRSHOW_ASAN 1
#  endif
#endif
#ifdef AIRSHOW_ASAN
extern "C" size_t __sanitizer_get_current_allocated_bytes();
#elif defined(__GLIBC__)
#  include <malloc.h>
#endif

#include "cast/CastAuth.h"
#include "cast/CastReceiver.h"
#include "cast/CastReceiverHost.h"
#include "cast/CastStreamingOffer.h"
#include "cast/CastStreamingReceiver.h"
#include "cast_channel.pb.h"
#include "protocol/AirShowHandler.h"
#include "protocol/CastCredentials.h"
#include "security/SecurityManager.h"
#include "settings/AppSettings.h"

using namespace airshow;

namespace {

int s_argc = 1;
const char* s_argv[] = {"test_security_hardening", nullptr};

class Env : public ::testing::Environment {
public:
    void SetUp() override {
        QStandardPaths::setTestModeEnabled(true);  // keep QSettings out of ~/.config
        QCoreApplication::setOrganizationName(QStringLiteral("AirShowTest"));
        QCoreApplication::setApplicationName(QStringLiteral("MalformedInput"));
        if (!QCoreApplication::instance())
            new QCoreApplication(s_argc, const_cast<char**>(s_argv));
        if (!gst_is_initialized()) gst_init(nullptr, nullptr);
    }
};
testing::Environment* const kEnv = testing::AddGlobalTestEnvironment(new Env);

template <typename Pred> bool spinUntil(Pred pred, int ms) {
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    return pred();
}

void spinFor(int ms) { spinUntil([] { return false; }, ms); }

// Some bugs make the code under test spin forever on the thread the test runs
// on. The watchdog turns that into a clear, fast failure instead of a ctest
// timeout with no explanation.
class HangWatchdog {
public:
    HangWatchdog(const char* what, int ms) : m_thread([this, what, ms] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (!m_done && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!m_done) {
            std::fprintf(stderr, "\n*** HANG: %s did not return within %d ms — "
                                 "the receiver thread is stuck (see the security hardening notes)\n",
                         what, ms);
            std::fflush(stderr);
            std::_Exit(3);
        }
    }) {}
    ~HangWatchdog() { m_done = true; m_thread.join(); }

private:
    std::atomic<bool> m_done{false};
    std::thread m_thread;
};

size_t heapInUse() {
#ifdef AIRSHOW_ASAN
    return __sanitizer_get_current_allocated_bytes();
#elif defined(__GLIBC__)
    return mallinfo2().uordblks;
#else
    return 0;
#endif
}
void put16(QByteArray& b, uint16_t v) { b.append(char(v >> 8)); b.append(char(v)); }
void put32(QByteArray& b, uint32_t v) { put16(b, uint16_t(v >> 16)); put16(b, uint16_t(v)); }
void put64(QByteArray& b, uint64_t v) { put32(b, uint32_t(v >> 32)); put32(b, uint32_t(v)); }

} // namespace

// ── AirShow companion protocol (TCP 7400) ─────────────────────────────────────

namespace {

QByteArray helloLine() {
    QJsonObject o{{"type", "HELLO"}, {"version", 1}, {"deviceName", "fuzz"}};
    return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
}

QByteArray frameHeader(uint8_t type, uint32_t len) {
    QByteArray h;
    h.append(char(type));
    h.append(char(0));
    put32(h, len);
    put64(h, 0);
    put16(h, 0);
    return h;
}

struct AirShowClient {
    QTcpSocket sock;
    bool connect() {
        sock.connectToHost(QStringLiteral("127.0.0.1"), AirShowHandler::kAirShowPort);
        return sock.waitForConnected(2000);
    }
    bool handshake() {
        sock.write(helloLine());
        sock.flush();
        return spinUntil([&] { return sock.canReadLine(); }, 2000);
    }
    bool closedWithin(int ms) {
        return spinUntil([&] { return sock.state() == QAbstractSocket::UnconnectedState; }, ms);
    }
};

} // namespace

TEST(AirShowFraming, ParseFrameHeaderRejectsShortInput) {
    AirShowHandler::FrameHeader h{};
    for (int n = 0; n < AirShowHandler::kFrameHeaderSize; ++n)
        EXPECT_FALSE(AirShowHandler::parseFrameHeader(QByteArray(n, '\xFF'), h)) << n;
}

TEST(AirShowFraming, ZeroLengthAndKeepaliveFramesAreHarmless) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    for (int i = 0; i < 100; ++i) c.sock.write(frameHeader(AirShowHandler::kTypeKeepalive, 0));
    c.sock.write(frameHeader(0x7F, 3) + "abc");  // unknown type with a payload
    c.sock.flush();
    spinFor(200);
    EXPECT_EQ(c.sock.state(), QAbstractSocket::ConnectedState);
    handler.stop();
}

// Length 0xFFFFFFF0: static_cast<int>(len) = -16, so header+len = 0. The loop in
// handleStreamingData() removes 0 bytes and never makes progress: the Qt main
// thread (UI, every other protocol) spins forever. One 16-byte packet, no auth.
TEST(AirShowFraming, LengthNearUint32MaxHangsMainThread) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    c.sock.write(frameHeader(AirShowHandler::kTypeVideoNal, 0xFFFFFFF0u));
    c.sock.flush();
    {
        HangWatchdog dog("AirShowHandler::handleStreamingData with length 0xFFFFFFF0", 3000);
        spinFor(300);
    }
    EXPECT_TRUE(c.closedWithin(1000)) << "a frame length above the protocol maximum must drop the client";
    handler.stop();
}

// Length 0x80000000: header+len overflows int (UB) and goes negative.
TEST(AirShowFraming, LengthWithHighBitSetIsNotRejected) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    c.sock.write(frameHeader(AirShowHandler::kTypeAudio, 0x80000000u) + QByteArray(64, 'x'));
    c.sock.flush();
    {
        HangWatchdog dog("AirShowHandler::handleStreamingData with length 0x80000000", 3000);
        spinFor(300);
    }
    EXPECT_TRUE(c.closedWithin(1000));
    handler.stop();
}

// Length 0x7FFFFFEF is "valid" today: the receiver waits for 2 GiB of payload,
// buffering whatever arrives. A frame larger than any sane NAL unit must drop
// the client instead.
TEST(AirShowFraming, HugeDeclaredLengthIsBufferedWithoutLimit) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    c.sock.write(frameHeader(AirShowHandler::kTypeVideoNal, 0x7FFFFFEFu));
    const QByteArray chunk(1 << 20, 'z');
    for (int i = 0; i < 16 && c.sock.state() == QAbstractSocket::ConnectedState; ++i) {
        c.sock.write(chunk);
        spinFor(20);
    }
    EXPECT_TRUE(c.closedWithin(1500)) << "receiver accepted a 2 GiB frame header";
    handler.stop();
}

TEST(AirShowHandshake, HelloWithoutNewlineIsBufferedWithoutLimit) {
    AirShowHandler handler(nullptr);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    const QByteArray chunk(1 << 20, '{');
    for (int i = 0; i < 16 && c.sock.state() == QAbstractSocket::ConnectedState; ++i) {
        c.sock.write(chunk);
        spinFor(20);
    }
    EXPECT_TRUE(c.closedWithin(1500)) << "16 MiB handshake line without '\\n' was accepted";
    handler.stop();
}

// With approval required the sender must wait for the prompt: nothing is
// acknowledged until the user answers, a refusal closes the connection and an
// approval gets HELLO_ACK. (Before the fix the handler never asked.)
namespace {
struct ApprovalFixture {
    AppSettings settings;
    SecurityManager security{settings};
    AirShowHandler handler{nullptr};
    QString lastRequest;
    // Approved senders are remembered (trusted devices), so a previous test's
    // approval of 127.0.0.1 would skip the prompt this test waits for.
    static void clearSecuritySettings() {
        QSettings s;
        s.remove(QStringLiteral("security"));
        s.sync();
    }
    ~ApprovalFixture() { clearSecuritySettings(); }
    ApprovalFixture() {
        clearSecuritySettings();
        settings.setRequireApproval(true);
        QObject::connect(&security, &SecurityManager::requestApproval,
                         [this](const QString& id, const QString&, const QString&) { lastRequest = id; });
        handler.setSecurityManager(&security);
    }
};
} // namespace

TEST(AirShowHandshake, SenderWaitsForApproval) {
    ApprovalFixture f;
    ASSERT_TRUE(f.handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    c.sock.write(helloLine());
    c.sock.flush();
    ASSERT_TRUE(spinUntil([&] { return !f.lastRequest.isEmpty(); }, 2000)) << "no approval prompt was raised";
    spinFor(200);
    EXPECT_FALSE(c.sock.canReadLine()) << "sender was acknowledged before approval";
    f.security.resolveApproval(f.lastRequest, true);
    ASSERT_TRUE(spinUntil([&] { return c.sock.canReadLine(); }, 2000));
    EXPECT_TRUE(c.sock.readLine().contains("HELLO_ACK"));
    f.handler.stop();
}

TEST(AirShowHandshake, DeniedSenderIsDisconnected) {
    ApprovalFixture f;
    ASSERT_TRUE(f.handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    c.sock.write(helloLine());
    c.sock.flush();
    ASSERT_TRUE(spinUntil([&] { return !f.lastRequest.isEmpty(); }, 2000));
    f.security.resolveApproval(f.lastRequest, false);
    EXPECT_TRUE(c.closedWithin(2000));
    EXPECT_FALSE(c.sock.readAll().contains("HELLO_ACK"));
    f.handler.stop();
}

TEST(AirShowHandshake, DataFloodWhileApprovalPendingDisconnects) {
    ApprovalFixture f;
    ASSERT_TRUE(f.handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    c.sock.write(helloLine());
    c.sock.flush();
    ASSERT_TRUE(spinUntil([&] { return !f.lastRequest.isEmpty(); }, 2000));
    const QByteArray chunk(64 * 1024, 'z');
    for (int i = 0; i < 16 && c.sock.state() == QAbstractSocket::ConnectedState; ++i) {
        c.sock.write(chunk);
        spinFor(20);
    }
    EXPECT_TRUE(c.closedWithin(1500));
    f.handler.stop();
}

TEST(AirShowHandshake, ApprovalWithoutPromptStillGetsHelloAck) {
    AppSettings settings;
    settings.setRequireApproval(false);
    SecurityManager security(settings);
    AirShowHandler handler(nullptr);
    handler.setSecurityManager(&security);
    ASSERT_TRUE(handler.start());
    AirShowClient c;
    ASSERT_TRUE(c.connect());
    ASSERT_TRUE(c.handshake());
    EXPECT_TRUE(c.sock.readLine().contains("HELLO_ACK"));
    handler.stop();
    settings.setRequireApproval(true);
}

// ── Cast channel (TLS 8009) ───────────────────────────────────────────────────

namespace {

class QuietHost : public cast::CastReceiverHost {
public:
    bool canDecode(const std::string&) override { return true; }
    bool playUrl(const QString&, bool, double, std::function<void(bool)>) override { return false; }
    void setPaused(bool) override {}
    bool startStream(const std::string&, const std::string&) override { return true; }
    void pushVideoFrame(const uint8_t*, size_t, bool) override {}
    void pushAudioFrame(const uint8_t*, size_t) override {}
    void stopStream() override {}
    void requestApproval(const QString&, const QHostAddress&, std::function<void(bool)>) override {
        ++approvalRequests;  // never answered: like a prompt nobody is looking at
    }
    int approvalRequests = 0;
};

const cast::CastAuthCredentials& castCreds() {
    static const cast::CastAuthCredentials empty;
    const auto& c = airshow::castCredentials();
    return c ? *c : empty;
}

bool connectTls(QSslSocket& sock, uint16_t port) {
    sock.setPeerVerifyMode(QSslSocket::VerifyNone);
    sock.connectToHostEncrypted(QStringLiteral("127.0.0.1"), port);
    return spinUntil([&] { return sock.isEncrypted(); }, 5000);
}

} // namespace

// The Cast channel used to accept any 32-bit length prefix and buffer up to 4 GiB
// per connection, before device auth or approval. Chromium/openscreen cap a
// CastMessage at 64 KiB; so does CastSession::kMaxMessageSize now.
TEST(CastFraming, LengthPrefixAbove64KiBClosesConnection) {
    const auto& creds = castCreds();
    if (!creds.isAvailableAt(uint64_t(QDateTime::currentSecsSinceEpoch())))
        GTEST_SKIP() << "built-in Cast credentials unavailable";
    QuietHost host;
    cast::CastReceiver receiver(&host, creds);
    constexpr uint16_t kPort = 18109;
    ASSERT_TRUE(receiver.start(kPort));
    QSslSocket sock;
    ASSERT_TRUE(connectTls(sock, kPort)) << qPrintable(sock.errorString());

    QByteArray hdr;
    put32(hdr, 0xFFFFFFFFu);
    sock.write(hdr);
    const QByteArray chunk(1 << 20, 'c');
    for (int i = 0; i < 8 && sock.state() == QAbstractSocket::ConnectedState; ++i) {
        sock.write(chunk);
        spinFor(30);
    }
    EXPECT_TRUE(spinUntil([&] { return sock.state() == QAbstractSocket::UnconnectedState; }, 2000))
        << "receiver kept buffering a 4 GiB Cast message";
    receiver.stop();
}

TEST(CastFraming, GarbageProtobufsAreIgnored) {
    const auto& creds = castCreds();
    if (!creds.isAvailableAt(uint64_t(QDateTime::currentSecsSinceEpoch())))
        GTEST_SKIP() << "built-in Cast credentials unavailable";
    QuietHost host;
    cast::CastReceiver receiver(&host, creds);
    constexpr uint16_t kPort = 18110;
    ASSERT_TRUE(receiver.start(kPort));
    QSslSocket sock;
    ASSERT_TRUE(connectTls(sock, kPort));

    std::mt19937 rng(99);
    for (int i = 0; i < 2000; ++i) {
        QByteArray body;
        const int n = int(rng() % 300);
        for (int j = 0; j < n; ++j) body.append(char(rng()));
        QByteArray msg;
        put32(msg, uint32_t(body.size()));
        sock.write(msg + body);
    }
    // Valid envelope, hostile contents: binary deviceauth with a garbage payload,
    // JSON payloads that are not objects, and an enormous namespace string.
    extensions::api::cast_channel::CastMessage m;
    m.set_protocol_version(extensions::api::cast_channel::CastMessage::CASTV2_1_0);
    m.set_source_id(std::string(60000, 's'));
    m.set_destination_id("receiver-0");
    m.set_namespace_("urn:x-cast:com.google.cast.tp.deviceauth");
    m.set_payload_type(extensions::api::cast_channel::CastMessage::BINARY);
    m.set_payload_binary(std::string("\x0a\xff\xff\xff\xff\x0f", 6));
    std::string s;
    m.SerializeToString(&s);
    QByteArray framed;
    put32(framed, uint32_t(s.size()));
    sock.write(framed + QByteArray::fromStdString(s));
    for (const char* json : {"[]", "1", "\"x\"", "{\"type\":[]}", "{\"type\":\"LAUNCH\",\"appId\":{}}"}) {
        m.set_namespace_("urn:x-cast:com.google.cast.receiver");
        m.set_source_id("sender-0");
        m.set_payload_type(extensions::api::cast_channel::CastMessage::STRING);
        m.set_payload_utf8(json);
        m.SerializeToString(&s);
        QByteArray f;
        put32(f, uint32_t(s.size()));
        sock.write(f + QByteArray::fromStdString(s));
    }
    spinFor(500);
    receiver.stop();
    SUCCEED();  // reaching here without an ASan report is the assertion
}

// Before approval, messages are held in m_heldMessages. They used to have no cap
// and no timeout, so an unapproved peer could grow receiver memory freely.
TEST(CastApproval, HeldMessagesAreBoundedAndPeerIsDropped) {
    const auto& creds = castCreds();
    if (!creds.isAvailableAt(uint64_t(QDateTime::currentSecsSinceEpoch())))
        GTEST_SKIP() << "built-in Cast credentials unavailable";
    QuietHost host;
    cast::CastReceiver receiver(&host, creds);
    constexpr uint16_t kPort = 18111;
    ASSERT_TRUE(receiver.start(kPort));
    QSslSocket sock;
    ASSERT_TRUE(connectTls(sock, kPort));

    extensions::api::cast_channel::CastMessage m;
    m.set_protocol_version(extensions::api::cast_channel::CastMessage::CASTV2_1_0);
    m.set_source_id("sender-0");
    m.set_destination_id("receiver-0");
    m.set_namespace_("urn:x-cast:com.google.cast.media");   // always needs approval
    m.set_payload_type(extensions::api::cast_channel::CastMessage::STRING);
    m.set_payload_utf8("{\"type\":\"GET_STATUS\",\"pad\":\"" + std::string(60000, 'p') + "\"}");
    std::string s;
    m.SerializeToString(&s);
    QByteArray f;
    put32(f, uint32_t(s.size()));
    f += QByteArray::fromStdString(s);

    spinFor(100);
    const size_t before = heapInUse();
    for (int i = 0; i < 1000 && sock.state() == QAbstractSocket::ConnectedState; ++i) {
        sock.write(f);
        if (i % 50 == 0) spinFor(10);
    }
    spinFor(1000);
    // Signed: the heap may end up below where it started once the peer is dropped.
    const auto grown = static_cast<std::ptrdiff_t>(heapInUse()) - static_cast<std::ptrdiff_t>(before);
    // ~60 MB sent; anything beyond a few MB retained means it is all being held.
    EXPECT_LT(grown, std::ptrdiff_t(16) << 20) << "held " << (grown >> 20) << " MiB for an unapproved peer";
    EXPECT_TRUE(spinUntil([&] { return sock.state() == QAbstractSocket::UnconnectedState; }, 2000))
        << "a peer that floods messages awaiting approval should be dropped";
    receiver.stop();
}

// ── Cast Streaming (UDP) ──────────────────────────────────────────────────────

// One RTP packet per frame, each declaring max packet id 0xFFFE, makes the
// receiver allocate 65 535 QByteArrays + flags per frame, for 120 frames ahead.
TEST(CastStreaming, MaxPacketIdDrivesUnboundedAllocation) {
    cast::CastStream s;
    s.kind = cast::CastStream::Kind::Video;
    s.codec = "vp8";
    s.senderSsrc = 0x1234;
    s.rtpPayloadType = 96;
    s.rtpTimebase = 90000;
    cast::CastStreamingReceiver rx;
    rx.setExpectedSender(QHostAddress::LocalHost);
    ASSERT_TRUE(rx.start({s}));

    QUdpSocket tx;
    const size_t before = heapInUse();
    for (uint32_t frame = 0; frame < 120; ++frame) {
        QByteArray p;
        p.append(char(0x80));
        p.append(char(96));
        put16(p, uint16_t(frame));
        put32(p, frame * 3000);
        put32(p, s.senderSsrc);
        p.append(char(0x00));        // no ref id, no extensions
        p.append(char(frame & 0xFF));
        put16(p, 0);                 // packet id
        put16(p, 0xFFFE);            // max packet id
        p.append("x");
        tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
        if (frame % 10 == 0) spinFor(5);
    }
    spinFor(300);
    const size_t grown = heapInUse() - before;
    EXPECT_LT(grown, size_t(32) << 20)
        << "120 packets (~2.4 KB) made the receiver allocate " << (grown >> 20) << " MiB";
    rx.stop();
}

// The largest legal max packet id on every frame still has to fit the per-stream
// budget: 120 frames x 4096 packets of bookkeeping must stay bounded.
TEST(CastStreaming, LargestAllowedPacketCountStaysWithinBudget) {
    cast::CastStream s;
    s.kind = cast::CastStream::Kind::Video;
    s.codec = "vp8";
    s.senderSsrc = 0x1234;
    s.rtpPayloadType = 96;
    s.rtpTimebase = 90000;
    cast::CastStreamingReceiver rx;
    rx.setExpectedSender(QHostAddress::LocalHost);
    ASSERT_TRUE(rx.start({s}));
    QUdpSocket tx;
    const size_t before = heapInUse();
    for (uint32_t frame = 0; frame < 120; ++frame) {
        QByteArray p;
        p.append(char(0x80));
        p.append(char(96));
        put16(p, uint16_t(frame));
        put32(p, frame * 3000);
        put32(p, s.senderSsrc);
        p.append(char(0x00));
        p.append(char(frame & 0xFF));
        put16(p, 0);
        put16(p, 4095);
        p.append(QByteArray(1000, 'x'));
        tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
        if (frame % 10 == 0) spinFor(5);
    }
    spinFor(300);
    EXPECT_LT(heapInUse() - before, size_t(48) << 20);
    rx.stop();
}

// A declared max packet id of 4096 or more is refused outright.
TEST(CastStreaming, MaxPacketIdAboveLimitIsDropped) {
    cast::CastStream s;
    s.kind = cast::CastStream::Kind::Video;
    s.codec = "vp8";
    s.senderSsrc = 0x1234;
    s.rtpPayloadType = 96;
    s.rtpTimebase = 90000;
    cast::CastStreamingReceiver rx;
    rx.setExpectedSender(QHostAddress::LocalHost);
    ASSERT_TRUE(rx.start({s}));
    QUdpSocket tx;
    spinFor(50);
    const size_t before = heapInUse();
    for (uint32_t frame = 0; frame < 100; ++frame) {
        QByteArray p;
        p.append(char(0x80)); p.append(char(96));
        put16(p, uint16_t(frame)); put32(p, 0); put32(p, s.senderSsrc);
        p.append(char(0x00)); p.append(char(frame & 0xFF));
        put16(p, 0); put16(p, 4096);
        p.append("x");
        tx.writeDatagram(p, QHostAddress::LocalHost, rx.localPort());
    }
    spinFor(300);
    EXPECT_LT(heapInUse() - before, size_t(2) << 20);
    rx.stop();
}

// ── Shutdown ─────────────────────────────────────────────────────────────────

// checkConnection() on a protocol thread is released by beginShutdown() instead of
// waiting out the approval timeout.
TEST(SecurityShutdown, BlockedApprovalIsReleasedByBeginShutdown) {
    AppSettings settings;
    settings.setRequireApproval(true);
    SecurityManager security(settings);
    security.setApprovalTimeoutMs(15000);
    std::atomic<int> result{-1};
    QThread* worker = QThread::create([&] {
        result = security.checkConnection(QStringLiteral("x"), QStringLiteral("AirPlay"),
                                          QStringLiteral("id-shutdown")) ? 1 : 0;
    });
    worker->start();
    QThread::msleep(200);
    security.beginShutdown();
    EXPECT_TRUE(worker->wait(QDeadlineTimer(1000)));
    EXPECT_EQ(result.load(), 0);
    worker->wait();
    delete worker;
}


