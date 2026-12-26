#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "esp_console.h"
#include "esp_err.h"
#include "esp_stdio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "csi_radar.h"
#include "net_cli.h"
#include "nvs_flash.h"
#include "sys_cli.h"
#include "wifi_cli.h"

static void init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static void consume_escape_seq(void)
{
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags < 0) {
        return;
    }
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    char next = 0;
    bool got_next = false;
    for (int i = 0; i < 5; i++) {
        vTaskDelay(1);
        if (read(STDIN_FILENO, &next, 1) == 1) {
            got_next = true;
            break;
        }
    }
    if (got_next && (next == '[' || next == 'O')) {
        char seq = 0;
        for (int i = 0; i < 16; i++) {
            ssize_t r = read(STDIN_FILENO, &seq, 1);
            if (r == 1) {
                if (seq >= '@' && seq <= '~') {
                    break;
                }
            } else {
                vTaskDelay(1);
                if (read(STDIN_FILENO, &seq, 1) != 1 || (seq >= '@' && seq <= '~')) {
                    break;
                }
            }
        }
    }
    fcntl(STDIN_FILENO, F_SETFL, flags);
}

static bool read_cli_line(char *buf, size_t cap)
{
    static bool prev_was_cr = false;
    size_t len = 0;

    while (1) {
        char ch = 0;
        ssize_t n = read(STDIN_FILENO, &ch, 1);
        if (n <= 0) {
            vTaskDelay(1);
            continue;
        }

        if (ch == '\n' && prev_was_cr) {
            prev_was_cr = false;
            continue;
        }
        prev_was_cr = (ch == '\r');

        if (ch == '\r' || ch == '\n') {
            fputs("\r\n", stdout);
            fflush(stdout);
            buf[len] = '\0';
            return true;
        }

        if (ch == 0x03) { /* Ctrl+C */
            fputs("^C\r\n", stdout);
            fflush(stdout);
            buf[0] = '\0';
            return false;
        }

        if (ch == 0x08 || ch == 0x7F) { /* Backspace / DEL */
            if (len > 0) {
                len--;
                fputs("\b \b", stdout);
                fflush(stdout);
            }
            continue;
        }

        if (ch == 0x1B) { /* Ignore ANSI escape sequences (e.g. arrow keys) */
            consume_escape_seq();
            continue;
        }

        if ((unsigned char)ch >= 0x20 && (unsigned char)ch < 0x7F) {
            if (len + 1 < cap) {
                buf[len++] = ch;
                putchar(ch);
                fflush(stdout);
            }
        }
    }
}

void app_main(void)
{
    init_nvs();

    printf("\r\n========================================\r\n");
    printf(" ESP32 Interactive CLI\r\n");
    printf("========================================\r\n");

    sys_cli_start_status_led();
    wifi_cli_init_and_auto_connect();

    fflush(stdout);
    fsync(fileno(stdout));
    ESP_ERROR_CHECK(esp_stdio_install_io_driver());
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);

    esp_console_config_t console_cfg = ESP_CONSOLE_CONFIG_DEFAULT();
    console_cfg.max_cmdline_length = 512;
    console_cfg.max_cmdline_args = 32;
    ESP_ERROR_CHECK(esp_console_init(&console_cfg));
    ESP_ERROR_CHECK(esp_console_register_help_command());

    wifi_cli_register_commands();
    net_cli_register_commands();
    sys_cli_register_commands();
    csi_radar_register_commands();

    printf("\r\nType 'help' for commands, or 'motion' for Wi-Fi motion radar.\r\n");
    fflush(stdout);

    char line[512];
    while (1) {
        fputs("esp32> ", stdout);
        fflush(stdout);
        if (!read_cli_line(line, sizeof(line))) {
            continue;
        }

        int ret = 0;
        esp_err_t err = esp_console_run(line, &ret);
        if (err == ESP_ERR_NOT_FOUND) {
            printf("Unrecognized command. Type 'help' to list commands.\n");
        } else if (err == ESP_ERR_INVALID_ARG) {
            /* Empty or whitespace-only line */
        } else if (err == ESP_OK && ret != 0) {
            printf("Command exited with status %d\n", ret);
        } else if (err != ESP_OK) {
            printf("Console error: %s\n", esp_err_to_name(err));
        }
    }
}
