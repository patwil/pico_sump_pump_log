#pragma once

#include "pico/stdlib.h"

#if PICO_DEBUG
    #define PICO_DEBUG_PRINT(format,args...) printf(format, ## args)
#else
    #define PICO_DEBUG_PRINT(...)
#endif

#define PICO_ERROR_PRINT(format,args...) fprintf(stderr, format, ## args)

// We'll reset if any monitored task
// misses this many watchdog checks
#define MAX_WATCHDOG_MISS_COUNT     3

// How often watchdog checks performed
#define WATCHDOG_CHECK_TIMER        60  // seconds

// How long to wait between fatal error condition
// and pulling the reset trigger
#define DELAY_BEFORE_RESET          10  // seconds

#define MAIN_TASK_NAME             "main"
#define MAIN_TASK_PRIO             (tskIDLE_PRIORITY + 1)
#define MAIN_TASK_STACKSIZE        2048

#define HTTPS_TASK_NAME             "https"
#define HTTPS_TASK_PRIO             (tskIDLE_PRIORITY + 2)
#define HTTPS_TASK_STACKSIZE        4096

#define CHECK_NET_TASK_NAME         "check_net"
#define CHECK_NET_TASK_PRIO         (tskIDLE_PRIORITY + 2)
#define CHECK_NET_TASK_STACKSIZE    2048

#define PUMP_STATE_MON_TASK_NAME         "pump_mon"
#define PUMP_STATE_MON_TASK_PRIO         (tskIDLE_PRIORITY + 2)
#define PUMP_STATE_MON_TASK_STACKSIZE    2048

#define LED_TASK_NAME               "led"
#define LED_TASK_PRIO               (tskIDLE_PRIORITY + 1)
#define LED_TASK_STACKSIZE          1024

#define WATCHDOG_TASK_NAME          "watchdog"
#define WATCHDOG_TASK_PRIO          (tskIDLE_PRIORITY + 1)
#define WATCHDOG_TASK_STACKSIZE     1024

#if defined(PICO_DEBUG_MEMMON)
#define MEMMON_TASK_NAME             "memmon"
#define MEMMON_TASK_PRIO             (tskIDLE_PRIORITY + 1)
#define MEMMON_TASK_STACKSIZE        2048
#endif

/**
 * @brief Trigger a watchdog reset after an optional delay.
 *
 * @param kdelay Delay in seconds before resetting.
 */
void software_reset(const uint32_t kdelay);

