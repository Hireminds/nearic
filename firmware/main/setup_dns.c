#include "setup_dns.h"
#include "network.h"
#include "setup_dns_packet.h"

#include "esp_netif_net_stack.h"
#include "lwip/udp.h"

// All access to this listener is on the lwIP thread. The AP is stopped only
// after the synchronous stop callback has removed it.
static struct udp_pcb *listener;

static void receive_query(void *arg, struct udp_pcb *pcb, struct pbuf *query,
                          const ip_addr_t *client, u16_t port)
{
    const struct netif *ap = arg;
    uint8_t packet[512];
    if (query->tot_len <= sizeof(packet)) {
        size_t size = pbuf_copy_partial(query, packet, query->tot_len, 0);
        size = nearic_setup_dns_answer(packet, size, sizeof(packet), &netif_ip4_addr(ap)->addr);
        if (size > 0) {
            struct pbuf *reply = pbuf_alloc(PBUF_TRANSPORT, size, PBUF_RAM);
            if (reply != NULL) {
                if (pbuf_take(reply, packet, size) == ERR_OK &&
                    udp_sendto(pcb, reply, client, port) == ERR_OK) {
                    nearic_portal_mark(PORTAL_DNS);
                    // The responder only sets ANCOUNT for an IPv4 answer.
                    if (packet[7] == 1) {
                        nearic_portal_mark(PORTAL_IPV4);
                    }
                }
                pbuf_free(reply);
            }
        }
    }
    pbuf_free(query);
}

static esp_err_t start_listener(void *ctx)
{
    struct netif *ap = esp_netif_get_netif_impl(ctx);
    if (ap == NULL || !netif_is_up(ap) || ip4_addr_isany_val(*netif_ip4_addr(ap)) || listener) {
        return ESP_ERR_INVALID_STATE;
    }
    listener = udp_new_ip_type(IPADDR_TYPE_V4);
    if (!listener) {
        return ESP_ERR_NO_MEM;
    }
    udp_bind_netif(listener, ap);
    if (udp_bind(listener, netif_ip_addr4(ap), 53) != ERR_OK) {
        udp_remove(listener);
        listener = NULL;
        return ESP_FAIL;
    }
    udp_recv(listener, receive_query, ap);
    return ESP_OK;
}

esp_err_t nearic_setup_dns_start(esp_netif_t *ap)
{
    return esp_netif_tcpip_exec(start_listener, ap);
}

static esp_err_t stop_listener(void *ctx)
{
    (void)ctx;
    if (listener) {
        udp_remove(listener);
        listener = NULL;
    }
    return ESP_OK;
}

esp_err_t nearic_setup_dns_stop(void)
{
    return esp_netif_tcpip_exec(stop_listener, NULL);
}
