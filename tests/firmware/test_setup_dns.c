#include "setup_dns_packet.h"
#include <assert.h>
#include <string.h>

int main(void)
{
    // Example OS probe with an EDNS record. The reply only retains the question.
    const uint8_t query[] = {0x12,0x34,1,0,0,1,0,0,0,0,0,1,
        5,'p','r','o','b','e',4,'t','e','s','t',0,0,1,0,1,
        0,0,41,0x04,0xd0,0,0,0,0,0,0};
    const size_t end_question = sizeof(query) - 11;
    const uint8_t ip[] = {192,168,4,1};
    uint8_t packet[512];
    memcpy(packet, query, sizeof(query));
    size_t n = nearic_setup_dns_answer(packet, sizeof(query), sizeof(packet), ip);
    assert(n == end_question + 16);
    assert(packet[0] == 0x12 && packet[1] == 0x34 && packet[2] == 0x85);
    assert(packet[7] == 1 && packet[11] == 0 && packet[end_question] == 0xc0);
    assert(memcmp(packet + n - sizeof(ip), ip, sizeof(ip)) == 0);
    assert(nearic_setup_dns_answer(packet, n, sizeof(packet), ip) == 0);
    memcpy(packet, query, sizeof(query));
    packet[end_question - 3] = 28; // AAAA, IPv4-only AP
    assert(nearic_setup_dns_answer(packet, sizeof(query), sizeof(packet), ip) == end_question);
    assert(packet[7] == 0);
    for (size_t cut = 0; cut < end_question; ++cut) {
        memcpy(packet, query, sizeof(query));
        assert(nearic_setup_dns_answer(packet, cut, sizeof(packet), ip) == 0);
    }
    memcpy(packet, query, sizeof(query));
    assert(nearic_setup_dns_answer(packet, sizeof(query), sizeof(query), ip) == 0);
    memcpy(packet, query, sizeof(query));
    packet[12] = 0xc0;
    assert(nearic_setup_dns_answer(packet, sizeof(query), sizeof(packet), ip) == 0);
    return 0;
}
