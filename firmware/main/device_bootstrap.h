#pragma once

#include "join_progress.h"

#include "device_https.h"

enum { NEARIC_DEVICE_ID_SIZE = 16 };

typedef struct {
    char device_id[23];
    char public_key[123];
} nearic_device_public_identity_t;

typedef struct {
    char device_id[23];
    char access_token[44];
} nearic_device_grant_t;

// The preparation owner passes the stable ID assigned to this BOX. Call with a
// hardware entropy source enabled, before starting the service worker. Repeating
// preparation for the same ID exports the existing public key.
esp_err_t nearic_device_prepare_identity(const uint8_t id[NEARIC_DEVICE_ID_SIZE],
                                          nearic_device_public_identity_t *identity);

// The trusted USB mode is the sole caller on the BOX. Replaying the same
// request exports the same committed key. Pass "-" for an initial identity.
esp_err_t nearic_device_prepare_usb_identity(const char *device_id, const char *operation_id,
                                              const char *previous_key_sha256,
                                              nearic_device_public_identity_t *identity);

// Physical station mode only. The digest argument uses base64url of the
// signed application SHA-256. The device signs a domain-separated transcript.
esp_err_t nearic_device_station_proof(const char *device_id, const char *operation_id,
                                      const char *challenge_id, const char *nonce, const char *app_digest,
                                      nearic_device_public_identity_t *identity, char proof[97]);

// Use with trusted UTC, an active Wi-Fi radio and one service owner. A saved
// grant belongs to the prepared identity. Save a newly issued grant before use.
esp_err_t nearic_device_get_access(const nearic_update_endpoint_t *endpoint,
                                   nearic_device_grant_t *grant, int *http_status,
                                   const nearic_join_observer_t *observer);
