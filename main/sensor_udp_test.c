#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// Temporary diagnostic firmware, independent of BLE/UDP production protocol.
#include "wifi_credentials.h"
#define PORT 9010
static bool connected;

static esp_err_t read_bytes(uint8_t addr, uint8_t reg, uint8_t *data, size_t n)
{
    return i2c_master_write_read_device(I2C_NUM_0, addr, &reg, 1, data, n, pdMS_TO_TICKS(50));
}
static esp_err_t write_bytes(uint8_t addr, uint8_t reg, uint16_t value, bool word)
{
    uint8_t data[3] = {reg, word ? value >> 8 : value, value & 255};
    return i2c_master_write_to_device(I2C_NUM_0, addr, data, word ? 3 : 2, pdMS_TO_TICKS(50));
}
static esp_err_t read_word(uint8_t addr, uint8_t reg, uint16_t *value)
{
    uint8_t data[2];
    esp_err_t e = read_bytes(addr, reg, data, 2);
    if (e == ESP_OK) *value = (uint16_t)data[0] << 8 | data[1];
    return e;
}
static int16_t signed_le(const uint8_t *p)
{
    return (int16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}
static bool init_fdc(uint8_t addr)
{
    uint16_t manufacturer = 0, device = 0;
    if (read_word(addr, 0x7e, &manufacturer) != ESP_OK || manufacturer != 0x5449 ||
        read_word(addr, 0x7f, &device) != ESP_OK || device != 0x3055) return false;
    if (write_bytes(addr, 0x1a, 0x3481, true) != ESP_OK) return false;
    for (unsigned ch = 0; ch < 4; ch++) {
        // shortcut: slow, high-resolution diagnostic scan; not the final 100 Hz acquisition.
        const uint8_t regs[] = {0x08 + ch, 0x10 + ch, 0x14 + ch, 0x1e + ch};
        const uint16_t values[] = {0xffff, 0x0100, 0x1001, 13 << 11};
        for (unsigned i = 0; i < 4; i++) {
            uint16_t actual = 0;
            if (write_bytes(addr, regs[i], values[i], true) != ESP_OK ||
                read_word(addr, regs[i], &actual) != ESP_OK || actual != values[i]) return false;
        }
    }
    return write_bytes(addr, 0x19, 0x3821, true) == ESP_OK &&
        write_bytes(addr, 0x1b, 0xc20d, true) == ESP_OK &&
        write_bytes(addr, 0x1a, 0x1481, true) == ESP_OK;
}
static bool init_bmi(uint8_t addr)
{
    uint8_t id = 0, pmu = 0;
    if (read_bytes(addr, 0, &id, 1) != ESP_OK || id != 0xd1) return false;
    if (write_bytes(addr, 0x7e, 0x11, false) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    if (write_bytes(addr, 0x7e, 0x15, false) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(100));
    return read_bytes(addr, 3, &pmu, 1) == ESP_OK && (pmu & 0x3c) == 0x14;
}
static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) esp_wifi_connect();
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        connected = false;
        esp_wifi_connect();
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        connected = true;
        puts("SENSOR_UDP Wi-Fi connected; listening for INSOLE_DISCOVER on UDP 9010");
    }
}
void app_main(void)
{
    const uint8_t negative[] = {0, 0x80}, positive[] = {0xff, 0x7f};
    assert(signed_le(negative) == -32768 && signed_le(positive) == 32767);
    ESP_ERROR_CHECK(nvs_flash_init()); // Never erase the saved BLE/UDP mode or credentials.
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    wifi_config_t credentials = {.sta = {.ssid = WIFI_SSID, .password = WIFI_PASS}};
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &credentials));
    ESP_ERROR_CHECK(esp_wifi_start());
    const i2c_config_t ic = {.mode = I2C_MODE_MASTER, .sda_io_num = 21, .scl_io_num = 22,
        .sda_pullup_en = GPIO_PULLUP_ENABLE, .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000};
    ESP_ERROR_CHECK(i2c_param_config(I2C_NUM_0, &ic));
    ESP_ERROR_CHECK(i2c_driver_install(I2C_NUM_0, ic.mode, 0, 0, 0));
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    assert(sock >= 0);
    struct timeval timeout = {.tv_usec = 1000};
    assert(setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    assert(bind(sock, (struct sockaddr *)&local, sizeof(local)) == 0);
    struct sockaddr_in destination = {0};
    bool subscribed = false, fdc[2] = {false}, bmi = false;
    uint8_t bmi_addr = 0x68;
    int64_t retry_at = 0;
    uint32_t sequence = 0, boot_id = esp_random();
    while (true) {
        char request[32];
        struct sockaddr_in sender;
        socklen_t sender_len = sizeof(sender);
        int count = recvfrom(sock, request, sizeof(request), 0, (struct sockaddr *)&sender, &sender_len);
        if (count == 15 && memcmp(request, "INSOLE_DISCOVER", 15) == 0) {
            destination = sender;
            subscribed = true;
        }
        if (esp_timer_get_time() >= retry_at) {
            for (unsigned i = 0; i < 2; i++) if (!fdc[i]) fdc[i] = init_fdc(0x2a + i);
            if (!bmi) {
                bmi_addr = 0x68;
                bmi = init_bmi(bmi_addr);
                if (!bmi) { bmi_addr = 0x69; bmi = init_bmi(bmi_addr); }
            }
            retry_at = esp_timer_get_time() + 5000000;
        }
        // Keep diagnostic formatting buffers off the small ESP-IDF main-task stack.
        static char channels[8][120];
        for (unsigned i = 0; i < 8; i++) {
            unsigned board = i / 4, ch = i % 4;
            uint16_t status = 0, msb = 0, lsb = 0;
            esp_err_t e = fdc[board] ? read_word(0x2a + board, 0x18, &status) : ESP_ERR_NOT_FOUND;
            bool fresh = e == ESP_OK && (status & (1u << (3 - ch)));
            if (fresh) {
                e = read_word(0x2a + board, ch * 2, &msb);
                if (e == ESP_OK) e = read_word(0x2a + board, ch * 2 + 1, &lsb);
            }
            if (e != ESP_OK) {
                fdc[board] = false;
                snprintf(channels[i], sizeof(channels[i]), "{\"raw\":null,\"valid\":false,\"error\":\"%s\"}", esp_err_to_name(e));
            } else if (!fresh) {
                strcpy(channels[i], "{\"raw\":null,\"valid\":false,\"error\":\"NOT_READY\"}");
            } else {
                uint32_t raw = (uint32_t)(msb & 0xfff) << 16 | lsb;
                uint16_t flags = msb & 0x3000;
                uint16_t errors = ((status >> 14) & 3) == ch ? status & 0xe00 : 0;
                snprintf(channels[i], sizeof(channels[i]), "{\"raw\":%" PRIu32 ",\"valid\":%s,\"flags\":%u,\"status\":%u}",
                    raw, raw > 0 && raw < 0xfffffff && !flags && !errors ? "true" : "false", flags, status);
            }
        }
        static char imu[256];
        strcpy(imu, "null");
        if (bmi) {
            uint8_t status = 0, bytes[12];
            esp_err_t e = read_bytes(bmi_addr, 0x1b, &status, 1);
            if (e == ESP_OK && (status & 0xc0) == 0xc0) {
                e = read_bytes(bmi_addr, 0x0c, bytes, sizeof(bytes));
                if (e == ESP_OK) snprintf(imu, sizeof(imu),
                    "{\"gyro_raw\":[%d,%d,%d],\"accel_raw\":[%d,%d,%d],\"valid\":true}",
                    signed_le(bytes), signed_le(bytes+2), signed_le(bytes+4),
                    signed_le(bytes+6), signed_le(bytes+8), signed_le(bytes+10));
            }
            if (e != ESP_OK) bmi = false;
        }
        static char packet[1800];
        int n = snprintf(packet, sizeof(packet),
            "{\"type\":\"sensor_diagnostic_v1\",\"boot_id\":%" PRIu32 ",\"seq\":%" PRIu32 ",\"t_us\":%" PRIi64 ",\"sda\":%d,\"scl\":%d,"
            "\"fdc_present\":[%s,%s],\"bmi_present\":%s,\"channels\":[%s,%s,%s,%s,%s,%s,%s,%s],\"imu\":%s}",
            boot_id, sequence++, esp_timer_get_time(), gpio_get_level(21), gpio_get_level(22),
            fdc[0] ? "true" : "false", fdc[1] ? "true" : "false", bmi ? "true" : "false",
            channels[0],channels[1],channels[2],channels[3],channels[4],channels[5],channels[6],channels[7],imu);
        if (n > 0 && n < sizeof(packet) && subscribed && connected) {
            if (sendto(sock, packet, n, 0, (struct sockaddr *)&destination, sizeof(destination)) < 0)
                printf("UDP send error %d\n", errno);
        }
        if (sequence % 10 == 1) printf("SENSOR_UDP wifi=%d receiver=%d FDC=%d,%d BMI=%d SDA=%d SCL=%d\n",
            connected, subscribed, fdc[0], fdc[1], bmi, gpio_get_level(21), gpio_get_level(22));
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
