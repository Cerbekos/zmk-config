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
#define RGB_EFFECT_SWIRL 3

/*
 * Indexed by default layer ID:
 * 0 is rainbow, 1=yellow, 2=orange, 3=red, 4=green, 5=cyan, 6=blue, 7=white.
 */
static const struct zmk_led_hsb layer_colors[] = {
    {.h = 0, .s = 100, .b = 50},
    {.h = 55, .s = 100, .b = 50},
    {.h = 20, .s = 100, .b = 50},
    {.h = 0, .s = 100, .b = 50},
    {.h = 120, .s = 100, .b = 50},
    {.h = 185, .s = 100, .b = 50},
    {.h = 240, .s = 100, .b = 50},
    {.h = 0, .s = 0, .b = 50},
};

/* Maps fader position (0=bottom .. 6=top) to its fixed color index in layer_colors. */
static const uint8_t fader_position_color_index[] = {3, 2, 1, 0, 4, 5, 6};

static uint8_t indicated_color = ZMK_KEYMAP_LAYER_ID_INVAL;

static int select_rainbow(void) {
    int err = zmk_rgb_underglow_set_hsb(layer_colors[0]);
    if (err) {
        return err;
    }

    return zmk_rgb_underglow_select_effect(RGB_EFFECT_SWIRL);
}

static uint8_t color_index_for_active_layer(uint8_t active_layer) {
    uint8_t fader_position = 0;
    uint8_t fader_layer = 0;
    if (gridaria_fader_get_state(&fader_position, &fader_layer) &&
        active_layer == fader_layer &&
        fader_position < ARRAY_SIZE(fader_position_color_index)) {
        return fader_position_color_index[fader_position];
    }

    return active_layer;
}

static void show_layer_color(uint8_t layer) {
    uint8_t color_index = color_index_for_active_layer(layer);
    if (color_index == indicated_color) {
        return;
    }

    int err = zmk_rgb_underglow_on();
    if (err) {
        LOG_ERR("Failed to enable underglow: %d", err);
        return;
    }

    if (color_index == 0 || color_index >= ARRAY_SIZE(layer_colors)) {
        err = select_rainbow();
    } else {
        err = zmk_rgb_underglow_set_hsb(layer_colors[color_index]);
        if (!err) {
            err = zmk_rgb_underglow_select_effect(RGB_EFFECT_SOLID);
        }
    }

    if (err) {
        LOG_ERR("Failed to set underglow for layer %u (color %u): %d", layer, color_index, err);
        return;
    }
    indicated_color = color_index;
}

void gridaria_layer_led_refresh(void) {
    zmk_keymap_layer_index_t layer_index = zmk_keymap_highest_layer_active();
    zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(layer_index);
    show_layer_color(layer);
}

static int gridaria_layer_led_listener(const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (!gridaria_battery_led_is_active()) {
        gridaria_layer_led_refresh();
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(gridaria_layer_led, gridaria_layer_led_listener);
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_layer_state_changed);
