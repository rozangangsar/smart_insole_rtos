#include "protocomm.h"
#include "protocomm_security2.h"
#include "esp_srp.h"
#include "pair_factory.h"

static QueueHandle_t profile_queue;
static volatile uint8_t wifi_outcome;
static uint32_t wifi_ticket;
static protocomm_t *pair_pc;
static uint16_t pair_conn;
static uint8_t *pair_reply;
static ssize_t pair_reply_len;
static bool factory_session;
static char owner_slot[15];
static int64_t next_factory_attempt;
typedef struct {
    uint8_t salt[16];
    uint8_t verifier[384];
} owner_record_t;
static owner_record_t owner_record;
static protocomm_security2_params_t pair_params;

static void pair_close(void)
{
    if (pair_pc) {
        protocomm_close_session(pair_pc, pair_conn);
        protocomm_delete(pair_pc);
        pair_pc = NULL;
    }
    free(pair_reply);
    pair_reply = NULL;
    pair_reply_len = 0;
}

static esp_err_t register_phone(const uint8_t *secret)
{
    char *salt = NULL, *verifier = NULL;
    int length = 0;
    esp_err_t err = esp_srp_gen_salt_verifier(SET_USER, strlen(SET_USER),
        (const char *)secret, 64, &salt, 16, &verifier, &length);
    if (err == ESP_OK && (length <= 0 || length > 384)) err = ESP_FAIL;
    if (err == ESP_OK) {
        owner_record_t record = {0};
        memcpy(record.salt, salt, 16);
        memcpy(record.verifier + 384 - length, verifier, length);
        nvs_handle_t h;
        err = nvs_open("paired_phones", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, owner_slot, &record, sizeof(record));
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
    }
    free(salt);
    free(verifier);
    return err;
}

static esp_err_t settings_command(uint32_t session, const uint8_t *in, ssize_t len,
                                 uint8_t **out, ssize_t *outlen, void *arg)
{
    if (!in || len < 1) return ESP_ERR_INVALID_ARG;
    *out = malloc(5);
    if (!*out) return ESP_ERR_NO_MEM;
    *outlen = 1;
    (*out)[0] = 0;
    if (factory_session && in[0] == 'P' && len == 65) {
        (*out)[0] = register_phone(in + 1) == ESP_OK;
    } else if (!factory_session && in[0] == 'W' && len >= 11 && len <= 97) {
        size_t n = in[1];
        if (n && n <= 32 && len >= 2+n+8 && len <= 2+n+63 &&
            !memchr(in+2, 0, len-2) && wifi_outcome != 2) {
            wifi_config_t candidate = {0};
            memcpy(candidate.sta.ssid, in+2, n);
            memcpy(candidate.sta.password, in+2+n, len-2-n);
            candidate.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
            wifi_ticket = esp_random();
            wifi_outcome = 2;
            if (xQueueSend(profile_queue, &candidate, 0) == pdTRUE) {
                (*out)[0] = 2;
                memcpy(*out+1, &wifi_ticket, 4);
                *outlen = 5;
            } else wifi_outcome = 0;
        }
    } else if (!factory_session && in[0] == 'S' && len == 5 && memcmp(in+1, &wifi_ticket, 4)==0)
        (*out)[0] = wifi_outcome;
    return ESP_OK;
}

// One GATT connection owns one Security 2 session. Each write is followed by a read.
static int secure_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (!pair_pc || conn != pair_conn || !pair_reply) return BLE_ATT_ERR_UNLIKELY;
        return os_mbuf_append(ctxt->om, pair_reply, pair_reply_len) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    uint8_t buf[512]; uint16_t len;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR || ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) || len<2)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    int skip = 1;
    if (buf[0] == 1 || buf[0] == 4) {
        if (len <= 13) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        pair_close();
        factory_session = buf[0] == 1;
        if (factory_session && esp_timer_get_time() < next_factory_attempt) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
        for (int i=1;i<=12;i++) if (!((buf[i]>='0' && buf[i]<='9')||(buf[i]>='a' && buf[i]<='f')))
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        memcpy(owner_slot, buf+1, 12); owner_slot[12]=0;
        skip = 13;
        if (factory_session) {
            next_factory_attempt = esp_timer_get_time() + 10000000;
            pair_params = (protocomm_security2_params_t){(const char*)factory_salt,16,(const char*)factory_verifier,384};
        } else {
            nvs_handle_t h;
            if (nvs_open("paired_phones", NVS_READONLY, &h)!=ESP_OK) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
            size_t n=sizeof(owner_record);
            esp_err_t err=nvs_get_blob(h, owner_slot, &owner_record, &n);
            nvs_close(h);
            if (err!=ESP_OK || n!=sizeof(owner_record)) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
            pair_params=(protocomm_security2_params_t){(const char*)owner_record.salt,16,(const char*)owner_record.verifier,384};
        }
        pair_conn = conn;
        pair_pc = protocomm_new();
        if (!pair_pc || protocomm_set_security(pair_pc,"session",&protocomm_security2,&pair_params)!=ESP_OK ||
            protocomm_add_endpoint(pair_pc,"settings",settings_command,NULL)!=ESP_OK ||
            protocomm_open_session(pair_pc,conn)!=ESP_OK) {
            pair_close(); return BLE_ATT_ERR_UNLIKELY;
        }
    } else if (!pair_pc || conn != pair_conn || (buf[0]!=2 && buf[0]!=3)) return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    free(pair_reply); pair_reply=NULL; pair_reply_len=0;
    if (protocomm_req_handle(pair_pc, buf[0]==3?"settings":"session", conn, buf+skip, len-skip,
                             &pair_reply,&pair_reply_len)!=ESP_OK || pair_reply_len>512) {
        if (factory_session) next_factory_attempt=esp_timer_get_time()+30000000;
        pair_close(); return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    return 0;
}
