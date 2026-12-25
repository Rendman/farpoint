// Farpoint TLS: identities, pairing and the encrypted control connection (host and client).
//
// Every host and every client has its own key and self-signed certificate (EC P-256), created on first
// use in its state directory. The control connection is TLS 1.3 with a certificate on both sides; each
// side pins the other's certificate fingerprint (SHA-256), learned once by pairing:
//
//   * The host has a pairing code (16 characters, about 80 bits, shown as ABCD-EFGH-JKMN-PQRS), printed
//     by `farpoint-host --pair-code`. The user types it into the client once.
//   * An unpaired client connects (TLS, no pinning yet) and sends
//         PAIR name=<client name> proof=HMAC-SHA256(code, "farpoint-pair-client-v1" | host fpr | client fpr)
//     The host checks it, adds the client's fingerprint to its list and answers
//         PAIRED name=<host name> proof=HMAC-SHA256(code, "farpoint-pair-host-v1" | host fpr | client fpr)
//     which the client checks before saving the host's fingerprint. Both proofs bind both certificates,
//     so a man in the middle can't relay them; the host proves only after the client did, so a rogue
//     client learns nothing; a rogue host gets one proof to attack offline, against an 80-bit code.
//   * After that, a connection whose peer fingerprint isn't on the list is refused (BYE reason=not_paired).
#pragma once

#include "farpoint_platform.h"   // (first: on Windows, winsock2.h before anything includes windows.h)

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "farpoint_proto.h"

namespace fp {

inline std::string tls_error() {
    unsigned long e = ERR_get_error();
    if (!e) return "TLS error";
    char buf[256];
    ERR_error_string_n(e, buf, sizeof buf);
    ERR_clear_error();
    return buf;
}

inline std::string to_hex(const unsigned char* p, size_t n) {
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += hex[p[i] >> 4]; s += hex[p[i] & 15]; }
    return s;
}

inline std::string cert_fingerprint(X509* cert) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    if (!cert || !X509_digest(cert, EVP_sha256(), md, &n)) return "";
    return to_hex(md, n);
}

// "3f2a...": the first 16 hex digits grouped, for people to compare.
inline std::string short_fingerprint(const std::string& fpr) {
    std::string s;
    for (size_t i = 0; i < 16 && i < fpr.size(); ++i) {
        if (i && i % 4 == 0) s += ':';
        s += fpr[i];
    }
    return s;
}

// ---------------------------------------------------------------- identity

struct Identity {
    EVP_PKEY* key = nullptr;
    X509* cert = nullptr;
    std::string fingerprint;
    ~Identity() {
        if (cert) X509_free(cert);
        if (key) EVP_PKEY_free(key);
    }
};

