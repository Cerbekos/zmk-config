/*
 * Copyright (c) 2026 Cerbekos
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <zmk/activity.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/keymap.h>

#include "gridaria_led.h"

#include <string.h>

LOG_MODULE_REGISTER(gridaria_fader, CONFIG_ZMK_LOG_LEVEL);

#define FADER_ACTIVE_POLL_PERIOD_MS 60
#define FADER_IDLE_POLL_PERIOD_MS 600
#define FADER_SAMPLE_COUNT 2
#define FADER_HYSTERESIS 12
#define FADER_ADC_MAX 4095
#define FADER_SCALE_MAX 1023
#define FADER_LAYER_COUNT 7
#define FADER_SETTINGS_COUNT FADER_LAYER_COUNT
#define FADER_KEYMAP_POSITION_COUNT 38

static const struct adc_dt_spec fader_adc = ADC_DT_SPEC_GET_BY_IDX(DT_PATH(zephyr_user), 0);
static const uint16_t fader_boundaries[] = {153, 306, 460, 563, 716, 869};
static const uint8_t default_fader_layers[FADER_LAYER_COUNT] = {3, 2, 1, 0, 4, 5, 6};
static uint16_t fader_samples[FADER_SAMPLE_COUNT];
static uint32_t fader_sample_sum;
static uint8_t fader_sample_index;
static uint8_t fader_layer_index = 3;
static uint8_t fader_applied_layer = ZMK_KEYMAP_LAYER_ID_INVAL;
static bool fader_initialized;
static bool fader_layer_applied;
static bool fader_adc_ready;
static bool fader_settings_warning_logged;
static bool fader_settings_cached;
static zmk_keymap_layer_id_t fader_settings_layer;
static uint16_t fader_settings_start;
static atomic_t fader_activity_state = ATOMIC_INIT(ZMK_ACTIVITY_ACTIVE);

static void fader_poll_work_handler(struct k_work *work);

K_WORK_DELAYABLE_DEFINE(fader_poll_work, fader_poll_work_handler);

static bool fader_settings_run_valid(zmk_keymap_layer_id_t layer_id, uint16_t start) {
    for (uint8_t offset = 0; offset < FADER_SETTINGS_COUNT; offset++) {
        const struct zmk_behavior_binding *binding =
            zmk_keymap_get_layer_binding_at_idx(layer_id, start + offset);
        if (binding == NULL || binding->behavior_dev == NULL ||
            strcmp(binding->behavior_dev, DEVICE_DT_NAME(DT_NODELABEL(fader_layer))) != 0 ||
            binding->param1 >= FADER_LAYER_COUNT) {
            return false;
        }
    }
    return true;
}

static const struct zmk_behavior_binding *fader_settings_binding(uint8_t position) {
    if (position >= FADER_SETTINGS_COUNT) {
        return NULL;
    }

    if (fader_settings_cached &&
        fader_settings_run_valid(fader_settings_layer, fader_settings_start)) {
        return zmk_keymap_get_layer_binding_at_idx(fader_settings_layer,
                                                   fader_settings_start + position);
    }
    fader_settings_cached = false;

    for (zmk_keymap_layer_index_t layer_index = 0; layer_index < ZMK_KEYMAP_LAYERS_LEN;
         layer_index++) {
        zmk_keymap_layer_id_t layer_id = zmk_keymap_layer_index_to_id(layer_index);
        for (uint16_t start = 0; start <= FADER_KEYMAP_POSITION_COUNT - FADER_SETTINGS_COUNT;
             start++) {
            if (fader_settings_run_valid(layer_id, start)) {
                fader_settings_layer = layer_id;
                fader_settings_start = start;
                fader_settings_cached = true;
                return zmk_keymap_get_layer_binding_at_idx(layer_id, start + position);
            }
        }
    }

    if (!fader_settings_warning_logged) {
        LOG_WRN("No contiguous set of %u fader settings found; using default layer assignments",
                FADER_SETTINGS_COUNT);
        fader_settings_warning_logged = true;
    }
    return NULL;
}

static uint8_t fader_target_layer(uint8_t position) {
    if (position >= FADER_SETTINGS_COUNT) {
        return default_fader_layers[0];
    }

    const struct zmk_behavior_binding *binding = fader_settings_binding(position);
    return binding == NULL ? default_fader_layers[position] : (uint8_t)binding->param1;
}

static void set_fader_layer(uint8_t layer_index) {
    uint8_t layer = fader_target_layer(layer_index);
    bool first_apply = !fader_layer_applied;
    if (layer_index == fader_layer_index && layer == fader_applied_layer && fader_layer_applied) {
        return;
    }

    fader_layer_index = layer_index;
    int err = zmk_keymap_layer_to(layer, false);
    if (err) {
        LOG_ERR("Failed to switch fader to layer %u: %d", layer, err);
    } else {
        fader_applied_layer = layer;
        fader_layer_applied = true;
        if (first_apply && !gridaria_battery_led_is_active()) {
            gridaria_layer_led_refresh();
        }
    }
}

static void process_fader_sample(uint16_t sample) {
    if (!fader_initialized) {
        for (uint8_t i = 0; i < FADER_SAMPLE_COUNT; i++) {
            fader_samples[i] = sample;
        }
        fader_sample_sum = (uint32_t)sample * FADER_SAMPLE_COUNT;
        fader_initialized = true;
        fader_layer_index = 0;
        while (fader_layer_index < ARRAY_SIZE(fader_boundaries) &&
               sample > fader_boundaries[fader_layer_index] + FADER_HYSTERESIS) {
            fader_layer_index++;
        }
        set_fader_layer(fader_layer_index);
        return;
    }

    fader_sample_sum -= fader_samples[fader_sample_index];
    fader_samples[fader_sample_index] = sample;
    fader_sample_sum += sample;
    fader_sample_index = (fader_sample_index + 1) % FADER_SAMPLE_COUNT;

    uint16_t filtered_sample = (uint16_t)(fader_sample_sum / FADER_SAMPLE_COUNT);
    uint8_t next_index = fader_layer_index;
    while (next_index > 0 &&
           filtered_sample < fader_boundaries[next_index - 1] - FADER_HYSTERESIS) {
        next_index--;
    }
    while (next_index < ARRAY_SIZE(fader_boundaries) &&
           filtered_sample > fader_boundaries[next_index] + FADER_HYSTERESIS) {
        next_index++;
    }
    set_fader_layer(next_index);
}

static void fader_poll_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    enum zmk_activity_state state = (enum zmk_activity_state)atomic_get(&fader_activity_state);
    if (!fader_adc_ready || state == ZMK_ACTIVITY_SLEEP) {
        return;
    }

    int16_t raw = 0;
    struct adc_sequence sequence = {
        .buffer = &raw,
        .buffer_size = sizeof(raw),
    };

    int err = adc_sequence_init_dt(&fader_adc, &sequence);
    if (err == 0) {
        err = adc_read_dt(&fader_adc, &sequence);
    }

    if (err < 0) {
        LOG_ERR("Failed to read fader ADC: %d", err);
    } else {
        uint32_t clamped = (uint32_t)CLAMP(raw, 0, FADER_ADC_MAX);
        uint16_t scaled = (uint16_t)((clamped * FADER_SCALE_MAX) / FADER_ADC_MAX);
        process_fader_sample(FADER_SCALE_MAX - scaled);
    }

    state = (enum zmk_activity_state)atomic_get(&fader_activity_state);
    if (state == ZMK_ACTIVITY_ACTIVE) {
        k_work_reschedule(&fader_poll_work, K_MSEC(FADER_ACTIVE_POLL_PERIOD_MS));
    } else if (state == ZMK_ACTIVITY_IDLE) {
        k_work_reschedule(&fader_poll_work, K_MSEC(FADER_IDLE_POLL_PERIOD_MS));
    }
}

static int fader_activity_listener(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    atomic_set(&fader_activity_state, ev->state);
    if (!fader_adc_ready) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    switch (ev->state) {
    case ZMK_ACTIVITY_ACTIVE:
        k_work_reschedule(&fader_poll_work, K_NO_WAIT);
        break;
    case ZMK_ACTIVITY_IDLE:
        k_work_reschedule(&fader_poll_work, K_MSEC(FADER_IDLE_POLL_PERIOD_MS));
        break;
    case ZMK_ACTIVITY_SLEEP:
        k_work_cancel_delayable(&fader_poll_work);
        break;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(gridaria_fader_activity, fader_activity_listener);
ZMK_SUBSCRIPTION(gridaria_fader_activity, zmk_activity_state_changed);

static int fader_layer_init(void) {
    if (!adc_is_ready_dt(&fader_adc)) {
        LOG_ERR("Fader ADC device is not ready");
        return -ENODEV;
    }

    int err = adc_channel_setup_dt(&fader_adc);
    if (err < 0) {
        LOG_ERR("Failed to configure fader ADC channel: %d", err);
        return err;
    }

    fader_adc_ready = true;
    atomic_set(&fader_activity_state, zmk_activity_get_state());
    k_work_reschedule(&fader_poll_work, K_NO_WAIT);
    return 0;
}

SYS_INIT(fader_layer_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
