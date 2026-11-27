/*
 * Copyright (c) 2026 Cerbekos
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zmk/activity.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/rgb_underglow.h>
#include <zmk/workqueue.h>

#include "gridaria_led.h"

LOG_MODULE_REGISTER(gridaria_layer_led, CONFIG_ZMK_LOG_LEVEL);

#define STRIP_CHOSEN DT_CHOSEN(zmk_underglow)
#define STRIP_NUM_PIXELS DT_PROP(STRIP_CHOSEN, chain_length)
#define RGB_EFFECT_SOLID 0
#define LAYER_LED_BRIGHTNESS 12
#define LAYER0_LED_UPDATE_DELAY K_MSEC(20)

BUILD_ASSERT(STRIP_NUM_PIXELS == 7, "Gridaria layer LED palette requires exactly seven LEDs");

/*
 * Static 7-color palette for Layer 0, matching Gridaria Keymap Editor's fader LEDs
 * from top (index 0) to bottom (index 6) at LAYER_LED_BRIGHTNESS (12%).
 */
static const struct led_rgb layer0_pixels[STRIP_NUM_PIXELS] = {
    {.r = 8, .g = 20, .b = 31},  /* #43aaff (pos 7 / top / L6) */
    {.r = 7, .g = 26, .b = 31},  /* #37d6ff (pos 6 / L5) */
    {.r = 10, .g = 31, .b = 16}, /* #4ae477 (pos 5 / L4) */
    {.r = 31, .g = 29, .b = 24}, /* #fff4c5 (pos 4 / center / L0) */
    {.r = 31, .g = 27, .b = 9},  /* #ffdf4d (pos 3 / L1) */
    {.r = 31, .g = 19, .b = 7},  /* #ff9c3d (pos 2 / L2) */
    {.r = 31, .g = 11, .b = 9},  /* #ff5847 (pos 1 / bottom / L3) */
};

static const struct led_rgb off_pixels[STRIP_NUM_PIXELS];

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

static const struct device *const led_strip = DEVICE_DT_GET(STRIP_CHOSEN);
static uint8_t indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
static bool boot_initialized;
static bool layer0_palette_active;
static bool layer0_idle_off;
static bool resume_underglow_on_active;

static void layer0_led_work_handler(struct k_work *work);

K_WORK_DELAYABLE_DEFINE(layer0_led_work, layer0_led_work_handler);

static void layer0_led_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    if (!layer0_palette_active || gridaria_battery_led_is_active() || gridaria_bt_led_is_active()) {
        return;
    }

    if (!device_is_ready(led_strip)) {
        LOG_ERR("Underglow LED strip is not ready");
        return;
    }

    struct led_rgb pixels[STRIP_NUM_PIXELS];
    const struct led_rgb *source = layer0_idle_off ? off_pixels : layer0_pixels;
    for (size_t i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = source[i];
    }

    int err = led_strip_update_rgb(led_strip, pixels, STRIP_NUM_PIXELS);
    if (err < 0) {
        LOG_ERR("Failed to update Layer 0 static LED palette: %d", err);
    }
}

static bool is_layer_led_enabled(void) {
    if (layer0_palette_active || resume_underglow_on_active) {
        return true;
    }

    bool underglow_on = false;
    int err = zmk_rgb_underglow_get_state(&underglow_on);
    if (err) {
        LOG_ERR("Failed to read underglow state: %d", err);
        return false;
    }
    return underglow_on;
}

