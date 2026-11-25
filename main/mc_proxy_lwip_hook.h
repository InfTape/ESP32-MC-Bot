#pragma once

#include "lwip/err.h"

struct pbuf;
struct tcp_hdr;
struct tcp_pcb;

#ifdef __cplusplus
extern "C" {
#endif

void mc_proxy_observe_tcp_input(const struct tcp_pcb* pcb, const struct tcp_hdr* header,
                                const struct pbuf* payload);

#ifdef __cplusplus
}
#endif

#define LWIP_HOOK_TCP_INPACKET_PCB(pcb, hdr, optlen, opt1len, opt2, p) \
    (mc_proxy_observe_tcp_input((pcb), (hdr), (p)), ERR_OK)