// Loads <dir>/<stem>.key and <dir>/<stem>.crt, creating them (P-256, self-signed, CN=common_name) if
// missing. The key file gets key_mode (0600 for the host; 0640 for a client whose group may pair).
inline bool load_or_create_identity(const std::string& dir, const std::string& stem, const std::string& common_name,
                                    mode_t key_mode, Identity& id, std::string* why) {
    std::string kp = dir + "/" + stem + ".key", cp = dir + "/" + stem + ".crt";
    // Reads both files; false while they are missing or still being written.
    auto read_both = [&]() {
        if (id.key) { EVP_PKEY_free(id.key); id.key = nullptr; }
        if (id.cert) { X509_free(id.cert); id.cert = nullptr; }
        if (FILE* kf = std::fopen(kp.c_str(), "r")) {
            id.key = PEM_read_PrivateKey(kf, nullptr, nullptr, nullptr);
            std::fclose(kf);
        }
        if (FILE* cf = std::fopen(cp.c_str(), "r")) {
            id.cert = PEM_read_X509(cf, nullptr, nullptr, nullptr);
            std::fclose(cf);
        }
        if (!id.key || !id.cert) return false;
        id.fingerprint = cert_fingerprint(id.cert);
        return true;
    };
    // An identity another farpoint-host is creating right now (on a fresh install the service starts
    // while the installer asks for the pairing code): use it once it is completely written.
    auto wait_for_other = [&]() {
        for (int i = 0; i < 50; ++i) {
            if (read_both()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (why) *why = "cannot read " + kp + " / " + cp;
        return false;
    };
    if (FILE* kf = std::fopen(kp.c_str(), "r")) {
        std::fclose(kf);
        return wait_for_other();
    }
    if (errno != ENOENT) {   // there, but not readable by us (permissions): say so, don't make another
        if (why) *why = "cannot read " + kp + ": " + std::strerror(errno);
        return false;
    }
    id.key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
    id.cert = X509_new();
    if (!id.key || !id.cert) { if (why) *why = "key generation: " + tls_error(); return false; }
    X509_set_version(id.cert, 2);
    unsigned char serial[16];
    RAND_bytes(serial, sizeof serial);
    serial[0] &= 0x7f;
    BIGNUM* bn = BN_bin2bn(serial, sizeof serial, nullptr);
    BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(id.cert));
    BN_free(bn);
    X509_gmtime_adj(X509_getm_notBefore(id.cert), -86400);
    X509_time_adj_ex(X509_getm_notAfter(id.cert), 100 * 365, 0, nullptr);   // (days: long is 32-bit on Windows)
    X509_set_pubkey(id.cert, id.key);
    X509_NAME* name = X509_NAME_new();   // (built separately: OpenSSL 4 hands out the cert's name read-only)
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8, reinterpret_cast<const unsigned char*>(common_name.c_str()),
                               -1, -1, 0);
    X509_set_subject_name(id.cert, name);
    X509_set_issuer_name(id.cert, name);
    X509_NAME_free(name);
    if (!X509_sign(id.cert, id.key, EVP_sha256())) { if (why) *why = "certificate: " + tls_error(); return false; }
    FILE* kf = create_exclusive(kp, key_mode);
    if (!kf && errno == EEXIST) return wait_for_other();   // the other one was quicker
    if (!kf) { if (why) *why = "cannot create " + kp + ": " + std::strerror(errno); return false; }
    // The certificate first, then the key (the file that marks the identity as taken) is filled in:
    // a reader that sees a complete key also finds the certificate.
    FILE* cf = std::fopen(cp.c_str(), "w");
    if (!cf) { std::fclose(kf); std::remove(kp.c_str()); if (why) *why = "cannot create " + cp; return false; }
    PEM_write_X509(cf, id.cert);
    std::fclose(cf);
    PEM_write_PrivateKey(kf, id.key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(kf);
    chmod(cp.c_str(), 0644);
    id.fingerprint = cert_fingerprint(id.cert);
    return true;
}

// ---------------------------------------------------------------- pairing code and proofs

// Crockford base32: no I, L, O, U. Typed codes are forgiving: case, dashes and spaces don't matter,
// and I/L read as 1, O as 0.
constexpr const char* kCodeAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

inline std::string new_pairing_code() {
    unsigned char r[16];
    RAND_bytes(r, sizeof r);
    std::string c;
    for (unsigned char b : r) c += kCodeAlphabet[b & 31];
    return c;
}

inline std::string normalize_code(const std::string& in) {
    std::string c;
    for (char ch : in) {
        char u = char(std::toupper(static_cast<unsigned char>(ch)));
        if (u == 'I' || u == 'L') u = '1';
        if (u == 'O') u = '0';
        if (std::strchr(kCodeAlphabet, u) && u) c += u;
    }
    return c;
}

inline std::string format_code(const std::string& code) {
    std::string s;
    for (size_t i = 0; i < code.size(); ++i) {
        if (i && i % 4 == 0) s += '-';
        s += code[i];
    }
    return s;
}

inline std::string pairing_proof(const std::string& code, const char* role, const std::string& host_fpr,
                                 const std::string& client_fpr) {
    std::string key = normalize_code(code);
    std::string msg = std::string("farpoint-pair-") + role + "-v1|" + host_fpr + "|" + client_fpr;
    unsigned char out[EVP_MAX_MD_SIZE];
    size_t n = 0;
    if (!EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr, key.data(), key.size(),
                   reinterpret_cast<const unsigned char*>(msg.data()), msg.size(), out, sizeof out, &n))
        return "";
    return to_hex(out, n);
}

