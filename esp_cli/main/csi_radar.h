#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start HTTP motion radar dashboard server when Wi-Fi obtains an IP.
 */
void csi_radar_on_got_ip(void);

/**
 * @brief Stop CSI sensing and HTTP motion radar server when Wi-Fi disconnects.
 */
void csi_radar_on_disconnected(void);

/**
 * @brief Register 'motion' (and alias 'radar') CLI commands.
 */
void csi_radar_register_commands(void);

#ifdef __cplusplus
}
#endif
