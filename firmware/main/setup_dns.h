#pragma once

#include "esp_netif.h"

esp_err_t nearic_setup_dns_start(esp_netif_t *ap);
esp_err_t nearic_setup_dns_stop(void);
