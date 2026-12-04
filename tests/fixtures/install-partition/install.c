/* Host test harness for src/eh_install.c partition OTA path. SPDX-License-Identifier: MIT */
#include "fake-idf.h"
#include "src/eh_install.c"

void *esp_crt_bundle_attach = NULL;

/* Minimal FIPS 180-4 SHA-256 so the fixture validates real digests end-to-end. */
static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
};
static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }
static void sha256_transform(psa_hash_operation_t *op, const uint8_t b[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i-15],7)^rotr(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1 = rotr(w[i-2],17)^rotr(w[i-2],19)^(w[i-2]>>10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=op->state[0],c0=op->state[1],c=op->state[2],d=op->state[3];
    uint32_t e=op->state[4],f=op->state[5],g=op->state[6],h=op->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr(e,6)^rotr(e,11)^rotr(e,25);
        uint32_t ch = (e&f)^((~e)&g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = rotr(a,2)^rotr(a,13)^rotr(a,22);
        uint32_t maj = (a&c0)^(a&c)^(c0&c);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=c0; c0=a; a=t1+t2;
    }
    op->state[0]+=a; op->state[1]+=c0; op->state[2]+=c; op->state[3]+=d;
    op->state[4]+=e; op->state[5]+=f; op->state[6]+=g; op->state[7]+=h;
}
psa_status_t psa_crypto_init(void) { return PSA_SUCCESS; }
psa_status_t psa_hash_setup(psa_hash_operation_t *op, int alg)
{
    assert(alg == PSA_ALG_SHA_256);
    static const uint32_t init[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    memcpy(op->state, init, sizeof(init));
    op->bitlen = 0; op->buflen = 0; op->active = true;
    return PSA_SUCCESS;
}
psa_status_t psa_hash_update(psa_hash_operation_t *op, const uint8_t *in, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        op->buf[op->buflen++] = in[i];
        if (op->buflen == 64) { sha256_transform(op, op->buf); op->bitlen += 512; op->buflen = 0; }
    }
    return PSA_SUCCESS;
}
psa_status_t psa_hash_finish(psa_hash_operation_t *op, uint8_t *hash, size_t hash_size, size_t *hash_len)
{
    assert(hash_size >= 32);
    op->bitlen += (uint64_t)op->buflen * 8;
    op->buf[op->buflen++] = 0x80;
    if (op->buflen > 56) {
        memset(op->buf + op->buflen, 0, 64 - op->buflen);
        sha256_transform(op, op->buf);
        op->buflen = 0;
    }
    memset(op->buf + op->buflen, 0, 56 - op->buflen);
    for (int i = 0; i < 8; i++) op->buf[63 - i] = (uint8_t)(op->bitlen >> (i * 8));
    sha256_transform(op, op->buf);
    for (int i = 0; i < 8; i++) {
        hash[i*4] = (uint8_t)(op->state[i] >> 24);
        hash[i*4+1] = (uint8_t)(op->state[i] >> 16);
        hash[i*4+2] = (uint8_t)(op->state[i] >> 8);
        hash[i*4+3] = (uint8_t)op->state[i];
    }
    *hash_len = 32;
    op->active = false;
    return PSA_SUCCESS;
}
psa_status_t psa_hash_abort(psa_hash_operation_t *op) { op->active = false; return PSA_SUCCESS; }

/* Simulated partitions and flash buffer for ui_apps (8 KiB). */
static const esp_partition_t s_parts[] = {
    { ESP_PARTITION_TYPE_DATA, 0x02, 0x009000, 0x006000, "nvs", false },
    { ESP_PARTITION_TYPE_APP,  ESP_PARTITION_SUBTYPE_APP_OTA_0, 0x020000, 0x100000, "launcher_a", false },
    { ESP_PARTITION_TYPE_APP,  ESP_PARTITION_SUBTYPE_APP_OTA_2, 0x220000, 0x700000, "app", false },
    { ESP_PARTITION_TYPE_DATA, 0x41, 0x920000, 0x002000, "ui_apps", false },
};
static uint8_t s_ui_flash[0x2000];
static int s_erase_calls, s_write_calls, s_reboots, s_pauses, s_resumes, s_ready;
static char *s_pending;
static const uint8_t *s_http_body;
static size_t s_http_len, s_http_pos;

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type, esp_partition_subtype_t subtype, const char *label)
{
    for (size_t i = 0; i < sizeof(s_parts)/sizeof(s_parts[0]); i++) {
        if (s_parts[i].type == type &&
            (subtype == ESP_PARTITION_SUBTYPE_ANY || s_parts[i].subtype == subtype) &&
            (!label || !strcmp(s_parts[i].label, label)))
            return &s_parts[i];
    }
    return NULL;
}
esp_err_t esp_partition_erase_range(const esp_partition_t *part, size_t offset, size_t size)
{
    assert(!strcmp(part->label, "ui_apps"));
    assert(offset + size <= sizeof(s_ui_flash));
    memset(s_ui_flash + offset, 0xff, size);
    s_erase_calls++;
    return ESP_OK;
}
esp_err_t esp_partition_write(const esp_partition_t *part, size_t offset, const void *src, size_t size)
{
    assert(!strcmp(part->label, "ui_apps"));
    assert(offset + size <= sizeof(s_ui_flash));
    memcpy(s_ui_flash + offset, src, size);
    s_write_calls++;
    return ESP_OK;
}
const esp_partition_t *esp_ota_get_running_partition(void) { return &s_parts[1]; }
esp_err_t esp_ota_begin(const esp_partition_t *p, size_t s, esp_ota_handle_t *o) { return ESP_FAIL; }
esp_err_t esp_ota_write_with_offset(esp_ota_handle_t h, const void *d, size_t s, uint32_t o) { return ESP_FAIL; }
esp_err_t esp_ota_end(esp_ota_handle_t h) { return ESP_FAIL; }
esp_err_t esp_ota_abort(esp_ota_handle_t h) { return ESP_OK; }
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p) { return ESP_FAIL; }

