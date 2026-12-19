#include "radio_hal.h"

#include <cstring>
#include <cstdint>
#include <cinttypes>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include <RadioLib.h>

#include "cc_airtime.h"
#include "cc_secure.h"

static const char *TAG = "radio_hal";

// ---------------------------------------------------------------------------
// Heltec WiFi LoRa 32 V3 Pin Definitions
// ---------------------------------------------------------------------------
constexpr gpio_num_t PIN_LORA_SCK   = GPIO_NUM_9;
constexpr gpio_num_t PIN_LORA_MISO  = GPIO_NUM_11;
constexpr gpio_num_t PIN_LORA_MOSI  = GPIO_NUM_10;
constexpr gpio_num_t PIN_LORA_NSS   = GPIO_NUM_8;
constexpr gpio_num_t PIN_LORA_DIO1  = GPIO_NUM_14;
constexpr gpio_num_t PIN_LORA_RST   = GPIO_NUM_12;
constexpr gpio_num_t PIN_LORA_BUSY  = GPIO_NUM_13;
constexpr gpio_num_t PIN_VEXT_CTRL  = GPIO_NUM_36;

// ---------------------------------------------------------------------------
// RadioLib Hardware Abstraction Layer for ESP-IDF
// ---------------------------------------------------------------------------
class EspHal : public RadioLibHal {
public:
    EspHal(int8_t sck, int8_t miso, int8_t mosi, spi_host_device_t host = SPI2_HOST)
        : RadioLibHal(GPIO_MODE_INPUT, GPIO_MODE_OUTPUT, 0, 1, GPIO_INTR_POSEDGE, GPIO_INTR_NEGEDGE),
          sck_(sck), miso_(miso), mosi_(mosi), host_(host), spi_handle_(nullptr) {}

    void init() override { spiBegin(); }
    void term() override { spiEnd(); }

    void pinMode(uint32_t pin, uint32_t mode) override {
        if (pin == RADIOLIB_NC) return;
        gpio_config_t conf = {
            .pin_bit_mask = (1ULL << pin),
            .mode = static_cast<gpio_mode_t>(mode),
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&conf);
    }

    void digitalWrite(uint32_t pin, uint32_t value) override {
        if (pin == RADIOLIB_NC) return;
        gpio_set_level(static_cast<gpio_num_t>(pin), value);
    }

    uint32_t digitalRead(uint32_t pin) override {
        if (pin == RADIOLIB_NC) return 0;
        return static_cast<uint32_t>(gpio_get_level(static_cast<gpio_num_t>(pin)));
    }

    void attachInterrupt(uint32_t interruptNum, void (*interruptCb)(void), uint32_t mode) override {
        if (interruptNum == RADIOLIB_NC) return;
        gpio_install_isr_service(0);
        gpio_set_intr_type(static_cast<gpio_num_t>(interruptNum), static_cast<gpio_int_type_t>(mode & 0x7));
        gpio_isr_handler_add(static_cast<gpio_num_t>(interruptNum), reinterpret_cast<gpio_isr_t>(interruptCb), nullptr);
    }

    void detachInterrupt(uint32_t interruptNum) override {
        if (interruptNum == RADIOLIB_NC) return;
        gpio_isr_handler_remove(static_cast<gpio_num_t>(interruptNum));
        gpio_set_intr_type(static_cast<gpio_num_t>(interruptNum), GPIO_INTR_DISABLE);
    }

    void delay(unsigned long ms) override { vTaskDelay(pdMS_TO_TICKS(ms)); }
    void delayMicroseconds(unsigned long us) override { esp_rom_delay_us(us); }
    unsigned long millis() override { return static_cast<unsigned long>(esp_timer_get_time() / 1000ULL); }
    unsigned long micros() override { return static_cast<unsigned long>(esp_timer_get_time()); }

