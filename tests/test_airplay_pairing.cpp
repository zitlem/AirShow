// Drives UxPlay's RAOP server over TCP the way an AirPlay client pairs, to check
// that PIN mode admits the real flow and nothing that goes around the PIN.
#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <plist/plist.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <map>
#include <set>
#include <string>

extern "C" {
#include "pairing.h"
#include "raop.h"
#include "stream.h"
}

namespace {

constexpr const char* kDeviceId = "AA:BB:CC:DD:EE:FF";
constexpr const char* kPin = "1234";

struct Server {
    std::atomic<int> sessionEvents{0};
    std::set<std::string> registered;   // base64 keys check_register accepts
    raop_t* raop = nullptr;
    unsigned short port = 0;
    QTemporaryDir dir;

    explicit Server(bool pinMode) {
        raop_callbacks_t cb = {};
        cb.cls = this;
        cb.audio_process = [](void*, raop_ntp_t*, audio_decode_struct*) {};
        cb.video_process = [](void*, raop_ntp_t*, video_decode_struct*) {};
        cb.conn_init = [](void* cls) { ++static_cast<Server*>(cls)->sessionEvents; };
        cb.conn_destroy = cb.conn_init;
        cb.conn_feedback = [](void*) {};
        cb.conn_reset = [](void*, int) {};
        cb.video_reset = [](void*, reset_type_t) {};
        cb.check_register = [](void* cls, const char* pk) {
            return static_cast<Server*>(cls)->registered.count(pk) > 0;
        };
        raop = raop_init(&cb);
        raop_set_log_callback(raop, [](void*, int, const char*) {}, nullptr);
        const std::string keyfile = dir.filePath("airplay.key").toStdString();
        EXPECT_GE(raop_init2(raop, 0, kDeviceId, keyfile.c_str()), 0);
        if (pinMode) raop_set_plist(raop, "pin", 10000 + 1234);
        EXPECT_GE(raop_start_httpd(raop, &port), 0);
    }
    ~Server() {
        raop_stop_httpd(raop);
        raop_destroy(raop);
    }
};

struct Reply {
    int status = 0;
    std::string body;
};

// One RTSP connection (UxPlay keeps pairing state per connection).
struct Client {
    QTcpSocket sock;
    int cseq = 0;

    explicit Client(const Server& s) {
        sock.connectToHost(QStringLiteral("127.0.0.1"), s.port);
        EXPECT_TRUE(sock.waitForConnected(3000));
    }

    Reply request(const std::string& method, const std::string& url, const std::string& body,
                  const char* type = "application/octet-stream") {
        const std::string head = method + " " + url + " RTSP/1.0\r\nCSeq: " +
            std::to_string(++cseq) + "\r\nContent-Type: " + type +
            "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        sock.write(head.data(), static_cast<qint64>(head.size()));
        sock.write(body.data(), static_cast<qint64>(body.size()));

        QByteArray got;
        while (sock.waitForReadyRead(3000)) {
            got += sock.readAll();
            const int end = got.indexOf("\r\n\r\n");
            if (end < 0) continue;
            int length = 0;
            const int at = got.indexOf("Content-Length: ");
            if (at >= 0 && at < end)
                length = got.mid(at + 16, got.indexOf('\r', at) - at - 16).toInt();
            if (got.size() >= end + 4 + length) {
                return {got.mid(9, 3).toInt(), got.mid(end + 4, length).toStdString()};
            }
        }
        return {};
    }
};

std::string toBin(plist_t node) {
    char* data = nullptr;
    uint32_t len = 0;
    plist_to_bin(node, &data, &len);
    std::string out(data, len);
    plist_mem_free(data);
    plist_free(node);
    return out;
}

std::string dataField(const std::string& body, const char* key) {
    plist_t root = nullptr;
    plist_from_bin(body.data(), static_cast<uint32_t>(body.size()), &root);
    std::string out;
    if (plist_t node = root ? plist_dict_get_item(root, key) : nullptr) {
        char* data = nullptr;
        uint64_t len = 0;
        plist_get_data_val(node, &data, &len);
        out.assign(data, len);
        plist_mem_free(data);
    }
    if (root) plist_free(root);
    return out;
}

Reply pinRequest(Client& c, std::initializer_list<std::pair<const char*, std::string>> fields) {
    plist_t d = plist_new_dict();
    for (const auto& f : fields)
        plist_dict_set_item(d, f.first, plist_new_data(f.second.data(), f.second.size()));
    return c.request("POST", "/pair-setup-pin", toBin(d), "application/x-apple-binary-plist");
}

Reply pinStart(Client& c) {
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "method", plist_new_string("pin"));
    plist_dict_set_item(d, "user", plist_new_string(kDeviceId));
    return c.request("POST", "/pair-setup-pin", toBin(d), "application/x-apple-binary-plist");
}

