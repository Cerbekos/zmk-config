/*
 * Copyright (c) 2026 Cerbekos
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define GRIDARIA_BEIGE_H 38
#define GRIDARIA_BEIGE_S 50
#define GRIDARIA_BEIGE_B 50
#define GRIDARIA_BEIGE_R 127
#define GRIDARIA_BEIGE_G 104
#define GRIDARIA_BEIGE_B_RGB 64

bool gridaria_battery_led_is_active(void);
bool gridaria_bt_led_is_active(void);
bool gridaria_layer_led_pause(void);
void gridaria_layer_led_resume(bool was_on);
void gridaria_layer_led_refresh(void);
bool gridaria_fader_get_state(uint8_t *position, uint8_t *layer);
