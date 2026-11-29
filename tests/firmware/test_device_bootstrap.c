#include <assert.h>
#include <string.h>
#include <unistd.h>

#include "device_access.h"
#include "device_bootstrap.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

static const uint8_t raw_id[NEARIC_DEVICE_ID_SIZE] = {
    240, 241, 242, 243, 244, 245, 246, 247, 248, 249, 250, 251, 252, 253, 254, 255,
};
static const char encoded_id[] = "8PHy8_T19vf4-fr7_P3-_w";
static const char access_token[] = "__________________________________________8";
static const char *const challenges[] = {
    "AAECAwQFBgcICQoLDA0ODw", "EBESExQVFhcYGRobHB0eHw", "ICEiIyQlJicoKSorLC0uLw",
};
static nearic_device_public_identity_t prepared;
static uint8_t stored_identity[NEARIC_DEVICE_ACCESS_MAX_SIZE];
static uint8_t stored_grant[NEARIC_DEVICE_ACCESS_MAX_SIZE];
static size_t identity_size;
static size_t grant_size;
static unsigned challenge_requests;
static unsigned proof_requests;

void esp_fill_random(void *buffer, size_t size)
{
    assert(getentropy(buffer, size) == 0);
}

esp_err_t nearic_device_identity_read(void *record, size_t capacity, size_t *size)
{
    assert(identity_size <= capacity);
    memcpy(record, stored_identity, identity_size);
    *size = identity_size;
    return identity_size > 0 ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nearic_device_identity_save(const void *record, size_t size)
{
    assert(identity_size == 0 && size <= sizeof(stored_identity));
    memcpy(stored_identity, record, size);
    identity_size = size;
    return ESP_OK;
}

esp_err_t nearic_device_access_read(void *record, size_t capacity, size_t *size)
{
    assert(grant_size <= capacity);
    memcpy(record, stored_grant, grant_size);
    *size = grant_size;
    return grant_size > 0 ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nearic_device_access_save(const void *record, size_t size)
{
    assert(grant_size == 0 && size <= sizeof(stored_grant));
    memcpy(stored_grant, record, size);
    grant_size = size;
    return ESP_OK;
}

esp_err_t nearic_device_access_clear(void)
{
    grant_size = 0;
    return ESP_OK;
}

bool nearic_https_valid_origin(const nearic_update_endpoint_t *endpoint)
{
    return endpoint != NULL && endpoint->host != NULL && endpoint->ca_pem != NULL;
}

static size_t decode_fixture(const char *base64url, uint8_t *buffer, size_t capacity)
{
    char padded[128];
    size_t size = strlen(base64url);
    assert(size < sizeof(padded) - 3);
    for (size_t i = 0; i < size; ++i) {
        const char ch = base64url[i];
        padded[i] = ch == '-' ? '+' : ch == '_' ? '/' : ch;
    }
    while (size % 4 != 0) {
        padded[size++] = '=';
    }
    size_t decoded;
    assert(mbedtls_base64_decode(buffer, capacity, &decoded, (const uint8_t *)padded, size) == 0);
    return decoded;
}

static void verify_proof(const char *proof, unsigned challenge_index)
{
    uint8_t spki[128];
    uint8_t signature[72];
    const size_t spki_size = decode_fixture(prepared.public_key, spki, sizeof(spki));
    const size_t signature_size = decode_fixture(proof, signature, sizeof(signature));
    static const char domain[] = "nearic-box-bootstrap-v2";
    uint8_t message[sizeof(domain) - 1 + 16 + 16 + 32 + 32];
    memcpy(message, domain, sizeof(domain) - 1);
    memcpy(message + sizeof(domain) - 1, raw_id, sizeof(raw_id));
    for (size_t i = 0; i < 16; ++i) {
        message[sizeof(domain) - 1 + 16 + i] = (uint8_t)(challenge_index * 16 + i);
    }
    for (size_t i = 0; i < 32; ++i) {
        message[sizeof(domain) - 1 + 32 + i] = (uint8_t)i;
    }
    assert(mbedtls_sha256(spki, spki_size, message + sizeof(message) - 32, 0) == 0);
    uint8_t hash[32];
    assert(mbedtls_sha256(message, sizeof(message), hash, 0) == 0);
    mbedtls_pk_context public_key;
    mbedtls_pk_init(&public_key);
    assert(mbedtls_pk_parse_public_key(&public_key, spki, spki_size) == 0);
    assert(mbedtls_pk_verify(&public_key, MBEDTLS_MD_SHA256, hash, sizeof(hash),
                            signature, signature_size) == 0);
    mbedtls_pk_free(&public_key);
}

esp_err_t nearic_https_post_json(const nearic_update_endpoint_t *endpoint, const char *path,
                                const char *body, int *http_status, cJSON **reply)
{
    assert(endpoint->access_token == NULL);
    cJSON *request = cJSON_Parse(body);
    assert(cJSON_IsObject(request));
    const char *device_id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(request, "deviceId"));
    assert(device_id != NULL && strcmp(device_id, encoded_id) == 0);
    *reply = cJSON_CreateObject();
    assert(*reply != NULL);
    if (strcmp(path, "/device/v1/bootstrap/challenge") == 0) {
        assert(cJSON_GetArraySize(request) == 1);
        assert(challenge_requests < sizeof(challenges) / sizeof(challenges[0]));
        assert(cJSON_AddStringToObject(*reply, "challengeId", challenges[challenge_requests++]));
        assert(cJSON_AddStringToObject(*reply, "challenge", "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8"));
        *http_status = 200;
    } else {
        assert(strcmp(path, "/device/v1/bootstrap") == 0 && cJSON_GetArraySize(request) == 3);
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(request, "challengeId"));
        const char *proof = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(request, "proof"));
        assert(id != NULL && strcmp(id, challenges[proof_requests]) == 0 && proof != NULL);
        verify_proof(proof, proof_requests++);
        if (proof_requests == 1) {
            // Simulate losing the first response after the service has issued the grant.
            *http_status = 0;
            cJSON_Delete(*reply);
            *reply = NULL;
            cJSON_Delete(request);
            return ESP_FAIL;
        }
        *http_status = 200;
        assert(cJSON_AddStringToObject(*reply, "deviceId", proof_requests == 2 ? challenges[0] : encoded_id));
        assert(cJSON_AddStringToObject(*reply, "accessToken", access_token));
    }
    cJSON_Delete(request);
    return ESP_OK;
}

