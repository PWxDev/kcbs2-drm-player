#pragma once

#include "iq_source.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace player {

class NetIqSource : public IqSource {
public:
    explicit NetIqSource(NetIqConfig cfg);
    ~NetIqSource() override;

    const char* name() const override;
    bool start(IqCallback cb) override;
    void stop() override;

    bool setFrequency(double hz) override;
    bool setGain(double gainDb) override;

    double sampleRate() const override { return sampleRate_.load(std::memory_order_relaxed); }
    double frequency() const override { return centerHz_.load(std::memory_order_relaxed); }
    bool isRunning() const override { return running_.load(std::memory_order_relaxed); }
    std::string statusText() const override;

private:
    struct SocketConn;

    void runLoop();
    void runSession();
    void runRtlTcp(SocketConn& conn);
    void runWebSocket(SocketConn& conn);
    bool sendWsText(SocketConn& conn, const std::string& text);
    bool sendWsFrame(SocketConn& conn, uint8_t opcode, const std::string& text);
    bool sendRtlTcpCmd(SocketConn& conn, uint8_t cmd, uint32_t param);
    bool sendRtlTcpCmdLocked(SocketConn& conn, uint8_t cmd, uint32_t param);
    bool sendFrequency(SocketConn& conn, double hz);
    void setStatus(const std::string& s);

    NetIqConfig cfg_;
    IqCallback cb_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<double> sampleRate_{48000.0};
    std::atomic<double> centerHz_{3205000.0};
    std::atomic<int> rtlGainTenths_{320};

    std::mutex txMtx_;
    SocketConn* activeConn_ = nullptr;
    bool protocolReady_ = false;
    bool retryable_ = true;
    std::thread worker_;
    mutable std::mutex statusMtx_;
    std::string status_{"Idle"};
};

} // namespace player
