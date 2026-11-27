// tcp_socket.cpp ── 带预读缓冲的 POSIX/lwIP TCP socket 实现

#include "protocol/tcp_socket.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "esp_timer.h"

namespace mc {

TcpSocket::~TcpSocket() { Close(); }

void TcpSocket::EnableSendSequenceTracking(const std::uint32_t initial_sequence,
                                           void (*on_before_close)())
{
    next_send_sequence_ = initial_sequence;
    on_before_close_ = on_before_close;
    track_sequence_ = true;
}

void TcpSocket::Connect(const std::string& host, const std::uint16_t port)
{
    Close();
    rx_pos_ = 0;
    rx_len_ = 0;
    rx_buf_.resize(kRxBufferSize);

    addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* addresses = nullptr;
    const std::string port_str = std::to_string(port);
    const int gai_ret = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &addresses);
    if (gai_ret != 0)
        throw std::runtime_error("getaddrinfo failed: " + std::to_string(gai_ret));

    for (addrinfo* a = addresses; a != nullptr; a = a->ai_next) {
        socket_ = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (socket_ < 0) continue;
        if (connect(socket_, a->ai_addr, static_cast<int>(a->ai_addrlen)) == 0) break;
        Close();
    }
    freeaddrinfo(addresses);

    if (socket_ < 0)
        throw std::runtime_error("could not connect to " + host + ':' + port_str);

    int nodelay = 1;
    setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    timeval tv{};
    tv.tv_sec  = 1;
    tv.tv_usec = 0;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    timeval snd_tv{};
    snd_tv.tv_sec  = 10;
    snd_tv.tv_usec = 0;
    setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
}

void TcpSocket::SendAll(const Bytes& bytes)
{
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const std::size_t rem = bytes.size() - sent;
        const int chunk = static_cast<int>(
            rem > static_cast<std::size_t>(std::numeric_limits<int>::max())
                ? std::numeric_limits<int>::max() : rem);
        const int n = send(socket_,
                           reinterpret_cast<const char*>(bytes.data() + sent),
                           chunk, 0);
        if (n <= 0) throw std::runtime_error("socket send failed");
        sent += static_cast<std::size_t>(n);
        if (track_sequence_)
            next_send_sequence_ += static_cast<std::uint32_t>(n);
    }
}

bool TcpSocket::WaitReadable(const int timeout_us)
{
    if (rx_pos_ < rx_len_) return true;
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(socket_, &readable);
    timeval timeout{timeout_us / 1000000, timeout_us % 1000000};
    const int ready = select(socket_ + 1, &readable, nullptr, nullptr, &timeout);
    if (ready < 0 && errno != EINTR)
        throw std::runtime_error("upstream select failed");
    return ready > 0;
}

bool TcpSocket::ReceiveByte(std::uint8_t& byte, const volatile bool& running)
{
    if (rx_pos_ < rx_len_) {
        byte = rx_buf_[rx_pos_++];
        return true;
    }
    if (rx_buf_.empty()) rx_buf_.resize(kRxBufferSize);
    while (running) {
        const int n = recv(socket_, reinterpret_cast<char*>(rx_buf_.data()),
                           static_cast<int>(rx_buf_.size()), 0);
        if (n > 0) {
            rx_len_ = static_cast<std::size_t>(n);
            rx_pos_ = 1;
            byte = rx_buf_[0];
            return true;
        }
        if (n == 0) throw std::runtime_error("server closed the connection");
        if (IsTimeout()) continue;
        throw std::runtime_error("socket recv failed");
    }
    return false;
}