    long pulseIn(uint32_t pin, uint32_t state, unsigned long timeout) override {
        if (pin == RADIOLIB_NC) return 0;
        uint32_t start = micros();
        while (digitalRead(pin) != state) { if ((micros() - start) > timeout) return 0; }
        uint32_t pulseStart = micros();
        while (digitalRead(pin) == state) { if ((micros() - pulseStart) > timeout) return 0; }
        return static_cast<long>(micros() - pulseStart);
    }

    void spiBegin() {
        if (spi_handle_ != nullptr) return;

        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = mosi_;
        buscfg.miso_io_num = miso_;
        buscfg.sclk_io_num = sck_;
        buscfg.quadwp_io_num = -1;
        buscfg.quadhd_io_num = -1;
        buscfg.max_transfer_sz = 256;
        spi_bus_initialize(host_, &buscfg, SPI_DMA_CH_AUTO);

        spi_device_interface_config_t devcfg = {};
        devcfg.clock_speed_hz = 2 * 1000 * 1000; // 2 MHz
        devcfg.mode = 0;
        devcfg.spics_io_num = -1; // NSS managed manually via RadioLib
        devcfg.queue_size = 1;
        spi_bus_add_device(host_, &devcfg, &spi_handle_);
    }

    void spiBeginTransaction() override {}

    void spiTransfer(uint8_t* out, size_t len, uint8_t* in) override {
        if (!spi_handle_) return;
        spi_transaction_t t = {};
        t.length = len * 8;
        t.tx_buffer = out;
        t.rx_buffer = in;
        spi_device_polling_transmit(spi_handle_, &t);
    }

    void spiEndTransaction() override {}

    void spiEnd() {
        if (spi_handle_) {
            spi_bus_remove_device(spi_handle_);
            spi_handle_ = nullptr;
            spi_bus_free(host_);
        }
    }

private:
    int8_t sck_, miso_, mosi_;
    spi_host_device_t host_;
    spi_device_handle_t spi_handle_;
};

static EspHal* s_hal = nullptr;
static SX1262* s_radio = nullptr;
static volatile bool s_dio1_flag = false;
static bool s_in_rx_mode = false;
static int16_t s_last_rssi = 0;
static uint32_t s_freq_hz = CONFIG_CC_LORA_FREQ_HZ;
static uint32_t s_toa_ms = 0;
static uint32_t s_toa_ext_ms = 0;
static uint8_t  s_rx_ext[sizeof(CcLabel)];
static bool     s_rx_has_ext = false;
static uint8_t  s_sf = CONFIG_CC_LORA_SF;

static void IRAM_ATTR on_dio1_interrupt(void) {
    s_dio1_flag = true;
}

// ---------------------------------------------------------------------------
// Signed frames (CC_LORA_SECURE)
// ---------------------------------------------------------------------------
#if CONFIG_CC_LORA_SECURE
constexpr size_t   FRAME_LEN   = CC_FRAME_LEN;
constexpr size_t   FRAME_EXT_LEN = CC_FRAME_EXT_LEN;
constexpr bool     SIGNED      = true;
#else
constexpr size_t   FRAME_LEN   = CC_PLAIN_LEN;
constexpr size_t   FRAME_EXT_LEN = CC_PLAIN_LEN + sizeof(CcLabel);
constexpr bool     SIGNED      = false;
#endif

static uint16_t  s_last_sender = 0;
static uint32_t  s_bad_mic = 0;
static uint32_t  s_replayed = 0;
[[maybe_unused]] static uint16_t s_node_id = 0;

#if CONFIG_CC_LORA_SECURE
constexpr uint32_t CTR_MAGIC   = 0xCC5EC0DEu;
static uint8_t   s_key[CC_KEY_LEN];
static ReplayGuard s_guard;

// Frame counter = epoch << 16 | sequence. The sequence lives in RTC memory, so a patient
// button keeps counting through deep sleep without touching flash. The epoch is in flash
// (NVS) and goes up by one at every power-up (and every 65536 frames), so a board's
// counters are always higher than anything it sent before.
RTC_DATA_ATTR static uint32_t s_ctr_magic;
RTC_DATA_ATTR static uint16_t s_ctr_epoch;
RTC_DATA_ATTR static uint16_t s_ctr_seq;