static void show_layer_color(uint8_t layer, bool force) {
    if (layer >= ARRAY_SIZE(layer_colors)) {
        layer = 0;
    }

    bool first_boot = !boot_initialized;
    boot_initialized = true;

    if (!first_boot && !is_layer_led_enabled()) {
        indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
        return;
    }

    if (!force && !first_boot && layer == indicated_layer) {
        return;
    }

    bool is_active = zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE;

    if (layer == 0) {
        bool underglow_on = false;
        int err = zmk_rgb_underglow_get_state(&underglow_on);
        if (err) {
            LOG_ERR("Failed to read underglow state: %d", err);
            return;
        }

        resume_underglow_on_active = false;
        layer0_palette_active = true;
        layer0_idle_off = !is_active;
        indicated_layer = 0;

        if (underglow_on) {
            err = zmk_rgb_underglow_off();
            if (err) {
                LOG_ERR("Failed to pause underglow for Layer 0 palette: %d", err);
                layer0_palette_active = false;
                indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
                return;
            }
        }

        k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &layer0_led_work,
                                    LAYER0_LED_UPDATE_DELAY);
        return;
    }

    bool was_layer0 = layer0_palette_active;
    layer0_palette_active = false;
    layer0_idle_off = false;
    k_work_cancel_delayable(&layer0_led_work);

    bool underglow_on = false;
    int err = zmk_rgb_underglow_get_state(&underglow_on);
    if (err) {
        LOG_ERR("Failed to read underglow state: %d", err);
        indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
        return;
    }

    err = zmk_rgb_underglow_set_hsb(layer_colors[layer]);
    if (!err) {
        err = zmk_rgb_underglow_select_effect(RGB_EFFECT_SOLID);
    }
    if (!err && (was_layer0 || resume_underglow_on_active || (first_boot && !underglow_on))) {
        if (is_active) {
            resume_underglow_on_active = false;
            err = zmk_rgb_underglow_on();
        } else {
            resume_underglow_on_active = true;
        }
    }

    if (err) {
        LOG_ERR("Failed to set underglow for layer %u: %d", layer, err);
        indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
        return;
    }
    indicated_layer = layer;
}

bool gridaria_layer_led_pause(void) {
    bool underglow_on = false;
    int err = zmk_rgb_underglow_get_state(&underglow_on);
    if (err) {
        LOG_ERR("Failed to read underglow state: %d", err);
        underglow_on = false;
    }

    bool was_on = underglow_on || layer0_palette_active || resume_underglow_on_active;
    layer0_palette_active = false;
    layer0_idle_off = false;
    resume_underglow_on_active = false;
    indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
    k_work_cancel_delayable(&layer0_led_work);

    if (underglow_on) {
        err = zmk_rgb_underglow_off();
        if (err) {
            LOG_ERR("Failed to pause underglow: %d", err);
        }
    }

    return was_on;
}

void gridaria_layer_led_resume(bool was_on) {
    if (!was_on) {
        indicated_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
        return;
    }

    if (zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE) {
        int err = zmk_rgb_underglow_on();
        if (err) {
            LOG_ERR("Failed to restore underglow: %d", err);
            return;
        }
        gridaria_layer_led_refresh();
    } else {
        resume_underglow_on_active = true;
    }
}

void gridaria_layer_led_refresh(void) {
    if (gridaria_battery_led_is_active() || gridaria_bt_led_is_active()) {
        return;
    }

    zmk_keymap_layer_index_t layer_index = zmk_keymap_highest_layer_active();
    zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(layer_index);
    show_layer_color(layer, true);
}

static int gridaria_layer_led_listener(const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) != NULL) {
        if (!gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
            zmk_keymap_layer_index_t layer_index = zmk_keymap_highest_layer_active();
            zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(layer_index);
            show_layer_color(layer, false);
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_activity_state_changed *activity = as_zmk_activity_state_changed(eh);
    if (activity != NULL) {
        if (activity->state == ZMK_ACTIVITY_ACTIVE) {
            if (resume_underglow_on_active) {
                resume_underglow_on_active = false;
                if (!gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
                    int err = zmk_rgb_underglow_on();
                    if (err) {
                        LOG_ERR("Failed to resume underglow on wake: %d", err);
                    } else {
                        gridaria_layer_led_refresh();
                    }
                }
            } else if (layer0_palette_active && layer0_idle_off) {
                layer0_idle_off = false;
                if (!gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
                    k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &layer0_led_work,
                                                K_NO_WAIT);
                }
            }
        } else if (layer0_palette_active && !layer0_idle_off) {
            layer0_idle_off = true;
            if (!gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
                k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &layer0_led_work,
                                            K_NO_WAIT);
            }
        }
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(gridaria_layer_led, gridaria_layer_led_listener);
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_activity_state_changed);
