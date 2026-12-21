#pragma once

/* Zero-initialised state for Octal PSRAM. Use it only for data that no ISR reads and that
 * no code touches while the flash cache is disabled. DMA buffers and stacks of tasks that
 * write flash, NVS or OTA stay in internal SRAM. Host tests compile it as ordinary .bss. */
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#endif

#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#endif