static uint16_t bump_epoch(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        if (nvs_flash_erase() == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    nvs_handle_t h;
    if (err == ESP_OK && nvs_open("cc_radio", NVS_READWRITE, &h) == ESP_OK) {
        uint16_t epoch = 0;
        nvs_get_u16(h, "epoch", &epoch);    // 0 when never saved
        epoch++;
        const bool saved = nvs_set_u16(h, "epoch", epoch) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
        if (saved) {
            return epoch;
        }
    }
    // No flash: a random epoch is still very unlikely to be below the last one
    ESP_LOGE(TAG, "Could not save the frame counter epoch; using a random one");
    return static_cast<uint16_t>(0x8000 | (esp_random() & 0x7FFF));
}

static uint32_t next_counter(void)
{
    if (s_ctr_magic != CTR_MAGIC || s_ctr_seq == 0xFFFF) {
        s_ctr_epoch = bump_epoch();
        s_ctr_seq = 0;
        s_ctr_magic = CTR_MAGIC;
        ESP_LOGI(TAG, "Frame counter epoch %u", s_ctr_epoch);
    }
    return (static_cast<uint32_t>(s_ctr_epoch) << 16) | ++s_ctr_seq;
}
#endif  // CONFIG_CC_LORA_SECURE

// ---------------------------------------------------------------------------
// Hourly airtime limit (CC_RADIO_AIRTIME_*)
// ---------------------------------------------------------------------------
#if CONFIG_CC_RADIO_AIRTIME_LIMIT
constexpr uint32_t AIR_LIMIT_MS   = static_cast<uint32_t>(CONFIG_CC_RADIO_AIRTIME_PERMILLE) * 3600u;
constexpr uint32_t AIR_ROUTINE_MS = AIR_LIMIT_MS * static_cast<uint32_t>(CONFIG_CC_RADIO_AIRTIME_ROUTINE_PCT) / 100u;
#if CONFIG_CC_RADIO_AIRTIME_CALLS_OVER_LIMIT
constexpr bool     AIR_CALLS_OVER = true;
#else
constexpr bool     AIR_CALLS_OVER = false;
#endif
#else
constexpr uint32_t AIR_LIMIT_MS   = 0;
#endif

// In RTC memory that resets do not clear: the count survives deep sleep (patient buttons),
// watchdog and software resets. After a power-up it is random and cc_air_valid() fails.
// The clock is the RTC-based system time, which keeps running through the same events.
RTC_NOINIT_ATTR static CcAirLedger s_air;
static uint32_t s_air_held = 0;
[[maybe_unused]] static uint32_t s_air_over = 0;

static uint32_t air_now_s(void)
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<uint32_t>(tv.tv_sec);
}

static void air_init(void)
{
    const uint32_t now_min = air_now_s() / 60;
    if (!cc_air_valid(s_air)) {
        cc_air_reset(s_air, now_min);
    }
    cc_air_advance(s_air, now_min);
#if CONFIG_CC_RADIO_AIRTIME_LIMIT
    ESP_LOGI(TAG, "Airtime limit %u.%u%% an hour (%" PRIu32 " ms; routine frames up to %" PRIu32 " ms). Used: %" PRIu32 " ms",
             CONFIG_CC_RADIO_AIRTIME_PERMILLE / 10, CONFIG_CC_RADIO_AIRTIME_PERMILLE % 10, AIR_LIMIT_MS, AIR_ROUTINE_MS,
             cc_air_used(s_air));
#else
    ESP_LOGW(TAG, "Airtime limit is OFF (LoRa Radio -> Keep to an hourly airtime limit)");
#endif
}