struct esp_http_client { int dummy; };
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg) { return calloc(1, sizeof(struct esp_http_client)); }
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int w) { s_http_pos = 0; return ESP_OK; }
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c) { return (int64_t)s_http_len; }
int esp_http_client_get_status_code(esp_http_client_handle_t c) { return 200; }
int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len)
{
    size_t rem = s_http_len - s_http_pos;
    size_t n = rem < (size_t)len ? rem : (size_t)len;
    if (n) { memcpy(buf, s_http_body + s_http_pos, n); s_http_pos += n; }
    return (int)n;
}
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c) { return s_http_pos == s_http_len; }
esp_err_t esp_http_client_close(esp_http_client_handle_t c) { return ESP_OK; }
esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t c) { return ESP_OK; }
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) { free(c); return ESP_OK; }

esp_err_t eh_hub_http_base(char *buf, size_t len) { strlcpy(buf, "https://api.esphub.ai", len); return ESP_OK; }
void eh_http_apply_auth(esp_http_client_handle_t c) {}
void eh_pause_mqtt(void) { s_pauses++; }
void eh_resume_mqtt(void) { s_resumes++; }
void eh_install_result_ready(void) { s_ready++; }
void eh_set_install_state(const char *s) {}
void eh_schedule_reboot(uint32_t ms) { s_reboots++; }
const char *eh_current_command_id(void) { return ""; }
esp_err_t eh_nvs_set_str(const char *k, const char *v)
{
    if (!strcmp(k, EH_KEY_PENDING)) { free(s_pending); s_pending = strdup(v); }
    return ESP_OK;
}
char *eh_nvs_get_str_alloc(const char *k) { return (!strcmp(k, EH_KEY_PENDING) && s_pending) ? strdup(s_pending) : NULL; }
esp_err_t eh_nvs_erase(const char *k) { if (!strcmp(k, EH_KEY_PENDING)) { free(s_pending); s_pending = NULL; } return ESP_OK; }

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, unsigned prio, void *out)
{
    fn(arg);
    return pdPASS;
}
void vTaskDelay(uint32_t ticks) {}
void vTaskDelete(void *task) {}
void eh_hex(const uint8_t *in, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hex[in[i] >> 4];
        out[2 * i + 1] = hex[in[i] & 0xf];
    }
    out[2 * n] = '\0';
}

