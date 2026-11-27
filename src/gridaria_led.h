/*
 * Copyright (c) 2026 Cerbekos
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <stdbool.h>

bool gridaria_battery_led_is_active(void);
bool gridaria_bt_led_is_active(void);
bool gridaria_layer_led_pause(void);
void gridaria_layer_led_resume(bool was_on);
void gridaria_layer_led_refresh(void);
