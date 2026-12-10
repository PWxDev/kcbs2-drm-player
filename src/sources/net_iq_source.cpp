#include "net_iq_source.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <openssl/rand.h>
#include <openssl/ssl.h>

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
        if (tls && ssl) return SSL_read(ssl, buf, int(len));
        if (fd != kInvalidSocket) return int(::recv(fd, static_cast<char*>(buf), int(len), 0));
        return -1;
    }

    bool readExact(void* dst, size_t len, const std::atomic<bool>& stopFlag) {
        auto* p = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < len && !stopFlag.load(std::memory_order_relaxed)) {
            const int r = readBytes(p + got, len - got);
            if (r > 0) {
                got += size_t(r);
            } else if (r == 0) {
                return false;
            } else {
                if (wasTransientSocketError()) continue;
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

SocketFd connectTcp(const std::string& host, int port, int timeoutSec = 5) {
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
    for (auto* p = res; p; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd == kInvalidSocket) continue;
#ifdef __APPLE__
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        setSocketTimeoutMs(fd, SO_RCVTIMEO, timeoutSec * 1000);
        setSocketTimeoutMs(fd, SO_SNDTIMEO, timeoutSec * 1000);
        if (::connect(fd, p->ai_addr, int(p->ai_addrlen)) == 0) {
            setSocketTimeoutMs(fd, SO_RCVTIMEO, 1000);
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

bool NetIqSource::sendWsTextLocked(SocketConn& conn, const std::string& text) {
    std::vector<uint8_t> frame;
    frame.reserve(text.size() + 10);
    frame.push_back(0x81); // FIN + Text opcode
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
    RAND_bytes(mask, 4);
    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < n; ++i) {
        frame.push_back(uint8_t(text[i]) ^ mask[i & 3]);
    }
    return conn.writeAll(frame.data(), frame.size());
}

bool NetIqSource::sendWsText(SocketConn& conn, const std::string& text) {
    std::lock_guard<std::mutex> lk(txMtx_);
    return sendWsTextLocked(conn, text);
}

bool NetIqSource::sendFrequencyLocked(SocketConn& conn, double hz) {
    if (cfg_.protocol == NetProtocol::RtlTcp) {
        return sendRtlTcpCmdLocked(conn, 0x01, uint32_t(hz));
    }
    if (cfg_.protocol == NetProtocol::KiwiSdr) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "SET mod=iq low_cut=-6000 high_cut=6000 freq=%.3f", hz / 1000.0);
        return sendWsTextLocked(conn, buf);
    }
    if (cfg_.protocol == NetProtocol::UberSdr) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "{\"type\":\"tune\",\"frequency\":%lld,\"mode\":\"iq48\"}", static_cast<long long>(std::llround(hz)));
        return sendWsTextLocked(conn, buf);
    }
    return true;
}

