#include "device_bootstrap.h"

#include <stdio.h>
#include <string.h>

#include "device_access.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mbedtls/ecp.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

enum {
    IDENTITY_FORMAT = 3,
    GRANT_FORMAT = 3,
    PREVIOUS_IDENTITY_FORMAT = 2,
    KEY_HASH_SIZE = 32,
    CHALLENGE_ID_SIZE = 16,
    CHALLENGE_SIZE = 32,
};
static const char transcript_domain[] = "nearic-box-bootstrap-v2";

typedef struct {
    uint8_t version;
    uint8_t key_hash[KEY_HASH_SIZE];
    nearic_device_grant_t grant;
} grant_record_t;

typedef struct {
    uint8_t device_id[NEARIC_DEVICE_ID_SIZE];
    uint8_t operation_id[16];
    uint8_t use_previous_key;
    uint8_t previous_key_hash[KEY_HASH_SIZE];
} preparation_t;

typedef struct {
    uint8_t version;
    preparation_t preparation;
    uint8_t key_hash[KEY_HASH_SIZE];
    uint8_t private_der[256];
} identity_record_t;

enum { PRIVATE_KEY_OFFSET = offsetof(identity_record_t, private_der) };
_Static_assert(PRIVATE_KEY_OFFSET == 98, "NVS identity layout changed");

static int random_bytes(void *context, unsigned char *output, size_t size)
{
    (void)context;
    esp_fill_random(output, size);
    return 0;
}

static bool encode_url(const uint8_t *input, size_t size, char *out, size_t capacity)
{
    char padded[128];
    size_t written = 0;
    if (mbedtls_base64_encode((unsigned char *)padded, sizeof(padded), &written, input, size) != 0) {
        return false;
    }
    while (written > 0 && padded[written - 1] == '=') {
        --written;
    }
    const bool fits = written < capacity;
    if (fits) {
        for (size_t i = 0; i < written; ++i) {
            const char ch = padded[i];
            out[i] = ch == '+' ? '-' : ch == '/' ? '_' : ch;
        }
        out[written] = '\0';
    }
    explicit_bzero(padded, sizeof(padded));
    return fits;
}

static bool decode_url(const char *input, uint8_t *output, size_t size)
{
    const size_t length = (size * 8 + 5) / 6;
    if (input == NULL || strlen(input) != length) {
        return false;
    }
    char padded[45];
    char canonical[45];
    for (size_t i = 0; i < length; ++i) {
        const char c = input[i];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            padded[i] = c;
        } else if (c == '-' || c == '_') {
            padded[i] = c == '-' ? '+' : '/';
        } else {
            return false;
        }
    }
    size_t end = length;
    while (end % 4 != 0) {
        padded[end++] = '=';
    }
    size_t decoded = 0;
    const bool valid = mbedtls_base64_decode(output, size, &decoded, (unsigned char *)padded, end) == 0 &&
                       decoded == size && encode_url(output, size, canonical, sizeof(canonical)) &&
                       strcmp(input, canonical) == 0;
    explicit_bzero(padded, sizeof(padded));
    explicit_bzero(canonical, sizeof(canonical));
    return valid;
}

static bool valid_grant(const nearic_device_grant_t *grant)
{
    uint8_t raw[32];
    const bool valid = grant->device_id[sizeof(grant->device_id) - 1] == '\0' &&
                       grant->access_token[sizeof(grant->access_token) - 1] == '\0' &&
                       decode_url(grant->device_id, raw, NEARIC_DEVICE_ID_SIZE) &&
                       decode_url(grant->access_token, raw, sizeof(raw));
    explicit_bzero(raw, sizeof(raw));
    return valid;
}

