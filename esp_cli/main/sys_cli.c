#include "sys_cli.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "argtable3/argtable3.h"
#include "driver/gpio.h"
#include "esp_chip_info.h"
#include "esp_console.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "wifi_cli.h"

#define STATUS_LED_GPIO GPIO_NUM_2

typedef enum {
    LED_MODE_AUTO = 0,
    LED_MODE_ON,
    LED_MODE_OFF,
    LED_MODE_MANUAL,
} led_mode_t;

static volatile led_mode_t s_led_mode = LED_MODE_AUTO;

static void status_led_task(void *arg)
{
    (void)arg;
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << STATUS_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cfg);

    while (1) {
        led_mode_t mode = s_led_mode;
        if (mode == LED_MODE_ON) {
            gpio_set_level(STATUS_LED_GPIO, 1);
            vTaskDelay(pdMS_TO_TICKS(200));
        } else if (mode == LED_MODE_OFF) {
            gpio_set_level(STATUS_LED_GPIO, 0);
            vTaskDelay(pdMS_TO_TICKS(200));
        } else if (mode == LED_MODE_MANUAL) {
            vTaskDelay(pdMS_TO_TICKS(200));
        } else if (wifi_cli_is_connected()) {
            /* Slow heartbeat once connected to Wi-Fi. */
            gpio_set_level(STATUS_LED_GPIO, 1);
            vTaskDelay(pdMS_TO_TICKS(100));
            if (s_led_mode == LED_MODE_AUTO) {
                gpio_set_level(STATUS_LED_GPIO, 0);
            }
            vTaskDelay(pdMS_TO_TICKS(1900));
        } else {
            /* Fast blink while connecting or disconnected. */
            gpio_set_level(STATUS_LED_GPIO, 1);
            vTaskDelay(pdMS_TO_TICKS(150));
            if (s_led_mode == LED_MODE_AUTO) {
                gpio_set_level(STATUS_LED_GPIO, 0);
            }
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
}

void sys_cli_start_status_led(void)
{
    xTaskCreate(status_led_task, "status_led", 2048, NULL, 1, NULL);
}

static const char *chip_model_str(esp_chip_model_t model)
{
    switch (model) {
    case CHIP_ESP32:   return "ESP32";
    case CHIP_ESP32S2: return "ESP32-S2";
    case CHIP_ESP32S3: return "ESP32-S3";
    case CHIP_ESP32C3: return "ESP32-C3";
    case CHIP_ESP32C2: return "ESP32-C2";
    case CHIP_ESP32C6: return "ESP32-C6";
    case CHIP_ESP32H2: return "ESP32-H2";
    case CHIP_ESP32P4: return "ESP32-P4";
    default:           return "ESP";
    }
}

static int cmd_info(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    esp_chip_info_t info = {0};
    esp_chip_info(&info);

    uint32_t flash_bytes = 0;
    esp_flash_get_size(NULL, &flash_bytes);

    uint8_t base_mac[6] = {0};
    esp_efuse_mac_get_default(base_mac);

    int64_t up_us = esp_timer_get_time();
    int64_t up_s = up_us / 1000000LL;
    int hrs = (int)(up_s / 3600LL);
    int mins = (int)((up_s % 3600LL) / 60LL);
    int secs = (int)(up_s % 60LL);
    int ms = (int)((up_us / 1000LL) % 1000LL);

    printf("Chip      : %s (rev %u.%u, %u cores)\n",
           chip_model_str(info.model), info.revision / 100, info.revision % 100, info.cores);
    printf("Features  :%s%s%s\n",
           (info.features & CHIP_FEATURE_WIFI_BGN) ? " Wi-Fi" : "",
           (info.features & CHIP_FEATURE_BT) ? " BT" : "",
           (info.features & CHIP_FEATURE_BLE) ? " BLE" : "");
    printf("Flash     : %" PRIu32 " MB (%s)\n",
           flash_bytes / (1024U * 1024U),
           (info.features & CHIP_FEATURE_EMB_FLASH) ? "embedded" : "external");
    printf("Base MAC  : %02x:%02x:%02x:%02x:%02x:%02x\n",
           base_mac[0], base_mac[1], base_mac[2], base_mac[3], base_mac[4], base_mac[5]);
    printf("ESP-IDF   : %s\n", esp_get_idf_version());
    printf("Uptime    : %02d:%02d:%02d.%03d\n", hrs, mins, secs, ms);
    printf("Free heap : %" PRIu32 " bytes (min %" PRIu32 " bytes)\n",
           esp_get_free_heap_size(), esp_get_minimum_free_heap_size());
    return 0;
}

static int cmd_free(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    printf("Free 8-bit    : %u bytes\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    printf("Free internal : %u bytes\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    printf("Free DMA      : %u bytes\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    printf("Largest block : %u bytes\n", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    printf("Min free ever : %u bytes\n", (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
    return 0;
}

#ifdef CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS
static int cmd_tasks(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    const size_t bytes_per_task = 48;
    UBaseType_t ntasks = uxTaskGetNumberOfTasks();
    char *buf = malloc((ntasks + 2) * bytes_per_task);
    if (buf == NULL) {
        printf("Out of memory\n");
        return 1;
    }

    fputs("Task Name\tState\tPrio\tHWM\tTask#", stdout);
#ifdef CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
    fputs("\tCore", stdout);
#endif
    fputs("\n", stdout);
    vTaskList(buf);
    fputs(buf, stdout);
    free(buf);
    return 0;
}
#endif

static struct {
    struct arg_int *pin;
    struct arg_str *action;
    struct arg_end *end;
} s_gpio_args;

static int cmd_gpio(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_gpio_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_gpio_args.end, argv[0]);
        return 1;
    }

    int pin = s_gpio_args.pin->ival[0];
    const char *act = s_gpio_args.action->sval[0];

    if (!GPIO_IS_VALID_GPIO(pin)) {
        printf("Invalid GPIO pin %d\n", pin);
        return 1;
    }

#if CONFIG_IDF_TARGET_ESP32
    /* GPIO 6..11 are wired to the SPI flash on classic ESP32 modules. */
    if (pin >= 6 && pin <= 11) {
        printf("Refusing GPIO %d (reserved for SPI flash).\n", pin);
        return 1;
    }
#endif

    if (pin == STATUS_LED_GPIO) {
        s_led_mode = LED_MODE_MANUAL;
    }

    if (strcmp(act, "in") == 0) {
        gpio_config_t cfg = {
            .pin_bit_mask = 1ULL << pin,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&cfg));
        printf("GPIO %d (IN) = %d\n", pin, gpio_get_level(pin));
        return 0;
    }

    if (!GPIO_IS_VALID_OUTPUT_GPIO(pin)) {
        printf("GPIO %d is input-only on this chip.\n", pin);
        return 1;
    }

    int next_level = -1;
    if (strcmp(act, "high") == 0 || strcmp(act, "1") == 0) {
        next_level = 1;
    } else if (strcmp(act, "low") == 0 || strcmp(act, "0") == 0) {
        next_level = 0;
    } else if (strcmp(act, "toggle") == 0) {
        next_level = gpio_get_level(pin) ? 0 : 1;
    } else {
        printf("Unknown action '%s'. Use: in | high | low | toggle\n", act);
        return 1;
    }

    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    ESP_ERROR_CHECK(gpio_set_level(pin, next_level));
    printf("GPIO %d (OUT) = %d\n", pin, next_level);
    return 0;
}

