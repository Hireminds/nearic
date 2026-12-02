#include "setup_dns_packet.h"

#include <string.h>

size_t nearic_setup_dns_answer(uint8_t *packet, size_t length, size_t capacity,
                               const void *ipv4)
{
    enum { header = 12, max_name = 255 };
    if (length < header || length > capacity || (packet[2] & 0xfe) != 0 ||
        packet[4] != 0 || packet[5] != 1 || packet[6] || packet[7] || packet[8] || packet[9]) {
        return 0;
    }
    size_t end = header;
    while (end < length && packet[end] != 0) {
        size_t label = packet[end++];
        if (label > 63 || label > length - end) {
            return 0;
        }
        end += label;
    }
    if (end - header >= max_name || length - end < 5) {
        return 0;
    }
    ++end; // End of the uncompressed question name.
    const unsigned type = ((unsigned)packet[end] << 8) | packet[end + 1];
    if (packet[end + 2] != 0 || packet[end + 3] != 1) {
        return 0;
    }
    end += 4;
    // Drop optional additional records; return no data for IPv6 and other types.
    packet[2] = 0x84 | (packet[2] & 1);
    packet[3] = 0;
    memset(packet + 6, 0, 6);
    if (type == 1) {
        static const uint8_t answer[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4};
        if (capacity - end < sizeof(answer) + 4) {
            return 0;
        }
        packet[7] = 1;
        memcpy(packet + end, answer, sizeof(answer));
        end += sizeof(answer);
        memcpy(packet + end, ipv4, 4);
        end += 4;
    }
    return end;
}