static esp_err_t load_grant(const char *device_id, const uint8_t key_hash[KEY_HASH_SIZE],
                            nearic_device_grant_t *grant)
{
    grant_record_t record;
    size_t size;
    esp_err_t error = nearic_device_access_read(&record, sizeof(record), &size);
    if (error == ESP_OK) {
        if (size == sizeof(record) && record.version == GRANT_FORMAT && valid_grant(&record.grant) &&
            strcmp(record.grant.device_id, device_id) == 0 &&
            memcmp(record.key_hash, key_hash, sizeof(record.key_hash)) == 0) {
            *grant = record.grant;
        } else {
            // Unbound grants from earlier images or a previous key are never reused.
            error = nearic_device_access_clear();
            if (error == ESP_OK) {
                error = ESP_ERR_NVS_NOT_FOUND;
            }
        }
    }
    explicit_bzero(&record, sizeof(record));
    return error;
}

static bool public_key_hash(const mbedtls_pk_context *key, uint8_t hash[KEY_HASH_SIZE])
{
    uint8_t der[128];
    const int length = mbedtls_pk_write_pubkey_der(key, der, sizeof(der));
    return length > 0 && mbedtls_sha256(der + sizeof(der) - length, (size_t)length, hash, 0) == 0;
}

static bool parse_private_key(mbedtls_pk_context *key, const uint8_t *der, size_t size)
{
    return mbedtls_pk_parse_key(key, der, size, NULL, 0, random_bytes, NULL) == 0 &&
           mbedtls_pk_get_type(key) == MBEDTLS_PK_ECKEY &&
           mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(*key)) == MBEDTLS_ECP_DP_SECP256R1;
}

static esp_err_t load_identity(identity_record_t *record, mbedtls_pk_context *key, bool *key_ready)
{
    size_t size = 0;
    esp_err_t error = nearic_device_identity_read(record, sizeof(*record), &size);
    *key_ready = false;
    if (error != ESP_OK) {
        return error;
    }
    if (record->version == PREVIOUS_IDENTITY_FORMAT) {
        // The initial v2 bootstrap draft stored only a device ID and DER key.
        enum { LEGACY_PREFIX = 1 + NEARIC_DEVICE_ID_SIZE };
        if (size <= LEGACY_PREFIX || size - LEGACY_PREFIX > sizeof(record->private_der)) {
            return ESP_ERR_INVALID_STATE;
        }
        const size_t der_size = size - LEGACY_PREFIX;
        memmove(record->private_der, (const uint8_t *)record + LEGACY_PREFIX, der_size);
        memset((uint8_t *)record + LEGACY_PREFIX, 0, PRIVATE_KEY_OFFSET - LEGACY_PREFIX);
        *key_ready = parse_private_key(key, record->private_der, der_size) &&
                     public_key_hash(key, record->key_hash);
        return *key_ready ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    if (record->version != IDENTITY_FORMAT || size < PRIVATE_KEY_OFFSET ||
        record->preparation.use_previous_key > 1) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t actual_hash[KEY_HASH_SIZE];
    *key_ready = size > PRIVATE_KEY_OFFSET &&
                 parse_private_key(key, record->private_der, size - PRIVATE_KEY_OFFSET) &&
                 public_key_hash(key, actual_hash) &&
                 memcmp(actual_hash, record->key_hash, sizeof(actual_hash)) == 0;
    return ESP_OK;
}

static esp_err_t create_identity(mbedtls_pk_context *key, const preparation_t *preparation)
{
    if (mbedtls_pk_setup(key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0 ||
        mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*key), random_bytes, NULL) != 0) {
        return ESP_FAIL;
    }
    identity_record_t record = {.version = IDENTITY_FORMAT, .preparation = *preparation};
    const int length = mbedtls_pk_write_key_der(key, record.private_der, sizeof(record.private_der));
    esp_err_t error = ESP_FAIL;
    if (length > 0 && public_key_hash(key, record.key_hash)) {
        memmove(record.private_der, record.private_der + sizeof(record.private_der) - length, (size_t)length);
        // Complete the grant removal before committing a new key. The key
        // fingerprint also prevents any recovered old grant from being used.
        error = nearic_device_access_clear();
        if (error == ESP_OK) {
            error = nearic_device_identity_save(&record, PRIVATE_KEY_OFFSET + (size_t)length);
        }
    }
    explicit_bzero(&record, sizeof(record));
    return error;
}

