/*
 * Copyright (c) 2026 Cerbekos
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zmk/activity.h>
#include <zmk/battery.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/rgb_underglow.h>
#include <zmk/usb.h>
#include <zmk/workqueue.h>

#include "gridaria_led.h"

LOG_MODULE_REGISTER(gridaria_layer_led, CONFIG_ZMK_LOG_LEVEL);

#define STRIP_CHOSEN DT_CHOSEN(zmk_underglow)
#define STRIP_NUM_PIXELS DT_PROP(STRIP_CHOSEN, chain_length)
#define CHG_GPIO_NODE DT_NODELABEL(gpio0)
#define CHG_GPIO_PIN 17
#define RGB_EFFECT_SOLID 0
#define RGB_EFFECT_SWIRL 3
#define CHARGING_LED_BRIGHTNESS 127
#define CHARGING_HOLD_INTERVAL K_MSEC(2000)
#define CHARGING_SWEEP_INTERVAL K_MSEC(180)
#define CHARGE_RECHECK_INTERVAL K_MSEC(5000)
#define STRIP_TAKEOVER_DELAY K_MSEC(20)

BUILD_ASSERT(STRIP_NUM_PIXELS == 7, "Gridaria layer LED requires exactly seven LEDs");

enum layer_led_mode {
    LED_MODE_NONE = 0,
    LED_MODE_SOLID,
    LED_MODE_RAINBOW,
    LED_MODE_BATTERY_STATIC,
    LED_MODE_CHARGING,
};

/*
 * Indexed by default layer ID:
 * 0 is rainbow (USB full), 1=yellow, 2=orange, 3=red, 4=green, 5=cyan, 6=blue, 7=white.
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

/*
 * Static 7-color palette used on battery power when at the center fader position (Layer 0),
 * matching each fader position's color from top (index 0) to bottom (index 6) at b=50.
 */
static const struct led_rgb battery_static_pixels[STRIP_NUM_PIXELS] = {
    {.r = 0, .g = 0, .b = 127},     /* pos 7 (top / L6): blue */
    {.r = 0, .g = 117, .b = 127},   /* pos 6 (L5): cyan */
    {.r = 0, .g = 127, .b = 0},     /* pos 5 (L4): green */
    {.r = 127, .g = 122, .b = 98},  /* pos 4 (center / L0): warm white */
    {.r = 127, .g = 117, .b = 0},   /* pos 3 (L1): yellow */
    {.r = 127, .g = 42, .b = 0},    /* pos 2 (L2): orange */
    {.r = 127, .g = 0, .b = 0},     /* pos 1 (bottom / L3): red */
};

static const struct led_rgb off_pixels[STRIP_NUM_PIXELS];

/* Maps fader position (0=bottom .. 6=top) to its fixed color index in layer_colors. */
static const uint8_t fader_position_color_index[] = {3, 2, 1, 0, 4, 5, 6};

static const struct device *const led_strip = DEVICE_DT_GET(STRIP_CHOSEN);
static const struct device *const chg_gpio = DEVICE_DT_GET(CHG_GPIO_NODE);

static enum layer_led_mode current_mode = LED_MODE_NONE;
static uint8_t indicated_color = ZMK_KEYMAP_LAYER_ID_INVAL;
static bool strip_idle_off;
static int8_t charging_sweep_step = -1;

static void strip_work_handler(struct k_work *work);
static void charge_poll_work_handler(struct k_work *work);

K_WORK_DELAYABLE_DEFINE(strip_work, strip_work_handler);
K_WORK_DELAYABLE_DEFINE(charge_poll_work, charge_poll_work_handler);

static bool is_usb_powered(void) {
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    return zmk_usb_is_powered();
#else
    return false;
#endif
}

#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
static void release_chg_pin_if_unpowered(void) {
    if (!is_usb_powered() && device_is_ready(chg_gpio)) {
        gpio_pin_configure(chg_gpio, CHG_GPIO_PIN, GPIO_DISCONNECTED);
    }
}
#endif

static bool is_battery_charging(void) {
    if (!is_usb_powered()) {
        return false;
    }
    if (!device_is_ready(chg_gpio)) {
        return false;
    }

    int err = gpio_pin_configure(chg_gpio, CHG_GPIO_PIN, GPIO_INPUT | GPIO_PULL_UP);
    if (err < 0) {
        LOG_ERR("Failed to configure CHG GPIO: %d", err);
        return false;
    }

    int val = gpio_pin_get(chg_gpio, CHG_GPIO_PIN);
    if (val < 0) {
        LOG_ERR("Failed to read CHG GPIO: %d", val);
        return false;
    }

    return val == 0;
}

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