static struct {
    struct arg_str *mode;
    struct arg_end *end;
} s_led_args;

static int cmd_led(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_led_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_led_args.end, argv[0]);
        return 1;
    }

    const char *m = s_led_args.mode->sval[0];
    if (strcmp(m, "auto") == 0) {
        s_led_mode = LED_MODE_AUTO;
        printf("LED (GPIO 2): auto status blink\n");
    } else if (strcmp(m, "on") == 0) {
        s_led_mode = LED_MODE_ON;
        printf("LED (GPIO 2): ON\n");
    } else if (strcmp(m, "off") == 0) {
        s_led_mode = LED_MODE_OFF;
        printf("LED (GPIO 2): OFF\n");
    } else {
        printf("Unknown mode '%s'. Use: auto | on | off\n", m);
        return 1;
    }
    return 0;
}

static int cmd_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    printf("Rebooting...\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
    return 0;
}

void sys_cli_register_commands(void)
{
    const esp_console_cmd_t info_cmd = {
        .command = "info",
        .help = "Show chip model, MAC, IDF version, flash, uptime, and heap",
        .hint = NULL,
        .func = &cmd_info,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&info_cmd));

    const esp_console_cmd_t free_cmd = {
        .command = "free",
        .help = "Show heap memory breakdown",
        .hint = NULL,
        .func = &cmd_free,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&free_cmd));

#ifdef CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS
    const esp_console_cmd_t tasks_cmd = {
        .command = "tasks",
        .help = "Show FreeRTOS task states, stack HWM, and priorities",
        .hint = NULL,
        .func = &cmd_tasks,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&tasks_cmd));
#endif

    s_gpio_args.pin = arg_int1(NULL, NULL, "<pin>", "GPIO number (e.g. 2 for onboard LED)");
    s_gpio_args.action = arg_str1(NULL, NULL, "<in|high|low|toggle>", "Pin mode/action");
    s_gpio_args.end = arg_end(2);

    const esp_console_cmd_t gpio_cmd = {
        .command = "gpio",
        .help = "Read or drive a GPIO pin (e.g. 'gpio 2 toggle')",
        .hint = NULL,
        .func = &cmd_gpio,
        .argtable = &s_gpio_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&gpio_cmd));

    s_led_args.mode = arg_str1(NULL, NULL, "<auto|on|off>", "Onboard LED mode");
    s_led_args.end = arg_end(1);

    const esp_console_cmd_t led_cmd = {
        .command = "led",
        .help = "Control onboard status LED on GPIO 2 (auto | on | off)",
        .hint = NULL,
        .func = &cmd_led,
        .argtable = &s_led_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&led_cmd));

    const esp_console_cmd_t reboot_cmd = {
        .command = "reboot",
        .help = "Restart the ESP32",
        .hint = NULL,
        .func = &cmd_reboot,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&reboot_cmd));
}