bool NetIqSource::setFrequency(double hz) {
    centerHz_.store(hz, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(txMtx_);
    if (!activeConn_ || !protocolReady_) return true;
    return sendFrequencyLocked(*activeConn_, hz);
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
    SocketConn conn;
    conn.fd = connectTcp(cfg_.host, cfg_.port);
    if (conn.fd == kInvalidSocket) {
        setStatus("TCP connect failed: " + cfg_.host + ":" + std::to_string(cfg_.port));
        running_.store(false, std::memory_order_relaxed);
        return;
    }

    if (cfg_.protocol != NetProtocol::RtlTcp && cfg_.useTls) {
        conn.sslCtx = SSL_CTX_new(TLS_client_method());
        if (!conn.sslCtx) {
            conn.closeConn();
            setStatus("OpenSSL context creation failed");
            running_.store(false, std::memory_order_relaxed);
            return;
        }
        conn.ssl = SSL_new(conn.sslCtx);
        SSL_set_tlsext_host_name(conn.ssl, cfg_.host.c_str());
        SSL_set_fd(conn.ssl, static_cast<int>(conn.fd));
        if (SSL_connect(conn.ssl) != 1) {
            conn.closeConn();
            setStatus("TLS handshake failed for " + cfg_.host);
            running_.store(false, std::memory_order_relaxed);
            return;
        }
        conn.tls = true;
    }

    {
        std::lock_guard<std::mutex> lk(txMtx_);
        activeConn_ = &conn;
        protocolReady_ = false;
    }

    if (cfg_.protocol == NetProtocol::RtlTcp) {
        runRtlTcp(conn);
    } else {
        runWebSocket(conn);
    }

    {
        std::lock_guard<std::mutex> lk(txMtx_);
        protocolReady_ = false;
        activeConn_ = nullptr;
    }
    conn.closeConn();
    running_.store(false, std::memory_order_relaxed);
    if (!stopRequested_.load(std::memory_order_relaxed) && statusText().find("failed") == std::string::npos) {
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
    sendRtlTcpCmd(conn, 0x02, uint32_t(sr));
    sendRtlTcpCmd(conn, 0x09, uint32_t(cfg_.rtlTcpDirectSampling));
    sendRtlTcpCmd(conn, 0x01, uint32_t(initHz));
    sendRtlTcpCmd(conn, 0x03, 1); // manual gain
    sendRtlTcpCmd(conn, 0x04, uint32_t(initGain));
    {
        std::lock_guard<std::mutex> lk(txMtx_);
        protocolReady_ = true;
        const double curHz = centerHz_.load(std::memory_order_relaxed);
        if (std::abs(curHz - initHz) > 0.5) {
            sendFrequencyLocked(conn, curHz);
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

    while (!stopRequested_.load(std::memory_order_relaxed)) {
        const int r = conn.readBytes(raw.data(), raw.size());
        if (r > 0) {
            const size_t n = size_t(r) / 2;
            for (size_t i = 0; i < n; ++i) {
                iq[i] = {(float(raw[2 * i]) - 127.5f) * inv, (float(raw[2 * i + 1]) - 127.5f) * inv};
            }
            if (cb_ && n > 0) cb_(iq.data(), n, sr);
        } else if (r == 0) {
            break;
        } else if (!wasTransientSocketError()) {
            break;
        }
    }
}

void NetIqSource::runWebSocket(SocketConn& conn) {
    uint8_t nonce[16]{};
    RAND_bytes(nonce, sizeof(nonce));
    const std::string wsKey = base64Encode(nonce, sizeof(nonce));

    const double initHz = centerHz_.load(std::memory_order_relaxed);
    std::string reqPath = cfg_.path.empty() ? "/" : cfg_.path;
    if (reqPath[0] != '/') reqPath = "/" + reqPath;
    if (cfg_.protocol == NetProtocol::KiwiSdr && reqPath.find("/SND") == std::string::npos) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
        reqPath = "/" + std::to_string(ms) + "/SND";
    } else if (cfg_.protocol == NetProtocol::UberSdr && reqPath.find('?') == std::string::npos) {
        reqPath += "?frequency=" + std::to_string(static_cast<long long>(std::llround(initHz))) + "&mode=iq48";
    }

    std::ostringstream oss;
    oss << "GET " << reqPath << " HTTP/1.1\r\n"
        << "Host: " << cfg_.host << ":" << cfg_.port << "\r\n"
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
    while (hdrBuf.size() < 8192 && !stopRequested_.load(std::memory_order_relaxed)) {
        const int r = conn.readBytes(&ch, 1);
        if (r <= 0) {
            if (r < 0 && wasTransientSocketError()) continue;
            setStatus("WebSocket upgrade read failed");
            return;
        }
        hdrBuf.push_back(ch);
        if (hdrBuf.size() >= 4 && hdrBuf.compare(hdrBuf.size() - 4, 4, "\r\n\r\n") == 0) {
            break;
        }
    }
    if (hdrBuf.find("101") == std::string::npos) {
        setStatus("WebSocket rejected by server (" + cfg_.host + ")");
        return;
    }

    if (cfg_.protocol == NetProtocol::KiwiSdr) {
        sendWsText(conn, "SET auth t=kiwi p=#");
        char tuneBuf[160];
        std::snprintf(tuneBuf, sizeof(tuneBuf),
                      "SET mod=iq low_cut=-6000 high_cut=6000 freq=%.3f",
                      initHz / 1000.0);
        sendWsText(conn, tuneBuf);
        sendWsText(conn, "SET AR OK in=12000 out=48000");
        sendWsText(conn, "SET compression=0");
        sendWsText(conn, "SET agc=0 man=100");
        sampleRate_.store(12000.0, std::memory_order_relaxed);
    } else {
        sampleRate_.store(48000.0, std::memory_order_relaxed);
    }
    {
        std::lock_guard<std::mutex> lk(txMtx_);
        protocolReady_ = true;
        const double curHz = centerHz_.load(std::memory_order_relaxed);
        if (std::abs(curHz - initHz) > 0.5) {
            sendFrequencyLocked(conn, curHz);
        }
    }

    setStatus(std::string("Streaming ") + name() + " (" + cfg_.host + ":" + std::to_string(cfg_.port) + ")");

    auto lastKeepalive = std::chrono::steady_clock::now();
    std::vector<uint8_t> msgAccum;
    uint8_t msgOpcode = 0;
    std::vector<std::complex<float>> iqOut;

    while (!stopRequested_.load(std::memory_order_relaxed)) {
        if (cfg_.protocol == NetProtocol::KiwiSdr) {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastKeepalive > std::chrono::seconds(4)) {
                sendWsText(conn, "SET keepalive");
                lastKeepalive = now;
            }
        }

        uint8_t b[2]{};
        if (!conn.readExact(b, 2, stopRequested_)) break;
        const bool fin = (b[0] & 0x80) != 0;
        const uint8_t opcode = b[0] & 0x0F;
        const bool masked = (b[1] & 0x80) != 0;
        uint64_t plen = b[1] & 0x7F;
        if (plen == 126) {
            uint8_t ext[2]{};
            if (!conn.readExact(ext, 2, stopRequested_)) break;
            plen = (uint64_t(ext[0]) << 8) | ext[1];
        } else if (plen == 127) {
            uint8_t ext[8]{};
            if (!conn.readExact(ext, 8, stopRequested_)) break;
            plen = 0;
            for (int i = 0; i < 8; ++i) plen = (plen << 8) | ext[i];
        }
        uint8_t maskKey[4]{};
        if (masked && !conn.readExact(maskKey, 4, stopRequested_)) break;
        if (plen > 8u * 1024u * 1024u) break;

        std::vector<uint8_t> payload(static_cast<size_t>(plen), 0);
        if (plen > 0 && !conn.readExact(payload.data(), size_t(plen), stopRequested_)) break;
        if (masked) {
            for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= maskKey[i & 3];
        }

        if (opcode == 0x08) {
            break; // Close
        } else if (opcode == 0x09) {
            // Reply PONG
            std::vector<uint8_t> pong{0x8A, uint8_t(0x80 | std::min<size_t>(payload.size(), 125)), 0, 0, 0, 0};
            const size_t pn = std::min<size_t>(payload.size(), 125);
            pong.insert(pong.end(), payload.begin(), payload.begin() + std::ptrdiff_t(pn));
            std::lock_guard<std::mutex> lk(txMtx_);
            conn.writeAll(pong.data(), pong.size());
            continue;
        } else if (opcode == 0x0A) {
            continue;
        }

        if (opcode != 0x00) {
            msgOpcode = opcode;
            msgAccum = std::move(payload);
        } else {
            msgAccum.insert(msgAccum.end(), payload.begin(), payload.end());
        }
        if (!fin) continue;

        if (msgOpcode == 0x01) {
            // Check KiwiSDR sample_rate announcement if sent as text
            const std::string txt(msgAccum.begin(), msgAccum.end());
            const auto srPos = txt.find("sample_rate=");
            if (srPos != std::string::npos) {
                const double sr = std::atof(txt.c_str() + srPos + 12);
                if (sr >= 8000.0 && sr <= 48000.0) {
                    sampleRate_.store(sr, std::memory_order_relaxed);
                }
            }
        } else if (msgOpcode == 0x02 && msgAccum.size() >= 4) {
            if (cfg_.protocol == NetProtocol::KiwiSdr) {
                // KiwiSDR binary packet starts with "SND" + flags(1) + seq(4) + smeter(2) = 10 bytes
                if (msgAccum.size() > 10 && std::memcmp(msgAccum.data(), "SND", 3) == 0) {
                    const uint8_t* audio = msgAccum.data() + 10;
                    const size_t n = (msgAccum.size() - 10) / 4;
                    iqOut.resize(n);
                    constexpr float inv = 1.0f / 32768.0f;
                    for (size_t i = 0; i < n; ++i) {
                        const int16_t iVal = int16_t((uint16_t(audio[4 * i]) << 8) | audio[4 * i + 1]);
                        const int16_t qVal = int16_t((uint16_t(audio[4 * i + 2]) << 8) | audio[4 * i + 3]);
                        iqOut[i] = {float(iVal) * inv, float(qVal) * inv};
                    }
                    if (cb_ && n > 0) cb_(iqOut.data(), n, sampleRate_.load(std::memory_order_relaxed));
                }
            } else {
                // UberSDR iq48 binary frame: raw interleaved little-endian int16 I/Q at 48 kHz
                const size_t n = msgAccum.size() / 4;
                iqOut.resize(n);
                constexpr float inv = 1.0f / 32768.0f;
                for (size_t i = 0; i < n; ++i) {
                    int16_t iVal = 0, qVal = 0;
                    std::memcpy(&iVal, msgAccum.data() + 4 * i, 2);
                    std::memcpy(&qVal, msgAccum.data() + 4 * i + 2, 2);
                    iqOut[i] = {float(iVal) * inv, float(qVal) * inv};
                }
                if (cb_ && n > 0) cb_(iqOut.data(), n, sampleRate_.load(std::memory_order_relaxed));
            }
        }
        msgAccum.clear();
    }
}

} // namespace player
