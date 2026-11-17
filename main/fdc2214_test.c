#include <stdio.h>
#include <stdbool.h>
#include <assert.h>
#include <inttypes.h>
#include "driver/i2c.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifndef FDC_IDLE_TUNING
#define FDC_IDLE_TUNING 0
#endif
#ifndef FDC_ISOLATED_SCAN
#define FDC_ISOLATED_SCAN 0
#endif
#ifndef FDC_RCOUNT
#define FDC_RCOUNT 0xffff
#endif
#ifndef FDC_SETTLECOUNT
#define FDC_SETTLECOUNT 0x1000
#endif
#ifndef FDC_LOOP_PERIOD_MS
#define FDC_LOOP_PERIOD_MS 100
#endif
#ifndef FDC_TARGET_HZ
#define FDC_TARGET_HZ 0
#endif
#if FDC_TARGET_HZ > 0
#define FDC_FRAME_PERIOD_US (1000000 / FDC_TARGET_HZ)
#else
#define FDC_FRAME_PERIOD_US ((int64_t)FDC_LOOP_PERIOD_MS * 1000)
#endif
#ifndef FDC_FAST_UART
#define FDC_FAST_UART 0
#endif
#ifndef FDC_FAST_UART_BAUD
#define FDC_FAST_UART_BAUD 921600
#endif
#ifndef FDC_I2C_HZ
#define FDC_I2C_HZ 100000
#endif
#ifndef FDC_LOG_EVERY_N
#define FDC_LOG_EVERY_N 1
#endif
#ifndef FDC_READ_POLL_MS
#define FDC_READ_POLL_MS 10
#endif
#define FDC_MUX_CONFIG 0xc20d
_Static_assert((FDC_MUX_CONFIG & 0xe000) == 0xc000, "Autoscan must cover CH0 through CH3");
_Static_assert(FDC_RCOUNT >= 0x0100 && FDC_RCOUNT <= 0xffff, "FDC_RCOUNT must be 0x0100..0xffff");
_Static_assert(FDC_SETTLECOUNT >= 1 && FDC_SETTLECOUNT <= 0xffff, "FDC_SETTLECOUNT must be 1..0xffff");
_Static_assert(FDC_LOOP_PERIOD_MS >= 1, "FDC_LOOP_PERIOD_MS must be positive");
_Static_assert(FDC_I2C_HZ >= 100000 && FDC_I2C_HZ <= 1000000, "FDC_I2C_HZ must be 100000..1000000");
_Static_assert(FDC_LOG_EVERY_N >= 1, "FDC_LOG_EVERY_N must be positive");
_Static_assert(FDC_READ_POLL_MS >= 1, "FDC_READ_POLL_MS must be positive");
// Each insole has a different LC load and needs its own measured drive settings.
// shortcut: validate these codes under pressure before production use.
static uint8_t selected_drive[2][4] = {
#if defined(FDC_DEFAULT_DRIVE) && FDC_DEFAULT_DRIVE
    {0, 0, 0, 0},
    {0, 0, 0, 0},
#elif defined(INSOLE_SIDE_LEFT)
    {20, 17, 23, 20}, // LEFT repeat idle sweep 2026-11-05; loaded validation pending.
    {15, 21, 20, 21},
#else
    {20, 17, 23, 20}, // RIGHT experiment: match LEFT drive codes to compare IMU stability.
    {15, 21, 20, 21}, // 0x2B CH0..CH3.
#endif
};

static const uint16_t current_ua[32] = {
    16,18,21,25,28,33,38,44,52,60,69,81,93,108,126,146,
    169,196,228,264,307,356,413,479,555,644,747,867,1006,1167,1354,1571
};

static uint16_t decode_register(const uint8_t bytes[2])
{
    return ((uint16_t)bytes[0] << 8) | bytes[1];
}

static uint32_t decode_channel(uint16_t msb, uint16_t lsb)
{
    return ((uint32_t)(msb & 0x0fff) << 16) | lsb;
}

static bool verified_sleep[2] = {false};