static esp_err_t prepare_identity(const preparation_t *preparation, nearic_device_public_identity_t *identity)
{
    memset(identity, 0, sizeof(*identity));
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    identity_record_t record;
    bool key_ready;
    esp_err_t error = load_identity(&record, &key, &key_ready);
    if (error == ESP_ERR_NVS_NOT_FOUND) {
        error = create_identity(&key, preparation);
    } else if (error == ESP_OK) {
        const preparation_t *saved = &record.preparation;
        if (memcmp(saved->device_id, preparation->device_id, sizeof(saved->device_id)) != 0) {
            error = ESP_ERR_INVALID_STATE;
        } else if (memcmp(saved->operation_id, preparation->operation_id, sizeof(saved->operation_id)) == 0) {
            if (!key_ready || saved->use_previous_key != preparation->use_previous_key ||
                memcmp(saved->previous_key_hash, preparation->previous_key_hash,
                       sizeof(saved->previous_key_hash)) != 0) {
                error = ESP_ERR_INVALID_STATE;
            }
        } else if (preparation->use_previous_key == 1 &&
                   memcmp(record.key_hash, preparation->previous_key_hash, sizeof(record.key_hash)) == 0) {
            mbedtls_pk_free(&key);
            mbedtls_pk_init(&key);
            error = create_identity(&key, preparation);
        } else {
            error = ESP_ERR_INVALID_STATE;
        }
    }
    explicit_bzero(&record, sizeof(record));

    if (error == ESP_OK) {
        uint8_t der[128];
        const int length = mbedtls_pk_write_pubkey_der(&key, der, sizeof(der));
        if (length <= 0 ||
            !encode_url(der + sizeof(der) - length, (size_t)length,
                        identity->public_key, sizeof(identity->public_key)) ||
            !encode_url(preparation->device_id, sizeof(preparation->device_id),
                        identity->device_id, sizeof(identity->device_id))) {
            memset(identity, 0, sizeof(*identity));
            error = ESP_FAIL;
        }
    }
    mbedtls_pk_free(&key);
    return error;
}