int main(void)
{
    nearic_update_endpoint_t origin = { .host = "fixture.invalid", .ca_pem = "fixture" };
    nearic_device_grant_t grant;
    int status;
    assert(nearic_device_get_access(&origin, &grant, &status) == ESP_ERR_NVS_NOT_FOUND);
    assert(challenge_requests == 0);
    assert(nearic_device_prepare_identity(raw_id, &prepared) == ESP_OK);
    assert(strcmp(prepared.device_id, encoded_id) == 0);
    nearic_device_public_identity_t repeated;
    assert(nearic_device_prepare_identity(raw_id, &repeated) == ESP_OK);
    assert(strcmp(repeated.public_key, prepared.public_key) == 0);
    const uint8_t other_id[NEARIC_DEVICE_ID_SIZE] = {0};
    assert(nearic_device_prepare_identity(other_id, &repeated) == ESP_ERR_INVALID_STATE);

    assert(nearic_device_get_access(&origin, &grant, &status) == ESP_FAIL && grant_size == 0);
    assert(nearic_device_get_access(&origin, &grant, &status) == ESP_ERR_INVALID_RESPONSE && grant_size == 0);
    assert(nearic_device_get_access(&origin, &grant, &status) == ESP_OK && grant_size != 0);
    assert(status == 200 && strcmp(grant.device_id, encoded_id) == 0);
    assert(strcmp(grant.access_token, access_token) == 0);
    assert(challenge_requests == 3 && proof_requests == 3);
    assert(nearic_device_get_access(&origin, &grant, &status) == ESP_OK);
    assert(status == 0 && challenge_requests == 3);
    assert(strcmp(grant.access_token, access_token) == 0);
    return 0;
}
