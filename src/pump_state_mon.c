/**
 * @file pump_state_mon.c
 * @brief Monitor state of sump pump and report state changes to
 *        https task
 */

#include <stdio.h>
#include <math.h>
#include <stdbool.h>

#include "pico/stdlib.h"
#include "FreeRTOS.h"
#include "task.h"
#include "hardware/adc.h"
#include "hardware/watchdog.h"
#include "rx_circular_buffer.h"
#include "pico_sump_log.h"
#include "sump_log_net.h"
#include "pump_state_mon.h"
#include "led_controller.h"

static const int k_adc_pin = 26;
static const int k_adc_input = 0;

static const float k_adc_ref_voltage = 3.3f;
static const float k_adc_max_value = 4095.0f; // 12 bit

// SCT-013-030 / 30A 1V voltage-output CT.
// 1.0 Vrms from CT = 30 Arms primary current.
static const float k_ct_amps_per_volt = 30.0f;

static const int k_sample_rate_hz = 4000;
static const int k_windows_ms = 200;
static const int k_adc_sample_count = ((k_sample_rate_hz * k_windows_ms) / 1000);

static const float k_noise_floor_a = 0.10f;
static const float k_pump_on_threshold_a = 1.0f;

extern volatile int pump_state_mon_task_heartbeat;
static TaskHandle_t pump_state_mon_task_h = NULL;

/**
 * @brief Read one ADC sample and convert it to volts.
 *
 * @return ADC input voltage in volts.
 */
static float read_adc_voltage(void)
{
    uint16_t raw = adc_read();
    return ((float)raw * k_adc_ref_voltage) / k_adc_max_value;
}

/**
 * @brief Sample the current-transformer input and calculate RMS primary current.
 *
 * Samples one measurement window, removes the measured DC bias, converts the
 * resulting ADC RMS voltage using the CT scale factor, and suppresses values
 * below the configured noise floor.
 *
 * @param[out] vrms_adc_out Optional destination for ADC-side RMS voltage.
 * @param[out] offset_v_out Optional destination for the measured DC offset.
 * @return Calculated primary RMS current in amperes.
 */
static float read_current_rms(float *vrms_adc_out, float *offset_v_out)
{
    float sum_v = 0.0f;
    float sum_v_sq = 0.0f;

    const uint32_t delay_us = 1000000u / k_sample_rate_hz;

    for (int i = 0; i < k_adc_sample_count; i++) {
        float v = read_adc_voltage();

        sum_v += v;
        sum_v_sq += v * v;

        sleep_us(delay_us);
    }

    float mean_v = sum_v / (float)k_adc_sample_count;
    float mean_v_sq = sum_v_sq / (float)k_adc_sample_count;

    // Remove the 1.65 V DC bias:
    // RMS_AC = sqrt(mean(v^2) - mean(v)^2)
    float variance = mean_v_sq - (mean_v * mean_v);

    if (variance < 0.0f) {
        variance = 0.0f;
    }

    float vrms_adc = sqrtf(variance);
    float primary_current_rms = vrms_adc * k_ct_amps_per_volt;

    if (primary_current_rms < k_noise_floor_a) {
        primary_current_rms = 0.0f;
    }

    if (vrms_adc_out != NULL) {
        *vrms_adc_out = vrms_adc;
    }

    if (offset_v_out != NULL) {
        *offset_v_out = mean_v;
    }

    return primary_current_rms;
}

/**
 * @brief FreeRTOS task that monitors RMS current and reports pump state changes.
 *
 * @param arg Unused.
 */
void pump_state_mon_task(void* arg) {
    (void)arg;

    bool pump_on = false;

    adc_init();
    adc_gpio_init(k_adc_pin);
    adc_select_input(k_adc_input);

    vTaskDelay(pdMS_TO_TICKS(2000));

    for (;;) {
        float vrms_adc = 0.0f;
        float offset_v = 0.0f;

        float current_a = read_current_rms(&vrms_adc, &offset_v);

        if ((current_a > k_pump_on_threshold_a) != pump_on) {
            pump_on = !pump_on;
            if (!send_pump_mon_state(pump_on)) {
                PICO_ERROR_PRINT("Error adding pump %s state to send queue\n", pump_on ? "on" : "off");
            }
            led_notify(pump_on ? EV_PUMP_ON : EV_PUMP_OFF);

            PICO_DEBUG_PRINT("Offset: %.3f V, ADC Vrms: %.4f V, Current: %.2f A RMS\n",
                             offset_v,
                             vrms_adc,
                             current_a);
        }

        vTaskDelay(pdMS_TO_TICKS(500));
        pump_state_mon_task_heartbeat++;
    } // end forever loop
}

/**
 * @brief Create the pump-state monitor FreeRTOS task.
 *
 * @param arg Optional task argument. The current task implementation ignores it.
 */
void create_pump_state_mon_task(void *arg) {
        xTaskCreate(pump_state_mon_task,
                    PUMP_STATE_MON_TASK_NAME,
                    PUMP_STATE_MON_TASK_STACKSIZE,
                    NULL,
                    PUMP_STATE_MON_TASK_PRIO,
                    &pump_state_mon_task_h);
}