esp_err_t nearic_device_prepare_identity(const uint8_t id[NEARIC_DEVICE_ID_SIZE],
                                          nearic_device_public_identity_t *identity)
{
    if (id == NULL || identity == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    preparation_t preparation = {0};
    memcpy(preparation.device_id, id, sizeof(preparation.device_id));
    return prepare_identity(&preparation, identity);
}

esp_err_t nearic_device_prepare_usb_identity(const char *device_id, const char *operation_id,
                                              const char *previous_key_sha256,
                                              nearic_device_public_identity_t *identity)
{
    if (identity == NULL || previous_key_sha256 == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    preparation_t preparation = {0};
    preparation.use_previous_key = strcmp(previous_key_sha256, "-") != 0;
    if (!decode_url(device_id, preparation.device_id, sizeof(preparation.device_id)) ||
        !decode_url(operation_id, preparation.operation_id, sizeof(preparation.operation_id)) ||
        (preparation.use_previous_key &&
         !decode_url(previous_key_sha256, preparation.previous_key_hash, sizeof(preparation.previous_key_hash)))) {
        return ESP_ERR_INVALID_ARG;
    }
    return prepare_identity(&preparation, identity);
}

esp_err_t nearic_device_station_proof(const char *device_id, const char *operation_id,
                                      const char *challenge_id, const char *nonce, const char *app_digest,
                                      nearic_device_public_identity_t *identity, char proof[97])
{
    static const char domain[] = "nearic-station-prepare-v1";
    struct {
        uint8_t domain[sizeof(domain) - 1];
        uint8_t device[16], operation[16], challenge_id[16], nonce[32], key_hash[32], app_hash[32];
    } message;
    memcpy(message.domain, domain, sizeof(message.domain));
    if (identity == NULL || proof == NULL ||
        !decode_url(device_id, message.device, sizeof(message.device)) ||
        !decode_url(operation_id, message.operation, sizeof(message.operation)) ||
        !decode_url(challenge_id, message.challenge_id, sizeof(message.challenge_id)) ||
        !decode_url(nonce, message.nonce, sizeof(message.nonce)) ||
        !decode_url(app_digest, message.app_hash, sizeof(message.app_hash))) {
        return ESP_ERR_INVALID_ARG;
    }
    proof[0] = '\0';
    esp_err_t error = nearic_device_prepare_usb_identity(device_id, operation_id, "-", identity);
    if (error != ESP_OK) {
        return error;
    }

    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    identity_record_t record;
    bool ready;
    error = load_identity(&record, &key, &ready);
    if (error == ESP_OK) {
        uint8_t hash[32], signature[72];
        size_t size = 0;
        memcpy(message.key_hash, record.key_hash, sizeof(message.key_hash));
        if (!ready || memcmp(record.preparation.device_id, message.device, sizeof(message.device)) != 0 ||
            memcmp(record.preparation.operation_id, message.operation, sizeof(message.operation)) != 0 ||
            mbedtls_sha256((const uint8_t *)&message, sizeof(message), hash, 0) != 0 ||
            mbedtls_pk_sign(&key, MBEDTLS_MD_SHA256, hash, sizeof(hash), signature, sizeof(signature),
                            &size, random_bytes, NULL) != 0 || !encode_url(signature, size, proof, 97)) {
            error = ESP_FAIL;
        }
    }
    explicit_bzero(&record, sizeof(record));
    mbedtls_pk_free(&key);
    return error;
}

static bool make_proof(mbedtls_pk_context *key, const cJSON *challenge, const char *id,
                       const char *device_id, const uint8_t *spki, size_t spki_size,
                       char *proof, size_t proof_size)
{
    enum { DOMAIN_SIZE = sizeof(transcript_domain) - 1, SHA256_SIZE = 32 };
    uint8_t transcript[DOMAIN_SIZE + NEARIC_DEVICE_ID_SIZE + CHALLENGE_ID_SIZE + CHALLENGE_SIZE + SHA256_SIZE];
    memcpy(transcript, transcript_domain, DOMAIN_SIZE);
    uint8_t *device_input = transcript + DOMAIN_SIZE;
    uint8_t *id_input = device_input + NEARIC_DEVICE_ID_SIZE;
    uint8_t *challenge_input = id_input + CHALLENGE_ID_SIZE;
    uint8_t *digest = challenge_input + CHALLENGE_SIZE;
    uint8_t hash[32];
    uint8_t signature[72];
    size_t signature_size = 0;
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(challenge, "challenge"));
    const bool ok = decode_url(device_id, device_input, NEARIC_DEVICE_ID_SIZE) &&
              decode_url(id, id_input, CHALLENGE_ID_SIZE) &&
              decode_url(value, challenge_input, CHALLENGE_SIZE) &&
              mbedtls_sha256(spki, spki_size, digest, 0) == 0 &&
              mbedtls_sha256(transcript, sizeof(transcript), hash, 0) == 0 &&
              mbedtls_pk_sign(key, MBEDTLS_MD_SHA256, hash, sizeof(hash), signature, sizeof(signature),
                              &signature_size, random_bytes, NULL) == 0 &&
              encode_url(signature, signature_size, proof, proof_size);
    explicit_bzero(transcript, sizeof(transcript));
    explicit_bzero(hash, sizeof(hash));
    explicit_bzero(signature, sizeof(signature));
    return ok;
}

static esp_err_t save_grant(cJSON *reply, const char *device_id, const uint8_t key_hash[KEY_HASH_SIZE],
                            nearic_device_grant_t *grant)
{
    grant_record_t record = {.version = GRANT_FORMAT};
    memcpy(record.key_hash, key_hash, sizeof(record.key_hash));
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "deviceId"));
    char *token = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "accessToken"));
    esp_err_t error = ESP_ERR_INVALID_RESPONSE;
    if (id != NULL && strcmp(id, device_id) == 0 &&
        token != NULL && strlen(token) == sizeof(record.grant.access_token) - 1) {
        strcpy(record.grant.device_id, id);
        strcpy(record.grant.access_token, token);
        if (valid_grant(&record.grant)) {
            error = nearic_device_access_save(&record, sizeof(record));
            if (error == ESP_OK) {
                *grant = record.grant;
            }
        }
    }
    if (token != NULL) {
        explicit_bzero(token, strlen(token));
    }
    explicit_bzero(&record, sizeof(record));
    return error;
}