static CcAirClass air_class(const CareConnectPacket *pkt, radio_prio_t prio)
{
    switch (prio) {
    case RADIO_PRIO_CALL:    return CcAirClass::CALL;
    case RADIO_PRIO_ROUTINE: return CcAirClass::ROUTINE;
    default:                 return pkt ? cc_air_class(*pkt) : CcAirClass::ROUTINE;
    }
}

[[maybe_unused]] static uint32_t air_cap_ms(CcAirClass cls)
{
#if CONFIG_CC_RADIO_AIRTIME_LIMIT
    return cls == CcAirClass::CALL ? AIR_LIMIT_MS : AIR_ROUTINE_MS;
#else
    return 0;
#endif
}

/** @return true if the frame may go out; counts calls sent over the limit */
static bool air_allows(CcAirClass cls, uint32_t toa_ms, bool sending)
{
#if CONFIG_CC_RADIO_AIRTIME_LIMIT
    cc_air_advance(s_air, air_now_s() / 60);
    const uint32_t used = cc_air_used(s_air);
    if (used + toa_ms <= air_cap_ms(cls)) {
        return true;
    }
    if (cls == CcAirClass::CALL && AIR_CALLS_OVER) {
        if (sending && (s_air_over++ % 10) == 0) {
            ESP_LOGW(TAG, "Call sent OVER the hourly airtime limit (%" PRIu32 " of %" PRIu32 " ms used; %" PRIu32 " so far)",
                     used, AIR_LIMIT_MS, s_air_over);
        }
        return true;
    }
    return false;
#else
    (void)cls;
    (void)toa_ms;
    (void)sending;
    return true;
#endif
}

static bool secure_init(void)
{
#if CONFIG_CC_LORA_SECURE
    if (!cc_parse_key(CONFIG_CC_LORA_NETWORK_KEY, s_key)) {
        ESP_LOGE(TAG, "Network key must be 32 hex characters (LoRa Radio -> Network key). Radio stays off.");
        return false;
    }
    static const char *DEFAULT_KEY = "6b3e1c9a52f04d87a1e6c3b9d2f05e74";
    if (strcmp(CONFIG_CC_LORA_NETWORK_KEY, DEFAULT_KEY) == 0) {
        ESP_LOGW(TAG, "Using the DEFAULT network key. Set your own before any real installation.");
    }
    if (s_ctr_magic != CTR_MAGIC) {
        next_counter();     // Bumps the epoch now, at power-up, not on the first send
        s_ctr_seq--;        // ... without using a counter value
    }
#endif
    return true;
}

bool radio_init(void)
{
    ESP_LOGI(TAG, "Initializing Radio (SX1262 on Heltec V3)...");

    // Enable Vext power rail on Heltec V3 (GPIO 36 LOW)
    gpio_config_t vext_cfg = {
        .pin_bit_mask = 1ULL << PIN_VEXT_CTRL,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&vext_cfg);
    gpio_set_level(PIN_VEXT_CTRL, 0);
    vTaskDelay(pdMS_TO_TICKS(10));

    if (!s_hal) {
        s_hal = new EspHal(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, SPI2_HOST);
    }

    if (!s_radio) {
        Module* mod = new Module(s_hal, PIN_LORA_NSS, PIN_LORA_DIO1, PIN_LORA_RST, PIN_LORA_BUSY);
        s_radio = new SX1262(mod);
    }

    // Floor channel from menuconfig, 125.0 kHz BW, CR 4/5 (5), Sync Word 0x12, Preamble 8
    s_freq_hz = CONFIG_CC_LORA_FREQ_HZ;
    s_sf = CONFIG_CC_LORA_SF;
    int16_t state = s_radio->begin(static_cast<float>(s_freq_hz) / 1e6f, 125.0f, CONFIG_CC_LORA_SF, 5, 0x12,
                                   CONFIG_CC_LORA_TX_DBM, 8, 1.8f, false);
    if (state != RADIOLIB_ERR_NONE) {
        ESP_LOGE(TAG, "SX1262 begin failed with error code: %d", state);
        return false;
    }

    s_radio->setTCXO(1.8f);
    s_radio->setDio2AsRfSwitch(true);
    s_radio->setDio1Action(on_dio1_interrupt);

    s_in_rx_mode = false;
    s_dio1_flag = false;

    if (!secure_init()) {
        return false;
    }

    s_toa_ms = static_cast<uint32_t>((s_radio->getTimeOnAir(FRAME_LEN) + 999) / 1000);
    s_toa_ext_ms = static_cast<uint32_t>((s_radio->getTimeOnAir(FRAME_EXT_LEN) + 999) / 1000);
    air_init();

    ESP_LOGI(TAG, "SX1262 initialized (%.4f MHz, BW 125 kHz, SF%d, CR 4/5, Sync 0x12, %d dBm, TCXO 1.8V, %u ms per frame%s)",
             static_cast<double>(s_freq_hz) / 1e6, CONFIG_CC_LORA_SF, CONFIG_CC_LORA_TX_DBM,
             static_cast<unsigned>(s_toa_ms), SIGNED ? ", signed" : ", NOT SIGNED");
    return true;
}

