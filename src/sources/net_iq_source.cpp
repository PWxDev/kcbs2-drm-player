// SPDX-License-Identifier: GPL-2.0-or-later
// KCBS2 DRM Player | PWxDev | https://github.com/PWxDev/kcbs2-drm-player
#include "net_iq_source.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <poll.h>
#include <cerrno>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <cctype>
#include <functional>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>
#include <vector>

namespace player {

namespace {
#ifdef _WIN32
using SocketFd = SOCKET;
constexpr SocketFd kInvalidSocket = INVALID_SOCKET;
constexpr int kShutBoth = SD_BOTH;

void ensureWinsockInit() {
    struct WsaInit {
        WsaInit() {
            WSADATA wsa{};
            WSAStartup(MAKEWORD(2, 2), &wsa);
        }
        ~WsaInit() { WSACleanup(); }
    };
    static WsaInit init;
}

void closeSocketFd(SocketFd fd) {
    if (fd != INVALID_SOCKET) ::closesocket(fd);
}

bool wasTransientSocketError() {
    const int e = WSAGetLastError();
    return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK || e == WSAEINTR;
}

void setSocketTimeoutMs(SocketFd fd, int optName, int ms) {
    DWORD tv = DWORD(ms);
    setsockopt(fd, SOL_SOCKET, optName, reinterpret_cast<const char*>(&tv), sizeof(tv));
}
#else
using SocketFd = int;
constexpr SocketFd kInvalidSocket = -1;
constexpr int kShutBoth = SHUT_RDWR;

void ensureWinsockInit() {}

void closeSocketFd(SocketFd fd) {
    if (fd >= 0) ::close(fd);
}

bool wasTransientSocketError() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

void setSocketTimeoutMs(SocketFd fd, int optName, int ms) {
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, optName, &tv, sizeof(tv));
}
#endif

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
} // namespace

struct NetIqSource::SocketConn {
    SocketFd fd = kInvalidSocket;
    SSL_CTX* sslCtx = nullptr;
    SSL* ssl = nullptr;
    bool tls = false;
    bool again = false;
    std::function<bool()> onIdle;

    void closeConn() {
        if (ssl) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
            ssl = nullptr;
        }
        if (sslCtx) {
            SSL_CTX_free(sslCtx);
            sslCtx = nullptr;
        }
        if (fd != kInvalidSocket) {
            ::shutdown(fd, kShutBoth);
            closeSocketFd(fd);
            fd = kInvalidSocket;
        }
    }

    int readBytes(void* buf, size_t len) {
        again = false;
        if (tls) {
            ERR_clear_error();
            int n = SSL_read(ssl, buf, int(len));
            if (n <= 0) {
                const int err = SSL_get_error(ssl, n);
                again = err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE;
                if (again) return -1;
            }
            return n;
        }
        int n = int(::recv(fd, static_cast<char*>(buf), int(len), 0));
        again = n < 0 && wasTransientSocketError();
        return n;
    }

    bool readExact(void* dst, size_t len, const std::atomic<bool>& stopFlag) {
        auto* p = static_cast<uint8_t*>(dst);
        size_t got = 0;
        auto last = std::chrono::steady_clock::now();
        while (got < len && !stopFlag.load(std::memory_order_relaxed)) {
            const int r = readBytes(p + got, len - got);
            if (r > 0) {
                got += size_t(r);
                last = std::chrono::steady_clock::now();
            } else if (r == 0) {
                return false;
            } else {
                if (again && std::chrono::steady_clock::now() - last < std::chrono::seconds(15)
                    && (!onIdle || onIdle())) continue;
                return false;
            }
        }
        return got == len;
    }

    bool writeAll(const void* src, size_t len) {
        const auto* p = static_cast<const uint8_t*>(src);
        size_t sent = 0;
        while (sent < len) {
            const int w = (tls && ssl) ? SSL_write(ssl, p + sent, int(len - sent))
                                       : int(::send(fd, reinterpret_cast<const char*>(p + sent), int(len - sent), kSendFlags));
            if (w <= 0) return false;
            sent += size_t(w);
        }
        return true;
    }
};

