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
    IDENTITY_FORMAT = 2,
    GRANT_FORMAT = 2,
    IDENTITY_KEY_OFFSET = 1 + NEARIC_DEVICE_ID_SIZE,
    IDENTITY_RECORD_SIZE = IDENTITY_KEY_OFFSET + 256,
    CHALLENGE_ID_SIZE = 16,
    CHALLENGE_SIZE = 32,
};
static const char transcript_domain[] = "nearic-box-bootstrap-v2";

typedef struct {
    uint8_t version;
    nearic_device_grant_t grant;
} grant_record_t;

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

static esp_err_t load_grant(const char *device_id, nearic_device_grant_t *grant)
{
    grant_record_t record;
    size_t size;
    esp_err_t error = nearic_device_access_read(&record, sizeof(record), &size);
    if (error == ESP_OK) {
        if (size == sizeof(record) && record.version == GRANT_FORMAT && valid_grant(&record.grant) &&
            strcmp(record.grant.device_id, device_id) == 0) {
            *grant = record.grant;
        } else {
            error = ESP_ERR_INVALID_STATE;
        }
    }
    explicit_bzero(&record, sizeof(record));
    return error;
}

static esp_err_t load_identity(mbedtls_pk_context *key, uint8_t id[NEARIC_DEVICE_ID_SIZE])
{
    uint8_t blob[IDENTITY_RECORD_SIZE];
    size_t size;
    esp_err_t error = nearic_device_identity_read(blob, sizeof(blob), &size);
    if (error == ESP_OK) {
        if (size <= IDENTITY_KEY_OFFSET || blob[0] != IDENTITY_FORMAT ||
            mbedtls_pk_parse_key(key, blob + IDENTITY_KEY_OFFSET, size - IDENTITY_KEY_OFFSET,
                                  NULL, 0, random_bytes, NULL) != 0 ||
            mbedtls_pk_get_type(key) != MBEDTLS_PK_ECKEY ||
            mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(*key)) != MBEDTLS_ECP_DP_SECP256R1) {
            error = ESP_ERR_INVALID_STATE;
        } else {
            memcpy(id, blob + 1, NEARIC_DEVICE_ID_SIZE);
        }
    }
    explicit_bzero(blob, sizeof(blob));
    return error;
}

static esp_err_t create_identity(mbedtls_pk_context *key, const uint8_t id[NEARIC_DEVICE_ID_SIZE])
{
    if (mbedtls_pk_setup(key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0 ||
        mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*key), random_bytes, NULL) != 0) {
        return ESP_FAIL;
    }
    uint8_t blob[IDENTITY_RECORD_SIZE];
    const int length = mbedtls_pk_write_key_der(key, blob + IDENTITY_KEY_OFFSET,
                                                 sizeof(blob) - IDENTITY_KEY_OFFSET);
    esp_err_t error = ESP_FAIL;
    if (length > 0) {
        memmove(blob + IDENTITY_KEY_OFFSET, blob + sizeof(blob) - length, (size_t)length);
        blob[0] = IDENTITY_FORMAT;
        memcpy(blob + 1, id, NEARIC_DEVICE_ID_SIZE);
        error = nearic_device_access_clear();
        if (error == ESP_OK) {
            error = nearic_device_identity_save(blob, IDENTITY_KEY_OFFSET + (size_t)length);
        }
    }
    explicit_bzero(blob, sizeof(blob));
    return error;
}

esp_err_t nearic_device_prepare_identity(const uint8_t id[NEARIC_DEVICE_ID_SIZE],
                                          nearic_device_public_identity_t *identity)
{
    if (id == NULL || identity == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(identity, 0, sizeof(*identity));
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    uint8_t saved_id[NEARIC_DEVICE_ID_SIZE];
    esp_err_t error = load_identity(&key, saved_id);
    if (error == ESP_ERR_NVS_NOT_FOUND) {
        error = create_identity(&key, id);
    } else if (error == ESP_OK && memcmp(saved_id, id, sizeof(saved_id)) != 0) {
        error = ESP_ERR_INVALID_STATE;
    }

    if (error == ESP_OK) {
        uint8_t der[128];
        const int length = mbedtls_pk_write_pubkey_der(&key, der, sizeof(der));
        if (length <= 0 ||
            !encode_url(der + sizeof(der) - length, (size_t)length,
                        identity->public_key, sizeof(identity->public_key)) ||
            !encode_url(id, NEARIC_DEVICE_ID_SIZE, identity->device_id, sizeof(identity->device_id))) {
            memset(identity, 0, sizeof(*identity));
            error = ESP_FAIL;
        }
    }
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

static esp_err_t save_grant(cJSON *reply, const char *device_id, nearic_device_grant_t *grant)
{
    grant_record_t record = {.version = GRANT_FORMAT};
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
                               const char *device_id, nearic_device_grant_t *grant, int *http_status)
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
    esp_err_t error = nearic_https_post_json(origin, "/device/v1/bootstrap/challenge", payload, http_status, &reply);
    if (error == ESP_OK) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "challengeId"));
        if (*http_status != 200 ||
            !make_proof(key, reply, id, device_id, spki, (size_t)length, proof, sizeof(proof))) {
            error = ESP_ERR_INVALID_RESPONSE;
        } else {
            snprintf(payload, sizeof(payload),
                     "{\"deviceId\":\"%s\",\"challengeId\":\"%s\",\"proof\":\"%s\"}",
                     device_id, id, proof);
            cJSON_Delete(reply);
            error = nearic_https_post_json(origin, "/device/v1/bootstrap", payload, http_status, &reply);
            if (error == ESP_OK) {
                error = save_grant(reply, device_id, grant);
            }
        }
    }
    cJSON_Delete(reply);
    explicit_bzero(payload, sizeof(payload));
    explicit_bzero(proof, sizeof(proof));
    return error;
}

esp_err_t nearic_device_get_access(const nearic_update_endpoint_t *endpoint,
                                   nearic_device_grant_t *grant, int *http_status)
{
    if (grant == NULL || http_status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    explicit_bzero(grant, sizeof(*grant));
    *http_status = 0;
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    uint8_t id[NEARIC_DEVICE_ID_SIZE];
    char device_id[sizeof(grant->device_id)];
    esp_err_t error = load_identity(&key, id);
    if (error == ESP_OK) {
        error = encode_url(id, sizeof(id), device_id, sizeof(device_id))
            ? load_grant(device_id, grant) : ESP_FAIL;
        if (error == ESP_ERR_NVS_NOT_FOUND) {
            error = nearic_https_valid_origin(endpoint) && endpoint->access_token == NULL
                ? request_grant(endpoint, &key, device_id, grant, http_status) : ESP_ERR_INVALID_ARG;
        }
    }
    mbedtls_pk_free(&key);
    return error;
}
