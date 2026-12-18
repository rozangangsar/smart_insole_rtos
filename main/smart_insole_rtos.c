#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/i2c.h"
#include "lwip/tcp.h"
#include "cJSON.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"

#if __has_include("wifi_credentials.h")
#include "wifi_credentials.h"
#else
#define WIFI_SSID ""
#define WIFI_PASS ""
#endif
#define HOST_IP "255.255.255.255"
#define UDP_COLLECTOR_PORT 9000
static uint32_t udp_boot_id;
#ifdef INSOLE_SIDE_LEFT
#define DEVICE_SIDE "LEFT"
#define DEVICE_SIDE_ID 0
#define BLE_DEVICE_NAME "SmartInsole-Left"
#define HOST_PORT 5006
#else
#define DEVICE_SIDE "RIGHT"
#define DEVICE_SIDE_ID 1
#define BLE_DEVICE_NAME "SmartInsole-Right"
#define HOST_PORT 5005
#endif

#ifndef FDC_RCOUNT
#define FDC_RCOUNT 2304
#endif
#ifndef FDC_SETTLECOUNT
#define FDC_SETTLECOUNT 2048
#endif
#ifndef FDC_LOOP_PERIOD_MS
#define FDC_LOOP_PERIOD_MS 20
#endif
#ifndef FDC_READ_POLL_MS
#define FDC_READ_POLL_MS 1
#endif
#ifndef FDC_I2C_HZ
#define FDC_I2C_HZ 400000
#endif
#ifndef FDC_PRESSURE_DIVISOR
#define FDC_PRESSURE_DIVISOR 2000
#endif

#define FDC_MUX_CONFIG 0xc20d
#define FDC_DECLARED_HZ 50
#define FDC_BASELINE_FRAMES 30
#define FSR_COUNT 8
#define IMU_COUNT 6
// Set to 1 to restore BMI160 initialization and sampling on both feet.
#define INSOLE_IMU_ENABLED 0

// Both insoles: GPIO13 to GND, internal pull-up, active LOW.
#define MODE_BUTTON_GPIO GPIO_NUM_13
#define MODE_HOLD_MS 2000
#define WIFI_CONNECTED_BIT BIT0

#define MODE_NAMESPACE "insole"
#define MODE_KEY "mode"

static const char *TAG = "SMART_INSOLE";

typedef enum {
    MODE_BLE = 0,
    MODE_WIFI = 1,
} operating_mode_t;

typedef struct {
    uint32_t seq;
    int64_t timestamp_us;
    uint32_t raw[FSR_COUNT];
    uint16_t pressure[FSR_COUNT];
    int16_t imu[IMU_COUNT];
    bool imu_valid;
    uint8_t sensor_valid_mask;
} sensor_sample_t;

// Versioned BLE protocol V1. Eight pressure values plus six IMU values = 50 bytes.
typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t version;
    uint8_t side;
    uint8_t flags;
    uint8_t fsr_count;
    uint16_t payload_length;
    uint32_t seq;
    int64_t timestamp_us;
    uint16_t pressure[FSR_COUNT];
    int16_t imu[IMU_COUNT];
    uint16_t crc16;
} ble_sensor_packet_t;

_Static_assert(sizeof(ble_sensor_packet_t) == 50,
               "BLE V1 eight-sensor packet must be 50 bytes");

typedef struct __attribute__((packed)) {
    uint8_t opcode;
    uint8_t version;
    uint16_t request_id;
} ble_sync_request_t;

typedef struct __attribute__((packed)) {
    uint8_t opcode;
    uint8_t version;
    uint16_t request_id;
    int64_t device_timestamp_us;
} ble_sync_response_t;

#define BLE_CLOCK_V2 2
typedef struct __attribute__((packed)) {
    uint8_t opcode;
    uint8_t version;
    uint16_t request_id;
    int64_t received_us;
    int64_t sent_us;
} ble_clock_v2_t;
_Static_assert(sizeof(ble_clock_v2_t) == 20, "BLE clock response size");

#define BLE_PACKET_MAGIC 0x5349
#define BLE_PROTOCOL_VERSION 1
#define BLE_FLAG_IMU 0x01
#define BLE_SYNC_REQUEST 0x01
#define BLE_SYNC_RESPONSE 0x02

static QueueHandle_t sample_queue;
static QueueHandle_t network_queue;
static volatile uint32_t network_drops;
typedef struct {
    struct sockaddr_in addr;
    uint8_t session[8];
} collector_t;
static QueueHandle_t collector_addresses;
static int udp_socket = -1;
static EventGroupHandle_t wifi_event_group;
static EventGroupHandle_t sensor_ready_event;
static operating_mode_t current_mode = MODE_BLE;
static bool mode_switching;
static portMUX_TYPE mode_mux = portMUX_INITIALIZER_UNLOCKED;

static uint16_t ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t ble_data_handle;
static uint16_t ble_control_handle;
static bool ble_notify_enabled;
static uint8_t ble_addr_type;
static const char *ble_device_name = BLE_DEVICE_NAME;

// Service: 7d2ea28a-f7bd-485a-bd9d-92ad6ecfe93e
static const ble_uuid128_t ble_service_uuid = BLE_UUID128_INIT(
    0x3e, 0xe9, 0xcf, 0x6e, 0xad, 0x92, 0x9d, 0xbd,
    0x5a, 0x48, 0xbd, 0xf7, 0x8a, 0xa2, 0x2e, 0x7d);

// Data: 8d53dc1d-1db7-4cd3-868b-8a527460aa84
static const ble_uuid128_t ble_data_uuid = BLE_UUID128_INIT(
    0x84, 0xaa, 0x60, 0x74, 0x52, 0x8a, 0x8b, 0x86,
    0xd3, 0x4c, 0xb7, 0x1d, 0x1d, 0xdc, 0x53, 0x8d);