namespace {

std::string base64Encode(const uint8_t* data, size_t len) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTbl[(v >> 18) & 63]);
        out.push_back(kTbl[(v >> 12) & 63]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 63] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 63] : '=');
    }
    return out;
}

bool connectBounded(SocketFd fd, addrinfo* addr, const std::atomic<bool>& stop) {
#ifdef _WIN32
    u_long mode = 1;
    if (ioctlsocket(fd, FIONBIO, &mode)) return false;
#else
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK)) return false;
#endif
    if (::connect(fd, addr->ai_addr, int(addr->ai_addrlen)) != 0) {
#ifdef _WIN32
        if (WSAGetLastError() != WSAEWOULDBLOCK) return false;
        WSAPOLLFD pfd{fd, POLLWRNORM, 0};
#else
        if (errno != EINPROGRESS) return false;
        pollfd pfd{fd, POLLOUT, 0};
#endif
        int ready = 0;
        for (int i = 0; i < 50 && !stop.load() && !ready; ++i) {
#ifdef _WIN32
            ready = WSAPoll(&pfd, 1, 100);
#else
            ready = poll(&pfd, 1, 100);
#endif
        }
        int error = 0;
#ifdef _WIN32
        int size = sizeof(error);
#else
        socklen_t size = sizeof(error);
#endif
        if (ready <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) || error)
            return false;
    }
#ifdef _WIN32
    mode = 0;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    return fcntl(fd, F_SETFL, flags) == 0;
#endif
}

SocketFd connectTcp(const std::string& host, int port, const std::atomic<bool>& stop) {
    constexpr int timeoutSec = 5;
    ensureWinsockInit();
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    const std::string portStr = std::to_string(port);
    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
        return kInvalidSocket;
    }

    SocketFd fd = kInvalidSocket;
    for (auto* p = res; p && !stop.load(); p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd == kInvalidSocket) continue;
#ifdef __APPLE__
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        setSocketTimeoutMs(fd, SO_RCVTIMEO, timeoutSec * 1000);
        setSocketTimeoutMs(fd, SO_SNDTIMEO, timeoutSec * 1000);
        if (connectBounded(fd, p, stop)) {
            break;
        }
        closeSocketFd(fd);
        fd = kInvalidSocket;
    }
    freeaddrinfo(res);
    return fd;
}

} // namespace

NetIqSource::NetIqSource(NetIqConfig cfg) : cfg_(std::move(cfg)) {
    centerHz_.store(cfg_.centerHz, std::memory_order_relaxed);
    rtlGainTenths_.store(cfg_.rtlTcpGainTenths, std::memory_order_relaxed);
    if (cfg_.protocol == NetProtocol::KiwiSdr) sampleRate_.store(12000.0, std::memory_order_relaxed);
    else if (cfg_.protocol == NetProtocol::RtlTcp) sampleRate_.store(cfg_.rtlTcpSampleRate, std::memory_order_relaxed);
    else sampleRate_.store(48000.0, std::memory_order_relaxed);
}

NetIqSource::~NetIqSource() {
    stop();
}

const char* NetIqSource::name() const {
    switch (cfg_.protocol) {
        case NetProtocol::UberSdr: return "Net: UberSDR WS";
        case NetProtocol::KiwiSdr: return "Net: KiwiSDR WS";
        case NetProtocol::RtlTcp: return "Net: rtl_tcp";
    }
    return "Network IQ";
}

void NetIqSource::setStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(statusMtx_);
    status_ = s;
}

std::string NetIqSource::statusText() const {
    std::lock_guard<std::mutex> lk(statusMtx_);
    return status_;
}

bool NetIqSource::start(IqCallback cb) {
    stop();
    cb_ = std::move(cb);
    stopRequested_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_relaxed);
    setStatus("Connecting to " + cfg_.host + ":" + std::to_string(cfg_.port) + "...");
    worker_ = std::thread(&NetIqSource::runLoop, this);
    return true;
}