radio_tx_result_t radio_send(const CareConnectPacket* pkt, radio_prio_t prio)
{
    if (!s_radio || !pkt) return RADIO_TX_FAILED;
    const CcAirClass cls = air_class(pkt, prio);
    if (!air_allows(cls, s_toa_ms, true)) {
        if ((s_air_held++ % 20) == 0) {
            ESP_LOGW(TAG, "Held back a %s frame (type %u): hourly airtime limit (%" PRIu32 " ms used, %" PRIu32 " held so far)",
                     cls == CcAirClass::CALL ? "call" : "routine", pkt->type, cc_air_used(s_air), s_air_held);
        }
        return RADIO_TX_NO_AIRTIME;
    }
    s_in_rx_mode = false;
    s_dio1_flag = false;
#if CONFIG_CC_LORA_SECURE
    uint8_t frame[CC_FRAME_LEN];
    cc_frame_seal(*pkt, s_node_id, next_counter(), s_key, frame);
    int16_t state = s_radio->transmit(frame, CC_FRAME_LEN);
#else
    int16_t state = s_radio->transmit(const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(pkt)), sizeof(CareConnectPacket));
#endif
    // Counted even on an error: the radio may have been on air
    cc_air_add(s_air, air_now_s() / 60, s_toa_ms);
    return (state == RADIOLIB_ERR_NONE) ? RADIO_TX_OK : RADIO_TX_FAILED;
}

radio_tx_result_t radio_send_ext(const CareConnectPacket* pkt, const void* ext, radio_prio_t prio)
{
    if (!s_radio || !pkt || !ext) return RADIO_TX_FAILED;
    const CcAirClass cls = air_class(pkt, prio);
    if (!air_allows(cls, s_toa_ext_ms, true)) {
        if ((s_air_held++ % 20) == 0) {
            ESP_LOGW(TAG, "Held back a %s frame (type %u, with extension): hourly airtime limit (%" PRIu32 " ms used)",
                     cls == CcAirClass::CALL ? "call" : "routine", pkt->type, cc_air_used(s_air));
        }
        return RADIO_TX_NO_AIRTIME;
    }
    s_in_rx_mode = false;
    s_dio1_flag = false;
    uint8_t frame[FRAME_EXT_LEN];
#if CONFIG_CC_LORA_SECURE
    cc_frame_seal_ext(*pkt, static_cast<const uint8_t*>(ext), s_node_id, next_counter(), s_key, frame);
#else
    memcpy(frame, pkt, sizeof(CareConnectPacket));
    memcpy(frame + sizeof(CareConnectPacket), ext, sizeof(CcLabel));
#endif
    const int16_t state = s_radio->transmit(frame, FRAME_EXT_LEN);
    cc_air_add(s_air, air_now_s() / 60, s_toa_ext_ms);
    return (state == RADIOLIB_ERR_NONE) ? RADIO_TX_OK : RADIO_TX_FAILED;
}