void TcpSocket::ReceiveExact(Bytes& output, const std::size_t length,
                             const volatile bool& running,
                             void (*on_idle)(void*), void* ctx)
{
    output.resize(length);
    std::size_t received = 0;
    if (rx_pos_ < rx_len_) {
        const std::size_t take = std::min(length, rx_len_ - rx_pos_);
        std::memcpy(output.data(), rx_buf_.data() + rx_pos_, take);
        rx_pos_ += take;
        received = take;
    }
    if (received == length) return;
    if (rx_buf_.empty()) rx_buf_.resize(kRxBufferSize);
    if (on_idle == nullptr) {
        while (received < length && running) {
            const std::size_t rem = length - received;
            if (rem >= rx_buf_.size()) {
                const int chunk = static_cast<int>(
                    rem > static_cast<std::size_t>(std::numeric_limits<int>::max())
                        ? std::numeric_limits<int>::max() : rem);
                const int n = recv(socket_,
                                   reinterpret_cast<char*>(output.data() + received),
                                   chunk, 0);
                if (n > 0) { received += static_cast<std::size_t>(n); continue; }
                if (n == 0) throw std::runtime_error("server closed the connection");
                if (IsTimeout()) continue;
                throw std::runtime_error("socket recv failed");
            }
            const int n = recv(socket_,
                               reinterpret_cast<char*>(rx_buf_.data()),
                               static_cast<int>(rx_buf_.size()), 0);
            if (n > 0) {
                const std::size_t avail = static_cast<std::size_t>(n);
                const std::size_t take = std::min(rem, avail);
                std::memcpy(output.data() + received, rx_buf_.data(), take);
                received += take;
                rx_pos_ = take;
                rx_len_ = avail;
                continue;
            }
            if (n == 0) throw std::runtime_error("server closed the connection");
            if (IsTimeout()) continue;
            throw std::runtime_error("socket recv failed");
        }
    } else {
        std::int64_t idle_since = 0;
        while (received < length && running) {
            const std::size_t rem = length - received;
            int n = 0;
            if (rem >= rx_buf_.size()) {
                const int chunk = static_cast<int>(
                    rem > static_cast<std::size_t>(std::numeric_limits<int>::max())
                        ? std::numeric_limits<int>::max() : rem);
                n = recv(socket_,
                         reinterpret_cast<char*>(output.data() + received),
                         chunk, MSG_DONTWAIT);
                if (n > 0) {
                    received += static_cast<std::size_t>(n);
                    idle_since = 0;
                    continue;
                }
            } else {
                n = recv(socket_,
                         reinterpret_cast<char*>(rx_buf_.data()),
                         static_cast<int>(rx_buf_.size()), MSG_DONTWAIT);
                if (n > 0) {
                    const std::size_t avail = static_cast<std::size_t>(n);
                    const std::size_t take = std::min(rem, avail);
                    std::memcpy(output.data() + received, rx_buf_.data(), take);
                    received += take;
                    rx_pos_ = take;
                    rx_len_ = avail;
                    idle_since = 0;
                    continue;
                }
            }
            if (n == 0) throw std::runtime_error("server closed the connection");
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                throw std::runtime_error("socket recv failed");
            const std::int64_t now = esp_timer_get_time();
            if (idle_since == 0) idle_since = now;
            else if (now - idle_since >= 15000000LL)
                throw std::runtime_error("socket recv timed out mid-frame");
            on_idle(ctx);
            (void)WaitReadable(2000);
        }
    }
    if (received != length)
        throw std::runtime_error("receive interrupted before completion");
}

void TcpSocket::Shutdown()
{
    if (socket_ >= 0)
        shutdown(socket_, SHUT_RDWR);
}

void TcpSocket::DiscardExact(const std::size_t length, const volatile bool& running)
{
    std::size_t received = 0;
    if (rx_pos_ < rx_len_) {
        const std::size_t take = std::min(length, rx_len_ - rx_pos_);
        rx_pos_ += take;
        received = take;
    }
    char sink[2048];
    while (received < length && running) {
        const std::size_t rem = length - received;
        const int chunk = static_cast<int>(rem > sizeof(sink) ? sizeof(sink) : rem);
        const int n = recv(socket_, sink, chunk, 0);
        if (n > 0) { received += static_cast<std::size_t>(n); continue; }
        if (n == 0) throw std::runtime_error("server closed the connection");
        if (IsTimeout()) continue;
        throw std::runtime_error("socket recv failed");
    }
    if (received != length)
        throw std::runtime_error("receive interrupted before completion");
}

bool TcpSocket::IsTimeout()
{
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

void TcpSocket::Close()
{
    rx_pos_ = 0;
    rx_len_ = 0;
    if (socket_ < 0) return;
    if (track_sequence_) {
        if (on_before_close_ != nullptr) {
            on_before_close_();
            on_before_close_ = nullptr;
        }
        track_sequence_ = false;
    }
    close(socket_);
    socket_ = -1;
}

} // namespace mc
