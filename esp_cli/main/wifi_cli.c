#include "wifi_cli.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "argtable3/argtable3.h"
#include "esp_console.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "csi_radar.h"
#include "net_cli.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "wifi_cli";

#define WIFI_NVS_NAMESPACE "cli_wifi"
#define WIFI_NVS_KEY_SSID  "ssid"
#define WIFI_NVS_KEY_PASS  "pass"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

#define INITIAL_MAX_RETRIES 3
#define RECONNECT_DELAY_US  (5000000LL)

static EventGroupHandle_t s_wifi_events;
static esp_netif_t *s_sta_netif;
static esp_timer_handle_t s_reconnect_timer;

static char s_ssid[33];
static char s_pass[65];
static bool s_auto_reconnect = true;
static bool s_burst_retry = true;
static int s_retry_count = 0;
static wifi_err_reason_t s_last_reason = 0;

static const char *authmode_to_str(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-ENT";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    case WIFI_AUTH_OWE:             return "OWE";
    default:                        return "OTHER";
    }
}

static const char *reason_to_str(wifi_err_reason_t reason)
{
    switch (reason) {
    case WIFI_REASON_UNSPECIFIED:                      return "UNSPECIFIED";
    case WIFI_REASON_AUTH_EXPIRE:                      return "AUTH_EXPIRE";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:           return "4WAY_HANDSHAKE_TIMEOUT";
    case WIFI_REASON_BEACON_TIMEOUT:                   return "BEACON_TIMEOUT";
    case WIFI_REASON_NO_AP_FOUND:                      return "NO_AP_FOUND (AP off or 5GHz-only?)";
    case WIFI_REASON_AUTH_FAIL:                        return "AUTH_FAIL (wrong password?)";
    case WIFI_REASON_ASSOC_FAIL:                       return "ASSOC_FAIL";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:                return "HANDSHAKE_TIMEOUT";
    case WIFI_REASON_CONNECTION_FAIL:                  return "CONNECTION_FAIL";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:return "NO_COMPATIBLE_SECURITY";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:return "AUTHMODE_THRESHOLD";
    default:                                           return "DISCONNECTED";
    }
}

static void load_credentials_from_nvs_or_default(void)
{
    strlcpy(s_ssid, CONFIG_CLI_WIFI_SSID, sizeof(s_ssid));
    strlcpy(s_pass, CONFIG_CLI_WIFI_PASSWORD, sizeof(s_pass));

    nvs_handle_t nvs;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t ssid_len = sizeof(s_ssid);
        if (nvs_get_str(nvs, WIFI_NVS_KEY_SSID, s_ssid, &ssid_len) == ESP_OK && s_ssid[0] != '\0') {
            size_t pass_len = sizeof(s_pass);
            if (nvs_get_str(nvs, WIFI_NVS_KEY_PASS, s_pass, &pass_len) != ESP_OK) {
                s_pass[0] = '\0';
            }
        } else {
            strlcpy(s_ssid, CONFIG_CLI_WIFI_SSID, sizeof(s_ssid));
            strlcpy(s_pass, CONFIG_CLI_WIFI_PASSWORD, sizeof(s_pass));
        }
        nvs_close(nvs);
    }
}