// Control: 44b16861-5f8e-4f69-9f94-2a7d9c566f31
static const ble_uuid128_t ble_control_uuid = BLE_UUID128_INIT(
    0x31, 0x6f, 0x56, 0x9c, 0x7d, 0x2a, 0x94, 0x9f,
    0x69, 0x4f, 0x8e, 0x5f, 0x61, 0x68, 0xb1, 0x44);

static uint16_t crc16_ccitt(const void *data, size_t length)
{
    const uint8_t *bytes = data;
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < length; i++) {
        crc ^= (uint16_t)bytes[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static ble_sensor_packet_t encode_sample(const sensor_sample_t *sample)
{
    ble_sensor_packet_t packet = {
        .magic = BLE_PACKET_MAGIC,
        .version = BLE_PROTOCOL_VERSION,
        .side = DEVICE_SIDE_ID,
        .flags = BLE_FLAG_IMU | (sample->sensor_valid_mask != 0xff ? 0x02 : 0) | (!sample->imu_valid ? 0x04 : 0)
            | ((sample->sensor_valid_mask & 0x0f) != 0x0f ? 0x08 : 0)
            | ((sample->sensor_valid_mask & 0xf0) != 0xf0 ? 0x10 : 0),
        .fsr_count = FSR_COUNT,
        .payload_length = sizeof(ble_sensor_packet_t),
        .seq = sample->seq,
        .timestamp_us = sample->timestamp_us,
    };
    for (int ch = 0; ch < FSR_COUNT; ch++) {
        packet.pressure[ch] = sample->pressure[ch];
    }
    for (int i = 0; i < IMU_COUNT; i++) {
        packet.imu[i] = sample->imu[i];
    }
    packet.crc16 = crc16_ccitt(&packet, sizeof(packet) - sizeof(packet.crc16));
    return packet;
}

static const uint8_t selected_drive[2][4] = {
#ifdef INSOLE_SIDE_LEFT
    {24, 23, 26, 21}, // LEFT idle sweep 2026-12-05; loaded validation pending.
    {19, 17, 24, 20},
#else
    {26, 18, 28, 20}, // RIGHT idle sweep 2026-11-17; loaded validation pending.
    {22, 23, 27, 24},
#endif
};

static bool fdc_verified_sleep[2];
static bool fdc_ready[2];
static bool fdc_known[2];
static int64_t fdc_retry_at[2];
static uint32_t fdc_baseline[FSR_COUNT];
static bool fdc_baseline_ready[FSR_COUNT];
static bool imu_ready;
static uint8_t imu_address;
static int64_t imu_retry_at;
static int64_t imu_last_fresh;

static esp_err_t fdc_write_register(uint8_t address, uint8_t reg, uint16_t value)
{
    if (address >= 0x2a && address <= 0x2b && (reg == 0x1a || reg == 0x1c))
        fdc_verified_sleep[address - 0x2a] = false;
    const uint8_t bytes[] = {reg, value >> 8, value & 0xff};
    return i2c_master_write_to_device(I2C_NUM_0, address, bytes, sizeof(bytes),
                                      pdMS_TO_TICKS(100));
}

static esp_err_t fdc_read_register(uint8_t address, uint8_t reg, uint16_t *value)
{
    uint8_t bytes[2];
    esp_err_t error = i2c_master_write_read_device(
        I2C_NUM_0, address, &reg, 1, bytes, sizeof(bytes), pdMS_TO_TICKS(100));
    if (error == ESP_OK) *value = ((uint16_t)bytes[0] << 8) | bytes[1];
    return error;
}

static esp_err_t fdc_set_sleep(uint8_t address, bool asleep)
{
    if (address < 0x2a || address > 0x2b) return ESP_ERR_INVALID_ARG;
    unsigned index = address - 0x2a;
    if (asleep && fdc_verified_sleep[index]) return ESP_OK;
    fdc_verified_sleep[index] = false;
    uint16_t target = asleep ? 0x3481 : 0x1481, actual = 0;
    esp_err_t error = fdc_write_register(address, 0x1a, target);
    if (error != ESP_OK) return error;
    error = fdc_read_register(address, 0x1a, &actual);
    if (error != ESP_OK) return error;
    if (actual != target) return ESP_ERR_INVALID_RESPONSE;
    fdc_verified_sleep[index] = asleep;
    return ESP_OK;
}

static esp_err_t fdc_read_channel(uint8_t address, uint8_t channel,
                                  uint16_t *status, uint32_t *raw, uint16_t *flags)
{
    if (channel > 3) return ESP_ERR_INVALID_ARG;
    *raw = 0;
    *flags = 0;
    esp_err_t error = fdc_read_register(address, 0x18, status);
    if (error != ESP_OK || !(*status & (1u << (3 - channel)))) return error;
    uint16_t msb = 0, lsb = 0;
    error = fdc_read_register(address, channel * 2, &msb);
    if (error != ESP_OK) return error;
    error = fdc_read_register(address, channel * 2 + 1, &lsb);
    if (error != ESP_OK) return error;
    *raw = ((uint32_t)(msb & 0x0fff) << 16) | lsb;
    *flags = msb & 0x3000;
    return ESP_OK;
}

static esp_err_t fdc_sample_channel(uint8_t address, uint8_t channel,
                                    uint16_t *status, uint32_t *raw, uint16_t *flags)
{
    int64_t deadline_us = esp_timer_get_time() + 30000;
    do {
        esp_err_t error = fdc_read_channel(address, channel, status, raw, flags);
        if (error != ESP_OK || (*status & (1u << (3 - channel)))) return error;
        vTaskDelay(pdMS_TO_TICKS(FDC_READ_POLL_MS));
    } while (esp_timer_get_time() < deadline_us);
    return ESP_OK;
}

static esp_err_t configure_fdc(uint8_t address)
{
    esp_err_t error = fdc_write_register(address, 0x1c, 0x8000);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(10));
    const struct {
        uint8_t reg;
        uint16_t value;
    } settings[] = {
        {0x1a, 0x3481}, {0x08, FDC_RCOUNT}, {0x10, FDC_SETTLECOUNT},
        {0x14, 0x1001}, {0x1e, selected_drive[address - 0x2a][0] << 11},
        {0x09, FDC_RCOUNT}, {0x11, FDC_SETTLECOUNT}, {0x15, 0x1001},
        {0x1f, selected_drive[address - 0x2a][1] << 11},
        {0x0a, FDC_RCOUNT}, {0x12, FDC_SETTLECOUNT}, {0x16, 0x1001},
        {0x20, selected_drive[address - 0x2a][2] << 11},
        {0x0b, FDC_RCOUNT}, {0x13, FDC_SETTLECOUNT}, {0x17, 0x1001},
        {0x21, selected_drive[address - 0x2a][3] << 11},
        {0x19, 0x3821}, {0x1b, FDC_MUX_CONFIG}, {0x1a, 0x1481},
    };
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
        error = fdc_write_register(address, settings[i].reg, settings[i].value);
        if (error != ESP_OK) return error;
        uint16_t actual = 0;
        error = fdc_read_register(address, settings[i].reg, &actual);
        if (error != ESP_OK) return error;
        if (actual != settings[i].value) return ESP_ERR_INVALID_RESPONSE;
    }
    return fdc_set_sleep(address, true);
}

