#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize networking, start Wi-Fi STA, and auto-connect to saved or default AP.
 *
 * Waits up to CONFIG_CLI_WIFI_CONNECT_TIMEOUT_MS for initial association + DHCP IP,
 * then lets the REPL start regardless so the CLI stays responsive even if the AP is off.
 */
void wifi_cli_init_and_auto_connect(void);

/**
 * @brief Register Wi-Fi CLI commands (status, scan, connect, disconnect).
 */
void wifi_cli_register_commands(void);

/**
 * @brief Return true if Wi-Fi station currently holds an IPv4 address.
 */
bool wifi_cli_is_connected(void);

/**
 * @brief Copy connected AP BSSID, gateway IPv4, and station IPv4 (network byte order).
 */
bool wifi_cli_get_link_info(uint8_t bssid_out[6], uint32_t *gw_ip_be_out, uint32_t *sta_ip_be_out);

#ifdef __cplusplus
}
#endif