void NetIqSource::stop() {
    stopRequested_.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(txMtx_);
        if (activeConn_ && activeConn_->fd != kInvalidSocket) {
            ::shutdown(activeConn_->fd, kShutBoth);
        }
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false, std::memory_order_relaxed);
    setStatus("Disconnected");
}

bool NetIqSource::sendRtlTcpCmdLocked(SocketConn& conn, uint8_t cmd, uint32_t param) {
    uint8_t pkt[5];
    pkt[0] = cmd;
    const uint32_t be = htonl(param);
    std::memcpy(pkt + 1, &be, 4);
    return conn.writeAll(pkt, sizeof(pkt));
}

bool NetIqSource::sendRtlTcpCmd(SocketConn& conn, uint8_t cmd, uint32_t param) {
    std::lock_guard<std::mutex> lk(txMtx_);
    return sendRtlTcpCmdLocked(conn, cmd, param);
}

bool NetIqSource::sendWsFrame(SocketConn& conn, uint8_t opcode, const std::string& text) {
    std::vector<uint8_t> frame;
    frame.reserve(text.size() + 10);
    frame.push_back(0x80 | opcode);
    const size_t n = text.size();
    if (n < 126) {
        frame.push_back(uint8_t(0x80 | n));
    } else if (n < 65536) {
        frame.push_back(0x80 | 126);
        frame.push_back(uint8_t((n >> 8) & 0xFF));
        frame.push_back(uint8_t(n & 0xFF));
    } else {
        return false;
    }
    uint8_t mask[4]{};
    if (RAND_bytes(mask, 4) != 1) return false;
    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < n; ++i) {
        frame.push_back(uint8_t(text[i]) ^ mask[i & 3]);
    }
    return conn.writeAll(frame.data(), frame.size());
}

bool NetIqSource::sendWsText(SocketConn& conn, const std::string& text) {
    return sendWsFrame(conn, 1, text);
}

bool NetIqSource::sendFrequency(SocketConn& conn, double hz) {
    if (cfg_.protocol == NetProtocol::RtlTcp) {
        return sendRtlTcpCmdLocked(conn, 0x01, uint32_t(hz));
    }
    if (cfg_.protocol == NetProtocol::KiwiSdr) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "SET mod=iq low_cut=-6000 high_cut=6000 freq=%.3f", hz / 1000.0);
        return sendWsText(conn, buf);
    }
    if (cfg_.protocol == NetProtocol::UberSdr) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "{\"type\":\"tune\",\"frequency\":%lld,\"mode\":\"iq48\"}", static_cast<long long>(std::llround(hz)));
        return sendWsText(conn, buf);
    }
    return true;
}

