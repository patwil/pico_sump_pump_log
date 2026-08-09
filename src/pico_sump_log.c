/**
 * @file pico_sump_log.c
 * @brief FreeRTOS HTTPS client logger for Raspberry Pi Pico W /
 *        Pico 2 W using lwIP + mbedTLS.
 */

#include <stdio.h>

#include "pico/stdlib.h"
#include "FreeRTOS.h"
#include "task.h"
#include "pico_tls.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "ping.h"
#include "hardware/watchdog.h"
#include "rx_circular_buffer.h"
#include "pico_sump_log.h"
#include "sump_log_net.h"
#include "pump_state_mon.h"
#include "led_controller.h"

// If present this include file is used to override
// some definitions and settings 
#if defined(USE_PRIVATE_INCLUDE)
    #include "private/private_defs.h"
#endif


/**
 * @brief Watchdog monitoring state for a FreeRTOS task.
 *
 * Associates a task heartbeat counter with the state needed to detect
 * consecutive watchdog misses.
 *
 * The monitored task owns and increments @ref heartbeat whenever it makes
 * progress. The watchdog task only reads the heartbeat and updates
 * @ref previous and @ref missed.
 */
typedef struct {
    volatile uint32_t *heartbeat; /**< Pointer to the task's heartbeat counter. */
    uint32_t previous;            /**< Heartbeat value observed at the previous check. */
    unsigned missed;              /**< Number of consecutive checks with no heartbeat change. */
    const char *name;             /**< Human-readable task name used in diagnostics. */
} task_watch_t;

// Watchdog flags for each of our tasks that
// ought to be running. Main task finishes after setup.
volatile uint32_t https_task_heartbeat;
volatile uint32_t check_net_task_heartbeat;
volatile uint32_t pump_state_mon_task_heartbeat;
volatile uint32_t led_task_heartbeat;

#if defined(PICO_DEBUG_MEMMON)
static TaskHandle_t memmon_task_h = NULL;
static volatile uint32_t memmon_task_heartbeat;
#endif

static TaskHandle_t watchdog_task_h = NULL;

/**
 * @brief Watchdog state table for all monitored tasks.
 *
 * Each entry identifies a task heartbeat counter and stores the state used by
 * the watchdog task to determine whether that task has made progress since the
 * previous watchdog check.
 *
 * Debug-only tasks may be conditionally included in the table.
 */
static task_watch_t watched_tasks[] = {
    { &https_task_heartbeat,          0, 0, "HTTPS" },
    { &check_net_task_heartbeat,      0, 0, "Check Net" },
    { &pump_state_mon_task_heartbeat, 0, 0, "Pump State Monitor" },
    { &led_task_heartbeat,            0, 0, "LED Controller" },
#if defined(PICO_DEBUG_MEMMON)
    { &memmon_task_heartbeat,         0, 0, "memmon" },
#endif
};

#define WIFI_RECONNECT_BACKOFF_MS  10000
#define TCPIP_OPERATION_PENDING    0xdeadbeef

#if defined(PICO_DEBUG_KEEP_TIMER_RUNNING)
#include "hardware/structs/timer.h"
/**
 * @brief Keep the RP2 timer peripheral running while the debugger is halted.
 */
static inline void dbg_keep_timer_running(void) { timer_hw->dbgpause = 0; }
#else
/**
 * @brief No-op replacement when debugger timer handling is not enabled.
 */
static inline void dbg_keep_timer_running(void) { }
#endif

#if defined(PICO_DEBUG_MEMMON)
/**
 * @brief Print memory usage for each active task. Only called
 *        in debug builds. Stack usage is historical High Water
 *        Mark (HWM) of task stack, rather than current stack
 *        usage.
 */
static void dump_task_stacks(void) {
    char buf[1024]; // should be large enough to hold info for all tasks

    memmon_task_heartbeat++;

    vTaskList(buf);

    memmon_task_heartbeat++;

    PICO_DEBUG_PRINT(
        "Task          State   Prio     Stack   Num      Affinity\n");
    PICO_DEBUG_PRINT("%s\n", buf);

    memmon_task_heartbeat++;

    PICO_DEBUG_PRINT(
        "heap: free=%u  min_ever_free=%u\n",
        (unsigned)xPortGetFreeHeapSize(),
        (unsigned)xPortGetMinimumEverFreeHeapSize());

    memmon_task_heartbeat++;
}

/**
 *  @brief FreeRTOS task that, once a minute, displays memory
 *         usage and, 30 seconds later, circular buffer
 *         indices/state. (debug builds)
 *
 * @param arg Unused.
 */
static void memmon_task(void *p) {
    (void)p;

    // Wait a minute before monitoring mem usage.
    for (int i = 0; i < 6; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        memmon_task_heartbeat++;
    }

    for (;;) {
        dump_task_stacks();
        vTaskDelay(pdMS_TO_TICKS(30000));
        memmon_task_heartbeat++;
        print_circ_buff_info();
        vTaskDelay(pdMS_TO_TICKS(30000));
        memmon_task_heartbeat++;
    } // end forever loop
}
#endif /* PICO_DEBUG_MEMMON */

/**
 * @brief Trigger a software reset after an optional delay.
 *
 * Uses FreeRTOS delay and then enables the hardware watchdog with a 1ms timeout.
 */