static esp_err_t save_credentials_to_nvs(const char *ssid, const char *pass)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, WIFI_NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, WIFI_NVS_KEY_PASS, pass ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static esp_err_t clear_credentials_in_nvs(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    nvs_erase_all(nvs);
    err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (s_auto_reconnect && s_ssid[0] != '\0') {
        esp_wifi_connect();
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (s_auto_reconnect && s_ssid[0] != '\0') {
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        s_last_reason = disc ? disc->reason : 0;
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        csi_radar_on_disconnected();

        if (!s_auto_reconnect) {
            return;
        }

        if (s_burst_retry && s_retry_count < INITIAL_MAX_RETRIES) {
            s_retry_count++;
            esp_wifi_connect();
        } else {
            s_burst_retry = false;
            xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
            /* Keep trying gently in the background in case the hotspot comes up later. */
            if (s_reconnect_timer != NULL && !esp_timer_is_active(s_reconnect_timer)) {
                esp_timer_start_once(s_reconnect_timer, RECONNECT_DELAY_US);
            }
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_retry_count = 0;
        s_burst_retry = true;
        s_last_reason = 0;
        if (s_reconnect_timer != NULL) {
            esp_timer_stop(s_reconnect_timer);
        }
        xEventGroupClearBits(s_wifi_events, WIFI_FAIL_BIT);
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        net_cli_on_got_ip();
        csi_radar_on_got_ip();
        ESP_LOGI(TAG, "Connected to \"%s\", IP: " IPSTR " (Radar UI: http://" IPSTR "/)",
                 s_ssid, IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.ip));
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        csi_radar_on_disconnected();
    }
}

static esp_err_t apply_and_connect(const char *ssid, const char *pass, uint32_t wait_ms)
{
    if (s_reconnect_timer != NULL) {
        esp_timer_stop(s_reconnect_timer);
    }

    s_auto_reconnect = false;
    esp_wifi_disconnect();

    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_pass, pass ? pass : "", sizeof(s_pass));

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, s_ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, s_pass, sizeof(wifi_config.sta.password));

    size_t pass_len = strlen(s_pass);
    if (pass_len >= 8) {
        wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    } else if (pass_len > 0) {
        wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
    } else {
        wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }
    wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    s_retry_count = 0;
    s_burst_retry = true;
    s_last_reason = 0;
    s_auto_reconnect = true;

    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        return err;
    }

    if (wait_ms == 0) {
        return ESP_OK;
    }

    EventBits_t bits = xEventGroupWaitBits(s_wifi_events,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           pdMS_TO_TICKS(wait_ms));
    return (bits & WIFI_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool wifi_cli_is_connected(void)
{
    if (s_wifi_events == NULL) {
        return false;
    }
    return (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) != 0;
}

bool wifi_cli_get_link_info(uint8_t bssid_out[6], uint32_t *gw_ip_be_out, uint32_t *sta_ip_be_out)
{
    if (!wifi_cli_is_connected() || s_sta_netif == NULL) {
        return false;
    }
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return false;
    }
    esp_netif_ip_info_t ip = {0};
    if (esp_netif_get_ip_info(s_sta_netif, &ip) != ESP_OK) {
        return false;
    }
    if (bssid_out != NULL) {
        memcpy(bssid_out, ap.bssid, 6);
    }
    if (gw_ip_be_out != NULL) {
        *gw_ip_be_out = ip.gw.addr;
    }
    if (sta_ip_be_out != NULL) {
        *sta_ip_be_out = ip.ip.addr;
    }
    return true;
}

void wifi_cli_init_and_auto_connect(void)
{
    esp_log_level_set("wifi", ESP_LOG_WARN);

    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    assert(s_sta_netif != NULL);

    const esp_timer_create_args_t timer_args = {
        .callback = &reconnect_timer_cb,
        .name = "wifi_reconn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));

    load_credentials_from_nvs_or_default();

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, s_ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, s_pass, sizeof(wifi_config.sta.password));
    size_t pass_len = strlen(s_pass);
    wifi_config.sta.threshold.authmode = (pass_len >= 8) ? WIFI_AUTH_WPA2_PSK
                                       : (pass_len > 0)  ? WIFI_AUTH_WPA_PSK
                                                         : WIFI_AUTH_OPEN;
    wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    printf("Wi-Fi: connecting to \"%s\"...\r\n", s_ssid);
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(s_wifi_events,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           pdMS_TO_TICKS(CONFIG_CLI_WIFI_CONNECT_TIMEOUT_MS));

    if (bits & WIFI_CONNECTED_BIT) {
        esp_netif_ip_info_t ip_info = {0};
        if (esp_netif_get_ip_info(s_sta_netif, &ip_info) == ESP_OK) {
            printf("Wi-Fi: connected! IP " IPSTR " (gw " IPSTR ")\r\n",
                   IP2STR(&ip_info.ip), IP2STR(&ip_info.gw));
        }
    } else {
        printf("Wi-Fi: not connected yet (%s). Retrying in background; use 'scan' or 'status'.\r\n",
               s_last_reason ? reason_to_str(s_last_reason) : "timeout");
    }
}

