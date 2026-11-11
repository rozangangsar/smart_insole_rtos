#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static uint16_t decode_be16(const uint8_t bytes[2])
{
    return ((uint16_t)bytes[0] << 8) | bytes[1];
}

static esp_err_t probe_address(uint8_t address)
{
    i2c_cmd_handle_t command = i2c_cmd_link_create();
    if (command == NULL) return ESP_ERR_NO_MEM;
    esp_err_t error = i2c_master_start(command);
    if (error == ESP_OK) error = i2c_master_write_byte(command, address << 1, true);
    if (error == ESP_OK) error = i2c_master_stop(command);
    if (error == ESP_OK) error = i2c_master_cmd_begin(I2C_NUM_0, command, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(command);
    return error;
}

static esp_err_t read_register(uint8_t address, uint8_t reg, uint8_t *bytes, size_t length)
{
    return i2c_master_write_read_device(I2C_NUM_0, address, &reg, 1,
        bytes, length, pdMS_TO_TICKS(100));
}

void app_main(void)
{
    const uint8_t test_bytes[2] = {0x54, 0x49};
    assert(decode_be16(test_bytes) == 0x5449);
    const gpio_config_t input_config = {
        .pin_bit_mask = (1ULL << GPIO_NUM_21) | (1ULL << GPIO_NUM_22),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&input_config));
    vTaskDelay(pdMS_TO_TICKS(20));
    printf("BUS_RELEASED before I2C driver: SDA=%d SCL=%d (ESP input-only, weak pull-ups enabled)\n",
        gpio_get_level(GPIO_NUM_21), gpio_get_level(GPIO_NUM_22));
    const i2c_config_t config = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = GPIO_NUM_21,
        .scl_io_num = GPIO_NUM_22,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000,
    };
    ESP_ERROR_CHECK(i2c_param_config(I2C_NUM_0, &config));
    ESP_ERROR_CHECK(i2c_driver_install(I2C_NUM_0, config.mode, 0, 0, 0));
    printf("I2C SCANNER: SDA=21 SCL=22, 100kHz; no sensor config or NVS writes\n");
    vTaskDelay(pdMS_TO_TICKS(10));
    unsigned int round = 0;
    while (1) {
        bool ack[128] = {false};
        unsigned int detected = 0, nacks = 0, timeouts = 0, other = 0;
        printf("SCAN_BEGIN round=%u time=%.1f s SDA=%d SCL=%d\n", ++round,
            esp_timer_get_time() / 1000000.0,
            gpio_get_level(GPIO_NUM_21), gpio_get_level(GPIO_NUM_22));
        for (uint8_t address = 0x08; address <= 0x77; address++) {
            esp_err_t error = probe_address(address);
            if (error == ESP_OK) {
                ack[address] = true;
                detected++;
                printf("I2C_ACK address=0x%02X\n", address);
            } else if (error == ESP_FAIL) {
                nacks++;
            } else if (error == ESP_ERR_TIMEOUT) {
                timeouts++;
                printf("I2C_TIMEOUT address=0x%02X\n", address);
            } else {
                other++;
                printf("I2C_ERROR address=0x%02X error=%s\n", address, esp_err_to_name(error));
            }
        }
        assert(detected + nacks + timeouts + other == 112);
        unsigned int fdc_count = 0, bmi_count = 0;
        for (uint8_t address = 0x2a; address <= 0x2b; address++) {
            if (!ack[address]) {
                printf("FDC_ABSENT address=0x%02X\n", address);
                continue;
            }
            uint8_t manufacturer[2] = {0}, device[2] = {0};
            esp_err_t manufacturer_error = read_register(address, 0x7e, manufacturer, 2);
            esp_err_t device_error = read_register(address, 0x7f, device, 2);
            if (manufacturer_error != ESP_OK || device_error != ESP_OK) {
                printf("FDC_READ_ERROR address=0x%02X manufacturer=%s device=%s\n", address,
                    esp_err_to_name(manufacturer_error), esp_err_to_name(device_error));
                continue;
            }
            bool verified = decode_be16(manufacturer) == 0x5449 && decode_be16(device) == 0x3055;
            fdc_count += verified;
            printf("FDC_ID address=0x%02X manufacturer=0x%04X device=0x%04X verified=%d\n",
                address, decode_be16(manufacturer), decode_be16(device), verified);
        }
        for (uint8_t address = 0x68; address <= 0x69; address++) {
            if (!ack[address]) {
                printf("BMI160_ABSENT address=0x%02X\n", address);
                continue;
            }
            uint8_t chip_id = 0;
            esp_err_t error = read_register(address, 0x00, &chip_id, 1);
            if (error != ESP_OK) {
                printf("BMI160_READ_ERROR address=0x%02X error=%s\n", address, esp_err_to_name(error));
                continue;
            }
            bmi_count += chip_id == 0xd1;
            printf("BMI160_ID address=0x%02X chip_id=0x%02X verified=%d\n",
                address, chip_id, chip_id == 0xd1);
        }
        printf("SCAN_SUMMARY round=%u ACK=%u NACK=%u TIMEOUT=%u OTHER=%u FDC=%u BMI160=%u\n",
            round, detected, nacks, timeouts, other, fdc_count, bmi_count);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