static void write_strip_pixels(const struct led_rgb *source) {
    if (!device_is_ready(led_strip)) {
        LOG_ERR("Underglow LED strip is not ready");
        return;
    }

    struct led_rgb pixels[STRIP_NUM_PIXELS];
    for (size_t i = 0; i < STRIP_NUM_PIXELS; i++) {
        pixels[i] = source[i];
    }

    int err = led_strip_update_rgb(led_strip, pixels, STRIP_NUM_PIXELS);
    if (err < 0) {
        LOG_ERR("Failed to update strip LEDs: %d", err);
    }
}

static void render_charging_frame(void) {
    if (!is_battery_charging()) {
        gridaria_layer_led_refresh();
        return;
    }

    uint8_t charge = zmk_battery_state_of_charge();
    if (charge > 100) {
        charge = 100;
    }
    size_t lit_pixels = (charge * STRIP_NUM_PIXELS + 99) / 100;
    if (lit_pixels == 0) {
        lit_pixels = 1;
    }

    struct led_rgb pixels[STRIP_NUM_PIXELS];
    for (size_t i = 0; i < STRIP_NUM_PIXELS; i++) {
        bool on = i >= STRIP_NUM_PIXELS - lit_pixels;
        if (on && charging_sweep_step >= 0) {
            size_t dark_index = (STRIP_NUM_PIXELS - 1) - (size_t)charging_sweep_step;
            if (i == dark_index) {
                on = false;
            }
        }
        pixels[i] = (struct led_rgb){
            .r = on ? CHARGING_LED_BRIGHTNESS : 0,
            .g = on ? CHARGING_LED_BRIGHTNESS : 0,
            .b = on ? CHARGING_LED_BRIGHTNESS : 0,
        };
    }

    write_strip_pixels(pixels);

    if (charging_sweep_step < 0) {
        charging_sweep_step = 0;
        k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &strip_work,
                                    CHARGING_HOLD_INTERVAL);
    } else if ((size_t)(charging_sweep_step + 1) < lit_pixels) {
        charging_sweep_step++;
        k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &strip_work,
                                    CHARGING_SWEEP_INTERVAL);
    } else {
        charging_sweep_step = -1;
        k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &strip_work,
                                    CHARGING_SWEEP_INTERVAL);
    }
}

static void strip_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    if (gridaria_battery_led_is_active() || gridaria_bt_led_is_active()) {
        return;
    }

    if (current_mode != LED_MODE_BATTERY_STATIC && current_mode != LED_MODE_CHARGING) {
        return;
    }

    if (strip_idle_off) {
        write_strip_pixels(off_pixels);
        return;
    }

    if (current_mode == LED_MODE_BATTERY_STATIC) {
        write_strip_pixels(battery_static_pixels);
        return;
    }

    render_charging_frame();
}

static void charge_poll_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    if (gridaria_battery_led_is_active() || gridaria_bt_led_is_active()) {
        return;
    }

    if (current_mode != LED_MODE_RAINBOW || zmk_activity_get_state() != ZMK_ACTIVITY_ACTIVE) {
        return;
    }

    if (!is_usb_powered() || is_battery_charging()) {
        gridaria_layer_led_refresh();
        return;
    }

    k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &charge_poll_work,
                                CHARGE_RECHECK_INTERVAL);
}