static int cmd_status(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    printf("STA MAC   : %02x:%02x:%02x:%02x:%02x:%02x\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("Target AP : \"%s\"\n", s_ssid);

    if (!wifi_cli_is_connected()) {
        printf("State     : DISCONNECTED");
        if (s_last_reason != 0) {
            printf(" (last reason %d: %s)", s_last_reason, reason_to_str(s_last_reason));
        }
        printf("\nAuto-retry: %s\n", s_auto_reconnect ? "on" : "off");
        return 0;
    }

    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        printf("State     : CONNECTED\n");
        printf("SSID      : %s\n", (char *)ap.ssid);
        printf("BSSID     : %02x:%02x:%02x:%02x:%02x:%02x\n",
               ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
        printf("Channel   : %u\n", ap.primary);
        printf("RSSI      : %d dBm\n", ap.rssi);
        printf("Auth      : %s\n", authmode_to_str(ap.authmode));
    } else {
        printf("State     : CONNECTED\n");
    }

    esp_netif_ip_info_t ip = {0};
    if (esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK) {
        printf("IPv4      : " IPSTR "\n", IP2STR(&ip.ip));
        printf("Netmask   : " IPSTR "\n", IP2STR(&ip.netmask));
        printf("Gateway   : " IPSTR "\n", IP2STR(&ip.gw));
    }

    esp_netif_dns_info_t dns = {0};
    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
        printf("DNS       : " IPSTR "\n", IP2STR(&dns.ip.u_addr.ip4));
    }
    return 0;
}

static int cmd_scan(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    bool resume_reconnect = s_auto_reconnect;
    if (!wifi_cli_is_connected()) {
        if (s_reconnect_timer != NULL) {
            esp_timer_stop(s_reconnect_timer);
        }
        s_auto_reconnect = false;
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    printf("Scanning 2.4 GHz Wi-Fi channels...\n");
    const wifi_scan_config_t scan_cfg = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        printf("Scan failed: %s\n", esp_err_to_name(err));
        if (resume_reconnect && !wifi_cli_is_connected()) {
            s_auto_reconnect = true;
            esp_wifi_connect();
        }
        return 1;
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    uint16_t max_aps = (ap_count > 32) ? 32 : ap_count;

    if (max_aps == 0) {
        printf("No 2.4 GHz APs found.\n");
    } else {
        wifi_ap_record_t *aps = calloc(max_aps, sizeof(wifi_ap_record_t));
        if (aps == NULL) {
            printf("Out of memory\n");
            return 1;
        }
        uint16_t fetched = max_aps;
        ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(&fetched, aps));

        printf("%-4s %-4s %-10s %s\n", "RSSI", "CH", "AUTH", "SSID");
        printf("---- ---- ---------- --------------------------------\n");
        bool found_target = false;
        for (uint16_t i = 0; i < fetched; i++) {
            const char *ssid_str = (const char *)aps[i].ssid;
            if (strcmp(ssid_str, s_ssid) == 0) {
                found_target = true;
            }
            printf("%-4d %-4u %-10s %s\n",
                   aps[i].rssi,
                   aps[i].primary,
                   authmode_to_str(aps[i].authmode),
                   ssid_str[0] ? ssid_str : "<hidden>");
        }
        printf("Found %u AP(s)%s.\n",
               ap_count,
               found_target ? " (target AP visible)" : "");
        if (!found_target) {
            printf("Note: \"%s\" was not seen on 2.4 GHz. Make sure your phone hotspot uses 2.4 GHz.\n",
                   s_ssid);
        }
        free(aps);
    }

    if (resume_reconnect && !wifi_cli_is_connected()) {
        s_auto_reconnect = true;
        esp_wifi_connect();
    }
    return 0;
}