static esp_err_t write_register(uint8_t address, uint8_t reg, uint16_t value)
{
    if (address >= 0x2a && address <= 0x2b && (reg == 0x1a || reg == 0x1c))
        verified_sleep[address - 0x2a] = false;
    const uint8_t bytes[] = {reg, value >> 8, value & 0xff};
    return i2c_master_write_to_device(I2C_NUM_0, address, bytes, sizeof(bytes), pdMS_TO_TICKS(100));
}

static esp_err_t read_register(uint8_t address, uint8_t reg, uint16_t *value)
{
    uint8_t bytes[2];
    esp_err_t error = i2c_master_write_read_device(I2C_NUM_0, address,
        &reg, 1, bytes, sizeof(bytes), pdMS_TO_TICKS(100));
    if (error == ESP_OK) *value = decode_register(bytes);
    return error;
}

static esp_err_t set_sleep_checked(uint8_t address, bool asleep)
{
    // Only skip a sleep already verified since the last wake/config write.
    if (address < 0x2a || address > 0x2b) return ESP_ERR_INVALID_ARG;
    unsigned index = address - 0x2a;
    if (asleep && verified_sleep[index]) return ESP_OK;
    verified_sleep[index] = false;
    uint16_t target = asleep ? 0x3481 : 0x1481, actual = 0;
    esp_err_t error = write_register(address, 0x1a, target);
    if (error != ESP_OK) return error;
    error = read_register(address, 0x1a, &actual);
    if (error != ESP_OK) return error;
    if (actual != target) return ESP_ERR_INVALID_RESPONSE;
    verified_sleep[index] = asleep;
    return ESP_OK;
}

static int16_t imu_signed_le(const uint8_t *p)
{
    uint16_t v = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    return v < 0x8000 ? (int16_t)v : (int16_t)((int32_t)v - 65536);
}

static esp_err_t imu_read(uint8_t address, uint8_t reg, uint8_t *data, size_t count)
{
    return i2c_master_write_read_device(I2C_NUM_0, address, &reg, 1, data, count, pdMS_TO_TICKS(100));
}

static esp_err_t imu_write(uint8_t address, uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_write_to_device(I2C_NUM_0, address, data, sizeof(data), pdMS_TO_TICKS(100));
}

static esp_err_t init_imu(uint8_t address)
{
    uint8_t id = 0;
    esp_err_t error = imu_read(address, 0x00, &id, 1);
    if (error != ESP_OK) return error;
    if (id != 0xd1) return ESP_ERR_INVALID_RESPONSE;
    printf("IMU_ID address=0x%02X chip_id=0x%02X verified=1\n", address, id);
    error = imu_write(address, 0x7e, 0xb6);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(200));
    error = imu_read(address, 0x00, &id, 1);
    if (error != ESP_OK) return error;
    if (id != 0xd1) return ESP_ERR_INVALID_RESPONSE;
    // Same initialization as the working legacy sketch, without automatic gyro-bias calibration.
    error = imu_write(address, 0x7e, 0x11);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(100));
    error = imu_write(address, 0x7e, 0x15);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(100));
    const uint8_t settings[][2] = {{0x40, 0x28}, {0x42, 0x28}, {0x41, 0x03}, {0x43, 0x03}};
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

static esp_err_t read_channel(uint8_t address, uint8_t channel, uint16_t *status, uint32_t *raw, uint16_t *flags)
{
    if (channel > 3) return ESP_ERR_INVALID_ARG;
    *raw = 0;
    *flags = 0;
    esp_err_t error = read_register(address, 0x18, status);
    if (error != ESP_OK || !(*status & (1u << (3 - channel)))) return error;
    uint16_t msb = 0, lsb = 0;
    error = read_register(address, channel * 2, &msb);
    if (error != ESP_OK) return error;
    error = read_register(address, channel * 2 + 1, &lsb);
    if (error != ESP_OK) return error;
    *raw = decode_channel(msb, lsb);
    *flags = msb & 0x3000;
    return ESP_OK;
}

static uint16_t channel_errors(uint8_t channel, uint16_t status)
{
    return ((status >> 14) & 3u) == channel ? status & 0x0e00 : 0;
}

