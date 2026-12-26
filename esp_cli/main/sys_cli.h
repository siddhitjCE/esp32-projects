#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start background onboard status LED task on GPIO 2.
 */
void sys_cli_start_status_led(void);

/**
 * @brief Register system CLI commands (info, free, tasks, gpio, led, reboot).
 */
void sys_cli_register_commands(void);

#ifdef __cplusplus
}
#endif