static void sha256_hex(const uint8_t *data, size_t len, char out[65])
{
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    uint8_t d[32]; size_t n = 0;
    assert(psa_hash_setup(&op, PSA_ALG_SHA_256) == PSA_SUCCESS);
    assert(psa_hash_update(&op, data, len) == PSA_SUCCESS);
    assert(psa_hash_finish(&op, d, sizeof(d), &n) == PSA_SUCCESS);
    eh_hex(d, 32, out);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *sc = argv[1];
    uint8_t payload[5000];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)((i * 37) ^ 0x5a);
    char digest[65];
    sha256_hex(payload, sizeof(payload), digest);
    s_http_body = payload;
    s_http_len = sizeof(payload);
    memset(s_ui_flash, 0xaa, sizeof(s_ui_flash));

    char err[128] = "";
    const char *tid = "11111111-2222-3333-4444-555555555555";
    cJSON *args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "kind", "partition");
    cJSON_AddStringToObject(args, "url", "https://api.esphub.ai/projects/p/boards/b/releases/1/partitions/ui_apps");
    cJSON_AddStringToObject(args, "command_id", tid);

    if (!strcmp(sc, "valid-partition")) {
        cJSON_AddStringToObject(args, "label", "ui_apps");
        cJSON_AddStringToObject(args, "sha256", digest);
        cJSON_AddNumberToObject(args, "image_size", sizeof(payload));
        cJSON *ack = cJSON_CreateObject();
        assert(eh_install_op(args, ack, err, sizeof(err)) == ESP_OK);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(ack, "kind")), "partition"));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(ack, "command_id")), tid));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(ack, "label")), "ui_apps"));
        cJSON_Delete(ack);
        assert(!s_running);
        assert(s_reboots == 0);
        assert(s_pauses == 1 && s_resumes == 1);
        assert(memcmp(s_ui_flash, payload, sizeof(payload)) == 0);
        for (size_t i = sizeof(payload); i < sizeof(s_ui_flash); i++) assert(s_ui_flash[i] == 0xff);
        cJSON *res = cJSON_Parse(s_pending);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(res, "name")), "install.done"));
        assert(!cJSON_GetObjectItem(res, "target"));
        cJSON *d = cJSON_GetObjectItem(res, "data");
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d, "command_id")), tid));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d, "label")), "ui_apps"));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(d, "sha256")), digest));
        assert(cJSON_GetObjectItem(d, "bytes")->valueint == (int)sizeof(payload));
        cJSON_Delete(res);
    } else if (!strcmp(sc, "reject-prefix")) {
        cJSON_AddStringToObject(args, "label", "nvs");
        assert(eh_install_op(args, NULL, err, sizeof(err)) == ESP_OK);
        assert(s_erase_calls == 0 && s_write_calls == 0 && s_reboots == 0);
        cJSON *res = cJSON_Parse(s_pending);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(res, "name")), "install.failed"));
        cJSON_Delete(res);
    } else if (!strcmp(sc, "sha-mismatch")) {
        cJSON_AddStringToObject(args, "label", "ui_apps");
        cJSON_AddStringToObject(args, "sha256", "0000000000000000000000000000000000000000000000000000000000000000");
        assert(eh_install_op(args, NULL, err, sizeof(err)) == ESP_OK);
        assert(s_reboots == 0);
        for (size_t i = 0; i < 4096; i++) assert(s_ui_flash[i] == 0xff);
        cJSON *res = cJSON_Parse(s_pending);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(res, "name")), "install.failed"));
        cJSON_Delete(res);
    } else if (!strcmp(sc, "oversize")) {
        cJSON_AddStringToObject(args, "label", "ui_apps");
        cJSON_AddNumberToObject(args, "image_size", 0x3000);
        assert(eh_install_op(args, NULL, err, sizeof(err)) == ESP_OK);
        assert(s_erase_calls == 0 && s_write_calls == 0);
        cJSON *res = cJSON_Parse(s_pending);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(res, "name")), "install.failed"));
        cJSON_Delete(res);
    } else if (!strcmp(sc, "invalid-args")) {
        assert(eh_install_op(args, NULL, err, sizeof(err)) == ESP_ERR_INVALID_ARG);
        cJSON_AddStringToObject(args, "label", "ui_apps");
        cJSON_AddStringToObject(args, "sha256", "not-a-sha");
        assert(eh_install_op(args, NULL, err, sizeof(err)) == ESP_ERR_INVALID_ARG);
    } else {
        return 2;
    }
    cJSON_Delete(args);
    free(s_pending);
    return 0;
}
