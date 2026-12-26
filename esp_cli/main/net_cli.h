#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Notify network CLI module that an IP address was obtained (starts SNTP once).
 */
void net_cli_on_got_ip(void);

/**
 * @brief Register network CLI commands (ping, nslookup, http, time).
 */
void net_cli_register_commands(void);

#ifdef __cplusplus
}
#endif
