/*
 * Updater state machine (design 4.5-4.7): install / backup / restore / blank-otadata / menu.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Run the updater. `manual` = the user asked for the menu (bootloader factory-reset key, or a key held when the
 * updater started). Never returns: every successful path ends in esp_restart(), every failure in a screen.
 */
void upd_flow_run(bool manual);

#ifdef __cplusplus
}
#endif
