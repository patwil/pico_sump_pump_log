#include "pico/stdlib.h"
#include "FreeRTOS.h"
#include "task.h"
#include "pico_sump_log.h"
#include "led_controller.h"

extern volatile int led_task_heartbeat;

// Pins (set these)
#define PUMP_ON_LED_PIN   2   // lit when pump on
#define SYS_OK_LED_PIN    3   // lit when system OK
#define NET_ACT_LED_PIN   4   // network link/activity

#define LED_ACTIVE_LEVEL 1   // set 0 if active-low LEDs

/**
 * @brief Set an LED output to its logical on or off state.
 *
 * Applies @ref LED_ACTIVE_LEVEL so the same call works with active-high or
 * active-low LEDs.
 *
 * @param pin GPIO number connected to the LED.
 * @param on True to turn the LED on; false to turn it off.
 */
static inline void led_put(uint pin, bool on) {
    gpio_put(pin, on ? LED_ACTIVE_LEVEL : !LED_ACTIVE_LEVEL);
}

/**
 * @brief Toggle the current output state of an LED GPIO.
 *
 * @param pin GPIO number connected to the LED.
 */
static inline void led_toggle(uint pin) {
    gpio_put(pin, !gpio_get(pin));
}

static TaskHandle_t led_task_h = NULL;

/**
 * @brief Send one or more LED-controller event bits to the LED task.
 *
 * If the LED task has not yet been created, the notification is ignored.
 */
void led_notify(uint32_t ev_bits) {
    if (led_task_h) xTaskNotify(led_task_h, ev_bits, eSetBits);
}

/**
 * @brief Update the pump-state and system-status LEDs.
 *
 * The system-status LED is lit only when the system is up and the pump is off.
 *
 * @param pump_on True when the sump pump is running.
 * @param system_up True when the monitored system is operating normally.
 */
static inline void set_pump_state_leds(bool pump_on, bool system_up) {
    led_put(PUMP_ON_LED_PIN,  pump_on);
    led_put(SYS_OK_LED_PIN, system_up && !pump_on);
}

/**
 * @brief FreeRTOS task that controls pump, system-status, and network LEDs.
 *
 * Initializes the three LED GPIOs, then waits for task-notification event bits
 * describing pump state, network link state, system state, and network activity.
 *
 * During system initialization, the system-status LED blinks until an
 * @c EV_SYSTEM_UP event is received. After initialization, the pump and
 * system-status LEDs show the current pump/system state, while the network LED
 * is steady on when the link is up and briefly blinks off for
 * @c EV_NET_ACTIVITY events. Network activity pulses are rate-limited.
 *
 * The task also periodically clears @c led_task_wdog_flag to indicate that it
 * is still running.
 *
 * @param arg Unused.
 */
static void led_task(void *arg) {
    (void)arg;

    gpio_init(PUMP_ON_LED_PIN);
    gpio_set_dir(PUMP_ON_LED_PIN, GPIO_OUT);

    gpio_init(SYS_OK_LED_PIN);
    gpio_set_dir(SYS_OK_LED_PIN, GPIO_OUT);

    gpio_init(NET_ACT_LED_PIN);
    gpio_set_dir(NET_ACT_LED_PIN, GPIO_OUT);

    bool pump_on = false;
    bool link_up = false;
    bool system_up = false;
    bool system_init = true;

    set_pump_state_leds(pump_on, system_up);
    led_put(NET_ACT_LED_PIN, false);

    TickType_t last_pulse = 0;

    for (;;) {
        uint32_t ev_bits = 0;
        // Mostly event-driven; also wakes occasionally to re-assert steady states
        xTaskNotifyWait(0, 0xFFFFFFFFu, &ev_bits, pdMS_TO_TICKS(1000));

        led_task_heartbeat++;

        if (ev_bits & EV_PUMP_ON)  pump_on = true;
        if (ev_bits & EV_PUMP_OFF) pump_on = false;

        if (ev_bits & EV_LINK_UP)   link_up = true;
        if (ev_bits & EV_LINK_DOWN) link_up = false;

        if (ev_bits & EV_SYSTEM_UP)  system_up = true;
        if (ev_bits & EV_SYSTEM_DOWN) system_up = false;

        if (system_init) {
            if (ev_bits & EV_SYSTEM_UP) {
                system_init = false;
            } else {
                led_toggle(SYS_OK_LED_PIN);
                continue;
            }
        }

        // Always keep pump LEDs correct
        set_pump_state_leds(pump_on, system_up);

        // Network LED base state: steady ON when link is up
        led_put(NET_ACT_LED_PIN, link_up);

        // Activity pulse: brief OFF blip while link is up (rate-limited)
        if ((ev_bits & EV_NET_ACTIVITY) && link_up) {
            TickType_t now = xTaskGetTickCount();
            if ((now - last_pulse) > pdMS_TO_TICKS(80)) {   // limit ~12 Hz
                last_pulse = now;
                led_put(NET_ACT_LED_PIN, false);
                vTaskDelay(pdMS_TO_TICKS(40));
                led_put(NET_ACT_LED_PIN, true);
            }
        }
    }
}

/**
 * @brief Create the LED controller FreeRTOS task.
 *
 * @param arg Optional task argument passed to the LED task.
 */
void create_led_task(void *arg) {
    xTaskCreate(led_task, LED_TASK_NAME, LED_TASK_STACKSIZE, arg, LED_TASK_PRIO, &led_task_h);
}

