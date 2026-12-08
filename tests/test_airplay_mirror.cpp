// Feeds crafted mirror-stream headers to UxPlay's raop_rtp_mirror over a real TCP
// connection. The sizes in these headers come from the client, so a bad one must
// drop the connection and not drive an allocation or a read past the payload
// (patches/uxplay-mirror-payload-bounds.patch).
#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QTcpSocket>

#include <atomic>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#endif

extern "C" {
#include "logger.h"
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
    unsigned short port = 0;

    Mirror() {
        logger = logger_init();
        logger_set_level(logger, getenv("MIRROR_LOG") ? 6 : 0);
        logger_set_callback(logger, [](void*, int, const char* m) { if (getenv("MIRROR_LOG")) fprintf(stderr, "%s\n", m); }, nullptr);
        raop_callbacks_t cb = {};
        cb.cls = this;
        cb.video_process = [](void*, raop_ntp_t*, video_decode_struct*) {};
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

} // namespace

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
