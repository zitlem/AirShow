// Feeds crafted mirror-stream headers to UxPlay's raop_rtp_mirror over a real TCP
// connection. The sizes in these headers come from the client, so a bad one must
// drop the connection and not drive an allocation or a read past the payload
// (patches/uxplay-mirror-payload-bounds.patch).
#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QTcpSocket>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#endif

extern "C" {
#include "logger.h"
#include "mirror_buffer.h"
#include "raop.h"
#include "raop_rtp_mirror.h"
#include "stream.h"
}

namespace {

struct Mirror {
    logger_t* logger = nullptr;
    raop_ntp_t* ntp = nullptr;
    raop_rtp_mirror_t* mirror = nullptr;
    std::atomic<bool> connReset{false};
    std::atomic<int> frames{0};
    std::atomic<int> firstByte{-1};
    unsigned short port = 0;

    Mirror() {
        logger = logger_init();
        logger_set_level(logger, getenv("MIRROR_LOG") ? 6 : 0);
        logger_set_callback(logger, [](void*, int, const char* m) { if (getenv("MIRROR_LOG")) fprintf(stderr, "%s\n", m); }, nullptr);
        raop_callbacks_t cb = {};
        cb.cls = this;
        cb.video_process = [](void* cls, raop_ntp_t*, video_decode_struct* data) {
            auto* self = static_cast<Mirror*>(cls);
            if (self->frames == 0 && data->data_len > 0) self->firstByte = data->data[0];
            ++self->frames;
        };
        cb.video_set_codec = [](void*, video_codec_t) { return 0; };
        cb.video_pause = [](void*) {};
        cb.video_reset = [](void*, reset_type_t) {};
        cb.conn_reset = [](void* cls, int) { static_cast<Mirror*>(cls)->connReset = true; };
        const char* remote = "127.0.0.1";
        timing_protocol_t proto = NTP;
        ntp = raop_ntp_init(logger, &cb, remote, 4, 7010, &proto);
        const unsigned char key[16] = {};
        mirror = raop_rtp_mirror_init(logger, &cb, ntp, remote, 4, key);
        uint64_t id = 1;
        raop_rtp_mirror_init_aes(mirror, &id);
        raop_rtp_mirror_start(mirror, &port, 0);
    }
    bool waitForFrames(int count) {
        for (int i = 0; i < 300 && frames < count; ++i) QThread::msleep(10);
        return frames >= count;
    }

    // start() after the thread has ended by itself must give a working listener again.
    bool restartWorks() {
        for (int i = 0; i < 300; ++i) {
            QThread::msleep(10);
            unsigned short next = 0;
            raop_rtp_mirror_start(mirror, &next, 0);   // leaves next at 0 while still running
            if (next == 0) continue;
            port = next;
            QTcpSocket sock;
            sock.connectToHost(QStringLiteral("127.0.0.1"), port);
            return sock.waitForConnected(3000);
        }
        return false;
    }

    ~Mirror() {
        raop_rtp_mirror_stop(mirror);
        raop_rtp_mirror_destroy(mirror);
        raop_ntp_destroy(ntp);
        logger_destroy(logger);
    }