static esp_err_t request_grant(const nearic_update_endpoint_t *origin, mbedtls_pk_context *key,
                               const char *device_id, const uint8_t key_hash[KEY_HASH_SIZE],
                               nearic_device_grant_t *grant, int *http_status,
                               const nearic_join_observer_t *observer)
{
    uint8_t der[128];
    int length = mbedtls_pk_write_pubkey_der(key, der, sizeof(der));
    if (length <= 0) {
        return ESP_FAIL;
    }
    const uint8_t *spki = der + sizeof(der) - length;
    cJSON *reply = NULL;
    char payload[200];
    char proof[100];
    snprintf(payload, sizeof(payload), "{\"deviceId\":\"%s\"}", device_id);
    nearic_join_step(observer, NEARIC_JOIN_CHALLENGE);
    esp_err_t error = nearic_https_post_json(origin, "/device/v1/bootstrap/challenge", payload, http_status, &reply);
    if (error == ESP_OK) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "challengeId"));
        if (*http_status == 200) {
            nearic_join_step(observer, NEARIC_JOIN_PROOF);
        }
        if (*http_status != 200 ||
            !make_proof(key, reply, id, device_id, spki, (size_t)length, proof, sizeof(proof))) {
            error = ESP_ERR_INVALID_RESPONSE;
        } else {
            snprintf(payload, sizeof(payload),
                     "{\"deviceId\":\"%s\",\"challengeId\":\"%s\",\"proof\":\"%s\"}",
                     device_id, id, proof);
            cJSON_Delete(reply);
            nearic_join_step(observer, NEARIC_JOIN_ACCESS);
            *http_status = 0;
            error = nearic_https_post_json(origin, "/device/v1/bootstrap", payload, http_status, &reply);
            if (error == ESP_OK) {
                error = save_grant(reply, device_id, key_hash, grant);
            }
        }
    }
    cJSON_Delete(reply);
    explicit_bzero(payload, sizeof(payload));
    explicit_bzero(proof, sizeof(proof));
    return error;
}

esp_err_t nearic_device_get_access(const nearic_update_endpoint_t *endpoint,
                                   nearic_device_grant_t *grant, int *http_status,
                                   const nearic_join_observer_t *observer)
{
    nearic_join_step(observer, NEARIC_JOIN_IDENTITY);
    if (grant == NULL || http_status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    explicit_bzero(grant, sizeof(*grant));
    *http_status = 0;
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    identity_record_t record;
    bool key_ready;
    char device_id[sizeof(grant->device_id)];
    esp_err_t error = load_identity(&record, &key, &key_ready);
    if (error == ESP_OK) {
        if (!key_ready) {
            error = ESP_ERR_INVALID_STATE;
        } else if (encode_url(record.preparation.device_id, sizeof(record.preparation.device_id),
                              device_id, sizeof(device_id))) {
            error = load_grant(device_id, record.key_hash, grant);
            if (error == ESP_ERR_NVS_NOT_FOUND) {
                error = nearic_https_valid_origin(endpoint) && endpoint->access_token == NULL
                    ? request_grant(endpoint, &key, device_id, record.key_hash, grant, http_status, observer)
                    : ESP_ERR_INVALID_ARG;
            }
        } else {
            error = ESP_FAIL;
        }
    }
    explicit_bzero(&record, sizeof(record));
    mbedtls_pk_free(&key);
    return error;
}