static bool sample_valid(uint8_t channel, uint32_t raw, uint16_t status, uint16_t flags)
{
    if (channel > 3) return false;
    return (status & (1u << (3 - channel))) && raw > 0 && raw < 0x0fffffff && flags == 0 && channel_errors(channel, status) == 0;
}

static esp_err_t sample_channel(uint8_t address, uint8_t channel, uint16_t *status, uint32_t *raw, uint16_t *flags)
{
    if (channel > 3) return ESP_ERR_INVALID_ARG;
    // Read only unread conversions; autoscan keeps all four channels running.
    int64_t deadline_us = esp_timer_get_time() + 250000;
    do {
        esp_err_t error = read_channel(address, channel, status, raw, flags);
        if (error != ESP_OK || (*status & (1u << (3 - channel)))) return error;
        vTaskDelay(pdMS_TO_TICKS(FDC_READ_POLL_MS));
    } while (esp_timer_get_time() < deadline_us);
    return ESP_OK;
}

static void print_channel(uint8_t channel, uint16_t status, uint32_t raw, uint16_t flags)
{
    if (!(status & (1u << (3 - channel)))) {
        printf(" | CH%u: BELUM ADA DATA", (unsigned int)channel);
        return;
    }
    uint16_t errors = channel_errors(channel, status);
    printf(" | CH%u Raw %9" PRIu32 " %5.3f MHz [%s%s%s%s] status=0x%04X flags=0x%04X",
        (unsigned int)channel, raw, (double)raw * 43.4 / 268435456.0,
        sample_valid(channel, raw, status, flags) ? "OK" : "PERLU DICEK",
        ((flags & 0x1000) || (errors & 0x0600)) ? " - amplitudo" : "",
        ((flags & 0x2000) || (errors & 0x0800)) ? " - timeout sensor" : "",
        (raw == 0 || raw == 0x0fffffff) ? " - di luar rentang" : "", status, flags);
}