static esp_err_t fdc_probe(uint8_t board)
{
    uint8_t address = 0x2a + board;
    uint16_t manufacturer = 0, device = 0;
    esp_err_t error = fdc_read_register(address, 0x7e, &manufacturer);
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "FDC probe 0x%02X manufacturer read: %s", address, esp_err_to_name(error));
        return error;
    }
    error = fdc_read_register(address, 0x7f, &device);
    if (error != ESP_OK) return error;
    if (manufacturer != 0x5449 || device != 0x3055) return ESP_ERR_NOT_FOUND;
    fdc_known[board] = true;
    return configure_fdc(address);
}

static int16_t imu_signed_le(const uint8_t *p)
{
    uint16_t v = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    return v < 0x8000 ? (int16_t)v : (int16_t)((int32_t)v - 65536);
}

static esp_err_t imu_read(uint8_t address, uint8_t reg, uint8_t *data, size_t count)
{
    return i2c_master_write_read_device(I2C_NUM_0, address, &reg, 1, data, count,
                                        pdMS_TO_TICKS(100));
}

static esp_err_t imu_write(uint8_t address, uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_write_to_device(I2C_NUM_0, address, data, sizeof(data),
                                      pdMS_TO_TICKS(100));
}

static esp_err_t init_imu(uint8_t address)
{
    uint8_t id = 0;
    esp_err_t error = imu_read(address, 0x00, &id, 1);
    if (error != ESP_OK) return error;
    ESP_LOGI(TAG, "BMI160 address=0x%02X chip_id=0x%02X", address, id);
    if (id != 0xd1) return ESP_ERR_INVALID_RESPONSE;
    error = imu_write(address, 0x7e, 0xb6);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(200));
    error = imu_read(address, 0x00, &id, 1);
    if (error != ESP_OK) return error;
    if (id != 0xd1) return ESP_ERR_INVALID_RESPONSE;
    error = imu_write(address, 0x7e, 0x11);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(100));
    error = imu_write(address, 0x7e, 0x15);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(100));
    const uint8_t settings[][2] = {{0x40, 0x28}, {0x42, 0x28},
                                   {0x41, 0x03}, {0x43, 0x03}};
    for (unsigned i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
        uint8_t actual = 0;
        error = imu_write(address, settings[i][0], settings[i][1]);
        if (error != ESP_OK) return error;
        vTaskDelay(pdMS_TO_TICKS(10));
        error = imu_read(address, settings[i][0], &actual, 1);
        if (error != ESP_OK) return error;
        if (actual != settings[i][1]) return ESP_ERR_INVALID_RESPONSE;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    uint8_t pmu = 0;
    error = imu_read(address, 0x03, &pmu, 1);
    if (error != ESP_OK) return error;
    return (pmu & 0x3c) == 0x14 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static void initialise_imu(void)
{
    if (imu_ready || esp_timer_get_time() < imu_retry_at) return;
    for (uint8_t address = 0x68; address <= 0x69; address++) {
        esp_err_t error = init_imu(address);
        ESP_LOGI(TAG, "BMI160 init 0x%02X: %s", address, esp_err_to_name(error));
        if (error == ESP_OK) {
            imu_address = address;
            imu_ready = true;
            imu_last_fresh = esp_timer_get_time();
            ESP_LOGI(TAG, "BMI160 ready at 0x%02X", address);
            return;
        }
    }
    imu_retry_at = esp_timer_get_time() + 5000000;
}

static void read_imu(int16_t values[IMU_COUNT], bool *valid)
{
    *valid = false;
    if (!imu_ready) return;
    uint8_t status = 0, data[12];
    esp_err_t error = imu_read(imu_address, 0x1b, &status, 1);
    if (error == ESP_OK && (status & 0xc0) != 0xc0) {
        if (esp_timer_get_time() - imu_last_fresh <= 2000000) return;
        error = ESP_ERR_TIMEOUT;
    }
    if (error == ESP_OK)
        error = imu_read(imu_address, 0x0c, data, sizeof(data));
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "BMI160 recovery 0x%02X error=%s status=0x%02X stale_ms=%" PRIi64,
                 imu_address, esp_err_to_name(error), status,
                 (esp_timer_get_time() - imu_last_fresh) / 1000);
        imu_ready = false;
        imu_retry_at = esp_timer_get_time() + 5000000;
        return;
    }
    for (int i = 0; i < IMU_COUNT; i++) values[i] = imu_signed_le(data + i * 2);
    imu_last_fresh = esp_timer_get_time();
    *valid = true;
}