struct Key {
    EVP_PKEY* pkey = nullptr;
    std::string pub;
    explicit Key(int type) {
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(type, nullptr);
        EVP_PKEY_keygen_init(ctx);
        EVP_PKEY_keygen(ctx, &pkey);
        EVP_PKEY_CTX_free(ctx);
        size_t len = 32;
        pub.resize(len);
        EVP_PKEY_get_raw_public_key(pkey, reinterpret_cast<unsigned char*>(&pub[0]), &len);
    }
    ~Key() { EVP_PKEY_free(pkey); }
};

std::string derive(const std::string& salt, const std::string& secret) {
    const std::string in = salt + secret;
    unsigned char hash[SHA512_DIGEST_LENGTH];
    SHA512(reinterpret_cast<const unsigned char*>(in.data()), in.size(), hash);
    return std::string(reinterpret_cast<char*>(hash), 16);
}

const unsigned char* u(const std::string& s) {
    return reinterpret_cast<const unsigned char*>(s.data());
}

// Step 3 of pair-setup-pin: our Ed25519 key, AES-GCM under a key from `sessionKey`.
Reply pinConfirm(Client& c, const std::string& sessionKey, const Key& identity) {
    const std::string key = derive("Pair-Setup-AES-Key", sessionKey);
    std::string iv = derive("Pair-Setup-AES-IV", sessionKey);
    iv[15]++;   // as the server does before decrypting
    std::string epk(32, '\0'), tag(16, '\0');
    int n = 0;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr);
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 16, nullptr);
    EVP_EncryptInit_ex(ctx, nullptr, nullptr, u(key), u(iv));
    EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(&epk[0]), &n, u(identity.pub), 32);
    EVP_EncryptFinal_ex(ctx, nullptr, &n);
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, &tag[0]);
    EVP_CIPHER_CTX_free(ctx);
    return pinRequest(c, {{"epk", epk}, {"authTag", tag}});
}

// pair-verify step 1; the reply body is empty when the server refuses the key.
Reply verifyStart(Client& c, const Key& ecdh, const Key& identity) {
    return c.request("POST", "/pair-verify",
                     std::string("\x01\x00\x00\x00", 4) + ecdh.pub + identity.pub);
}