static esp_err_t set_drive_current(uint8_t address, const uint8_t codes[4])
{
    for (unsigned ch = 0; ch < 4; ch++) if (codes[ch] > 31) return ESP_ERR_INVALID_ARG;
    esp_err_t error = write_register(address, 0x1a, 0x3481);
    if (error != ESP_OK) return error;
    for (unsigned ch = 0; ch < 4; ch++) {
        uint16_t value = (uint16_t)codes[ch] << 11, actual = 0;
        error = write_register(address, 0x1e + ch, value);
        if (error != ESP_OK) return error;
        error = read_register(address, 0x1e + ch, &actual);
        if (error != ESP_OK) return error;
        if (actual != value) return ESP_ERR_INVALID_RESPONSE;
    }
    if (FDC_ISOLATED_SCAN) return ESP_OK; // Leave asleep until its exclusive conversion slot.
    error = write_register(address, 0x1a, 0x1481);
    if (error != ESP_OK) return error;
    uint16_t actual = 0;
    error = read_register(address, 0x1a, &actual);
    if (error != ESP_OK) return error;
    return actual == 0x1481 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static int select_drive_candidate(const bool good[32])
{
    int best_start = 0, best_length = 0, length = 0;
    for (int i = 0; i <= 32; i++) {
        if (i < 32 && good[i]) {
            length++;
        } else {
            if (length > best_length) {
                best_start = i - length;
                best_length = length;
            }
            length = 0;
        }
    }
    // The centre of a passing band has more margin than its lowest-current edge.
    return best_length ? best_start + (best_length - 1) / 2 : -1;
}

static esp_err_t calibrate_drive_current(void)
{
    if (FDC_ISOLATED_SCAN) {
        bool good[2][4][32] = {false};
        esp_err_t error = ESP_OK;
        puts("CAL_BEGIN isolated idle sweep: one FDC awake, normal drive only, no NVS writes");
        for (unsigned b = 0; b < 2; b++) {
            error = set_sleep_checked(0x2a + b, true);
            if (error != ESP_OK) return error;
        }
        for (uint8_t code = 0; code < 32; code++) {
            const uint8_t codes[4] = {code, code, code, code};
            for (unsigned b = 0; b < 2; b++) {
                error = set_drive_current(0x2a + b, codes);
                if (error != ESP_OK) return error;
                unsigned received[4] = {0}, valid[4] = {0}, amplitude[4] = {0}, watchdog[4] = {0};
                for (unsigned sample = 0; sample < 11; sample++) {
                    uint16_t status[4] = {0}, flags[4] = {0}; uint32_t raw[4] = {0};
                    for (uint8_t ch = 0; ch < 4; ch++) {
                        error = read_channel(0x2a + b, ch, &status[ch], &raw[ch], &flags[ch]);
                        if (error != ESP_OK) return error;
                    }
                    error = set_sleep_checked(0x2a + b, false);
                    if (error != ESP_OK) return error;
                    for (uint8_t ch = 0; ch < 4; ch++) {
                        error = sample_channel(0x2a + b, ch, &status[ch], &raw[ch], &flags[ch]);
                        if (error != ESP_OK) {
                            esp_err_t sleep_error = set_sleep_checked(0x2a + b, true);
                            if (sleep_error != ESP_OK) return sleep_error;
                            // A conversion timeout rejects this setting; communication failures still abort.
                            if (error == ESP_ERR_TIMEOUT) goto isolated_sweep_report;
                            return error;
                        }
                        // Discard the first exclusive frame after changing drive.
                        if (sample == 0 || !(status[ch] & (1u << (3 - ch)))) continue;
                        received[ch]++;
                        valid[ch] += sample_valid(ch, raw[ch], status[ch], flags[ch]);
                        amplitude[ch] += (flags[ch] & 0x1000) != 0 || (channel_errors(ch, status[ch]) & 0x600) != 0;
                        watchdog[ch] += (flags[ch] & 0x2000) != 0 || (channel_errors(ch, status[ch]) & 0x800) != 0;
                    }
                    error = set_sleep_checked(0x2a + b, true);
                    if (error != ESP_OK) return error;
                }
isolated_sweep_report:
                for (unsigned ch = 0; ch < 4; ch++) {
                    good[b][ch][code] = error == ESP_OK && received[ch] == 10 && valid[ch] == 10;
                    printf("CAL_STEP addr=0x%02X ch=%u code=%u ua=%u received=%u ok=%u amplitude=%u watchdog=%u isolated=1\n",
                        0x2a + b, ch, code, current_ua[code], received[ch], valid[ch], amplitude[ch], watchdog[ch]);
                }
            }
        }
        for (unsigned b = 0; b < 2; b++) for (unsigned ch = 0; ch < 4; ch++) {
            int candidate = select_drive_candidate(good[b][ch]);
            printf("CAL_CANDIDATE addr=0x%02X ch=%u code=%d idle_only=1 isolated=1\n", 0x2a + b, ch, candidate);
            if (candidate >= 0) selected_drive[b][ch] = candidate;
        }
        puts("CAL_END isolated: candidates need loaded validation; failed channels retain original codes");
        return ESP_OK;
    }
    static bool good[2][4][32];
    for (unsigned b = 0; b < 2; b++) for (unsigned ch = 0; ch < 4; ch++)
        for (unsigned code = 0; code < 32; code++) good[b][ch][code] = false;
    puts("CAL_BEGIN idle sweep: 32 normal-current codes, no pressure, HIGH_CURRENT_DRV OFF, no NVS writes");
    for (uint8_t code = 0; code < 32; code++) {
        const uint8_t codes[4] = {code, code, code, code};
        for (unsigned b = 0; b < 2; b++) {
            esp_err_t error = set_drive_current(0x2a + b, codes);
            if (error != ESP_OK) return error;
        }
        vTaskDelay(pdMS_TO_TICKS(300));
        // Drain old/latched results, then wait at least one complete four-channel scan.
        for (unsigned b = 0; b < 2; b++) for (uint8_t ch = 0; ch < 4; ch++) {
            uint16_t status = 0, flags = 0; uint32_t raw = 0;
            esp_err_t error = read_channel(0x2a + b, ch, &status, &raw, &flags);
            if (error != ESP_OK) return error;
        }
        unsigned received[2][4] = {0}, valid[2][4] = {0}, amplitude[2][4] = {0}, watchdog[2][4] = {0};
        for (unsigned sample = 0; sample < 10; sample++) {
            vTaskDelay(pdMS_TO_TICKS(120));
            for (unsigned b = 0; b < 2; b++) for (uint8_t ch = 0; ch < 4; ch++) {
                uint16_t status = 0, flags = 0; uint32_t raw = 0;
                esp_err_t error = read_channel(0x2a + b, ch, &status, &raw, &flags);
                if (error != ESP_OK) return error;
                if (!(status & (1u << (3 - ch)))) continue;
                received[b][ch]++;
                valid[b][ch] += sample_valid(ch, raw, status, flags);
                amplitude[b][ch] += (flags & 0x1000) != 0 || (channel_errors(ch, status) & 0x600) != 0;
                watchdog[b][ch] += (flags & 0x2000) != 0 || (channel_errors(ch, status) & 0x800) != 0;
            }
        }
        for (unsigned b = 0; b < 2; b++) for (unsigned ch = 0; ch < 4; ch++) {
            good[b][ch][code] = received[b][ch] == 10 && valid[b][ch] == 10;
            printf("CAL_STEP addr=0x%02X ch=%u code=%u ua=%u received=%u ok=%u amplitude=%u watchdog=%u\n",
                0x2a + b, ch, code, current_ua[code], received[b][ch], valid[b][ch], amplitude[b][ch], watchdog[b][ch]);
        }
    }
    for (unsigned b = 0; b < 2; b++) {
        for (unsigned ch = 0; ch < 4; ch++) {
            int candidate = select_drive_candidate(good[b][ch]);
            printf("CAL_CANDIDATE addr=0x%02X ch=%u code=%d idle_only=1\n", 0x2a + b, ch, candidate);
            if (candidate >= 0) selected_drive[b][ch] = candidate;
        }
    }
    puts("CAL_END: candidates are NOT validated under pressure; channels with code=-1 retain original drive");
    return ESP_OK;
}

static esp_err_t configure_sensor(uint8_t address)
{
    esp_err_t error = write_register(address, 0x1c, 0x8000);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(10));
    const struct {
        uint8_t reg;
        uint16_t value;
    } settings[] = {
        {0x1a, 0x3481}, // TI-required reserved bits; sleep while configuring; internal clock.
        {0x08, FDC_RCOUNT},
        {0x10, FDC_SETTLECOUNT},
        {0x14, 0x1001}, // Differential input below 8.75 MHz; input/reference dividers = 1.
        {0x1e, selected_drive[address - 0x2a][0] << 11},
        {0x09, FDC_RCOUNT},
        {0x11, FDC_SETTLECOUNT},
        {0x15, 0x1001},
        {0x1f, selected_drive[address - 0x2a][1] << 11},
        {0x0a, FDC_RCOUNT},
        {0x12, FDC_SETTLECOUNT},
        {0x16, 0x1001},
        {0x20, selected_drive[address - 0x2a][2] << 11},
        {0x0b, FDC_RCOUNT},
        {0x13, FDC_SETTLECOUNT},
        {0x17, 0x1001},
        {0x21, selected_drive[address - 0x2a][3] << 11},
        {0x19, 0x3821}, // Retain watchdog/amplitude flags instead of hiding bad conversions.
        {0x1b, FDC_MUX_CONFIG}, // Four-channel mode supports the internal reference clock without single-channel overclocking.
        {0x1a, 0x1481},
    };
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
        error = write_register(address, settings[i].reg, settings[i].value);
        if (error != ESP_OK) return error;
        uint16_t actual = 0;
        error = read_register(address, settings[i].reg, &actual);
        if (error != ESP_OK) return error;
        printf("FDC 0x%02X config 0x%02X=0x%04X readback=0x%04X\n",
            address, settings[i].reg, settings[i].value, actual);
        if (actual != settings[i].value) return ESP_ERR_INVALID_RESPONSE;
    }
    printf("FDC 0x%02X drive codes=%u,%u,%u,%u rcount=%u settle=%u idle_tuning=%d\n",
        address, selected_drive[address - 0x2a][0], selected_drive[address - 0x2a][1],
        selected_drive[address - 0x2a][2], selected_drive[address - 0x2a][3],
        FDC_RCOUNT, FDC_SETTLECOUNT, FDC_IDLE_TUNING);
    if (FDC_ISOLATED_SCAN) return set_sleep_checked(address, true);
    return ESP_OK;
}