    // Sends a 128-byte header (little-endian payload size, packet type) and the payload,
    // and reports whether the server then closed the connection.
    bool dropsConnection(int payloadSize, unsigned char type, const std::vector<unsigned char>& payload) {
        QTcpSocket sock;
        sock.connectToHost(QStringLiteral("127.0.0.1"), port);
        if (!sock.waitForConnected(3000)) return false;
        unsigned char header[128] = {};
        std::memcpy(header, &payloadSize, 4);
        header[4] = type;
        sock.write(reinterpret_cast<const char*>(header), sizeof header);
        if (!payload.empty()) sock.write(reinterpret_cast<const char*>(payload.data()), payload.size());
        sock.flush();
        return sock.state() == QAbstractSocket::UnconnectedState || sock.waitForDisconnected(3000);
    }
};

std::vector<unsigned char> h264Config(unsigned short spsSize, unsigned short ppsSize, size_t total) {
    std::vector<unsigned char> p(total, 0);
    p[6] = spsSize >> 8; p[7] = spsSize & 0xFF;
    if (total > size_t(spsSize) + 10u) {
        p[spsSize + 9] = ppsSize >> 8; p[spsSize + 10] = ppsSize & 0xFF;
    }
    return p;
}

// Video packets are encrypted. AES-CTR is symmetric, so UxPlay's own decryption with
// the same key and stream id as Mirror() produces the ciphertext.
std::vector<unsigned char> encrypted(std::vector<unsigned char> plain) {
    logger_t* logger = logger_init();
    const unsigned char key[16] = {};
    mirror_buffer_t* buffer = mirror_buffer_init(logger, key);
    uint64_t id = 1;
    mirror_buffer_init_aes(buffer, &id);
    std::vector<unsigned char> out(plain.size());
    mirror_buffer_decrypt(buffer, plain.data(), out.data(), int(plain.size()));
    mirror_buffer_destroy(buffer);
    logger_destroy(logger);
    return out;
}

// One connection that takes several packets.
struct Stream {
    QTcpSocket sock;
    explicit Stream(const Mirror& m) {
        sock.connectToHost(QStringLiteral("127.0.0.1"), m.port);
        EXPECT_TRUE(sock.waitForConnected(3000));
    }
    void send(unsigned char type, const std::vector<unsigned char>& payload, int declared = -1) {
        unsigned char header[128] = {};
        const int size = declared < 0 ? int(payload.size()) : declared;
        std::memcpy(header, &size, 4);
        header[4] = type;
        sock.write(reinterpret_cast<const char*>(header), sizeof header);
        if (!payload.empty()) sock.write(reinterpret_cast<const char*>(payload.data()), payload.size());
        while (sock.bytesToWrite() > 0 && sock.waitForBytesWritten(3000)) {}
    }
};

std::vector<unsigned char> hevcConfig(bool conforming) {
    std::vector<unsigned char> p(0x75, 0);
    const unsigned char hvc1[4] = {0x68, 0x76, 0x63, 0x31};
    std::memcpy(&p[4], hvc1, 4);
    for (unsigned char tag : {0xa0, 0xa1, 0xa2})   // VPS, SPS, PPS of one byte each
        p.insert(p.end(), {tag, 0x00, 0x01, 0x00, 0x01, 0x40});
    if (!conforming) p[0x75] = 0;
    return p;
}

} // namespace

// Waits until the frame callback has run, so a test knows its packet was processed.
TEST(MirrorStream, NalLengthThatOverflowsTheOffsetIsMarkedInvalid) {
    Mirror m;
    Stream s(m);
    s.send(0x00, encrypted({0x7F, 0xFF, 0xFF, 0xFF, 0x01, 0x02, 0x03, 0x04}));
    s.send(0x00, encrypted({0x00, 0x00, 0x00}));   // too short for a length
    ASSERT_TRUE(m.waitForFrames(2));
    EXPECT_EQ(m.firstByte, 1);                     // UxPlay's "invalid data" mark
}

// Keystream left over from one packet carries into the next, which may be shorter
// than what is left: it used to be written past the end of that packet.
TEST(MirrorStream, PacketsShorterThanTheLeftoverKeystreamStayInBounds) {
    std::vector<unsigned char> plain(40);
    for (size_t i = 0; i < plain.size(); ++i) plain[i] = static_cast<unsigned char>(i);
    const std::vector<unsigned char> cipher = encrypted(plain);

    logger_t* logger = logger_init();
    const unsigned char key[16] = {};
    mirror_buffer_t* buffer = mirror_buffer_init(logger, key);
    uint64_t id = 1;
    mirror_buffer_init_aes(buffer, &id);
    size_t at = 0;
    for (int size : {20, 3, 2, 15}) {
        std::vector<unsigned char> in(cipher.begin() + at, cipher.begin() + at + size);
        std::vector<unsigned char> out(size + 16, 0xEE);
        mirror_buffer_decrypt(buffer, in.data(), out.data(), size);
        EXPECT_TRUE(std::equal(out.begin(), out.begin() + size, plain.begin() + at)) << at;
        EXPECT_EQ(std::count(out.begin() + size, out.end(), 0xEE), 16) << at;
        at += size;
    }
    mirror_buffer_destroy(buffer);
    logger_destroy(logger);
}

