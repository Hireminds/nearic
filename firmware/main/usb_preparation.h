#pragma once

#include <stdbool.h>

// Physical recovery at startup, before Wi-Fi and audio use the ADC.
void nearic_usb_prepare_if_requested(void);

// Called by the network owner. Normal USB accepts only initial provisioning
// and replay for the stored identity, including after the first boot.
void nearic_usb_station_poll(bool radio_running);
