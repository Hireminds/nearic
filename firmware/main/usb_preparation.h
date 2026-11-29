#pragma once

// Run once on a normal boot, before Wi-Fi, audio or other ADC users start.
// Preparation requires both a data host and the physical Config button.
void nearic_usb_prepare_if_requested(void);
