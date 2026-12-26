#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"

#include "esp_bt_defs.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_sdp_api.h"
#include "esp_hidd.h"
#include "esp_hid_gap.h"

#define TAG                 "BT_KBD"
#define DEVICE_NAME         "ESP32 Keyboard"
#define LED_GPIO            GPIO_NUM_2
#define UART_PORT           UART_NUM_0
#define UART_RX_BUF_SIZE    1024

#define RPT_ID_KEYBOARD     1
#define RPT_ID_CONSUMER     2

#define MOD_LSHIFT          0x02

static esp_hidd_dev_t *s_hid_dev = NULL;
static volatile bool s_hid_ready = false;

/* Standard Boot-compatible Keyboard + Consumer Control HID Report Map */
static const unsigned char s_kbd_report_map[] = {
    /* --- Keyboard (Report ID 1): 8-byte input, 1-byte LED output --- */
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x85, RPT_ID_KEYBOARD,
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,        //   Usage Minimum (Left Control)
    0x29, 0xE7,        //   Usage Maximum (Right GUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data,Var,Abs) - Modifier byte
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x03,        //   Input (Const,Var,Abs) - Reserved byte
    0x95, 0x05,        //   Report Count (5)
    0x75, 0x01,        //   Report Size (1)
    0x05, 0x08,        //   Usage Page (LEDs)
    0x19, 0x01,        //   Usage Minimum (Num Lock)
    0x29, 0x05,        //   Usage Maximum (Kana)
    0x91, 0x02,        //   Output (Data,Var,Abs) - LED report
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x03,        //   Report Size (3)
    0x91, 0x03,        //   Output (Const,Var,Abs) - LED padding
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x73,        //   Logical Maximum (115)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0x73,        //   Usage Maximum (115)
    0x81, 0x00,        //   Input (Data,Array,Abs) - 6 keycodes
    0xC0,              // End Collection

    /* --- Consumer Control (Report ID 2): 16-bit media usage ID --- */
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, RPT_ID_CONSUMER,
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x03,  //   Logical Maximum (0x03FF)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x03,  //   Usage Maximum (0x03FF)
    0x75, 0x10,        //   Report Size (16)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data,Array,Abs)
    0xC0,              // End Collection
};

static esp_hid_raw_report_map_t s_report_maps[] = {
    {
        .data = s_kbd_report_map,
        .len = sizeof(s_kbd_report_map),
    },
};

static esp_hid_device_config_t s_hid_config = {
    .vendor_id         = 0x16C0,
    .product_id        = 0x05DF,
    .version           = 0x0100,
    .device_name       = DEVICE_NAME,
    .manufacturer_name = "Espressif",
    .serial_number     = "ESP32-KBD-001",
    .report_maps       = s_report_maps,
    .report_maps_len   = 1,
};

static void print_status(void)
{
    printf("STATE:%s\n", s_hid_ready ? "CONNECTED" : "DISCOVERABLE");
    fflush(stdout);
}

static void send_kbd_report(uint8_t mod, uint8_t k1, uint8_t k2, uint8_t k3,
                            uint8_t k4, uint8_t k5, uint8_t k6)
{
    if (!s_hid_dev || !s_hid_ready) {
        return;
    }
    uint8_t report[8] = { mod, 0x00, k1, k2, k3, k4, k5, k6 };
    esp_hidd_dev_input_set(s_hid_dev, 0, RPT_ID_KEYBOARD, report, sizeof(report));
}

static void send_kbd_tap(uint8_t mod, uint8_t keycode)
{
    if (!s_hid_dev || !s_hid_ready) {
        return;
    }
    send_kbd_report(mod, keycode, 0, 0, 0, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(18));
    send_kbd_report(0, 0, 0, 0, 0, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(12));
}

static void send_consumer_tap(uint16_t usage)
{
    if (!s_hid_dev || !s_hid_ready) {
        return;
    }
    uint8_t report[2] = { (uint8_t)(usage & 0xFF), (uint8_t)((usage >> 8) & 0xFF) };
    esp_hidd_dev_input_set(s_hid_dev, 0, RPT_ID_CONSUMER, report, sizeof(report));
    vTaskDelay(pdMS_TO_TICKS(25));
    report[0] = 0;
    report[1] = 0;
    esp_hidd_dev_input_set(s_hid_dev, 0, RPT_ID_CONSUMER, report, sizeof(report));
    vTaskDelay(pdMS_TO_TICKS(15));
}