// pair-verify step 2: prove we hold the private key.
Reply verifyFinish(Client& c, const Key& ecdh, const Key& identity, const std::string& reply) {
    const std::string theirs = reply.substr(0, 32);
    EVP_PKEY* peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, u(theirs), 32);
    EVP_PKEY_CTX* dctx = EVP_PKEY_CTX_new(ecdh.pkey, nullptr);
    std::string secret(32, '\0');
    size_t len = 32;
    EVP_PKEY_derive_init(dctx);
    EVP_PKEY_derive_set_peer(dctx, peer);
    EVP_PKEY_derive(dctx, reinterpret_cast<unsigned char*>(&secret[0]), &len);
    EVP_PKEY_CTX_free(dctx);
    EVP_PKEY_free(peer);

    const std::string message = ecdh.pub + theirs;
    std::string sig(64, '\0');
    size_t sigLen = 64;
    EVP_MD_CTX* md = EVP_MD_CTX_new();
    EVP_DigestSignInit(md, nullptr, nullptr, nullptr, identity.pkey);
    EVP_DigestSign(md, reinterpret_cast<unsigned char*>(&sig[0]), &sigLen, u(message), 64);
    EVP_MD_CTX_free(md);

    // The first 64 bytes of the keystream were used for the server's signature.
    const std::string key = derive("Pair-Verify-AES-Key", secret);
    const std::string iv = derive("Pair-Verify-AES-IV", secret);
    const std::string plain = std::string(64, '\0') + sig;
    std::string enc(128, '\0');
    int n = 0;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(ctx, EVP_aes_128_ctr(), nullptr, u(key), u(iv));
    EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(&enc[0]), &n, u(plain), 128);
    EVP_CIPHER_CTX_free(ctx);
    return c.request("POST", "/pair-verify", std::string(4, '\0') + enc.substr(64));
}

// The client half of SRP-6a as UxPlay's server computes it (Apple's variant:
// SHA-1, RFC 5054 2048-bit group, a double-length session key). UxPlay's own
// client code is compiled out.
constexpr const char* kN =
    "AC6BDB41324A9A9BF166DE5E1389582FAF72B6651987EE07FC3192943DB56050"
    "A37329CBB4A099ED8193E0757767A13DD52312AB4B03310DCD7F48A9DA04FD50"
    "E8083969EDB767B0CF6095179A163AB3661A05FBD5FAAAE82918A9962F0B93B8"
    "55F97993EC975EEAA80D740ADBF4FF747359D041D5C33EA71D281E446B14773B"
    "CA97B43A23FB801676BD207A436C6481F1D2B9078717461A5B9D32E688F87748"
    "544523B524B0D57D5EA77A2775D2ECFA032CFBDBF52FB3786160279004E57AE6"
    "AF874E7303CE53299CCC041C7BC308D82A5698F3A8D0C38271AE35F8E9DBFBB6"
    "94B5C803D89F7AE435DE236D525F54759B65E372FCD68EF20FA7111F9E4AFF73";

using Num = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
Num num() { return Num(BN_new(), BN_free); }
Num num(const std::string& s) {
    return Num(BN_bin2bn(u(s), static_cast<int>(s.size()), nullptr), BN_free);
}
std::string bytes(const BIGNUM* n, int pad = 0) {
    std::string out(std::max(pad, BN_num_bytes(n)), '\0');
    BN_bn2binpad(n, reinterpret_cast<unsigned char*>(&out[0]), static_cast<int>(out.size()));
    return out;
}
std::string sha1(const std::string& in) {
    unsigned char hash[SHA_DIGEST_LENGTH];
    SHA1(u(in), in.size(), hash);
    return std::string(reinterpret_cast<char*>(hash), SHA_DIGEST_LENGTH);
}

struct SrpResult { std::string A, proof, sessionKey; };

