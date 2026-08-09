#pragma once

/**
 * @brief Connect to the configured Wi-Fi network.
 *
 * @return lwIP error code; @c ERR_OK on success.
 */
int connect_to_wifi(void);

/**
 * @brief Queue a pump state for transmission by the HTTPS task.
 *
 * @param pump_on True when the pump is on; false when it is off.
 * @return Nonzero when the state was queued successfully; zero otherwise.
 */
int send_pump_mon_state(bool pump_on);

/**
 * @brief Create the network-monitor FreeRTOS task.
 *
 * @param arg Optional task argument passed to the network-monitor task.
 */
void create_check_net_task(void* arg);

/**
 * @brief Create the HTTPS logger FreeRTOS task.
 *
 * @param arg Optional task argument passed to the HTTPS task.
 */
void create_https_task(void *arg);