bool radio_last_ext(void* out)
{
    if (!s_rx_has_ext || !out) return false;
    memcpy(out, s_rx_ext, sizeof(s_rx_ext));
    return true;
}

uint32_t radio_time_on_air_ext_ms(void)
{
    return s_toa_ext_ms;
}

bool radio_transmit(const CareConnectPacket* pkt)
{
    return radio_send(pkt, RADIO_PRIO_AUTO) == RADIO_TX_OK;
}

bool radio_airtime_allows(const CareConnectPacket* pkt, radio_prio_t prio, uint32_t toa_ms)
{
    return air_allows(air_class(pkt, prio), toa_ms ? toa_ms : s_toa_ms, false);
}

uint32_t radio_airtime_wait_s(const CareConnectPacket* pkt, radio_prio_t prio, uint32_t toa_ms)
{
    const CcAirClass cls = air_class(pkt, prio);
    const uint32_t need = toa_ms ? toa_ms : s_toa_ms;
    if (air_allows(cls, need, false)) {
        return 0;
    }
    return cc_air_wait_s(s_air, air_now_s(), need, air_cap_ms(cls));
}

void radio_airtime_stats(uint32_t *used_ms, uint32_t *limit_ms, uint32_t *held)
{
    cc_air_advance(s_air, air_now_s() / 60);
    if (used_ms)  *used_ms = cc_air_used(s_air);
    if (limit_ms) *limit_ms = AIR_LIMIT_MS;
    if (held)     *held = s_air_held;
}

uint32_t radio_airtime_permille(void)
{
    cc_air_advance(s_air, air_now_s() / 60);
    return (cc_air_used(s_air) + 1800u) / 3600u;
}

bool radio_start_receive(void)
{
    if (!s_radio) return false;
    s_dio1_flag = false;
    int16_t state = s_radio->startReceive();
    if (state == RADIOLIB_ERR_NONE) {
        s_in_rx_mode = true;
        return true;
    }
    s_in_rx_mode = false;
    return false;
}

bool radio_try_read(CareConnectPacket* pkt)
{
    if (!s_radio || !pkt) return false;

    if (s_dio1_flag || gpio_get_level(PIN_LORA_DIO1) == 1) {
        s_dio1_flag = false;
        uint8_t buf[64];
        const size_t len = s_radio->getPacketLength();
        int16_t state = s_radio->readData(buf, len < sizeof(buf) ? len : sizeof(buf));
        if (state == RADIOLIB_ERR_NONE) {
#if CONFIG_CC_LORA_SECURE
            uint16_t sender = 0;
            uint32_t counter = 0;
            bool has_ext = false;
            const CcOpen res = cc_frame_open_any(buf, len, s_key, pkt, s_rx_ext, &has_ext, &sender, &counter);
            bool ok = (res == CcOpen::OK);
            if (res == CcOpen::BAD_MIC || (res == CcOpen::BAD_LENGTH && len == CC_PLAIN_LEN)) {
                // Wrong key, another network, damage, or an unsigned frame from old firmware
                if ((s_bad_mic++ % 50) == 0) {
                    ESP_LOGW(TAG, "Dropped a frame with a bad signature (%u bytes, %" PRIu32 " so far)",
                             static_cast<unsigned>(len), s_bad_mic);
                }
            } else if (ok && !s_guard.accept(sender, counter, static_cast<uint32_t>(esp_timer_get_time() / 1000))) {
                ok = false;
                if ((s_replayed++ % 20) == 0) {
                    ESP_LOGW(TAG, "Dropped a replayed frame from 0x%04X (counter %" PRIu32 ", %" PRIu32 " so far)",
                             sender, counter, s_replayed);
                }
            }
            if (!ok) {
                s_radio->startReceive();
                s_in_rx_mode = true;
                return false;
            }
            s_last_sender = sender;
            s_rx_has_ext = has_ext;
#else
            if (len != sizeof(CareConnectPacket) && len != FRAME_EXT_LEN) {
                s_radio->startReceive();
                s_in_rx_mode = true;
                return false;
            }
            memcpy(pkt, buf, sizeof(CareConnectPacket));
            s_rx_has_ext = (len == FRAME_EXT_LEN);
            if (s_rx_has_ext) {
                memcpy(s_rx_ext, buf + sizeof(CareConnectPacket), sizeof(s_rx_ext));
            }
#endif
            s_last_rssi = static_cast<int16_t>(s_radio->getRSSI());
            s_in_rx_mode = false;
            return true;
        } else {
            ESP_LOGW(TAG, "readData error: %d, resuming RX", state);
            s_radio->startReceive();
            s_in_rx_mode = true;
        }
    }
    return false;
}