SrpResult srpClient(const std::string& user, const std::string& pin,
                    const std::string& salt, const std::string& Bbytes) {
    BN_CTX* ctx = BN_CTX_new();
    BIGNUM* rawN = nullptr;
    BN_hex2bn(&rawN, kN);
    Num N(rawN, BN_free), g = num(std::string(1, '\x02')), a = num(), A = num(), v = num(),
        kv = num(), base = num(), ux = num(), exp = num(), S = num();
    Num B = num(Bbytes), s = num(salt);
    BN_rand(a.get(), 256, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY);
    BN_mod_exp(A.get(), g.get(), a.get(), N.get(), ctx);
    const int len = BN_num_bytes(N.get());
    Num x = num(sha1(bytes(s.get()) + sha1(user + ":" + pin)));
    Num k = num(sha1(bytes(N.get()) + bytes(g.get(), len)));
    Num uu = num(sha1(bytes(A.get(), len) + bytes(B.get(), len)));
    // S = (B - k*g^x) ^ (a + u*x)
    BN_mod_exp(v.get(), g.get(), x.get(), N.get(), ctx);
    BN_mod_mul(kv.get(), k.get(), v.get(), N.get(), ctx);
    BN_mod_sub(base.get(), B.get(), kv.get(), N.get(), ctx);
    BN_mul(ux.get(), uu.get(), x.get(), ctx);
    BN_add(exp.get(), a.get(), ux.get());
    BN_mod_exp(S.get(), base.get(), exp.get(), N.get(), ctx);
    BN_CTX_free(ctx);

    const std::string K = sha1(bytes(S.get()) + std::string(4, '\0')) +
                          sha1(bytes(S.get()) + std::string("\0\0\0\1", 4));
    std::string hx = sha1(bytes(N.get()));
    const std::string hg = sha1(bytes(g.get()));
    for (size_t i = 0; i < hx.size(); ++i) hx[i] = static_cast<char>(hx[i] ^ hg[i]);
    return {bytes(A.get()),
            sha1(hx + sha1(user) + bytes(s.get()) + bytes(A.get()) + bytes(B.get()) + K), K};
}

std::string base64(const std::string& raw) {
    return QByteArray::fromStdString(raw).toBase64().toStdString();
}

int setupStatus(Client& c) {
    return c.request("SETUP", "rtsp://127.0.0.1/1", toBin(plist_new_dict()),
                     "application/x-apple-binary-plist").status;
}

TEST(AirPlayPairingTest, ProbeDoesNotStartOrEndASession) {
    Server server(false);
    {
        Client c(server);
        ASSERT_EQ(c.request("OPTIONS", "*", "").status, 200);
    }
    raop_stop_httpd(server.raop);
    EXPECT_EQ(server.sessionEvents, 0);
}

TEST(AirPlayPairingTest, PinPairingThenVerifyThenSetup) {
    Server server(true);
    Client c(server);
    Key identity(EVP_PKEY_ED25519), ecdh(EVP_PKEY_X25519);

    c.request("POST", "/pair-pin-start", "");
    const Reply challenge = pinStart(c);
    ASSERT_EQ(challenge.status, 200);
    const std::string salt = dataField(challenge.body, "salt");
    const std::string B = dataField(challenge.body, "pk");

    const SrpResult srp = srpClient(kDeviceId, kPin, salt, B);
    ASSERT_EQ(pinRequest(c, {{"pk", srp.A}, {"proof", srp.proof}}).status, 200);
    ASSERT_EQ(pinConfirm(c, srp.sessionKey, identity).status, 200);

    const Reply step1 = verifyStart(c, ecdh, identity);
    ASSERT_EQ(step1.body.size(), 96u);
    EXPECT_EQ(verifyFinish(c, ecdh, identity, step1.body).status, 200);
    EXPECT_NE(setupStatus(c), 470);
}

// Requests with a missing or short field (a client controls all of them) must be
// refused or ignored, never crash the server (patches/uxplay-null-checks.patch).
std::string setupBody(const std::string& eiv, const std::string& ekey, bool withEiv, bool withEkey) {
    plist_t d = plist_new_dict();
    if (withEiv) plist_dict_set_item(d, "eiv", plist_new_data(eiv.data(), eiv.size()));
    if (withEkey) plist_dict_set_item(d, "ekey", plist_new_data(ekey.data(), ekey.size()));
    return toBin(d);
}

void pairAndVerify(Client& c) {
    Key identity(EVP_PKEY_ED25519), ecdh(EVP_PKEY_X25519);
    c.request("POST", "/pair-pin-start", "");
    const Reply challenge = pinStart(c);
    ASSERT_EQ(challenge.status, 200);
    const SrpResult srp = srpClient(kDeviceId, kPin, dataField(challenge.body, "salt"),
                                    dataField(challenge.body, "pk"));
    ASSERT_EQ(pinRequest(c, {{"pk", srp.A}, {"proof", srp.proof}}).status, 200);
    ASSERT_EQ(pinConfirm(c, srp.sessionKey, identity).status, 200);
    const Reply step1 = verifyStart(c, ecdh, identity);
    ASSERT_EQ(step1.body.size(), 96u);
    ASSERT_EQ(verifyFinish(c, ecdh, identity, step1.body).status, 200);
}