void app_main(void)
{
    const uint8_t negative[] = {0x00, 0x80}, positive[] = {0xff, 0x7f}, minus_one[] = {0xff, 0xff};
    assert(imu_signed_le(negative) == -32768 && imu_signed_le(positive) == 32767);
    assert(imu_signed_le(minus_one) == -1);
    const uint8_t test_bytes[2] = {0x54, 0x49};
    assert(decode_register(test_bytes) == 0x5449);
    assert(decode_channel(0x3abc, 0xdef0) == 0x0abcdef0);
    assert(decode_channel(0x0000, 0x0000) == 0);
    assert(decode_channel(0x0fff, 0xffff) == 0x0fffffff);
    assert(sample_valid(0, 100, 0x0048, 0));
    assert(!sample_valid(0, 100, 0x0048, 0x1000));
    assert(!sample_valid(0, 100, 0x0848, 0));
    assert(!sample_valid(0, 0, 0x0048, 0));
    assert(!sample_valid(0, 0x0fffffff, 0x0048, 0));
    assert(!sample_valid(0, 100, 0, 0));
    assert(sample_valid(2, 100, 0x0042, 0));
    assert(!sample_valid(2, 100, 0x0048, 0));
    assert(!sample_valid(2, 100, 0x0042, 0x1000));
    assert(!sample_valid(2, 100, 0x8842, 0));
    assert(sample_valid(0, 100, 0x8848, 0));
    assert(sample_valid(2, 100, 0x0842, 0));
    assert(!sample_valid(4, 100, 0x0048, 0));
    assert(sample_valid(1, 100, 0x0044, 0));
    assert(!sample_valid(1, 100, 0x0048, 0));
    assert(!sample_valid(1, 100, 0x4444, 0x1000));
    assert(!sample_valid(1, 100, 0x4844, 0));
    assert(sample_valid(3, 100, 0x0041, 0));
    assert(!sample_valid(3, 100, 0x0042, 0));
    assert(!sample_valid(3, 100, 0xc841, 0));
    bool test_good[32] = {false};
    assert(select_drive_candidate(test_good) == -1);
    for (int i = 10; i <= 14; i++) test_good[i] = true;
    assert(select_drive_candidate(test_good) == 12);
    for (int i = 0; i < 32; i++) test_good[i] = i >= 30;
    assert(select_drive_candidate(test_good) == 30);
    const i2c_config_t config = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = GPIO_NUM_21,
        .scl_io_num = GPIO_NUM_22,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = FDC_I2C_HZ,
    };
    ESP_ERROR_CHECK(i2c_param_config(I2C_NUM_0, &config));
    ESP_ERROR_CHECK(i2c_driver_install(I2C_NUM_0, config.mode, 0, 0, 0));