static void initialise_fdc(void)
{
    i2c_config_t config = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = 21,
        .scl_io_num = 22,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = FDC_I2C_HZ,
    };
    ESP_ERROR_CHECK(i2c_param_config(I2C_NUM_0, &config));
    ESP_ERROR_CHECK(i2c_driver_install(I2C_NUM_0, config.mode, 0, 0, 0));
    ESP_LOGI(TAG, "I2C SDA21=%d SCL22=%d clock=%dHz", gpio_get_level(GPIO_NUM_21), gpio_get_level(GPIO_NUM_22), FDC_I2C_HZ);
    for (uint8_t board = 0; board < 2; board++) {
        esp_err_t error = fdc_probe(board);
        fdc_ready[board] = error == ESP_OK;
        fdc_retry_at[board] = esp_timer_get_time() + 5000000;
        ESP_LOGI(TAG, "FDC 0x%02X %s", 0x2a + board,
                 fdc_ready[board] ? "ready" : esp_err_to_name(error));
    }
    if (INSOLE_IMU_ENABLED) initialise_imu();
    else ESP_LOGI(TAG, "BMI160 acquisition disabled (pressure-only)");
}

static void read_fdc_frame(uint32_t raw[FSR_COUNT], bool valid[FSR_COUNT])
{
    for (int i = 0; i < FSR_COUNT; i++) {
        raw[i] = 0;
        valid[i] = false;
    }
    for (uint8_t board = 0; board < 2; board++) {
        uint8_t address = 0x2a + board;
        if (!fdc_ready[board] && esp_timer_get_time() >= fdc_retry_at[board]) {
            esp_err_t error = fdc_probe(board);
            fdc_ready[board] = error == ESP_OK;
            fdc_retry_at[board] = esp_timer_get_time() + 5000000;
        }
        if (!fdc_ready[board]) continue;

        esp_err_t error = ESP_OK;
        if (fdc_known[1 - board]) error = fdc_set_sleep(0x2a + 1 - board, true);
        if (error == ESP_OK) error = fdc_set_sleep(address, true);
        uint16_t status[4] = {0}, flags[4] = {0};
        for (uint8_t ch = 0; ch < 4 && error == ESP_OK; ch++) {
            uint32_t discard = 0;
            error = fdc_read_channel(address, ch, &status[ch], &discard, &flags[ch]);
        }
        if (error == ESP_OK) error = fdc_set_sleep(address, false);
        for (uint8_t ch = 0; ch < 4 && error == ESP_OK; ch++) {
#ifdef INSOLE_SIDE_LEFT
            const uint8_t index = board * 4 + ch;
#else
            // RIGHT physical labels are reversed relative to the previous packet order.
            const uint8_t index = board * 4 + (3 - ch);
#endif
            error = fdc_sample_channel(address, ch, &status[ch], &raw[index],
                                       &flags[ch]);
            if (error == ESP_OK &&
                (!(status[ch] & (1u << (3 - ch))) ||
                 raw[index] == 0 || raw[index] == 0x0fffffff)) {
                raw[index] = 0;
            } else if (error == ESP_OK) {
                valid[index] = true;
                static uint16_t reads[2][4], warns[2][4];
                reads[board][ch]++;
                if ((flags[ch] & 0x1000) || ((status[ch] >> 14) == ch && (status[ch] & 0x0600)))
                    warns[board][ch]++;
                if (reads[board][ch] == 250) {
                    ESP_LOGI(TAG, "AMPSTAT %02x %u %u/250", address, ch, warns[board][ch]);
                    reads[board][ch] = warns[board][ch] = 0;
                }
            }
        }
        if (fdc_set_sleep(address, true) != ESP_OK) error = ESP_ERR_INVALID_RESPONSE;
        if (error != ESP_OK) {
            fdc_ready[board] = false;
            fdc_retry_at[board] = esp_timer_get_time() + 5000000;
        }
    }
    // Physical location -> previously displayed channel, operator press test 2026-11-17.
#ifdef INSOLE_SIDE_LEFT
    const uint8_t source_indices[8] = {3, 2, 1, 0, 7, 6, 5, 4};
#else
    const uint8_t source_indices[8] = {7, 6, 5, 4, 3, 2, 1, 0};
#endif
    uint32_t previous_raw[8];
    bool previous_valid[8];
    memcpy(previous_raw, raw, sizeof(previous_raw));
    memcpy(previous_valid, valid, sizeof(previous_valid));
    for (unsigned i = 0; i < 8; i++) {
        raw[i] = previous_raw[source_indices[i]];
        valid[i] = previous_valid[source_indices[i]];
    }
}

