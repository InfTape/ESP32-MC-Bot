#pragma once
// tcp_socket.hpp ── 带预读缓冲与可选发送序号追踪的 POSIX/lwIP TCP 封装

#include <cstddef>
#include <cstdint>
#include <string>

#include "protocol/mc_wire.hpp"

namespace mc {

class TcpSocket {
public:
    TcpSocket() = default;
    ~TcpSocket();
    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    /// 阻塞连接到 host:port
    void Connect(const std::string& host, std::uint16_t port);

    /// 发送全部字节（循环直到完成）
    void SendAll(const Bytes& bytes);
    bool WaitReadable(int timeout_us = 25000);

    int Fd() const { return socket_; }
    void EnableSendSequenceTracking(std::uint32_t initial_sequence,
                                    void (*on_before_close)() = nullptr);
    std::uint32_t NextSendSequence() const { return next_send_sequence_; }

    /// 接收 1 字节；running=false 时提前返回 false
    bool ReceiveByte(std::uint8_t& byte, const volatile bool& running);

    /// 精确接收 length 字节；running=false 时抛出 runtime_error
    void ReceiveExact(Bytes& output, std::size_t length, const volatile bool& running,
                      void (*on_idle)(void*) = nullptr, void* ctx = nullptr);

    /// 精确读取并丢弃 length 字节（堆装不下的超大帧，保连接不崩）
    void DiscardExact(std::size_t length, const volatile bool& running);

    /// 双向掐断连接（线程安全，可从其他任务调用）：令阻塞 recv 立刻返回 0
    void Shutdown();

private:
    static bool IsTimeout();
    void Close();

    static constexpr std::size_t kRxBufferSize = 8192;

    int           socket_ = -1;
    Bytes         rx_buf_;
    std::size_t   rx_pos_ = 0;
    std::size_t   rx_len_ = 0;
    std::uint32_t next_send_sequence_ = 0;
    bool          track_sequence_ = false;
    void          (*on_before_close_)() = nullptr;
};

} // namespace mc