void software_reset(const uint32_t kdelay) {
    if (kdelay) {
        PICO_ERROR_PRINT("\nReset in %1u second%s...\n", kdelay, kdelay == 1 ? "" : "s");
    }
    vTaskDelay(pdMS_TO_TICKS(kdelay * 1000));
    watchdog_enable(1, 1);
    while (true);
}

/**
 * @brief Check whether a monitored task has made progress since the last check.
 *
 * Compares the task's current heartbeat counter with the value saved during
 * the previous watchdog check. If the counter has changed, the task is
 * considered healthy and its consecutive missed-check count is reset.
 * Otherwise, the missed-check count is incremented.
 *
 * @param[in,out] w Watchdog state for the monitored task, including its
 *                  heartbeat counter, previous value, missed-check count,
 *                  and task name.
 *
 * @return true if the task has not exceeded the allowed consecutive missed
 *         watchdog checks; false if the task should be considered failed.
 */
static bool check_task_watchdog(task_watch_t *w)
{
    uint32_t current = *w->heartbeat;

    if (current == w->previous) {
        ++w->missed;

        if (w->missed >= MAX_WATCHDOG_MISS_COUNT) {
            PICO_ERROR_PRINT("%s task watchdog fail\n", w->name);
            return false;
        }
    } else {
        w->previous = current;
        w->missed = 0;
    }

    return true;
}

/**
 * @brief FreeRTOS task that monitors other tasks and resets on repeated misses.
 * 
 * We don't check main task because it finishes after setting up
 * other tasks.
 * 
 * LED Controller is an unimportant task, but we'll check it
 * just because the LEDs are a visible status indication.
 * 
 * @param arg Unused.
 */
void watchdog_task(void* arg) {
    (void)arg;

    const int kmax_wdog_miss_count = MAX_WATCHDOG_MISS_COUNT;

    // Initialise each watchdog entry’s previous value.
    // This makes the first watchdog interval a true baseline:
    // “Did this task progress since the watchdog began monitoring it?”
    //
    for (size_t i = 0; i < LEN(watched_tasks); ++i) {
        watched_tasks[i].previous = *watched_tasks[i].heartbeat;
        watched_tasks[i].missed = 0;
    }

    for (;;) {
        // Delay before checking each task
        vTaskDelay(pdMS_TO_TICKS(WATCHDOG_CHECK_TIMER*1000));

        bool do_reset = false;

        for (size_t i = 0; i < LEN(watched_tasks); ++i) {
            if (!check_task_watchdog(&watched_tasks[i])) {
                do_reset = true;
            }
        }

        if (do_reset) {
            led_notify(EV_SYSTEM_DOWN);
            const uint32_t kreset_delay = DELAY_BEFORE_RESET;
            software_reset(kreset_delay);
            assert(0); // should never reach this line
        }

        led_notify(EV_SYSTEM_UP);
    } // end forever loop
}

/**
 * @brief FreeRTOS setup task: init Wi-Fi, start worker tasks, then exit.
 * @param arg Unused.
 */
static void main_task(void *arg) {
    (void)arg;

    dbg_keep_timer_running();

    // short delay for UART
    vTaskDelay(pdMS_TO_TICKS(200));

    if (cyw43_arch_init_with_country(CY43_COUNTRY_CODE)) {
        PICO_ERROR_PRINT("cyw43_arch_init() failed\n");
        const uint32_t kreset_delay = DELAY_BEFORE_RESET;
        software_reset(kreset_delay);
    }

    cyw43_arch_enable_sta_mode();

    if (connect_to_wifi() == ERR_OK) {

        create_check_net_task(NULL);

        // allow net connection time to settle
        vTaskDelay(pdMS_TO_TICKS(10000));

        create_https_task(NULL);

        create_pump_state_mon_task(NULL);

        xTaskCreate(watchdog_task,
                    WATCHDOG_TASK_NAME,
                    WATCHDOG_TASK_STACKSIZE,
                    NULL,
                    WATCHDOG_TASK_PRIO,
                    &watchdog_task_h);

        led_notify(EV_SYSTEM_UP);
    } else {
        led_notify(EV_SYSTEM_DOWN);
        cyw43_arch_deinit();
        // Reboot and see if wifi connection works next time
        const uint32_t kreset_delay = DELAY_BEFORE_RESET;
        software_reset(kreset_delay);
        assert(0); // should never reach this line
    }

    // Done with init; this task can exit
    vTaskDelete(NULL);
}

/**
 * @brief Program entry point.
 *
 * Initializes stdio, starts the main FreeRTOS task, then starts the scheduler.
 *
 * @return Never returns.
 */
int main(void) {
    stdio_init_all();

#if defined(PICO_DEBUG_MEMMON)
    xTaskCreate(memmon_task, MEMMON_TASK_NAME, MEMMON_TASK_STACKSIZE, NULL, MEMMON_TASK_PRIO, &memmon_task_h);
    vTaskCoreAffinitySet(memmon_task_h, 1u << 0);
#endif /* PICO_DEBUG_MEMMON */

    xTaskCreate(main_task, MAIN_TASK_NAME, MAIN_TASK_STACKSIZE, NULL, MAIN_TASK_PRIO, NULL);

    create_led_task(NULL);

    vTaskStartScheduler();

    for (;;) tight_loop_contents();
}