static void capture_baseline(void)
{
    uint64_t sums[FSR_COUNT] = {0};
    unsigned counts[FSR_COUNT] = {0};
    for (int frame = 0; frame < FDC_BASELINE_FRAMES; frame++) {
        uint32_t raw[FSR_COUNT];
        bool valid[FSR_COUNT];
        read_fdc_frame(raw, valid);
        for (int ch = 0; ch < FSR_COUNT; ch++) {
            if (valid[ch]) {
                sums[ch] += raw[ch];
                counts[ch]++;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(FDC_LOOP_PERIOD_MS));
    }
    for (int ch = 0; ch < FSR_COUNT; ch++) {
        if (counts[ch] >= FDC_BASELINE_FRAMES / 2) {
            fdc_baseline[ch] = (uint32_t)(sums[ch] / counts[ch]);
            fdc_baseline_ready[ch] = true;
        }
    }
    ESP_LOGI(TAG, "Baseline captured; boot the insole unloaded for correct pressure zero");
}

static uint16_t pressure_from_raw(uint8_t channel, uint32_t raw, bool valid)
{
    if (!valid || raw == 0) return 0;
    if (!fdc_baseline_ready[channel]) {
        fdc_baseline[channel] = raw;
        fdc_baseline_ready[channel] = true;
        return 0;
    }
    if (raw > fdc_baseline[channel] + 5000) {
        fdc_baseline[channel] += (raw - fdc_baseline[channel]) / 32;
    }
    uint32_t delta = raw < fdc_baseline[channel] ? fdc_baseline[channel] - raw : 0;
    uint32_t value = delta / FDC_PRESSURE_DIVISOR;
    return (uint16_t)(value > 65535 ? 65535 : value);
}

static void save_mode_and_restart(operating_mode_t next_mode)
{
    taskENTER_CRITICAL(&mode_mux);
    if (mode_switching) {
        taskEXIT_CRITICAL(&mode_mux);
        return;
    }
    mode_switching = true;
    taskEXIT_CRITICAL(&mode_mux);

    nvs_handle_t handle;
    ESP_ERROR_CHECK(nvs_open(MODE_NAMESPACE, NVS_READWRITE, &handle));
    ESP_ERROR_CHECK(nvs_set_u8(handle, MODE_KEY, (uint8_t)next_mode));
    ESP_ERROR_CHECK(nvs_commit(handle));
    nvs_close(handle);

    ESP_LOGW(TAG, "Switching mode %s -> %s",
             current_mode == MODE_BLE ? "BLE" : "TCP",
             next_mode == MODE_BLE ? "BLE" : "TCP");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static operating_mode_t load_mode(void)
{
    nvs_handle_t handle;
    uint8_t stored_mode = MODE_BLE;

    esp_err_t err = nvs_open(MODE_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return MODE_BLE;
    }
    ESP_ERROR_CHECK(err);
    err = nvs_get_u8(handle, MODE_KEY, &stored_mode);
    nvs_close(handle);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return MODE_BLE;
    }
    ESP_ERROR_CHECK(err);
    return stored_mode == MODE_WIFI ? MODE_WIFI : MODE_BLE;
}

static void mode_button_task(void *arg)
{
    bool pressing = false;
    TickType_t pressed_at = 0;
    TickType_t released_at = 0;
    bool release_pending = false;

    // Require a stable release after boot so a held button cannot toggle twice.
    unsigned released_samples = 0;
    ESP_LOGI(TAG, "Button GPIO%d initial=%d; release before holding 2s", MODE_BUTTON_GPIO, gpio_get_level(MODE_BUTTON_GPIO));
    while (released_samples < 3) {
        released_samples = gpio_get_level(MODE_BUTTON_GPIO) ? released_samples + 1 : 0;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "Button armed GPIO%d", MODE_BUTTON_GPIO);

    while (true) {
        bool pressed = gpio_get_level(MODE_BUTTON_GPIO) == 0;

        if (pressed && !pressing) {
            ESP_LOGI(TAG, "Button pressed GPIO%d", MODE_BUTTON_GPIO);
            pressing = true;
            pressed_at = xTaskGetTickCount();
        }
        if (pressed) {
            release_pending = false;
        } else if (pressing) {
            if (!release_pending) {
                released_at = xTaskGetTickCount();
                release_pending = true;
            } else if (xTaskGetTickCount() - released_at >= pdMS_TO_TICKS(150)) {
                TickType_t held = released_at - pressed_at;
                ESP_LOGI(TAG, "Button released after %ums", (unsigned)(held * portTICK_PERIOD_MS));
                pressing = false;
                release_pending = false;
                if (held >= pdMS_TO_TICKS(MODE_HOLD_MS)) {
                    operating_mode_t next = current_mode == MODE_BLE ? MODE_WIFI : MODE_BLE;
                    save_mode_and_restart(next);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}


static void mode_button_init(void)
{
    gpio_config_t config = {
        .pin_bit_mask = 1ULL << MODE_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&config));
    xTaskCreate(mode_button_task, "mode_button", 2048, NULL, 6, NULL);
}

static void sensor_task(void *arg)
{
    uint32_t seq = 0;
    int64_t rate_started_us = esp_timer_get_time();

    while (true) {
        const int64_t started_us = esp_timer_get_time();
        sensor_sample_t sample = {
            .seq = seq,
            .timestamp_us = esp_timer_get_time(),
        };
        uint32_t raw[FSR_COUNT];
        bool valid[FSR_COUNT];

        read_fdc_frame(raw, valid);
        for (int ch = 0; ch < FSR_COUNT; ch++) {
            sample.raw[ch] = raw[ch];
            sample.pressure[ch] = pressure_from_raw(ch, raw[ch], valid[ch]);
            if (valid[ch]) sample.sensor_valid_mask |= (1u << ch);
        }
        if (INSOLE_IMU_ENABLED) {
            if (!imu_ready) initialise_imu();
            read_imu(sample.imu, &sample.imu_valid);
        } else {
            memset(sample.imu, 0, sizeof(sample.imu));
            sample.imu_valid = false;
        }

        if (current_mode == MODE_BLE && xQueueSend(sample_queue, &sample, 0) != pdPASS && seq % 100 == 0) {
            ESP_LOGW(TAG, "BLE queue full, sample dropped");
        }
        if (current_mode == MODE_WIFI) {
            ble_sensor_packet_t frame = encode_sample(&sample);
            if (xQueueSend(network_queue, &frame, 0) != pdPASS) network_drops++;
        }

        if (seq % 300 == 0) {
            ESP_LOGI(TAG,
                     "seq=%" PRIu32 " p=%u,%u,%u,%u,%u,%u,%u,%u imu=%d sensor_valid_mask=0x%02X SDA=%d SCL=%d",
                     seq, sample.pressure[0], sample.pressure[1],
                     sample.pressure[2], sample.pressure[3],
                     sample.pressure[4], sample.pressure[5],
                     sample.pressure[6], sample.pressure[7],
                     sample.imu_valid, sample.sensor_valid_mask, gpio_get_level(GPIO_NUM_21), gpio_get_level(GPIO_NUM_22));
            if (seq > 0) ESP_LOGI(TAG, "Sampling target=%dHz actual=%.2fHz (since start)",
                FDC_DECLARED_HZ, seq * 1000000.0 / (esp_timer_get_time() - rate_started_us));
        }

        seq++;
        int64_t remaining_us = started_us + (int64_t)FDC_LOOP_PERIOD_MS * 1000 - esp_timer_get_time();
        if (remaining_us > (int64_t)portTICK_PERIOD_MS * 1000)
            vTaskDelay((TickType_t)(remaining_us / ((int64_t)portTICK_PERIOD_MS * 1000)));
        remaining_us = started_us + (int64_t)FDC_LOOP_PERIOD_MS * 1000 - esp_timer_get_time();
        if (remaining_us > 0) esp_rom_delay_us((uint32_t)remaining_us);
    }
}

static void start_sensor_task(void)
{
    sample_queue = xQueueCreate(64, sizeof(sensor_sample_t));
    network_queue = xQueueCreate(current_mode == MODE_WIFI ? 512 : 1, sizeof(ble_sensor_packet_t));
    if (sample_queue == NULL || network_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create sample queues");
        return;
    }
    xTaskCreatePinnedToCore(sensor_task, "sensor_task", 4096,
                            NULL, 5, NULL, 1);
}

static void sensor_setup_task(void *arg)
{
    initialise_fdc();
    capture_baseline();
    start_sensor_task();
    xEventGroupSetBits(sensor_ready_event, BIT0);
    vTaskDelete(NULL);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT &&
               event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        ESP_LOGW(TAG, "Wi-Fi disconnected, reconnecting...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = event_data;
        ESP_LOGI(TAG, "Wi-Fi connected. ESP IP: " IPSTR,
                 IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    if (wifi_event_group) return;
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *station = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_netif_set_hostname(station, "smart-insole"));

    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

}

static void wifi_init_sta(void)
{
    wifi_init();
    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };
    nvs_handle_t h;
    if (nvs_open("insole_wifi", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(wifi_config.sta);
        wifi_sta_config_t saved;
        if (nvs_get_blob(h, "station", &saved, &len) == ESP_OK && len == sizeof(saved))
            wifi_config.sta = saved;
        nvs_close(h);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    if (!wifi_config.sta.ssid[0]) {
        ESP_LOGW(TAG, "No station configured. Use BLE settings to configure Wi-Fi.");
        return;
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Connecting to configured Wi-Fi");
}

static void udp_sync_task(void *arg)
{
    char request[512];
    while (true) {
        if (udp_socket < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        struct sockaddr_in source;
        socklen_t source_length = sizeof(source);
        int received = recvfrom(udp_socket, request, sizeof(request) - 1, 0,
                                (struct sockaddr *)&source, &source_length);
        if (received <= 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if ((received == 15 && !memcmp(request,"SI-TCP2",7)) ||
            (received == 7 && !memcmp(request,"SI-TCP1",7))) {
            collector_t target = {.addr = source};
            if (received == 15) memcpy(target.session, request+7, 8);
            if (collector_addresses) xQueueOverwrite(collector_addresses, &target);
            continue;
        }
        request[received] = '\0';
        cJSON *root = cJSON_Parse(request);
        if (root == NULL) continue;
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
        const cJSON *nonce = cJSON_GetObjectItemCaseSensitive(root, "nonce");
        const cJSON *h1 = cJSON_GetObjectItemCaseSensitive(root, "h1_us");
        if (!cJSON_IsString(type) || strcmp(type->valuestring, "sync") != 0 ||
            !cJSON_IsString(nonce) || !cJSON_IsNumber(h1)) {
            cJSON_Delete(root);
            continue;
        }

        int64_t e2 = esp_timer_get_time();
        int64_t e3 = esp_timer_get_time();
        char reply[320];
        int length = snprintf(reply, sizeof(reply),
            "{\"v\":1,\"type\":\"sync_reply\",\"foot\":\"%s\","
            "\"device_id\":\"%s\",\"boot_id\":\"%08" PRIx32 "\","
            "\"nonce\":\"%s\",\"h1_us\":%.0f,"
            "\"e2_us\":%" PRIi64 ",\"e3_us\":%" PRIi64 ",\"t_us\":%" PRIi64 "}",
            DEVICE_SIDE_ID == 0 ? "left" : "right", BLE_DEVICE_NAME,
            udp_boot_id, nonce->valuestring, h1->valuedouble, e2, e3, e3);
        sendto(udp_socket, reply, length, 0, (struct sockaddr *)&source,
               source_length);
        cJSON_Delete(root);
    }
}

static void tcp_sender_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Unable to create UDP socket");
        vTaskDelete(NULL);
        return;
    }
    collector_addresses = xQueueCreate(1, sizeof(collector_t));
    assert(collector_addresses);
    int broadcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
    struct sockaddr_in local = {
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_family = AF_INET,
        .sin_port = htons(UDP_COLLECTOR_PORT),
    };
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) == 0) {
        udp_socket = sock;
        xTaskCreatePinnedToCore(udp_sync_task, "udp_sync", 4096,
                                NULL, 3, NULL, 0);
    } else {
        ESP_LOGW(TAG, "UDP bind failed; clock sync disabled");
    }

    struct sockaddr_in destination = {
        .sin_addr.s_addr = inet_addr(HOST_IP),
        .sin_family = AF_INET,
        .sin_port = htons(UDP_COLLECTOR_PORT),
    };
    if (udp_socket < 0) {
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    collector_t previous = {0};
    static ble_sensor_packet_t batch[28];
    size_t pending = 0;
    for (;;) {
        collector_t peer;
        xQueueReset(collector_addresses);
        sendto(sock, "SI-DISC2", 8, 0, (struct sockaddr *)&destination, sizeof(destination));
        if (xQueueReceive(collector_addresses, &peer, pdMS_TO_TICKS(750)) != pdPASS) {
            sendto(sock, "SI-DISC1", 8, 0, (struct sockaddr *)&destination,sizeof(destination));
            if (xQueueReceive(collector_addresses,&peer,pdMS_TO_TICKS(750)) != pdPASS) continue;
        }
        int stream = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (stream < 0) continue;
        struct timeval timeout = {.tv_sec = 10};
        setsockopt(stream, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (connect(stream, (struct sockaddr *)&peer.addr, sizeof(peer.addr)) == 0) {
            // Leave TCP coalescing enabled to avoid exhausting lwIP segments on small frames.
            ESP_LOGI(TAG, "TCP connected");
            const uint8_t legacy[8] = {0};
            if (!memcmp(peer.session, legacy, 8) || memcmp(peer.session, previous.session, 8) ||
                peer.addr.sin_addr.s_addr != previous.addr.sin_addr.s_addr || peer.addr.sin_port != previous.addr.sin_port) {
                xQueueReset(network_queue);
                pending = 0;
            }
            previous = peer;
            uint32_t sent = 0;
            const uint32_t drops_before = network_drops;
            bool connected = true;
            while (connected) {
                size_t count = pending;
                if (!count) {
                    if (xQueueReceive(network_queue,batch,portMAX_DELAY) != pdPASS) continue;
                    count = 1;
                }
                // Combine small writes while bounding the aggregation delay to 40 ms.
                TickType_t start = xTaskGetTickCount();
                while (count < 3) {
                    TickType_t elapsed = xTaskGetTickCount() - start;
                    TickType_t limit = pdMS_TO_TICKS(40);
                    if (elapsed >= limit || xQueueReceive(network_queue, &batch[count], limit - elapsed) != pdPASS) break;
                    count++;
                }
                while (count < sizeof(batch)/sizeof(batch[0]) && xQueueReceive(network_queue, &batch[count], 0) == pdPASS) count++;
                size_t offset = 0, length = count * sizeof(batch[0]);
                while (offset < length) {
                    int bytes = send(stream, ((char *)batch) + offset, length - offset, 0);
                    if (bytes <= 0) { ESP_LOGW(TAG, "TCP send failed errno=%d", errno); connected = false; break; }
                    offset += bytes;
                }
                size_t complete = offset / sizeof(batch[0]);
                pending = count - complete;
                if (pending) memmove(batch, batch+complete, pending*sizeof(batch[0]));
                if (connected) {
                    uint32_t previous = sent;
                    sent += count;
                    if (previous / 250 != sent / 250)
                        ESP_LOGI(TAG, "TCP sent=%" PRIu32 " dropped=%" PRIu32 " queued=%u",
                                 sent, network_drops - drops_before, (unsigned)uxQueueMessagesWaiting(network_queue));
                }
            }
        }
        close(stream);
    }
}

static void start_tcp_mode(void)
{
    ESP_LOGI(TAG, "TCP sample transport starting");
    wifi_init_sta();
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    xTaskCreatePinnedToCore(tcp_sender_task, "tcp_sender", 4096,
                            NULL, 4, NULL, 0);
}

static const ble_uuid128_t wifi_uuid = BLE_UUID128_INIT(
    0x33,0x6f,0x56,0x9c,0x7d,0x2a,0x94,0x9f,0x69,0x4f,0x8e,0x5f,0x61,0x68,0xb1,0x44);
#include "pair_transport.inc"

static void network_setup_task(void *arg)
{
    wifi_config_t candidate;
    for (;;) {
        if (xQueueReceive(profile_queue, &candidate, portMAX_DELAY) != pdTRUE) continue;
        wifi_config_t previous = {0};
        bool restore = current_mode == MODE_WIFI && esp_wifi_get_config(WIFI_IF_STA, &previous)==ESP_OK;
        esp_wifi_stop();
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        bool started = esp_wifi_set_config(WIFI_IF_STA, &candidate) == ESP_OK && esp_wifi_start() == ESP_OK;
        bool ok = started && (xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE,
                    pdMS_TO_TICKS(15000)) & WIFI_CONNECTED_BIT);
        if (started && (current_mode == MODE_BLE || !ok)) esp_wifi_stop();
        if (ok) {
            nvs_handle_t h;
            ok = nvs_open("insole_wifi", NVS_READWRITE, &h) == ESP_OK;
            if (ok) {
                ok = nvs_set_blob(h, "station", &candidate.sta, sizeof(candidate.sta)) == ESP_OK && nvs_commit(h) == ESP_OK;
                nvs_close(h);
            }
        }
        memset(&candidate, 0, sizeof(candidate));
        if (!ok && restore) {
            esp_wifi_stop();
            esp_wifi_set_config(WIFI_IF_STA, &previous);
            esp_wifi_start();
        }
        wifi_outcome = ok ? 1 : 0;
    }
}

static int ble_gatt_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    const int64_t received_us = esp_timer_get_time();
    if (attr_handle != ble_control_handle ||
        ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return 0;
    }

    ble_sync_request_t request;
    uint16_t length = 0;
    int rc = ble_hs_mbuf_to_flat(ctxt->om, &request, sizeof(request), &length);
    if (rc != 0 || length != sizeof(request) ||
        request.opcode != BLE_SYNC_REQUEST ||
        (request.version != BLE_PROTOCOL_VERSION && request.version != BLE_CLOCK_V2)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    if (request.version == BLE_CLOCK_V2) {
        ble_clock_v2_t clock_reply = {
            .opcode = BLE_SYNC_RESPONSE, .version = BLE_CLOCK_V2,
            .request_id = request.request_id, .received_us = received_us,
        };
        clock_reply.sent_us = esp_timer_get_time();
        struct os_mbuf *reply = ble_hs_mbuf_from_flat(&clock_reply, sizeof(clock_reply));
        if (!reply) return BLE_ATT_ERR_INSUFFICIENT_RES;
        ble_gatts_notify_custom(conn_handle, ble_control_handle, reply);
        return 0;
    }

    ble_sync_response_t response = {
        .opcode = BLE_SYNC_RESPONSE,
        .version = BLE_PROTOCOL_VERSION,
        .request_id = request.request_id,
        .device_timestamp_us = esp_timer_get_time(),
    };
    struct os_mbuf *buffer = ble_hs_mbuf_from_flat(&response, sizeof(response));
    if (buffer != NULL) {
        ble_gatts_notify_custom(conn_handle, ble_control_handle, buffer);
    }
    return 0;
}

static const struct ble_gatt_svc_def ble_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &ble_service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &ble_data_uuid.u,
                .access_cb = ble_gatt_access,
                .val_handle = &ble_data_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &ble_control_uuid.u,
                .access_cb = ble_gatt_access,
                .val_handle = &ble_control_handle,
                .flags = BLE_GATT_CHR_F_WRITE |
                         BLE_GATT_CHR_F_WRITE_NO_RSP |
                         BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &wifi_uuid.u,
                .access_cb = secure_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_READ,
            },
            {0},
        },
    },
    {0},
};

static void ble_advertise(void);

static int ble_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            ble_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "BLE connected");
        } else {
            ble_advertise();
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        pair_close();
        ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        ble_notify_enabled = false;
        ESP_LOGI(TAG, "BLE disconnected");
        ble_advertise();
        break;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == ble_data_handle) {
            ble_notify_enabled = event->subscribe.cur_notify;
            ESP_LOGI(TAG, "BLE notifications %s",
                     ble_notify_enabled ? "enabled" : "disabled");
        }
        break;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ble_advertise();
        break;

    default:
        break;
    }
    return 0;
}

