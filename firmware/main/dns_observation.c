// USB-only pilot trace. Track the lwIP resolver while the clock hostname is looked up.
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/ip.h"
#include "lwip/udp.h"

static atomic_bool observing;
static const char *const tag = "nearic_dns";

void nearic_dns_observation_begin(void)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    for (int i = ESP_NETIF_DNS_MAIN; sta && i <= ESP_NETIF_DNS_FALLBACK; ++i) {
        esp_netif_dns_info_t server = {0};
        if (esp_netif_get_dns_info(sta, i, &server) == ESP_OK) {
            char address[INET6_ADDRSTRLEN];
            bool v6 = server.ip.type == ESP_IPADDR_TYPE_V6;
            const void *bytes = v6 ? (const void *)&server.ip.u_addr.ip6 : (const void *)&server.ip.u_addr.ip4;
            if (inet_ntop(v6 ? AF_INET6 : AF_INET, bytes, address, sizeof(address))) {
                ESP_LOGI(tag, "config slot=%d server=%s", i, address);
            }
        }
    }
    atomic_store(&observing, true);
}

void nearic_dns_observation_end(int result)
{
    atomic_store(&observing, false);
    ESP_LOGI(tag, "lookup result=%d", result);
}

static unsigned word(const uint8_t *p)
{
    return ((unsigned)p[0] << 8) | p[1];
}

err_t __real_udp_sendto(struct udp_pcb *, struct pbuf *, const ip_addr_t *, u16_t);
err_t __wrap_udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst, u16_t port)
{
    uint8_t id[2];
    bool trace = port == 53 && atomic_load(&observing) &&
                 pbuf_copy_partial(p, id, sizeof(id), 0) == sizeof(id);
    err_t result = __real_udp_sendto(pcb, p, dst, port);
    if (trace) {
        char address[IPADDR_STRLEN_MAX];
        ESP_LOGI(tag, "send server=%s local_port=%u id=%u result=%d",
                 ipaddr_ntoa_r(dst, address, sizeof(address)), (unsigned)pcb->local_port, word(id), (int)result);
    }
    return result;
}

void __real_udp_input(struct pbuf *, struct netif *);
void __wrap_udp_input(struct pbuf *p, struct netif *netif)
{
    // At the UDP input boundary the IP header has already been removed. No payload is retained.
    uint8_t udp_dns[20];
    if (atomic_load(&observing) && pbuf_copy_partial(p, udp_dns, sizeof(udp_dns), 0) == sizeof(udp_dns) &&
        word(udp_dns) == 53) {
        char address[IPADDR_STRLEN_MAX];
        ESP_LOGI(tag, "recv server=%s local_port=%u id=%u qr=%u tc=%u rcode=%u answers=%u",
                 ipaddr_ntoa_r(ip_current_src_addr(), address, sizeof(address)), word(udp_dns + 2),
                 word(udp_dns + 8), udp_dns[10] >> 7, (udp_dns[10] >> 1) & 1U,
                 udp_dns[11] & 15U, word(udp_dns + 14));
    }
    __real_udp_input(p, netif);
}
