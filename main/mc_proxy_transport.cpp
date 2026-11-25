#include "mc_proxy_transport.hpp"
#include "sdkconfig.h"

#if CONFIG_MC_PROXY_ENABLE && defined(ESP_PLATFORM)

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "lwip/api.h"
#include "lwip/pbuf.h"
extern "C" {
#include "lwip/priv/sockets_priv.h"
}
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcpip.h"

#include "mc_proxy_lwip_hook.h"
#include "mc_proxy_tcp_timing.hpp"

namespace {

using mc_proxy_transport::TcpTiming;

// The PCB is accessed on the TCP/IP task. The application reads the timing data.
const tcp_pcb* tracked = nullptr;
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
TcpTiming timing;
bool available = false;

struct Selection {
    int fd;
    std::uint32_t next_sequence = 0;
    bool found = false;
};

void SelectSocket(void* argument)
{
    auto& selection = *static_cast<Selection*>(argument);
    const auto* socket = selection.fd >= 0 ? lwip_socket_dbg_get_socket(selection.fd) : nullptr;
    tracked = socket && socket->conn ? socket->conn->pcb.tcp : nullptr;
    if (tracked) {
        selection.next_sequence = tracked->snd_lbb;
        selection.found = true;
    }
    portENTER_CRITICAL(&lock);
    timing.Reset(tracked ? tracked->lastack : 0);
    available = selection.found;
    portEXIT_CRITICAL(&lock);
}

void RefreshProgress(void*)
{
    if (!tracked) return;
    portENTER_CRITICAL(&lock);
    timing.ObserveProgress(tracked->rcv_nxt);
    portEXIT_CRITICAL(&lock);
}

} // namespace

extern "C" void mc_proxy_observe_tcp_input(const tcp_pcb* pcb, const tcp_hdr* header,
                                          const pbuf* payload)
{
    if (!tracked || tracked != pcb || pcb->state != ESTABLISHED) return;
    const auto flags = TCPH_FLAGS(header);
    if (!(flags & TCP_ACK) || flags & (TCP_RST | TCP_SYN)) return;
    const auto now_us = esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    // This hook runs before lwIP processes the current segment. rcv_nxt
    // already reflects the previous segment, whose arrival time is saved.
    timing.ObserveProgress(pcb->rcv_nxt);
    timing.ObserveAck(header->ackno, pcb->snd_nxt, now_us);
    if (payload->tot_len)
        timing.ObserveData(header->seqno, payload->tot_len, pcb->rcv_nxt, pcb->rcv_wnd, now_us);
    portEXIT_CRITICAL(&lock);
}

namespace mc_proxy_transport {

bool Track(int fd, std::uint32_t& next_sequence)
{
    Selection selection{fd};
    if (tcpip_callback_wait(SelectSocket, &selection) != ERR_OK || !selection.found) return false;
    next_sequence = selection.next_sequence;
    return true;
}

void Untrack()
{
    Selection selection{-1};
    tcpip_callback_wait(SelectSocket, &selection);
}

void RecordChunk(std::uint32_t wire_bytes, std::int64_t received_us)
{
    portENTER_CRITICAL(&lock);
    if (available) timing.ObserveChunk(wire_bytes, received_us);
    portEXIT_CRITICAL(&lock);
}

Timing Read(std::uint32_t ping_end, std::int64_t sent_us, std::int64_t reply_us)
{
    portENTER_CRITICAL(&lock);
    const bool refresh = available && timing.HasOpenGap();
    portEXIT_CRITICAL(&lock);
    // The final missing segment may carry the Pong. Check its progress even
    // if no later packet has arrived to run the input hook again.
    const bool gap_available = !refresh || tcpip_callback_wait(RefreshProgress, nullptr) == ERR_OK;

    portENTER_CRITICAL(&lock);
    auto result = available ? timing.Read(ping_end, sent_us, reply_us) : Timing{};
    portEXIT_CRITICAL(&lock);
    if (!gap_available) result.rx_gap_us = -1;
    return result;
}

} // namespace mc_proxy_transport

#elif CONFIG_MC_PROXY_ENABLE

namespace mc_proxy_transport {
bool Track(int, std::uint32_t&) { return false; }
void Untrack() {}
void RecordChunk(std::uint32_t, std::int64_t) {}
Timing Read(std::uint32_t, std::int64_t, std::int64_t) { return {}; }
} // namespace mc_proxy_transport

#endif