static void ble_advertise(void)
{
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)ble_device_name;
    fields.name_len = strlen(ble_device_name);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE advertisement data failed: %d", rc);
        return;
    }

    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    rc = ble_gap_adv_start(ble_addr_type, NULL, BLE_HS_FOREVER,
                           &params, ble_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE advertising failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "BLE advertising as %s", ble_device_name);
    }
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    assert(rc == 0);
    rc = ble_hs_id_infer_auto(0, &ble_addr_type);
    assert(rc == 0);
    ble_advertise();
}

static void ble_on_reset(int reason)
{
    ESP_LOGE(TAG, "BLE host reset: %d", reason);
}

static void ble_host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ble_sender_task(void *arg)
{
    sensor_sample_t sample;

    while (true) {
        if (xQueueReceive(sample_queue, &sample, portMAX_DELAY) != pdPASS) {
            continue;
        }
        if (!ble_notify_enabled ||
            ble_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
            continue;
        }

        ble_sensor_packet_t packet = encode_sample(&sample);

        struct os_mbuf *buffer =
            ble_hs_mbuf_from_flat(&packet, sizeof(packet));
        if (buffer == NULL) {
            continue;
        }
        int rc = ble_gatts_notify_custom(
            ble_conn_handle, ble_data_handle, buffer);
        if (rc != 0 && sample.seq % 100 == 0) {
            ESP_LOGW(TAG, "BLE notification dropped: %d", rc);
        }
    }
}