TEST(MirrorStream, BrokenHevcConfigAfterAGoodOneDoesNotAbort) {
    Mirror m;
    Stream s(m);
    s.send(0x01, hevcConfig(true));
    s.send(0x01, hevcConfig(false));
    s.send(0x00, encrypted({0x00, 0x00, 0x00, 0x01, 0x26}));
    EXPECT_TRUE(m.waitForFrames(1));
}

TEST(MirrorStream, ClosingMidPacketAllowsARestart) {
    Mirror m;
    {
        Stream s(m);
        s.send(0x00, std::vector<unsigned char>(100, 0), 32 * 1024 * 1024);
        s.sock.disconnectFromHost();
    }
    EXPECT_TRUE(m.restartWorks());
}

TEST(MirrorStream, MirroringRestartsAfterADroppedConnection) {
    Mirror m;
    EXPECT_TRUE(m.dropsConnection(-1, 0x00, {}));
    EXPECT_TRUE(m.restartWorks());
    EXPECT_TRUE(m.connReset);
}

TEST(MirrorStream, NegativePayloadSizeDropsTheConnection) {
    Mirror m;
    EXPECT_TRUE(m.dropsConnection(-1, 0x00, {}));
}

TEST(MirrorStream, HugePayloadSizeDropsTheConnection) {
    Mirror m;
    EXPECT_TRUE(m.dropsConnection(0x7FFFFFFF, 0x00, {}));
}

TEST(MirrorStream, TooShortH264ConfigDropsTheConnection) {
    Mirror m;
    EXPECT_TRUE(m.dropsConnection(9, 0x01, std::vector<unsigned char>(9, 0)));
}

TEST(MirrorStream, H264SpsSizeBeyondThePayloadDropsTheConnection) {
    Mirror m;
    EXPECT_TRUE(m.dropsConnection(32, 0x01, h264Config(0x7000, 4, 32)));
}

TEST(MirrorStream, H264NegativeSpsSizeDropsTheConnection) {
    Mirror m;
    EXPECT_TRUE(m.dropsConnection(32, 0x01, h264Config(0xFFF0, 4, 32)));
}

TEST(MirrorStream, H264PpsSizeBeyondThePayloadDropsTheConnection) {
    Mirror m;
    EXPECT_TRUE(m.dropsConnection(32, 0x01, h264Config(4, 500, 32)));
}

TEST(MirrorStream, HevcVpsSizeBeyondThePayloadDropsTheConnection) {
    Mirror m;
    std::vector<unsigned char> p(0x80, 0);
    const unsigned char hvc1[4] = {0x68, 0x76, 0x63, 0x31};
    std::memcpy(&p[4], hvc1, 4);
    const unsigned char vps[5] = {0xa0, 0x00, 0x01, 0x00, 0xFF};  // size 255, 6 bytes remain
    std::memcpy(&p[0x75], vps, 5);
    EXPECT_TRUE(m.dropsConnection(int(p.size()), 0x01, p));
}

TEST(MirrorStream, WellFormedPacketKeepsTheConnection) {
    Mirror m;
    // type 0x02 is the old-protocol keep-alive: no payload, must not be dropped
    EXPECT_FALSE(m.dropsConnection(0, 0x02, {}));
    EXPECT_FALSE(m.connReset);
}

int main(int argc, char** argv) {
#ifdef _WIN32
    // The test drives raop_ntp / raop_rtp_mirror directly, bypassing raop_init (which is
    // what starts Winsock); without this their sockets fail and Mirror() dereferences null.
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