TEST(AirPlayHardeningTest, AudioModeWithoutTheKeyIsIgnored) {
    Server server(false);
    Client c(server);
    const Reply r = c.request("POST", "/audioMode", toBin(plist_new_dict()),
                              "application/x-apple-binary-plist");
    EXPECT_NE(r.status, 0);   // answered, and the server is still alive
    EXPECT_NE(c.request("POST", "/audioMode", toBin(plist_new_dict()),
                        "application/x-apple-binary-plist").status, 0);
}

TEST(AirPlayHardeningTest, SetupWithShortEivOrEkeyIsRefused) {
    Server server(true);
    Client c(server);
    pairAndVerify(c);
    const std::string ekey(72, 'k'), eiv(16, 'i');
    for (const auto& body : {setupBody("iv", ekey, true, true), setupBody(eiv, "short", true, true)})
        EXPECT_EQ(c.request("SETUP", "rtsp://127.0.0.1/1", body,
                            "application/x-apple-binary-plist").status, 400);
    // the same connection and the server still work
    EXPECT_NE(setupStatus(c), 0);
}

TEST(AirPlayHardeningTest, SetupWithoutUserAgentDoesNotCrash) {
    Server server(true);
    Client c(server);
    pairAndVerify(c);
    c.request("SETUP", "rtsp://127.0.0.1/1", setupBody(std::string(16, 'i'), std::string(72, 'k'), true, true),
              "application/x-apple-binary-plist");
    EXPECT_NE(setupStatus(c), 0);
}

// A session ID the connection never stored, or a changed one, used to hit
// assert(!strcmp(id, NULL)) or abort (patches/uxplay-receiver-hardening.patch).
TEST(AirPlayHardeningTest, SessionIdOnAnRtspConnectionIsRefused) {
    Server server(false);
    Client c(server);
    ASSERT_EQ(c.request("OPTIONS", "*", "").status, 200);
    const std::string head = "OPTIONS * RTSP/1.0\r\nCSeq: 2\r\nX-Apple-Session-ID: x\r\n\r\n";
    c.sock.write(head.data(), static_cast<qint64>(head.size()));
    ASSERT_TRUE(c.sock.waitForReadyRead(3000));
    EXPECT_TRUE(c.sock.readAll().startsWith("RTSP/1.0 400"));
    EXPECT_EQ(c.request("OPTIONS", "*", "").status, 200);
}

// Password mode: a client controls the whole Authorization header.
TEST(AirPlayHardeningTest, MalformedDigestAuthorizationIsRejected) {
    for (const char* header : {"", "x", "Digest username=\"a\"",
                               "Digest username=\"a\",realm=\"r\",nonce=\"n\",uri=\"u\"",
                               "Digest username=\"a\",realm=\"r\",nonce=\"n\",uri=\"u\",qop=auth,response=\"z\""}) {
        EXPECT_FALSE(pairing_digest_verify("SETUP", header, "secret")) << header;
    }
}

TEST(AirPlayPairingTest, RememberedKeyReconnects) {
    Server server(true);
    Client c(server);
    Key identity(EVP_PKEY_ED25519), ecdh(EVP_PKEY_X25519);
    server.registered.insert(base64(identity.pub));

    const Reply step1 = verifyStart(c, ecdh, identity);
    ASSERT_EQ(step1.body.size(), 96u);
    EXPECT_EQ(verifyFinish(c, ecdh, identity, step1.body).status, 200);
    EXPECT_NE(setupStatus(c), 470);
}