static void start_ble_mode(void)
{
    ESP_LOGI(TAG, "BLE transport starting (%s)", DEVICE_SIDE);
    ESP_ERROR_CHECK(nimble_port_init());
    ble_att_set_preferred_mtu(517);
    wifi_init();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    profile_queue = xQueueCreate(1, sizeof(wifi_config_t));
    assert(profile_queue);
    BaseType_t created = xTaskCreate(network_setup_task, "wifi_setup", 4096, NULL, 4, NULL);
    assert(created == pdPASS);
    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(ble_services);
    assert(rc == 0);
    rc = ble_gatts_add_svcs(ble_services);
    assert(rc == 0);
    rc = ble_svc_gap_device_name_set(ble_device_name);
    assert(rc == 0);

    nimble_port_freertos_init(ble_host_task);
    if (current_mode == MODE_BLE) xTaskCreatePinnedToCore(ble_sender_task, "ble_sender", 4096,
                            NULL, 4, NULL, 0);
}

void app_main(void)
{
    udp_boot_id = esp_random();
    esp_err_t result = nvs_flash_init();
    if (result == ESP_ERR_NVS_NO_FREE_PAGES ||
        result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(result);

    current_mode = load_mode();
    ESP_LOGI(TAG, "Mode=%s side=%s button=GPIO13 hold=2000ms then release",
             current_mode == MODE_BLE ? "BLE" : "TCP", DEVICE_SIDE);
    ESP_LOGI(TAG, "FDC isolated=1 target=%dHz RCOUNT=%d SETTLECOUNT=%d I2C=%d; boot unloaded for baseline",
             FDC_DECLARED_HZ, FDC_RCOUNT, FDC_SETTLECOUNT, FDC_I2C_HZ);
    mode_button_init();

    sensor_ready_event = xEventGroupCreate();
    xTaskCreatePinnedToCore(sensor_setup_task, "sensor_setup", 4096,
                            NULL, 5, NULL, 1);
    xEventGroupWaitBits(sensor_ready_event, BIT0, pdFALSE, pdTRUE,
                        portMAX_DELAY);

    start_ble_mode();
    if (current_mode == MODE_WIFI) start_tcp_mode();
}