#if FDC_FAST_UART
    esp_err_t baud_error = uart_set_baudrate(UART_NUM_0, FDC_FAST_UART_BAUD);
    vTaskDelay(pdMS_TO_TICKS(20));
    printf("UART_BAUD target=%d result=%s\n", FDC_FAST_UART_BAUD, esp_err_to_name(baud_error));
#endif
    printf("Dual FDC2214 CH0-CH3 test: SDA=21 SCL=22, %dHz; SD is NOT driven\n", FDC_I2C_HZ);
    printf("FDC_ISOLATED_SCAN=%d: %s\n", FDC_ISOLATED_SCAN,
        FDC_ISOLATED_SCAN ? "only one FDC awake; slower diagnostic acquisition" : "both FDCs continuously converting");
    printf("0x2A dan 0x2B: masing-masing CH0-CH3, transaksi dibaca berurutan; target frame=%uHz\n", FDC_TARGET_HZ);
    printf("Waktu = detik sejak ESP menyala | Raw = nilai mentah | MHz = frekuensi sensor (perkiraan)\n");
    vTaskDelay(pdMS_TO_TICKS(10));
    bool ready[2] = {false};
    bool known[2] = {false};
    int64_t retry_at[2] = {0};
    bool tuning_done = !FDC_IDLE_TUNING;
    bool imu_ready = false;
    uint8_t imu_address = 0x69;
    int64_t imu_retry_at = 0, imu_last_fresh = 0;
    uint32_t sequence = 0;
    while (1) {
        const int64_t frame_start_us = esp_timer_get_time();
        const int64_t frame_deadline_us = frame_start_us + FDC_FRAME_PERIOD_US;
        int64_t board_us[2] = {0}, print_us = 0;
        bool log_frame = sequence % FDC_LOG_EVERY_N == 0;
        if (log_frame && sequence % 10 == 0) {
            printf("FDC_MODE isolated=%d rcount=%u settle=%u period_ms=%.3f i2c_hz=%u log_every_n=%u\n",
                FDC_ISOLATED_SCAN, FDC_RCOUNT, FDC_SETTLECOUNT, (double)FDC_FRAME_PERIOD_US / 1000.0,
                FDC_I2C_HZ, FDC_LOG_EVERY_N);
            printf("FDC_TIMING target_hz=%u period_us=%" PRId64 "\n", FDC_TARGET_HZ, (int64_t)FDC_FRAME_PERIOD_US);
        }
        for (size_t board = 0; board < 2; board++) {
            const int64_t board_start_us = esp_timer_get_time();
            uint8_t address = 0x2a + board;
            if (!ready[board] && esp_timer_get_time() >= retry_at[board]) {
                uint16_t manufacturer = 0, device = 0;
                esp_err_t manufacturer_error = read_register(address, 0x7e, &manufacturer);
                esp_err_t device_error = read_register(address, 0x7f, &device);
                printf("Address 0x%02X: manufacturer=0x%04X (%s), device=0x%04X (%s)\n",
                    address, manufacturer, esp_err_to_name(manufacturer_error), device, esp_err_to_name(device_error));
                if (manufacturer_error == ESP_OK && device_error == ESP_OK &&
                    manufacturer == 0x5449 && device == 0x3055) {
                    known[board] = true;
                    esp_err_t error = configure_sensor(address);
                    ready[board] = error == ESP_OK;
                    printf("FDC 0x%02X configuration: %s\n", address, esp_err_to_name(error));
                }
                retry_at[board] = esp_timer_get_time() + 5000000;
            }
            uint16_t status[4] = {0}, flags[4] = {0};
            uint32_t raw[4] = {0};
            esp_err_t errors[4] = {ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_STATE,
                ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_STATE};
            if (ready[board]) {
                esp_err_t isolation_error = ESP_OK;
                if (FDC_ISOLATED_SCAN) {
                    // Silence the peer and discard old conversions before starting this board.
                    if (known[1 - board]) isolation_error = set_sleep_checked(0x2a + 1 - board, true);
                    if (isolation_error == ESP_OK) isolation_error = set_sleep_checked(address, true);
                    for (uint8_t ch = 0; ch < 4 && isolation_error == ESP_OK; ch++) {
                        isolation_error = read_channel(address, ch, &status[ch], &raw[ch], &flags[ch]);
                    }
                    if (isolation_error == ESP_OK) isolation_error = set_sleep_checked(address, false);
                }
                for (uint8_t ch = 0; ch < 4; ch++) {
                    errors[ch] = isolation_error != ESP_OK ? isolation_error :
                        sample_channel(address, ch, &status[ch], &raw[ch], &flags[ch]);
                    if (errors[ch] != ESP_OK) {
                        ready[board] = false;
                        retry_at[board] = esp_timer_get_time() + 5000000;
                        break;
                    }
                }
                if (FDC_ISOLATED_SCAN) {
                    esp_err_t sleep_error = set_sleep_checked(address, true);
                    if (sleep_error != ESP_OK) {
                        for (unsigned ch = 0; ch < 4; ch++) errors[ch] = sleep_error;
                        ready[board] = false;
                        retry_at[board] = esp_timer_get_time() + 5000000;
                    }
                }
            }
            board_us[board] = esp_timer_get_time() - board_start_us;
            const int64_t print_start_us = esp_timer_get_time();
            if (log_frame) {
                printf("F1,%" PRIu32 ",%" PRId64 ",%02X", sequence, esp_timer_get_time(), address);
                for (uint8_t ch = 0; ch < 4; ch++) {
                    printf(",%" PRIu32 ",%04X,%04X,%d", raw[ch], status[ch], flags[ch], (int)errors[ch]);
                }
                printf("\n");
            }
            print_us += esp_timer_get_time() - print_start_us;
        }
        if (!FDC_IDLE_TUNING && !imu_ready && esp_timer_get_time() >= imu_retry_at) {
            for (uint8_t address = 0x68; address <= 0x69; address++) {
                esp_err_t error = init_imu(address);
                printf("IMU_INIT address=0x%02X result=%s\n", address, esp_err_to_name(error));
                if (error == ESP_OK) {
                    imu_address = address;
                    imu_ready = true;
                    imu_last_fresh = esp_timer_get_time();
                    break;
                }
            }
            imu_retry_at = esp_timer_get_time() + 5000000;
        }
        if (imu_ready) {
            uint8_t status = 0, data[12];
            esp_err_t error = imu_read(imu_address, 0x1b, &status, 1);
            if (error == ESP_OK && (status & 0xc0) == 0xc0) {
                error = imu_read(imu_address, 0x0c, data, sizeof(data));
                if (error == ESP_OK) {
                    imu_last_fresh = esp_timer_get_time();
                    if (log_frame) {
                        printf("IMU_RAW No %" PRIu32 " | Waktu %.6f s | IMU 0x%02X | Acc %d,%d,%d | Gyro %d,%d,%d\n",
                            sequence, imu_last_fresh / 1000000.0, imu_address,
                            imu_signed_le(data + 6), imu_signed_le(data + 8), imu_signed_le(data + 10),
                            imu_signed_le(data), imu_signed_le(data + 2), imu_signed_le(data + 4));
                    }
                }
            } else if (error == ESP_OK) {
                printf("IMU_WAIT address=0x%02X status=0x%02X\n", imu_address, status);
                if (esp_timer_get_time() - imu_last_fresh > 2000000) error = ESP_ERR_TIMEOUT;
            }
            if (error != ESP_OK) {
                printf("IMU_ERROR address=0x%02X error=%s\n", imu_address, esp_err_to_name(error));
                imu_ready = false;
                imu_retry_at = esp_timer_get_time() + 5000000;
            }
        } else {
            puts("IMU_ABSENT: belum ada data IMU");
        }
        if (!tuning_done && ready[0] && ready[1]) {
            // Only run once this boot; abort on communication failure and restore the selected settings.
            esp_err_t error = calibrate_drive_current();
            printf("CAL_RESULT %s\n", esp_err_to_name(error));
            tuning_done = true;
            for (unsigned b = 0; b < 2; b++) {
                ready[b] = configure_sensor(0x2a + b) == ESP_OK;
                retry_at[b] = esp_timer_get_time() + 5000000;
            }
        }
        if (sequence % 100 == 0) printf("FDC_PROFILE a_us=%" PRId64 " b_us=%" PRId64 " print_us=%" PRId64 " total_us=%" PRId64 "\n",
            board_us[0], board_us[1], print_us, esp_timer_get_time() - frame_start_us);
        sequence++;
        // 25ms is not an integer number of 10ms RTOS ticks. Do not round to 20ms.
        int64_t remaining_us = frame_deadline_us - esp_timer_get_time();
        if (remaining_us > (int64_t)portTICK_PERIOD_MS * 1000) {
            vTaskDelay((TickType_t)(remaining_us / ((int64_t)portTICK_PERIOD_MS * 1000)));
        }
        remaining_us = frame_deadline_us - esp_timer_get_time();
        if (remaining_us > 0) esp_rom_delay_us((uint32_t)remaining_us);
    }
}