bool NetIqSource::setFrequency(double hz) {
    centerHz_.store(hz, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(txMtx_);
    // Only the worker may access the WebSocket's SSL object.
    if (cfg_.protocol != NetProtocol::RtlTcp || !activeConn_ || !protocolReady_) return true;
    return sendFrequency(*activeConn_, hz);
}

bool NetIqSource::setGain(double gainDb) {
    const int tenths = int(std::llround(gainDb * 10.0));
    rtlGainTenths_.store(tenths, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(txMtx_);
    if (activeConn_ && protocolReady_ && cfg_.protocol == NetProtocol::RtlTcp) {
        return sendRtlTcpCmdLocked(*activeConn_, 0x04, uint32_t(tenths));
    }
    return true;
}

void NetIqSource::runLoop() {
#ifndef _WIN32
    // OpenSSL writes do not use MSG_NOSIGNAL.
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
#endif
    int delay = 1;
    while (!stopRequested_.load()) {
        retryable_ = true;
        setStatus("Connecting to " + cfg_.host + ":" + std::to_string(cfg_.port));
        const auto started = std::chrono::steady_clock::now();
        runSession();
        if (stopRequested_.load() || !cfg_.autoReconnect || !retryable_) break;
        if (std::chrono::steady_clock::now() - started > std::chrono::seconds(30)) delay = 1;
        setStatus(statusText() + " (retry in " + std::to_string(delay) + "s)");
        for (int i = 0; i < 10 * delay && !stopRequested_.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        delay = std::min(30, delay * 2);
    }
    running_.store(false);
}

void NetIqSource::runSession() {
    if (cfg_.host.empty() || cfg_.port < 1 || cfg_.port > 65535 ||
        cfg_.host.find_first_of(" \r\n\t") != std::string::npos ||
        cfg_.path.find_first_of(" \r\n\t") != std::string::npos) {
        retryable_ = false;
        setStatus("Invalid host, path or port");
        return;
    }
    SocketConn conn;
    conn.fd = connectTcp(cfg_.host, cfg_.port, stopRequested_);
    if (conn.fd == kInvalidSocket) {
        setStatus("TCP connect failed: " + cfg_.host + ":" + std::to_string(cfg_.port));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(txMtx_);
        activeConn_ = &conn;
        protocolReady_ = false;
    }
    auto receive = [&] {
        if (stopRequested_.load()) return;
        if (cfg_.protocol != NetProtocol::RtlTcp && cfg_.useTls) {
            conn.sslCtx = SSL_CTX_new(TLS_client_method());
            if (!conn.sslCtx) {
                setStatus("OpenSSL context creation failed");
                return;
            }
            SSL_CTX_set_verify(conn.sslCtx, SSL_VERIFY_PEER, nullptr);
            bool roots = SSL_CTX_set_default_verify_paths(conn.sslCtx) == 1;
#if defined(_WIN32) && OPENSSL_VERSION_NUMBER >= 0x30200000L
            roots |= SSL_CTX_load_verify_store(conn.sslCtx, "org.openssl.winstore:") == 1;
#endif
            conn.ssl = SSL_new(conn.sslCtx);
            unsigned char addr[16];
            bool ip = inet_pton(AF_INET, cfg_.host.c_str(), addr) == 1 ||
                      inet_pton(AF_INET6, cfg_.host.c_str(), addr) == 1;
            if (!roots || !conn.ssl ||
                (ip ? X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(conn.ssl), cfg_.host.c_str()) != 1
                    : SSL_set_tlsext_host_name(conn.ssl, cfg_.host.c_str()) != 1 ||
                      X509_VERIFY_PARAM_set1_host(SSL_get0_param(conn.ssl), cfg_.host.c_str(), 0) != 1) ||
                SSL_set_fd(conn.ssl, static_cast<int>(conn.fd)) != 1) {
                retryable_ = false;
                setStatus("TLS verification setup failed");
                return;
            }
            if (SSL_connect(conn.ssl) != 1) {
                const long result = SSL_get_verify_result(conn.ssl);
                retryable_ = result == X509_V_OK;
                setStatus("TLS handshake failed for " + cfg_.host +
                          (retryable_ ? "" : std::string(": ") + X509_verify_cert_error_string(result)));
                return;
            }
            conn.tls = true;
        }
        setSocketTimeoutMs(conn.fd, SO_RCVTIMEO, 1000);
        if (cfg_.protocol == NetProtocol::RtlTcp) runRtlTcp(conn);
        else runWebSocket(conn);
    };
    receive();
    {
        std::lock_guard<std::mutex> lk(txMtx_);
        protocolReady_ = false;
        activeConn_ = nullptr;
    }
    conn.closeConn();
    if (statusText().rfind("Streaming", 0) == 0) {
        setStatus("Stream closed");
    }
}

void NetIqSource::runRtlTcp(SocketConn& conn) {
    uint8_t hdr[12]{};
    if (!conn.readExact(hdr, sizeof(hdr), stopRequested_) || std::memcmp(hdr, "RTL0", 4) != 0) {
        setStatus("rtl_tcp handshake failed (missing RTL0 header)");
        return;
    }
    const double sr = cfg_.rtlTcpSampleRate;
    const double initHz = centerHz_.load(std::memory_order_relaxed);
    const int initGain = rtlGainTenths_.load(std::memory_order_relaxed);
    sampleRate_.store(sr, std::memory_order_relaxed);
    if (!sendRtlTcpCmd(conn, 0x02, uint32_t(sr)) ||
        !sendRtlTcpCmd(conn, 0x09, uint32_t(cfg_.rtlTcpDirectSampling)) ||
        !sendRtlTcpCmd(conn, 0x01, uint32_t(initHz)) ||
        !sendRtlTcpCmd(conn, 0x03, 1) ||
        !sendRtlTcpCmd(conn, 0x04, uint32_t(initGain))) {
        setStatus("rtl_tcp setup failed");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(txMtx_);
        protocolReady_ = true;
        const double curHz = centerHz_.load(std::memory_order_relaxed);
        if (std::abs(curHz - initHz) > 0.5) {
            sendFrequency(conn, curHz);
        }
        const int curGain = rtlGainTenths_.load(std::memory_order_relaxed);
        if (curGain != initGain) {
            sendRtlTcpCmdLocked(conn, 0x04, uint32_t(curGain));
        }
    }

    setStatus("Streaming rtl_tcp " + cfg_.host + ":" + std::to_string(cfg_.port));
    std::vector<uint8_t> raw(16384);
    std::vector<std::complex<float>> iq(8192);
    constexpr float inv = 1.0f / 127.5f;

    size_t pending = 0;
    int timeouts = 0;
    while (!stopRequested_.load(std::memory_order_relaxed)) {
        const int r = conn.readBytes(raw.data() + pending, raw.size() - pending);
        if (r > 0) {
            timeouts = 0;
            const size_t bytes = pending + size_t(r);
            const size_t n = bytes / 2;
            for (size_t i = 0; i < n; ++i) {
                iq[i] = {(float(raw[2 * i]) - 127.5f) * inv, (float(raw[2 * i + 1]) - 127.5f) * inv};
            }
            pending = bytes % 2;
            if (pending) raw[0] = raw[bytes - 1];
            if (cb_ && n > 0) cb_(iq.data(), n, sr);
        } else if (r == 0) {
            break;
        } else if (!conn.again || ++timeouts >= 15) {
            break;
        }
    }
}

void NetIqSource::runWebSocket(SocketConn& conn) {
    uint8_t nonce[16]{};
    if (RAND_bytes(nonce, sizeof(nonce)) != 1) { setStatus("WebSocket nonce failed"); return; }
    const std::string wsKey = base64Encode(nonce, sizeof(nonce));

    const double initHz = centerHz_.load(std::memory_order_relaxed);
    std::string reqPath = cfg_.path.empty() ? "/" : cfg_.path;
    if (reqPath[0] != '/') reqPath = "/" + reqPath;
    if (cfg_.protocol == NetProtocol::KiwiSdr && (reqPath == "/" || reqPath == "/ws" || reqPath == "/SND")) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
        reqPath = "/" + std::to_string(ms) + "/SND";
    } else if (cfg_.protocol == NetProtocol::UberSdr && reqPath.find('?') == std::string::npos) {
        reqPath += "?frequency=" + std::to_string(static_cast<long long>(std::llround(initHz))) + "&mode=iq48";
    }

    std::ostringstream oss;
    oss << "GET " << reqPath << " HTTP/1.1\r\n"
        << "Host: " << (cfg_.host.find(':') == std::string::npos ? cfg_.host : "[" + cfg_.host + "]") << ":" << cfg_.port << "\r\n"
        << "Upgrade: websocket\r\n"
        << "Connection: Upgrade\r\n"
        << "Sec-WebSocket-Key: " << wsKey << "\r\n"
        << "Sec-WebSocket-Version: 13\r\n\r\n";
    const std::string req = oss.str();
    if (!conn.writeAll(req.data(), req.size())) {
        setStatus("WebSocket upgrade write failed");
        return;
    }

    // Read HTTP response headers up to \r\n\r\n
    std::string hdrBuf;
    char ch = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (hdrBuf.size() < 8192 && std::chrono::steady_clock::now() < deadline) {
        if (!conn.readExact(&ch, 1, stopRequested_)) break;
        hdrBuf.push_back(ch);
        if (hdrBuf.size() >= 4 && hdrBuf.compare(hdrBuf.size() - 4, 4, "\r\n\r\n") == 0) break;
    }
    std::istringstream headers(hdrBuf);
    std::string line, version, code;
    std::getline(headers, line);
    std::istringstream(line) >> version >> code;
    if (version != "HTTP/1.1" || code != "101" || hdrBuf.find("\r\n\r\n") == std::string::npos) {
        retryable_ = code.empty() || code[0] != '4';
        setStatus("WebSocket upgrade failed: " + code);
        return;
    }
    auto lower = [](std::string s) {
        for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    auto trim = [](const std::string& s) {
        auto first = s.find_first_not_of(" \t\r");
        if (first == std::string::npos) return std::string();
        return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
    };
    bool upgrade = false, connection = false;
    std::string accept;
    while (std::getline(headers, line) && line != "\r") {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = lower(line.substr(0, colon));
        const std::string value = trim(line.substr(colon + 1));
        if (key == "sec-websocket-accept") accept = value;
        if (key == "upgrade" && lower(value) == "websocket") upgrade = true;
        if (key == "connection") {
            std::istringstream tokens(value);
            std::string token;
            while (std::getline(tokens, token, ',')) connection |= lower(trim(token)) == "upgrade";
        }
    }
    const std::string challenge = wsKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (!upgrade || !connection ||
        EVP_Digest(challenge.data(), challenge.size(), digest, &size, EVP_sha1(), nullptr) != 1 ||
        accept != base64Encode(digest, size)) {
        retryable_ = false;
        setStatus("Invalid WebSocket upgrade response");
        return;
    }

    const bool kiwi = cfg_.protocol == NetProtocol::KiwiSdr;
    sampleRate_.store(kiwi ? 12000 : 48000);
    bool ready = !kiwi;
    double tuned = initHz;
    if (kiwi && !sendWsText(conn, "SET auth t=kiwi p=#")) {
        setStatus("KiwiSDR authentication write failed");
        return;
    }
    const std::string streaming = std::string("Streaming ") + name() + " (" + cfg_.host + ")";
    setStatus(ready ? streaming : "Waiting for KiwiSDR sample rate");
    auto lastKeepalive = std::chrono::steady_clock::now();
    const auto negotiateUntil = lastKeepalive + std::chrono::seconds(15);
    // Both tune requests and reads use the worker thread, including on WSS.
    conn.onIdle = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (kiwi && now - lastKeepalive >= std::chrono::seconds(4)) {
            if (!sendWsText(conn, "SET keepalive")) return false;
            lastKeepalive = now;
        }
        if (!ready && now >= negotiateUntil) {
            setStatus("KiwiSDR negotiation timed out");
            return false;
        }
        const double hz = centerHz_.load();
        if (ready && std::abs(tuned - hz) > 0.5) {
            if (!sendFrequency(conn, hz)) return false;
            tuned = hz;
        }
        return true;
    };
    std::vector<uint8_t> message;
    std::vector<std::complex<float>> iq;
    uint8_t type = 0;
    constexpr size_t limit = 8 * 1024 * 1024;
    while (!stopRequested_.load() && conn.onIdle()) {
        uint8_t header[2]{};
        if (!conn.readExact(header, 2, stopRequested_)) break;
        const bool fin = (header[0] & 0x80) != 0;
        const uint8_t opcode = header[0] & 15;
        const bool control = opcode >= 8;
        uint64_t length = header[1] & 127;
        if ((header[0] & 0x70) || (header[1] & 0x80) ||
            (control && (!fin || length > 125 || opcode > 10)) ||
            (!control && (opcode > 2 || ((opcode == 0) != (type != 0))))) {
            setStatus("Invalid WebSocket frame");
            return;
        }
        if (length >= 126) {
            uint8_t ext[8]{};
            const size_t count = length == 126 ? 2 : 8;
            if (!conn.readExact(ext, count, stopRequested_)) break;
            length = 0;
            for (size_t i = 0; i < count; ++i) length = (length << 8) | ext[i];
        }
        if (control) {
            std::string payload(size_t(length), '\0');
            if (!conn.readExact(payload.data(), payload.size(), stopRequested_)) break;
            if (opcode == 8) {
                sendWsFrame(conn, 8, payload);
                setStatus("WebSocket closed by server");
                break;
            }
            if (opcode == 9 && !sendWsFrame(conn, 10, payload)) break;
            continue;
        }
        if (length > limit - message.size()) {
            setStatus("WebSocket message too large");
            return;
        }
        if (opcode) type = opcode;
        const auto pos = message.size();
        message.resize(pos + size_t(length));
        if (length && !conn.readExact(message.data() + pos, size_t(length), stopRequested_)) break;
        if (!fin) continue;

        const bool isMsg = message.size() >= 3 && std::memcmp(message.data(), "MSG", 3) == 0;
        if (kiwi && (type == 1 || isMsg)) {
            // MSG has a single delimiter after its three-byte tag.
            const size_t skip = isMsg ? std::min<size_t>(4, message.size()) : 0;
            std::istringstream fields(std::string(message.begin() + skip, message.end()));
            std::string field;
            while (fields >> field) {
                const auto eq = field.find('=');
                const std::string key = field.substr(0, eq);
                const std::string value = eq == std::string::npos ? "" : field.substr(eq + 1);
                if (key == "too_busy" || (key == "badp" && value != "0") || key == "down") {
                    retryable_ = key != "badp";
                    setStatus("KiwiSDR: " + key + "=" + value.substr(0, 64));
                    return;
                }
                const double rate = std::strtod(value.c_str(), nullptr);
                if (!(rate >= 8000 && rate <= 48000)) continue;
                if (key == "audio_rate") {
                    if (!sendWsText(conn, "SET AR OK in=" + std::to_string(int(rate)) + " out=48000")) return;
                } else if (key == "sample_rate") {
                    sampleRate_.store(rate);
                    if (!ready) {
                        tuned = centerHz_.load();
                        if (!sendFrequency(conn, tuned) ||
                            !sendWsText(conn, "SET compression=0") ||
                            !sendWsText(conn, "SET agc=0 hang=0 thresh=-100 slope=6 decay=1000 manGain=100") ||
                            !sendWsText(conn, "SET squelch=0 max=0") ||
                            !sendWsText(conn, "SET keepalive")) {
                            setStatus("KiwiSDR setup failed");
                            return;
                        }
                        ready = true;
                        setStatus(streaming);
                    }
                }
            }
        } else if (ready && type == 2 && !message.empty()) {
            // Kiwi IQ carries a 10-byte SND header plus a 10-byte GPS timestamp.
            const size_t offset = kiwi ? 20 : 0;
            if (kiwi && (message.size() < 3 || std::memcmp(message.data(), "SND", 3))) {
                // Other Kiwi control channels do not carry samples.
            } else if (message.size() < offset || (message.size() - offset) % 4) {
                setStatus("Invalid network IQ frame length");
                return;
            } else {
                iq.resize((message.size() - offset) / 4);
                auto component = [kiwi](const uint8_t* p) {
                    const int value = kiwi ? p[0] * 256 + p[1] : p[1] * 256 + p[0];
                    return float(value < 32768 ? value : value - 65536) / 32768.0f;
                };
                for (size_t i = 0; i < iq.size(); ++i) {
                    const auto* p = message.data() + offset + 4 * i;
                    iq[i] = {component(p), component(p + 2)};
                }
                if (cb_ && !iq.empty()) cb_(iq.data(), iq.size(), sampleRate());
            }
        }
        type = 0;
        message.clear();
    }
    conn.onIdle = {};
    if (!ready && statusText().find("Waiting") == 0) setStatus("KiwiSDR negotiation failed");
}

} // namespace player