static void update_layer_led(uint8_t layer, bool force) {
    uint8_t color_index = color_index_for_active_layer(layer);
    enum layer_led_mode desired_mode;

    if (color_index != 0 && color_index < ARRAY_SIZE(layer_colors)) {
        desired_mode = LED_MODE_SOLID;
    } else if (is_battery_charging()) {
        desired_mode = LED_MODE_CHARGING;
        color_index = 0;
    } else if (!is_usb_powered()) {
        desired_mode = LED_MODE_BATTERY_STATIC;
        color_index = 0;
    } else {
        desired_mode = LED_MODE_RAINBOW;
        color_index = 0;
    }

    if (!force && desired_mode == current_mode && color_index == indicated_color) {
        return;
    }

    k_work_cancel_delayable(&strip_work);
    k_work_cancel_delayable(&charge_poll_work);

    if (desired_mode == LED_MODE_SOLID || desired_mode == LED_MODE_RAINBOW) {
        int err = zmk_rgb_underglow_on();
        if (err) {
            LOG_ERR("Failed to enable underglow: %d", err);
            return;
        }

        if (desired_mode == LED_MODE_RAINBOW) {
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

        current_mode = desired_mode;
        indicated_color = color_index;
        strip_idle_off = false;

        if (desired_mode == LED_MODE_RAINBOW && zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE) {
            k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &charge_poll_work,
                                        CHARGE_RECHECK_INTERVAL);
        }
        return;
    }

    bool underglow_on = false;
    int err = zmk_rgb_underglow_get_state(&underglow_on);
    if (err) {
        LOG_ERR("Failed to read underglow state: %d", err);
        underglow_on = false;
    }
    if (underglow_on) {
        err = zmk_rgb_underglow_off();
        if (err) {
            LOG_ERR("Failed to pause underglow for custom strip mode: %d", err);
            return;
        }
    }

    current_mode = desired_mode;
    indicated_color = 0;
    charging_sweep_step = -1;
    enum zmk_activity_state activity_state = zmk_activity_get_state();
    strip_idle_off = desired_mode == LED_MODE_CHARGING
                         ? (activity_state == ZMK_ACTIVITY_SLEEP)
                         : (activity_state != ZMK_ACTIVITY_ACTIVE);
    k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &strip_work,
                                underglow_on ? STRIP_TAKEOVER_DELAY : K_NO_WAIT);
}

bool gridaria_layer_led_pause(void) {
    k_work_cancel_delayable(&strip_work);
    k_work_cancel_delayable(&charge_poll_work);

    bool underglow_on = false;
    int err = zmk_rgb_underglow_get_state(&underglow_on);
    if (err) {
        LOG_ERR("Failed to read underglow state: %d", err);
        underglow_on = false;
    }

    bool was_on = underglow_on || current_mode == LED_MODE_BATTERY_STATIC ||
                  current_mode == LED_MODE_CHARGING;
    current_mode = LED_MODE_NONE;
    indicated_color = ZMK_KEYMAP_LAYER_ID_INVAL;
    strip_idle_off = false;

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
        current_mode = LED_MODE_NONE;
        indicated_color = ZMK_KEYMAP_LAYER_ID_INVAL;
        return;
    }

    gridaria_layer_led_refresh();
}

void gridaria_layer_led_refresh(void) {
    if (gridaria_battery_led_is_active() || gridaria_bt_led_is_active()) {
        return;
    }

    zmk_keymap_layer_index_t layer_index = zmk_keymap_highest_layer_active();
    zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(layer_index);
    update_layer_led(layer, true);
}

static int gridaria_layer_led_listener(const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) != NULL) {
        if (!gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
            zmk_keymap_layer_index_t layer_index = zmk_keymap_highest_layer_active();
            zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(layer_index);
            update_layer_led(layer, false);
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    if (as_zmk_usb_conn_state_changed(eh) != NULL) {
        release_chg_pin_if_unpowered();
        gridaria_layer_led_refresh();
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

    if (as_zmk_battery_state_changed(eh) != NULL) {
        if (current_mode == LED_MODE_CHARGING && !strip_idle_off &&
            !gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
            charging_sweep_step = -1;
            k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &strip_work, K_NO_WAIT);
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_activity_state_changed *activity = as_zmk_activity_state_changed(eh);
    if (activity != NULL) {
        if (activity->state == ZMK_ACTIVITY_ACTIVE) {
            if (current_mode == LED_MODE_BATTERY_STATIC || current_mode == LED_MODE_CHARGING) {
                strip_idle_off = false;
                charging_sweep_step = -1;
                if (!gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
                    k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &strip_work,
                                                K_NO_WAIT);
                }
            } else if (current_mode == LED_MODE_RAINBOW && is_usb_powered()) {
                k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &charge_poll_work,
                                            CHARGE_RECHECK_INTERVAL);
            }
        } else {
            k_work_cancel_delayable(&charge_poll_work);
            bool should_turn_off =
                current_mode == LED_MODE_BATTERY_STATIC ||
                (current_mode == LED_MODE_CHARGING && activity->state == ZMK_ACTIVITY_SLEEP);
            if (should_turn_off) {
                strip_idle_off = true;
                if (!gridaria_battery_led_is_active() && !gridaria_bt_led_is_active()) {
                    k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &strip_work,
                                                K_NO_WAIT);
                }
            }
        }
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(gridaria_layer_led, gridaria_layer_led_listener);
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_layer_state_changed);
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_usb_conn_state_changed);
#endif
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_battery_state_changed);
ZMK_SUBSCRIPTION(gridaria_layer_led, zmk_activity_state_changed);
