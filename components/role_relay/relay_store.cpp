#include "relay_store.h"

#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "relay_store";

static const char *NVS_NAMESPACE = "cc_relay";
static const char *NVS_KEY       = "state";
static const char *NVS_KEY_BTNS  = "buttons";
constexpr uint8_t  BTNS_FORMAT   = 1;
static const char *NVS_KEY_LABELS = "labels";
constexpr uint8_t  LABELS_FORMAT  = 1;
constexpr size_t   MAX_BTNS      = 64;

// Bump when the record layout changes: an older record is then ignored, not misread
constexpr uint8_t STORE_FORMAT = 1;

// Largest queue and list the record can hold (the relay uses 32 and 6)
constexpr size_t MAX_Q = 32;
constexpr size_t MAX_R = 8;

struct __attribute__((packed)) StoreHeader {
    uint8_t format;
    uint8_t q_len;
    uint8_t r_len;
    uint8_t pkt_size;   // sizeof(CareConnectPacket) when written
};

static_assert(sizeof(StoredRequest) == 4, "StoredRequest must stay 4 bytes");

constexpr size_t MAX_RECORD = sizeof(StoreHeader) + MAX_Q * sizeof(CareConnectPacket) + MAX_R * sizeof(StoredRequest);

static nvs_handle_t s_nvs = 0;
static bool         s_ready = false;
static uint8_t      s_last[MAX_RECORD];
static uint8_t      s_buf[MAX_RECORD];   // Work buffer, kept off the relay task's stack
static size_t       s_last_len = 0;      // 0 = unknown, always write
static uint32_t     s_last_write_ms = 0;

bool relay_store_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // Partition full or from a newer NVS format: wipe it. Anything saved there is lost.
        ESP_LOGW(TAG, "NVS partition unusable (%s); erasing it", esp_err_to_name(err));
        if (nvs_flash_erase() == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed (%s). Calls will be kept in RAM only.", esp_err_to_name(err));
        return false;
    }
    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed (%s). Calls will be kept in RAM only.", esp_err_to_name(err));
        return false;
    }
    s_ready = true;
    return true;
}

bool relay_store_load(CareConnectPacket *q, size_t q_max, size_t *q_len,
                      StoredRequest *r, size_t r_max, size_t *r_len)
{
    *q_len = 0;
    *r_len = 0;
    if (!s_ready) {
        return false;
    }

    uint8_t *buf = s_buf;
    size_t len = sizeof(s_buf);
    const esp_err_t err = nvs_get_blob(s_nvs, NVS_KEY, buf, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Saved state unreadable (%s); starting empty", esp_err_to_name(err));
        return false;
    }

    StoreHeader h;
    if (len < sizeof(h)) {
        ESP_LOGW(TAG, "Saved state too short (%u bytes); ignored", static_cast<unsigned>(len));
        return false;
    }
    memcpy(&h, buf, sizeof(h));
    const size_t want = sizeof(h) + h.q_len * sizeof(CareConnectPacket) + h.r_len * sizeof(StoredRequest);
    if (h.format != STORE_FORMAT || h.pkt_size != sizeof(CareConnectPacket) || len != want ||
        h.q_len > MAX_Q || h.r_len > MAX_R) {
        ESP_LOGW(TAG, "Saved state from another firmware layout (format %u, %u bytes); ignored",
                 h.format, static_cast<unsigned>(len));
        return false;
    }

    const uint8_t *p = buf + sizeof(h);
    size_t nq = 0;
    for (size_t i = 0; i < h.q_len; ++i, p += sizeof(CareConnectPacket)) {
        CareConnectPacket pkt;
        memcpy(&pkt, p, sizeof(pkt));
        // Keep only well-formed forward frames; never let a bad record block the queue
        if (pkt.version != CC_PKT_VERSION || pkt.type != CC_TYPE_FWD ||
            !(cc_is_call_kind(pkt.alert_kind) || cc_is_button_status_kind(pkt.alert_kind))) {
            continue;
        }
        if (nq < q_max) {
            q[nq++] = pkt;
        }
    }
    size_t nr = 0;
    for (size_t i = 0; i < h.r_len; ++i, p += sizeof(StoredRequest)) {
        StoredRequest row;
        memcpy(&row, p, sizeof(row));
        if (!cc_is_call_kind(row.kind) || row.count == 0) {
            continue;
        }
        if (nr < r_max) {
            r[nr++] = row;
        }
    }
    *q_len = nq;
    *r_len = nr;

    // What is in flash now matches what was loaded only if nothing was dropped
    if (nq == h.q_len && nr == h.r_len) {
        memcpy(s_last, buf, len);
        s_last_len = len;
    }
    return true;
}

