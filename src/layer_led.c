/*
 * Copyright (c) 2026 Cerbekos
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/rgb_underglow.h>

#include "gridaria_led.h"

LOG_MODULE_REGISTER(gridaria_layer_led, CONFIG_ZMK_LOG_LEVEL);

#define RGB_EFFECT_SOLID 0
#define LAYER_LED_BRIGHTNESS 12

/*
 * Indexed by keymap layer ID, matching Gridaria Keymap Editor's fader LED palette:
 * L0: #fff4c5 (center), L1: #ffdf4d, L2: #ff9c3d, L3: #ff5847 (bottom),
 * L4: #4ae477, L5: #37d6ff, L6: #43aaff (top), L7: white.
 */
static const struct zmk_led_hsb layer_colors[] = {
    {.h = 49, .s = 23, .b = LAYER_LED_BRIGHTNESS},
    {.h = 49, .s = 70, .b = LAYER_LED_BRIGHTNESS},
    {.h = 29, .s = 76, .b = LAYER_LED_BRIGHTNESS},
    {.h = 6, .s = 72, .b = LAYER_LED_BRIGHTNESS},
    {.h = 138, .s = 68, .b = LAYER_LED_BRIGHTNESS},
    {.h = 192, .s = 78, .b = LAYER_LED_BRIGHTNESS},
    {.h = 207, .s = 74, .b = LAYER_LED_BRIGHTNESS},
    {.h = 0, .s = 0, .b = LAYER_LED_BRIGHTNESS},
};

static uint8_t indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;

static void show_layer_color(uint8_t layer, bool force) {
    if (layer >= ARRAY_SIZE(layer_colors)) {
        layer = 0;
    }

    bool underglow_on = false;
    int err = zmk_rgb_underglow_get_state(&underglow_on);
    if (err) {
        LOG_ERR("Failed to read underglow state: %d", err);
        return;
    }

    if (!underglow_on) {
        indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
        return;
    }

    if (!force && layer == indicated_layer) {
        return;
    }

    err = zmk_rgb_underglow_set_hsb(layer_colors[layer]);
    if (!err) {
        err = zmk_rgb_underglow_select_effect(RGB_EFFECT_SOLID);
    }

    if (err) {
        LOG_ERR("Failed to set underglow for layer %u: %d", layer, err);
        return;
    }
    indicated_layer = layer;
}

void gridaria_layer_led_refresh(void) {
    zmk_keymap_layer_index_t layer_index = zmk_keymap_highest_layer_active();
    zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(layer_index);
    show_layer_color(layer, true);
}

static int gridaria_layer_led_listener(const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (!gridaria_battery_led_is_active()) {
        zmk_keymap_layer_index_t layer_index = zmk_keymap_highest_layer_active();
        zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(layer_index);
        show_layer_color(layer, false);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(gridaria_layer_led, gridaria_layer_led_listener);
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_layer_state_changed);