bool radio_receive_blocking(CareConnectPacket* pkt, int timeout_ms)
{
    if (!s_radio || !pkt) return false;

    // Only initiate receive if the radio is not currently receiving
    if (!s_in_rx_mode) {
        if (!radio_start_receive()) {
            return false;
        }
    }

    const int poll_step_ms = 10;
    int elapsed_ms = 0;

    while (timeout_ms <= 0 || elapsed_ms < timeout_ms) {
        if (radio_try_read(pkt)) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(poll_step_ms));
        elapsed_ms += poll_step_ms;
    }
    return false;
}

void radio_sleep(void)
{
    if (s_radio) {
        s_in_rx_mode = false;
        s_radio->sleep();
        ESP_LOGI(TAG, "SX1262 put to sleep");
    }
}

int16_t radio_get_last_rssi(void)
{
    return s_last_rssi;
}

void radio_set_node_id(uint16_t id)
{
    s_node_id = id;
}

uint16_t radio_last_sender(void)
{
    return s_last_sender;
}

void radio_auth_stats(uint32_t *bad_mic, uint32_t *replayed)
{
    *bad_mic = s_bad_mic;
    *replayed = s_replayed;
}

bool radio_channel_busy(void)
{
    if (!s_radio) return false;
    s_in_rx_mode = false;
    s_dio1_flag = false;
    const int16_t state = s_radio->scanChannel();
    s_dio1_flag = false;  // CAD also raises DIO1; don't let it look like a received packet
    return state == RADIOLIB_LORA_DETECTED;
}

bool radio_set_frequency(uint32_t freq_hz)
{
    if (!s_radio) return false;
    if (freq_hz == s_freq_hz) return true;
    s_in_rx_mode = false;
    s_dio1_flag = false;
    const int16_t state = s_radio->setFrequency(static_cast<float>(freq_hz) / 1e6f);
    if (state != RADIOLIB_ERR_NONE) {
        ESP_LOGE(TAG, "setFrequency(%" PRIu32 ") failed: %d", freq_hz, state);
        return false;
    }
    s_freq_hz = freq_hz;
    return true;
}

uint32_t radio_frequency_hz(void)
{
    return s_freq_hz;
}

uint32_t radio_time_on_air_ms(void)
{
    return s_toa_ms;
}

bool radio_set_sf(uint8_t sf)
{
    if (!s_radio) return false;
    if (sf == s_sf) return true;
    s_in_rx_mode = false;
    s_dio1_flag = false;
    s_radio->standby();
    const int16_t state = s_radio->setSpreadingFactor(sf);
    if (state != RADIOLIB_ERR_NONE) {
        ESP_LOGE(TAG, "setSpreadingFactor(%u) failed: %d", sf, state);
        return false;
    }
    s_sf = sf;
    s_toa_ms = static_cast<uint32_t>((s_radio->getTimeOnAir(FRAME_LEN) + 999) / 1000);
    s_toa_ext_ms = static_cast<uint32_t>((s_radio->getTimeOnAir(FRAME_EXT_LEN) + 999) / 1000);
    return true;
}

uint8_t radio_sf(void)
{
    return s_sf;
}
