#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static int16_t signed_le(const uint8_t *bytes)
{
    uint16_t value = (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
    return value < 0x8000 ? (int16_t)value : (int16_t)((int32_t)value - 65536);
}

static bool normal_mode(uint8_t pmu)
{
    return (pmu & 0x3c) == 0x14;
}

static esp_err_t read_register(i2c_master_dev_handle_t device, uint8_t reg, uint8_t *bytes, size_t count)
{
    return i2c_master_transmit_receive(device, &reg, 1, bytes, count, 100);
}

static esp_err_t wake_sensor(i2c_master_dev_handle_t device)
{
    const uint8_t accel[] = {0x7e, 0x11}, gyro[] = {0x7e, 0x15};
    esp_err_t error = i2c_master_transmit(device, accel, sizeof(accel), 100);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(10));
    error = i2c_master_transmit(device, gyro, sizeof(gyro), 100);
    if (error != ESP_OK) return error;
    vTaskDelay(pdMS_TO_TICKS(100));
    uint8_t pmu = 0;
    error = read_register(device, 0x03, &pmu, 1);
    if (error != ESP_OK) return error;
    printf("BMI_PMU value=0x%02X accel_gyro_normal=%d\n", pmu, normal_mode(pmu));
    return normal_mode(pmu) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static void monitor_sensor(i2c_master_dev_handle_t device, uint8_t address, uint32_t speed)
{
    uint32_t sequence = 0;
    int64_t last_fresh_us = esp_timer_get_time();
    while (true) {
        uint8_t status = 0, bytes[12];
        esp_err_t error = read_register(device, 0x1b, &status, 1);
        if (error != ESP_OK) {
            printf("BMI_READ_ERROR address=0x%02X error=%s\n", address, esp_err_to_name(error));
            return;
        }
        if ((status & 0xc0) == 0xc0) {
            error = read_register(device, 0x0c, bytes, sizeof(bytes));
            if (error != ESP_OK) {
                printf("BMI_READ_ERROR address=0x%02X error=%s\n", address, esp_err_to_name(error));
                return;
            }
            last_fresh_us = esp_timer_get_time();
            printf("BMI_DATA No %" PRIu32 " | %.1f s | address=0x%02X speed=%" PRIu32
                " Hz | Acc raw %d,%d,%d | Gyro raw %d,%d,%d\n",
                sequence++, last_fresh_us / 1000000.0, address, speed,
                signed_le(bytes + 6), signed_le(bytes + 8), signed_le(bytes + 10),
                signed_le(bytes), signed_le(bytes + 2), signed_le(bytes + 4));
        } else {
            printf("BMI_WAIT address=0x%02X status=0x%02X belum ada data baru\n", address, status);
            if (esp_timer_get_time() - last_fresh_us > 2000000) {
                puts("BMI_STALE: no fresh accel/gyro for 2 s; retry identity and power-mode setup");
                return;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void app_main(void)
{
    const uint8_t zero[] = {0, 0}, min[] = {0, 0x80}, max[] = {0xff, 0x7f}, minus_one[] = {0xff, 0xff};
    assert(signed_le(zero) == 0 && signed_le(min) == -32768);
    assert(signed_le(max) == 32767 && signed_le(minus_one) == -1);
    assert(normal_mode(0x14) && !normal_mode(0) && !normal_mode(0x10));
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << 21) | (1ULL << 22), .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));
    vTaskDelay(pdMS_TO_TICKS(20));
    printf("BMI_BUS_RELEASED SDA=%d SCL=%d (digital levels, not voltage measurements)\n",
        gpio_get_level(21), gpio_get_level(22));
    const i2c_master_bus_config_t config = {
        .i2c_port = I2C_NUM_0, .sda_io_num = GPIO_NUM_21, .scl_io_num = GPIO_NUM_22,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    ESP_ERROR_CHECK(i2c_new_master_bus(&config, &bus));
    puts("BMI_TEST: new ESP-IDF I2C driver, direct CHIP_ID reads; SDA21 SCL22; no BLE/UDP or NVS writes");
    const uint32_t speeds[] = {100000, 10000};
    uint32_t round = 0;
    while (true) {
        uint32_t speed = speeds[round % 2];
        printf("BMI_ROUND %" PRIu32 " | %.1f s | speed=%" PRIu32 " Hz SDA=%d SCL=%d\n",
            ++round, esp_timer_get_time() / 1000000.0, speed, gpio_get_level(21), gpio_get_level(22));
        for (uint8_t address = 0x68; address <= 0x69; address++) {
            const i2c_device_config_t device_config = {
                .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = address, .scl_speed_hz = speed,
            };
            i2c_master_dev_handle_t device = NULL;
            ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &device_config, &device));
            bool verified = true;
            // Three matching reads are required before sending any configuration command.
            for (unsigned attempt = 0; attempt < 3; attempt++) {
                uint8_t id = 0;
                esp_err_t error = read_register(device, 0x00, &id, 1);
                if (error != ESP_OK) {
                    printf("BMI_ID address=0x%02X speed=%" PRIu32 " attempt=%u error=%s\n",
                        address, speed, attempt + 1, esp_err_to_name(error));
                    verified = false;
                    break;
                }
                printf("BMI_ID address=0x%02X speed=%" PRIu32 " attempt=%u id=0x%02X verified=%d\n",
                    address, speed, attempt + 1, id, id == 0xd1);
                if (id != 0xd1) { verified = false; break; }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            if (verified) {
                esp_err_t error = wake_sensor(device);
                printf("BMI_WAKE address=0x%02X result=%s\n", address, esp_err_to_name(error));
                if (error == ESP_OK) monitor_sensor(device, address, speed);
            }
            ESP_ERROR_CHECK(i2c_master_bus_rm_device(device));
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
