#pragma once

// Events (task notifications bits)
#define EV_PUMP_ON      (1u << 0)
#define EV_PUMP_OFF     (1u << 1)
#define EV_LINK_UP      (1u << 2)
#define EV_LINK_DOWN    (1u << 3)
#define EV_SYSTEM_UP    (1u << 4)
#define EV_SYSTEM_DOWN  (1u << 5)
#define EV_NET_ACTIVITY (1u << 6)


/**
 * @brief Send one or more event bits to the LED controller task.
 *
 * @param ev_bits Bitwise OR of one or more @c EV_* event flags.
 */
void led_notify(uint32_t ev_bits);

/**
 * @brief Create the LED controller FreeRTOS task.
 *
 * @param arg Optional task argument passed to the LED task.
 */
void create_led_task(void *arg);