static bool ascii_to_hid(char ch, uint8_t *mod, uint8_t *code)
{
    *mod = 0;
    *code = 0;

    if (ch >= 'a' && ch <= 'z') {
        *code = (uint8_t)(0x04 + (ch - 'a'));
        return true;
    }
    if (ch >= 'A' && ch <= 'Z') {
        *mod = MOD_LSHIFT;
        *code = (uint8_t)(0x04 + (ch - 'A'));
        return true;
    }
    if (ch >= '1' && ch <= '9') {
        *code = (uint8_t)(0x1E + (ch - '1'));
        return true;
    }
    if (ch == '0') {
        *code = 0x27;
        return true;
    }

    switch (ch) {
    case '\n': case '\r': *code = 0x28; return true;
    case 0x1B: *code = 0x29; return true;
    case '\b': case 0x7F: *code = 0x2A; return true;
    case '\t': *code = 0x2B; return true;
    case ' ':  *code = 0x2C; return true;
    case '-':  *code = 0x2D; return true;
    case '_':  *mod = MOD_LSHIFT; *code = 0x2D; return true;
    case '=':  *code = 0x2E; return true;
    case '+':  *mod = MOD_LSHIFT; *code = 0x2E; return true;
    case '[':  *code = 0x2F; return true;
    case '{':  *mod = MOD_LSHIFT; *code = 0x2F; return true;
    case ']':  *code = 0x30; return true;
    case '}':  *mod = MOD_LSHIFT; *code = 0x30; return true;
    case '\\': *code = 0x31; return true;
    case '|':  *mod = MOD_LSHIFT; *code = 0x31; return true;
    case ';':  *code = 0x33; return true;
    case ':':  *mod = MOD_LSHIFT; *code = 0x33; return true;
    case '\'': *code = 0x34; return true;
    case '"':  *mod = MOD_LSHIFT; *code = 0x34; return true;
    case '`':  *code = 0x35; return true;
    case '~':  *mod = MOD_LSHIFT; *code = 0x35; return true;
    case ',':  *code = 0x36; return true;
    case '<':  *mod = MOD_LSHIFT; *code = 0x36; return true;
    case '.':  *code = 0x37; return true;
    case '>':  *mod = MOD_LSHIFT; *code = 0x37; return true;
    case '/':  *code = 0x38; return true;
    case '?':  *mod = MOD_LSHIFT; *code = 0x38; return true;
    case '!':  *mod = MOD_LSHIFT; *code = 0x1E; return true;
    case '@':  *mod = MOD_LSHIFT; *code = 0x1F; return true;
    case '#':  *mod = MOD_LSHIFT; *code = 0x20; return true;
    case '$':  *mod = MOD_LSHIFT; *code = 0x21; return true;
    case '%':  *mod = MOD_LSHIFT; *code = 0x22; return true;
    case '^':  *mod = MOD_LSHIFT; *code = 0x23; return true;
    case '&':  *mod = MOD_LSHIFT; *code = 0x24; return true;
    case '*':  *mod = MOD_LSHIFT; *code = 0x25; return true;
    case '(':  *mod = MOD_LSHIFT; *code = 0x26; return true;
    case ')':  *mod = MOD_LSHIFT; *code = 0x27; return true;
    default:   return false;
    }
}

static void bt_hidd_event_callback(void *handler_args, esp_event_base_t base,
                                   int32_t id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_hidd_event_t event = (esp_hidd_event_t)id;
    esp_hidd_event_data_t *param = (esp_hidd_event_data_t *)event_data;

    switch (event) {
    case ESP_HIDD_START_EVENT:
        if (param->start.status == ESP_OK) {
            ESP_LOGI(TAG, "Classic BT HID started! Setting connectable & discoverable as \"%s\"", DEVICE_NAME);
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            print_status();
        } else {
            ESP_LOGE(TAG, "HID START failed: %d", param->start.status);
        }
        break;

    case ESP_HIDD_CONNECT_EVENT:
        if (param->connect.status == ESP_OK) {
            ESP_LOGI(TAG, "Classic BT HID CONNECTED");
            s_hid_ready = true;
            esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            print_status();
        } else {
            ESP_LOGE(TAG, "HID CONNECT failed: %d", param->connect.status);
        }
        break;

    case ESP_HIDD_PROTOCOL_MODE_EVENT:
        ESP_LOGI(TAG, "Protocol mode: %s",
                 param->protocol_mode.protocol_mode ? "REPORT" : "BOOT");
        break;

    case ESP_HIDD_DISCONNECT_EVENT:
        ESP_LOGI(TAG, "Classic BT HID DISCONNECTED; making discoverable again");
        s_hid_ready = false;
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        print_status();
        break;

    default:
        break;
    }
}