static struct {
    struct arg_lit *save;
    struct arg_lit *reset;
    struct arg_str *ssid;
    struct arg_str *password;
    struct arg_end *end;
} s_connect_args;

static int cmd_connect(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_connect_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_connect_args.end, argv[0]);
        return 1;
    }

    if (s_connect_args.reset->count > 0) {
        ESP_ERROR_CHECK(clear_credentials_in_nvs());
        load_credentials_from_nvs_or_default();
        printf("Reset saved Wi-Fi credentials to default \"%s\".\n", s_ssid);
    } else if (s_connect_args.ssid->count > 0) {
        const char *new_ssid = s_connect_args.ssid->sval[0];
        const char *new_pass = (s_connect_args.password->count > 0) ? s_connect_args.password->sval[0] : "";
        strlcpy(s_ssid, new_ssid, sizeof(s_ssid));
        strlcpy(s_pass, new_pass, sizeof(s_pass));
        if (s_connect_args.save->count > 0) {
            esp_err_t save_err = save_credentials_to_nvs(s_ssid, s_pass);
            if (save_err != ESP_OK) {
                printf("Warning: failed to save to NVS (%s)\n", esp_err_to_name(save_err));
            } else {
                printf("Saved \"%s\" to NVS.\n", s_ssid);
            }
        }
    }

    printf("Connecting to \"%s\"...\n", s_ssid);
    esp_err_t err = apply_and_connect(s_ssid, s_pass, 10000);
    if (err == ESP_OK) {
        esp_netif_ip_info_t ip = {0};
        esp_netif_get_ip_info(s_sta_netif, &ip);
        printf("Connected! IP: " IPSTR "\n", IP2STR(&ip.ip));
        return 0;
    }

    printf("Not connected within 10s (%s). Continuing background retries.\n",
           s_last_reason ? reason_to_str(s_last_reason) : esp_err_to_name(err));
    return 1;
}

static int cmd_disconnect(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    s_auto_reconnect = false;
    if (s_reconnect_timer != NULL) {
        esp_timer_stop(s_reconnect_timer);
    }
    esp_wifi_disconnect();
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    printf("Disconnected and paused auto-reconnect.\n");
    return 0;
}

void wifi_cli_register_commands(void)
{
    const esp_console_cmd_t status_cmd = {
        .command = "status",
        .help = "Show Wi-Fi connection, IP, RSSI, and MAC info",
        .hint = NULL,
        .func = &cmd_status,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&status_cmd));

    const esp_console_cmd_t scan_cmd = {
        .command = "scan",
        .help = "Scan nearby 2.4 GHz Wi-Fi access points",
        .hint = NULL,
        .func = &cmd_scan,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&scan_cmd));

    s_connect_args.save = arg_lit0("s", "save", "Save SSID and password to NVS");
    s_connect_args.reset = arg_lit0("r", "reset", "Clear NVS override and use default hotspot");
    s_connect_args.ssid = arg_str0(NULL, NULL, "<ssid>", "Wi-Fi SSID (quote if it has spaces)");
    s_connect_args.password = arg_str0(NULL, NULL, "<pass>", "Wi-Fi password");
    s_connect_args.end = arg_end(2);

    const esp_console_cmd_t connect_cmd = {
        .command = "connect",
        .help = "Connect to default hotspot or a specified SSID",
        .hint = NULL,
        .func = &cmd_connect,
        .argtable = &s_connect_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&connect_cmd));

    const esp_console_cmd_t disconnect_cmd = {
        .command = "disconnect",
        .help = "Disconnect Wi-Fi and pause auto-reconnect",
        .hint = NULL,
        .func = &cmd_disconnect,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&disconnect_cmd));
}
