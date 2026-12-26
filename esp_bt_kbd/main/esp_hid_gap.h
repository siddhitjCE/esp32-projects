#ifndef _ESP_HID_GAP_H_
#define _ESP_HID_GAP_H_

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t esp_hid_gap_init(void);
void esp_hid_bt_clear_bonds(void);

#ifdef __cplusplus
}
#endif

#endif /* _ESP_HID_GAP_H_ */