TEST(AirPlayPairingTest, UnknownKeyStaysRefusedOnRetry) {
    Server server(true);
    Client c(server);
    Key identity(EVP_PKEY_ED25519), ecdh(EVP_PKEY_X25519);
    EXPECT_TRUE(verifyStart(c, ecdh, identity).body.empty());
    EXPECT_TRUE(verifyStart(c, ecdh, identity).body.empty());
    EXPECT_EQ(setupStatus(c), 470);
}

TEST(AirPlayPairingTest, PlainPairSetupDoesNotReplaceThePin) {
    Server server(true);
    Client c(server);
    Key identity(EVP_PKEY_ED25519), ecdh(EVP_PKEY_X25519);
    c.request("POST", "/pair-setup", identity.pub);
    EXPECT_TRUE(verifyStart(c, ecdh, identity).body.empty());
    EXPECT_EQ(setupStatus(c), 470);
}

TEST(AirPlayPairingTest, SetupNeedsPairing) {
    Server server(true);
    Client c(server);
    EXPECT_EQ(setupStatus(c), 470);
}

// A remembered public key is not a secret: SETUP also needs the signature.
TEST(AirPlayPairingTest, SetupNeedsProofOfThePrivateKey) {
    Server server(true);
    Client c(server);
    Key identity(EVP_PKEY_ED25519), ecdh(EVP_PKEY_X25519);
    server.registered.insert(base64(identity.pub));
    ASSERT_EQ(verifyStart(c, ecdh, identity).body.size(), 96u);
    EXPECT_EQ(setupStatus(c), 470);
}

TEST(AirPlayPairingTest, ConfirmStepNeedsThePinProof) {
    Server server(true);
    Client c(server);
    Key identity(EVP_PKEY_ED25519);
    ASSERT_EQ(pinStart(c).status, 200);
    // Without the proof step the server's session key is still all zeroes.
    EXPECT_EQ(pinConfirm(c, std::string(40, '\0'), identity).status, 470);
}

// The SRP salt and verifier are big numbers that lose their leading zero bytes
// (about one pairing in 256 each); such a start used to be refused with 470.
// 2000 starts make that all but certain to occur if the bug is there. They share
// one connection (every start replaces the session's SRP state): opening 2000
// sockets in a row is what made this flaky on the macOS runner.
TEST(AirPlayPairingTest, PinStartNeverFailsOnShortVerifier) {
    Server server(true);
    Client c(server);
    std::map<int, int> failures;   // status -> count
    for (int i = 0; i < 2000; ++i) {
        const int status = pinStart(c).status;
        if (status != 200) ++failures[status];
    }
    std::string seen;
    for (const auto& [status, count] : failures)
        seen += " status " + std::to_string(status) + " x" + std::to_string(count);
    EXPECT_TRUE(failures.empty()) << "pair-setup-pin start refused:" << seen;
}

TEST(AirPlayPairingTest, OversizedFieldsAreRejected) {
    Server server(true);
    Client c(server);
    ASSERT_EQ(pinStart(c).status, 200);
    EXPECT_EQ(pinRequest(c, {{"pk", std::string(256, 'a')},
                             {"proof", std::string(4096, 'b')}}).status, 470);
    EXPECT_EQ(pinRequest(c, {{"epk", "x"}, {"authTag", "y"}}).status, 470);
    EXPECT_EQ(setupStatus(c), 470);   // still serving
}

TEST(AirPlayPairingTest, WithoutPinModePairingIsUnchanged) {
    Server server(false);
    Client c(server);
    Key identity(EVP_PKEY_ED25519), ecdh(EVP_PKEY_X25519);
    c.request("POST", "/pair-setup", identity.pub);
    const Reply step1 = verifyStart(c, ecdh, identity);
    ASSERT_EQ(step1.body.size(), 96u);
    EXPECT_EQ(verifyFinish(c, ecdh, identity, step1.body).status, 200);
    EXPECT_NE(setupStatus(c), 470);
    // pair-setup-pin is not served at all.
    EXPECT_EQ(pinStart(c).status, 470);
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