inline bool proof_equal(const std::string& a, const std::string& b) {
    return a.size() == b.size() && !a.empty() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

// ---------------------------------------------------------------- small files

inline std::string read_file(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Replaces path atomically (temp file + rename), with the given mode.
inline bool write_file(const std::string& path, const std::string& text, mode_t mode) {
    return write_file_atomic(path, text, mode);
}

// The pairing code in PATH, created if missing (renew: a new one). Two farpoint-hosts starting together
// (the service and the installer's --pair-code on a fresh install) end up with the same code: only one
// of them creates the file, the other reads it.
inline std::string load_or_create_pairing_code(const std::string& path, bool renew = false) {
    if (renew) {
        std::string code = new_pairing_code();
        return write_file(path, code + "\n", 0600) ? code : "";
    }
    for (int i = 0; i < 50; ++i) {
        std::string code = normalize_code(read_file(path));
        if (code.size() == 16) return code;
        if (FILE* f = create_exclusive(path, 0600)) {
            code = new_pairing_code();
            bool ok = std::fputs((code + "\n").c_str(), f) >= 0;
            ok = std::fclose(f) == 0 && ok;
            return ok ? code : "";
        }
        if (errno != EEXIST) return "";
        std::this_thread::sleep_for(std::chrono::milliseconds(100));   // being written by the other one
    }
    std::string code = new_pairing_code();   // there for 5 s but not a code: damaged, replace it
    return write_file(path, code + "\n", 0600) ? code : "";
}

// ---------------------------------------------------------------- TLS contexts and connections

inline int accept_any_cert(int, X509_STORE_CTX*) { return 1; }   // self-signed; pinned after the handshake

inline SSL_CTX* make_tls_ctx(bool server, Identity& id, std::string* why) {
    SSL_CTX* ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
    if (!ctx) { if (why) *why = tls_error(); return nullptr; }
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    if (SSL_CTX_use_certificate(ctx, id.cert) != 1 || SSL_CTX_use_PrivateKey(ctx, id.key) != 1) {
        if (why) *why = tls_error();
        SSL_CTX_free(ctx);
        return nullptr;
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | (server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), accept_any_cert);
    if (server) SSL_CTX_set_num_tickets(ctx, 0);   // every connection does the full handshake (and pinning)
    return ctx;
}

// One TLS connection over a TCP socket. Thread-safe: one lock around every OpenSSL call (an SSL object
// can't be read and written concurrently). After the handshake the socket is non-blocking: read()
// never waits, write_all() waits up to its timeout.
class TlsConn {
public:
    int fd = -1;
    SSL* ssl = nullptr;
    std::string peer_fingerprint;

    TlsConn() = default;
    TlsConn(const TlsConn&) = delete;
    TlsConn& operator=(const TlsConn&) = delete;
    ~TlsConn() { close(); }

    // Handshake on a connected (blocking) socket, up to timeout_ms. Takes ownership of fd either way.
    bool handshake(SSL_CTX* ctx, int sock, bool server, int timeout_ms, std::string* why) {
        std::lock_guard<std::mutex> l(m_);
        fd = sock;
        set_socket_timeouts(fd, timeout_ms);
        ssl = SSL_new(ctx);
        SSL_set_fd(ssl, fd);
        int r = server ? SSL_accept(ssl) : SSL_connect(ssl);
        if (r != 1) {
            if (why) *why = socket_would_block() ? "TLS handshake timed out" : "TLS handshake: " + tls_error();
            return false;
        }
        X509* peer = SSL_get1_peer_certificate(ssl);
        peer_fingerprint = cert_fingerprint(peer);
        if (peer) X509_free(peer);
        set_nonblocking(fd);
        return true;
    }

    // >0 bytes, 0 closed, -1 error, -2 nothing available now.
    ssize_t read(void* buf, size_t n) {
        std::lock_guard<std::mutex> l(m_);
        if (!ssl) return -1;
        int r = SSL_read(ssl, buf, int(n));
        if (r > 0) return r;
        int e = SSL_get_error(ssl, r);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return -2;
        if (e == SSL_ERROR_ZERO_RETURN) return 0;
        ERR_clear_error();
        return -1;
    }

    bool write_all(const std::string& s, int timeout_ms = 1000) {
        std::lock_guard<std::mutex> l(m_);
        if (!ssl) return false;
        size_t off = 0;
        uint64_t deadline = mono_ns() + uint64_t(timeout_ms) * 1000000ull;
        while (off < s.size()) {
            int r = SSL_write(ssl, s.data() + off, int(s.size() - off));
            if (r > 0) { off += size_t(r); continue; }
            int e = SSL_get_error(ssl, r);
            if (e != SSL_ERROR_WANT_WRITE && e != SSL_ERROR_WANT_READ) { ERR_clear_error(); return false; }
            uint64_t now = mono_ns();
            if (now >= deadline) return false;
            wait_socket(fd, e == SSL_ERROR_WANT_WRITE, int((deadline - now) / 1000000ull) + 1);
        }
        return true;
    }

    // Blocking read of one line (handshake phase helpers), up to timeout_ms.
    bool read_line(std::string& line, int timeout_ms) {
        uint64_t deadline = mono_ns() + uint64_t(timeout_ms) * 1000000ull;
        for (;;) {
            size_t nl = buffered_.find('\n');
            if (nl != std::string::npos) {
                line = buffered_.substr(0, nl);
                buffered_.erase(0, nl + 1);
                return true;
            }
            char buf[1024];
            ssize_t n = read(buf, sizeof buf);
            if (n > 0) { buffered_.append(buf, size_t(n)); continue; }
            if (n == 0 || n == -1) return false;
            uint64_t now = mono_ns();
            if (now >= deadline) return false;
            wait_socket(fd, false, int((deadline - now) / 1000000ull) + 1);
        }
    }
    // Keying material derived from this TLS session (RFC 8446 exporter): fresh for every connection.
    bool export_key(const char* label, unsigned char* out, size_t len) {
        std::lock_guard<std::mutex> l(m_);
        return ssl && SSL_export_keying_material(ssl, out, len, label, std::strlen(label), nullptr, 0, 0) == 1;
    }
    // Bytes read_line() received past its last line (hand them to the session's line reader).
    std::string take_buffered() { std::string s; s.swap(buffered_); return s; }

    void close() {
        std::lock_guard<std::mutex> l(m_);
        if (ssl) {
            SSL_shutdown(ssl);   // non-blocking: best effort close_notify
            SSL_free(ssl);
            ssl = nullptr;
        }
        if (fd >= 0) close_socket(fd);
        fd = -1;
    }

private:
    std::mutex m_;
    std::string buffered_;
};

// ---------------------------------------------------------------- media encryption

// Video and audio datagrams (host -> client): AES-128-GCM, the key and a 4-byte salt from the control
// connection's TLS exporter. The packet header stays readable and is authenticated (additional data);
// the payload is encrypted in place and followed by a 16-byte tag. The 12-byte nonce is the salt plus
// 8 bytes unique per packet within the session, from fields every packet already carries:
//   video: 'V', stream, frame (32 bits), packet index (16 bits)
//   audio: 'A', 0, seq (32 bits), 0, 0
// (a 32-bit frame counter lasts 2 years at 60 fps; audio's 248 days; each connection has its own key).
struct MediaKey {
    unsigned char key[16] = {}, salt[4] = {};
    bool on = false;
};

inline bool derive_media_key(TlsConn& c, MediaKey& k) {
    unsigned char b[20];
    if (!c.export_key("EXPORTER-farpoint-media-v1", b, sizeof b)) return false;
    std::memcpy(k.key, b, 16);
    std::memcpy(k.salt, b + 16, 4);
    k.on = true;
    OPENSSL_cleanse(b, sizeof b);
    return true;
}

// The microphone's key (client -> host): its own exporter label, so the two directions never share a key.
inline bool derive_mic_key(TlsConn& c, MediaKey& k) {
    unsigned char b[20];
    if (!c.export_key("EXPORTER-farpoint-mic-v1", b, sizeof b)) return false;
    std::memcpy(k.key, b, 16);
    std::memcpy(k.salt, b + 16, 4);
    k.on = true;
    OPENSSL_cleanse(b, sizeof b);
    return true;
}
inline void mic_nonce_tail(uint32_t seq, uint8_t out[8]) {
    out[0] = 'M'; out[1] = 0;
    std::memcpy(out + 2, &seq, 4);
    out[6] = out[7] = 0;
}

inline void video_nonce_tail(uint8_t stream, uint32_t frame, uint16_t index, uint8_t out[8]) {
    out[0] = 'V'; out[1] = stream;
    std::memcpy(out + 2, &frame, 4);
    std::memcpy(out + 6, &index, 2);
}
inline void audio_nonce_tail(uint32_t seq, uint8_t out[8]) {
    out[0] = 'A'; out[1] = 0;
    std::memcpy(out + 2, &seq, 4);
    out[6] = out[7] = 0;
}

// One direction's cipher context (not thread-safe: one per sending/receiving thread).
class MediaCipher {
public:
    MediaCipher() = default;
    MediaCipher(const MediaCipher&) = delete;
    MediaCipher& operator=(const MediaCipher&) = delete;
    ~MediaCipher() { if (ctx_) EVP_CIPHER_CTX_free(ctx_); }

    bool set_key(const MediaKey& k, bool encrypt) {
        if (!ctx_) ctx_ = EVP_CIPHER_CTX_new();
        enc_ = encrypt;
        std::memcpy(salt_, k.salt, 4);
        on_ = k.on && ctx_ &&
              (encrypt ? EVP_EncryptInit_ex(ctx_, EVP_aes_128_gcm(), nullptr, k.key, nullptr)
                       : EVP_DecryptInit_ex(ctx_, EVP_aes_128_gcm(), nullptr, k.key, nullptr)) == 1;
        return on_;
    }
    bool on() const { return on_; }

    // In place; writes the tag after the payload (the buffer needs MEDIA_TAG bytes of room).
    bool seal(const uint8_t tail[8], const uint8_t* aad, size_t aad_len, uint8_t* data, size_t len) {
        unsigned char iv[12];
        std::memcpy(iv, salt_, 4);
        std::memcpy(iv + 4, tail, 8);
        int n = 0;
        if (EVP_EncryptInit_ex(ctx_, nullptr, nullptr, nullptr, iv) != 1 ||
            EVP_EncryptUpdate(ctx_, nullptr, &n, aad, int(aad_len)) != 1 ||
            EVP_EncryptUpdate(ctx_, data, &n, data, int(len)) != 1 || EVP_EncryptFinal_ex(ctx_, data + n, &n) != 1)
            return false;
        return EVP_CIPHER_CTX_ctrl(ctx_, EVP_CTRL_GCM_GET_TAG, int(MEDIA_TAG), data + len) == 1;
    }
    // In place; len excludes the tag that follows. False if forged or damaged.
    bool open(const uint8_t tail[8], const uint8_t* aad, size_t aad_len, uint8_t* data, size_t len) {
        unsigned char iv[12];
        std::memcpy(iv, salt_, 4);
        std::memcpy(iv + 4, tail, 8);
        int n = 0;
        if (EVP_DecryptInit_ex(ctx_, nullptr, nullptr, nullptr, iv) != 1 ||
            EVP_DecryptUpdate(ctx_, nullptr, &n, aad, int(aad_len)) != 1 ||
            EVP_DecryptUpdate(ctx_, data, &n, data, int(len)) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx_, EVP_CTRL_GCM_SET_TAG, int(MEDIA_TAG), data + len) != 1)
            return false;
        return EVP_DecryptFinal_ex(ctx_, data + n, &n) == 1;
    }

private:
    EVP_CIPHER_CTX* ctx_ = nullptr;
    unsigned char salt_[4] = {};
    bool enc_ = true, on_ = false;
};

}  // namespace fp