static void esp_sdp_cb(esp_sdp_cb_event_t event, esp_sdp_cb_param_t *param)
{
    if (event == ESP_SDP_INIT_EVT && param->init.status == ESP_SDP_SUCCESS) {
        esp_bluetooth_sdp_dip_record_t dip_record = {
            .hdr = {
                .type = ESP_SDP_TYPE_DIP_SERVER,
            },
            .vendor           = s_hid_config.vendor_id,
            .vendor_id_source = ESP_SDP_VENDOR_ID_SRC_BT,
            .product          = s_hid_config.product_id,
            .version          = s_hid_config.version,
            .primary_record   = true,
        };
        esp_sdp_create_record((esp_bluetooth_sdp_record_t *)&dip_record);
    }
}

static void led_task(void *arg)
{
    (void)arg;
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    while (1) {
        if (s_hid_ready) {
            gpio_set_level(LED_GPIO, 1);
            vTaskDelay(pdMS_TO_TICKS(100));
            gpio_set_level(LED_GPIO, 0);
            vTaskDelay(pdMS_TO_TICKS(1900));
        } else {
            gpio_set_level(LED_GPIO, 1);
            vTaskDelay(pdMS_TO_TICKS(150));
            gpio_set_level(LED_GPIO, 0);
            vTaskDelay(pdMS_TO_TICKS(350));
        }
    }
}

static void handle_line(char *line)
{
    if (line[0] == '\0') {
        return;
    }

    switch (line[0]) {
    case 'T': {
        unsigned int mod = 0, code = 0;
        if (sscanf(line + 1, "%x %x", &mod, &code) == 2) {
            send_kbd_tap((uint8_t)mod, (uint8_t)code);
        }
        break;
    }
    case 'K': {
        unsigned int v[7] = {0};
        int n = sscanf(line + 1, "%x %x %x %x %x %x %x",
                       &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]);
        if (n >= 2) {
            send_kbd_report((uint8_t)v[0], (uint8_t)v[1], (uint8_t)v[2],
                            (uint8_t)v[3], (uint8_t)v[4], (uint8_t)v[5], (uint8_t)v[6]);
        }
        break;
    }
    case 'C': {
        unsigned int usage = 0;
        if (sscanf(line + 1, "%x", &usage) == 1) {
            send_consumer_tap((uint16_t)usage);
        }
        break;
    }
    case 'P': {
        const char *p = (line[1] == ' ') ? (line + 2) : (line + 1);
        for (; *p != '\0'; p++) {
            uint8_t mod = 0, code = 0;
            if (ascii_to_hid(*p, &mod, &code)) {
                send_kbd_tap(mod, code);
            }
        }
        break;
    }
    case 'R':
        send_kbd_report(0, 0, 0, 0, 0, 0, 0);
        break;
    case 'S':
        print_status();
        break;
    case 'B':
        printf("Clearing Bluetooth bonds...\n");
        fflush(stdout);
        esp_hid_bt_clear_bonds();
        break;
    default:
        break;
    }
}

static void serial_cmd_task(void *arg)
{
    (void)arg;
    uart_driver_install(UART_PORT, UART_RX_BUF_SIZE, 0, 0, NULL, 0);

    static char line[256];
    size_t pos = 0;
    uint8_t ch = 0;

    while (1) {
        int n = uart_read_bytes(UART_PORT, &ch, 1, pdMS_TO_TICKS(20));
        if (n <= 0) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (pos > 0) {
                line[pos] = '\0';
                handle_line(line);
                pos = 0;
            }
        } else if (pos < sizeof(line) - 1) {
            line[pos++] = (char)ch;
        }
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    printf("\n========================================\n");
    printf(" ESP32 USB-to-Classic-BT Keyboard Bridge\n");
    printf(" Bluetooth name: %s\n", DEVICE_NAME);
    printf("========================================\n");
    fflush(stdout);

    ESP_ERROR_CHECK(esp_hid_gap_init());

    ESP_ERROR_CHECK(esp_bt_gap_set_device_name(DEVICE_NAME));
    esp_bt_cod_t cod = {0};
    cod.major = ESP_BT_COD_MAJOR_DEV_PERIPHERAL;
    cod.minor = ESP_BT_COD_MINOR_PERIPHERAL_KEYBOARD;
    ESP_ERROR_CHECK(esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_MAJOR_MINOR));

    vTaskDelay(pdMS_TO_TICKS(500));

    ESP_ERROR_CHECK(esp_hidd_dev_init(&s_hid_config, ESP_HID_TRANSPORT_BT,
                                      bt_hidd_event_callback, &s_hid_dev));
    ESP_ERROR_CHECK(esp_sdp_register_callback(esp_sdp_cb));
    ESP_ERROR_CHECK(esp_sdp_init());

    xTaskCreate(led_task, "led_task", 2048, NULL, 2, NULL);
    xTaskCreate(serial_cmd_task, "serial_cmd", 4096, NULL, 5, NULL);
}