bool relay_store_save(const CareConnectPacket *q, size_t q_len, const StoredRequest *r, size_t r_len)
{
    if (!s_ready) {
        return false;
    }
    if (q_len > MAX_Q) {
        q_len = MAX_Q;
    }
    if (r_len > MAX_R) {
        r_len = MAX_R;
    }

    uint8_t *buf = s_buf;
    StoreHeader h = { STORE_FORMAT, static_cast<uint8_t>(q_len), static_cast<uint8_t>(r_len),
                      static_cast<uint8_t>(sizeof(CareConnectPacket)) };
    size_t len = 0;
    memcpy(buf, &h, sizeof(h));
    len += sizeof(h);
    memcpy(buf + len, q, q_len * sizeof(CareConnectPacket));
    len += q_len * sizeof(CareConnectPacket);
    memcpy(buf + len, r, r_len * sizeof(StoredRequest));
    len += r_len * sizeof(StoredRequest);

    // Nothing changed (for example a repeat press only moved a row): no flash write
    if (len == s_last_len && memcmp(buf, s_last, len) == 0) {
        return true;
    }

    const int64_t t0 = esp_timer_get_time();
    esp_err_t err = nvs_set_blob(s_nvs, NVS_KEY, buf, len);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    s_last_write_ms = static_cast<uint32_t>((esp_timer_get_time() - t0) / 1000LL);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Saving relay state failed (%s); queued calls are in RAM only", esp_err_to_name(err));
        s_last_len = 0;   // Unknown flash contents: write again next time
        return false;
    }
    memcpy(s_last, buf, len);
    s_last_len = len;
    return true;
}

bool relay_store_save_buttons(const uint16_t *ids, size_t n)
{
    if (!s_ready) {
        return false;
    }
    if (n > MAX_BTNS) {
        n = MAX_BTNS;
    }
    uint8_t buf[2 + MAX_BTNS * sizeof(uint16_t)];
    buf[0] = BTNS_FORMAT;
    buf[1] = static_cast<uint8_t>(n);
    memcpy(buf + 2, ids, n * sizeof(uint16_t));
    esp_err_t err = nvs_set_blob(s_nvs, NVS_KEY_BTNS, buf, 2 + n * sizeof(uint16_t));
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Saving the button list failed (%s)", esp_err_to_name(err));
        return false;
    }
    return true;
}

size_t relay_store_load_buttons(uint16_t *ids, size_t max)
{
    if (!s_ready) {
        return 0;
    }
    uint8_t buf[2 + MAX_BTNS * sizeof(uint16_t)];
    size_t len = sizeof(buf);
    if (nvs_get_blob(s_nvs, NVS_KEY_BTNS, buf, &len) != ESP_OK || len < 2 || buf[0] != BTNS_FORMAT ||
        len != 2 + buf[1] * sizeof(uint16_t)) {
        return 0;
    }
    size_t n = buf[1] < max ? buf[1] : max;
    memcpy(ids, buf + 2, n * sizeof(uint16_t));
    return n;
}

bool relay_store_save_labels(const CcLabelSet &set)
{
    if (!s_ready) {
        return false;
    }
    uint8_t buf[1 + sizeof(CcLabelSet)];
    buf[0] = LABELS_FORMAT;
    memcpy(buf + 1, &set, sizeof(set));
    esp_err_t err = nvs_set_blob(s_nvs, NVS_KEY_LABELS, buf, sizeof(buf));
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Saving the key labels failed (%s)", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool relay_store_load_labels(CcLabelSet *set)
{
    if (!s_ready) {
        return false;
    }
    uint8_t buf[1 + sizeof(CcLabelSet)];
    size_t len = sizeof(buf);
    if (nvs_get_blob(s_nvs, NVS_KEY_LABELS, buf, &len) != ESP_OK || len != sizeof(buf) || buf[0] != LABELS_FORMAT) {
        return false;
    }
    memcpy(set, buf + 1, sizeof(*set));
    return true;
}

uint32_t relay_store_last_write_ms(void)
{
    return s_last_write_ms;
}
