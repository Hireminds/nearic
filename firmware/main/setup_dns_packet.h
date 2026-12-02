#pragma once

#include <stddef.h>
#include <stdint.h>

// Replace a single Internet-class question with a non-cacheable local answer.
// Return zero for unsupported or incomplete requests. IPv4 bytes are in wire order.
size_t nearic_setup_dns_answer(uint8_t *packet, size_t length, size_t capacity,
                               const void *ipv4);
