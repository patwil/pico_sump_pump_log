/**
 * @file sump_log_net.c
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
#include "https_ca_cert.h"
#include "db_api_key.h"
#include "pico_sump_log.h"
#include "sump_log_net.h"
#include "rx_circular_buffer.h"
#include "led_controller.h"

// If present this include file is used to override
// some definitions and settings 
#if defined(USE_PRIVATE_INCLUDE)
    #include "private/private_defs.h"
#endif

// This should be tailored for user's database
// here or, more discreetly, in private_defs.h
#ifndef HTTPS_REQUEST
    #ifndef HTTPS_HOST
        #error HTTPS_HOST is not defined
    #endif

    // Default for User Agent. It should be defined in cmake.
    #ifndef USER_AGENT
        #define USER_AGENT "pico2w"
    #endif

    #define HTTPS_REQ_CONTENT \
        "state=%1d&powerup=%1d"

    #define HTTPS_REQUEST \
        "POST /sump_pump_logger HTTP/1.1\r\n" \
        "Host: " HTTPS_HOST "\r\n" \
        "Content-Type: application/x-www-form-urlencoded\r\n" \
        "User-Agent: " USER_AGENT "/1.0\r\n" \
        "Accept: */*\r\n" \
        "Accept-Encoding: identity\r\n" \
        "Connection: close\r\n" \

    #define HTTPS_POST_REQ \
        HTTPS_REQUEST \
        "Content-Length: %1d\r\n" \
        "\r\n"
        HTTPS_REQ_CONTENT

    #define HTTPS_GET_REQ \
        HTTPS_REQUEST \
        "\r\n"

#endif // !HTTPS_REQUEST

#define HTTPS_REQUEST_SZ sizeof(HTTPS_POST_REQ)

typedef enum ping_status_e {
    PING_OK      = 0,
    PING_TIMEOUT = 1,
    PING_ERROR   = -1
} ping_status_t;

extern volatile int https_task_heartbeat;
extern volatile int check_net_task_heartbeat;

static TaskHandle_t check_net_task_h = NULL;
static TaskHandle_t https_task_h = NULL;

static const u8_t https_ca_cert[] = HTTPS_CA_CERT;

static volatile int net_connection_ok = 0;

// Event queue to talk from pump state monitor thread -> this task
static QueueHandle_t pump_state_q = NULL;
#define PUMP_STATE_QUEUE_LEN 50

/**
 * @brief Convert an lwIP error code to a short human-readable string.
 * @param e lwIP error code.
 * @return Static string describing @p e.
 */
static const char* lwip_errstr(err_t e) {
    switch(e){
    case ERR_OK: return "OK";
    case ERR_MEM: return "MEM";                 // Out of memory
    case ERR_BUF: return "BUF";                 // Buffer
    case ERR_TIMEOUT: return "TIMEOUT";         // Timeout
    case ERR_RTE: return "RTE";                 // Routing problem
    case ERR_INPROGRESS: return "INPROGRESS";   // Operation in progress
    case ERR_VAL: return "VAL";                 // Illegal value
    case ERR_WOULDBLOCK: return "WOULDBLOCK";   // Operation would block
    case ERR_USE: return "USE";                 // Address in use
    case ERR_ALREADY: return "ALREADY";         // Already connecting
    case ERR_ISCONN: return "ISCONN";           // Conn already established
    case ERR_CONN: return "CONN";               // Not connected
    case ERR_IF: return "IF";                   // Low-level netif error
    case ERR_ABRT: return "ABRT";               // Connection aborted
    case ERR_RST: return "RST";                 // Connection reset
    case ERR_CLSD: return "CLSD";               // Connection closed
    case ERR_ARG: return "ARG";                 // Illegal argument
    default: return "?";
    }
}

/**
 * @brief Convert HTTPS state machine status to a human-readable string.
 * @param https_status Status enum value.
 * @return Static string describing @p https_status.
 */
static const char* https_status_str(https_status_t https_status) {
      switch (https_status) {
      case HTTPS_OK: return "OK";
      case HTTPS_CONNECTED: return "Connected";
      case HTTPS_SENT: return "Sent";
      case HTTPS_RX_DATA: return "Rx Data";
      case HTTPS_RX_DONE: return "Rx Done";
      case HTTPS_RX_ERROR: return "Rx error";
      case HTTPS_WRITE_ERROR: return "Write error";
      case HTTPS_TLS_CONFIG_ERROR: return "TLS Config error";
      case HTTPS_SET_HOSTNAME_ERROR: return "Set Hostname error";
      case HTTPS_CONNECTION_ERROR: return "Connection error";
      case HTTPS_ERROR: return "Error";
      default: break;
      }
      return "Unknown https status";
}

/**
 * @brief Fetch the current IPv4 gateway address from the default lwIP netif.
 *
 * On success, writes the gateway address into @p ip_addr.
 *
 * @param[out] ip_addr Destination for the gateway IP (must not be NULL).
 * @return @p ip_addr on success, NULL on failure.
 */
static ip_addr_t* get_gateway_ip(ip_addr_t* ip_addr) {
    if (ip_addr == NULL) {
        PICO_ERROR_PRINT("NULL ip_addr arg in %s\n", __FUNCTION__);
        return NULL;
    }

    ip_addr->addr = IPADDR_NONE;

    struct netif *n = netif_default;
    if (!n) {
        PICO_ERROR_PRINT("netif_default is NULL\n");
        return NULL;
    }

    // For IPv4:
    ip_addr_set_ip4_u32(ip_addr, ip4_addr_get_u32(netif_ip4_gw(n)));
    return ip_addr;
}

/**
 * @brief Print the current IPv4 gateway address (debug builds).
 */
static void print_gateway_ip(void) {
    ip_addr_t gw;
    if (get_gateway_ip(&gw)) {
        // Print it
        PICO_DEBUG_PRINT("Gateway: %s\n", gw.addr != IPADDR_NONE ? ipaddr_ntoa(&gw) : "not set");
    }

    // If you want it as a u32 in network byte order:
    // uint32_t gw_u32 = ip4_addr_get_u32(gw);
}

/**
 * @brief Ping the current gateway and return the previous ping result.
 *
 * The first call (or any call after @p ping_target is reset to IPADDR_NONE)
 * initializes the ping module with the current gateway IP.
 *
 * @param[in,out] ping_target Gateway target address; set to IPADDR_NONE to re-init.
 * @return PING_OK, PING_TIMEOUT, or PING_ERROR.
 */
static ping_status_t ping_gateway(ip_addr_t* ping_target) {

    if (ping_target == NULL) {
        return PING_ERROR;
    }

    // See if we need to (re)initialise
    if (ping_target->addr == IPADDR_NONE) {
        led_notify(EV_NET_ACTIVITY);
        if ((get_gateway_ip(ping_target) == NULL) || (ping_target->addr == IPADDR_NONE)) {
            return PING_ERROR;
        }

        ping_init(ping_target);
        led_notify(EV_NET_ACTIVITY);
        PICO_DEBUG_PRINT("init ping to %s\n", ipaddr_ntoa(ping_target));

        // Presume that ping is OK for now
        return PING_OK;
    }

    ping_status_t ping_rc = (get_last_ping_result() == 1) ? PING_OK : PING_TIMEOUT;

    ping_send_now();
    led_notify(EV_NET_ACTIVITY);

    return ping_rc;
}

/**
 * @brief Connect to the configured Wi-Fi SSID with retries and timeout.
 *
 * @return lwIP error code (ERR_OK on success).
 */
int connect_to_wifi(void) {
    const int ktimeout_ms = 15000; // 15s
    const int kmax_attempts = 3;   // 45s. Has to be under a minute for watchdog
    int attempt = 0;
    int rc = ERR_OK;
    do {
        PICO_DEBUG_PRINT("Connecting to \"%s\"...\n", PICO_WIFI_SSID);
        rc = cyw43_arch_wifi_connect_timeout_ms(PICO_WIFI_SSID,
                                                PICO_WIFI_PASSWORD,
                                                CYW43_AUTH_WPA2_AES_PSK,
                                                ktimeout_ms);
        if (rc == ERR_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));

    } while (attempt++ < kmax_attempts);
    if (rc != ERR_OK) {
        PICO_ERROR_PRINT("failed to connect after %1d attempts\n", attempt);
        return rc;
    }
#ifdef PICO_DEBUG
    vTaskDelay(pdMS_TO_TICKS(1000));
    print_gateway_ip();
#endif
    return rc;
}

/**
 * @brief FreeRTOS task that monitors Wi-Fi link and periodically pings the gateway.
 * @param arg Unused.
 */
static void check_net_task(void* arg) {
    (void)arg;

    ip_addr_t gateway_ip = {0};
    gateway_ip.addr = IPADDR_NONE;

    // check wifi link status every 10 seconds, but ping
    // gateway once a minute.
    const uint32_t kping_interval = 6;
    uint32_t ping_timer = kping_interval;
    const int kmax_consecutive_missed_pings = 10;
    int consecutive_missed_pings_count = 0;

    net_connection_ok = 0;

    for (;;) {
        check_net_task_heartbeat++;

        int rc = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (rc != CYW43_LINK_UP) {

            net_connection_ok = 0;
            led_notify(EV_LINK_DOWN);

            PICO_DEBUG_PRINT("WiFi not ready (link=%d). Reconnecting...\n", rc);

            // We need to check if gateway has changed after reconnect.
            // Setting addr to NONE will force ping reinitialisation.
            gateway_ip.addr = IPADDR_NONE;

            int retry = 0;
            do {
                rc = connect_to_wifi();
                check_net_task_heartbeat++;
                if (rc == ERR_OK) {
                    break;
                }
                // Force a clean state before reconnect
                cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);

                vTaskDelay(pdMS_TO_TICKS(10000));
            } while (retry++ < 30);
            if (rc != ERR_OK) {
                PICO_ERROR_PRINT("Failed to reconnect to wifi\n");
                const uint32_t kreset_delay = DELAY_BEFORE_RESET;
                software_reset(kreset_delay);
                assert(0); // should never reach this line
            }

            // try again from the top
            continue;
        }

        net_connection_ok = 1;
        led_notify(EV_LINK_UP);

        if (--ping_timer == 0) {
            ping_timer = kping_interval;
            ping_status_t pingrc = ping_gateway(&gateway_ip);
            if (pingrc == PING_OK) {
                consecutive_missed_pings_count = 0;
            } else {
                // Maybe we should do something if ping keeps failing,
                net_connection_ok = 0;
                led_notify(EV_LINK_DOWN);
                PICO_ERROR_PRINT("ping gateway %s\n", pingrc == PING_TIMEOUT ? "Timeout" : "Error");
                consecutive_missed_pings_count++;
                if (consecutive_missed_pings_count >= kmax_consecutive_missed_pings) {
                    // force reconnect to Wi-Fi
                    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
                    vTaskDelay(pdMS_TO_TICKS(250));
                    PICO_ERROR_PRINT("Missed %d consecutive pings. Forcing reconnect to W-Fi\n",
                                     consecutive_missed_pings_count);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(10000));
    } // end forever loop
}

/**
 * @brief Create the network-monitor FreeRTOS task.
 *
 * @param arg Optional task argument passed to the network-monitor task.
 */
void create_check_net_task(void* arg) {
    xTaskCreate(check_net_task,
                CHECK_NET_TASK_NAME,
                CHECK_NET_TASK_STACKSIZE,
                arg,
                CHECK_NET_TASK_PRIO,
                &check_net_task_h);
}

/**
 * @brief Queue a pump state for transmission by the HTTPS task.
 *
 * @param pump_on True when the pump is on; false when it is off.
 * @return Nonzero when the state was queued successfully; zero otherwise.
 */
int send_pump_mon_state(bool pump_on) {
    int pump_state = pump_on ? 1 : 0;
    int rc = (pump_state_q != NULL) &&
            (xQueueSend(pump_state_q, (void*) &pump_state, pdMS_TO_TICKS(100)) == pdPASS);
    return rc;
}

/**
 * @brief Send one HTTPS request and wait for the TLS transaction to finish.
 *
 * Resolves the configured host, creates a per-request TLS configuration and
 * event queue, schedules the client startup on the lwIP TCP/IP thread, and
 * processes resulting connection events.
 *
 * In lwIP, the raw TCP/altcp API (including altcp_tls) is not
 * thread-safe: its protocol control blocks (PCBs), timers,
 * retransmits, and callback dispatch all live in lwIP’s
 * TCP/IP core.
 * In the FreeRTOS port (pico_cyw43_arch_lwip_sys_freertos),
 * that core runs in the dedicated tcpip thread.
 *
 * So anything that creates/modifies a PCB:
 * altcp_new/altcp_connect/altcp_write/altcp_close, setting
 * callbacks, etc. - must run on the tcpip thread (or under lwIP
 * core locking). Otherwise you get races between your task and
 * the tcpip thread (e.g. freeing/changing a PCB while the core
 * is processing it), which can show up as missing callbacks,
 * ERR_ABRT, hangs in altcp_close(), or hard-to-reproduce
 * deadlocks. The safe pattern is to do all altcp work inside
 * the tcpip thread via callbacks (recv/connected/sent) or by
 * scheduling work with tcpip_callback().
 *
 * @param https_req_str Null-terminated HTTP request text to send.
 * @return lwIP error code; @c ERR_OK when the request completed successfully.
 */
static err_t send_https_request(char* https_req_str) {
    err_t errc = ERR_OK;

    connection_state_t connection_state = {0};
    connection_state.http_request = https_req_str;

    // Event queue to talk from lwIP thread -> this task
    QueueHandle_t https_q;
    errc = resolve_hostname(HTTPS_HOST, &connection_state.ipaddr);
    if (errc == ERR_OK) {
        PICO_DEBUG_PRINT("%s IP address: %s\n", HTTPS_HOST, ipaddr_ntoa(&connection_state.ipaddr));
    } else {
        PICO_ERROR_PRINT("Error (%d) resolving IP address for %s\n", (int)errc, HTTPS_HOST);
        // Delay to let net check task fix any local network errors
        vTaskDelay(pdMS_TO_TICKS(15000));
        return errc;
    }

    https_q = xQueueCreate(TLS_STATE_QUEUE_LEN, sizeof(tcp_evt_t));

    if (https_q == NULL) {
        PICO_ERROR_PRINT("Error creating https queue\n");
        return ERR_MEM;
    }
    connection_state.q = https_q;

    struct altcp_tls_config* pconfig =
        altcp_tls_create_config_client(https_ca_cert, sizeof(https_ca_cert));

    if (pconfig == NULL) {
        PICO_ERROR_PRINT("Error creating TLS client config\n");
        return ERR_BUF;
    }
    connection_state.pconfig = pconfig;

    // Schedule the TCP/IP-thread function:
    errc = tcpip_callback(tcpip_start_client, &connection_state);
    if (errc == ERR_OK) {
        tcp_evt_t e;
        bool in_progress = true;
        while (in_progress && xQueueReceive(https_q, &e, portMAX_DELAY)) {
            switch (e.status) {
            case HTTPS_OK:
                break;
            case HTTPS_CONNECTED:
            case HTTPS_SENT:
                PICO_DEBUG_PRINT("%s to %s\n", https_status_str(e.status), HTTPS_HOST);
                break;
            case HTTPS_RX_DATA:
                int tot_len = e.len;
                u8_t rx_data[1024+1]; // 1KB plus trailing NULL
                size_t rx_data_max_size = LEN(rx_data) - 1;
                size_t tot_bytes_read = 0;
                PICO_DEBUG_PRINT("Received %d bytes:\n", tot_len);
                while (tot_bytes_read < tot_len) {
                    size_t n = circ_buff_read(rx_data, rx_data_max_size);
                    if (n == 0) {
                        break;
                    }
                    rx_data[n] = 0; // trailing NULL
                    PICO_DEBUG_PRINT(rx_data);
                    tot_bytes_read += n;
                }
                PICO_DEBUG_PRINT("\n");
                if (tot_bytes_read != tot_len) {
                    PICO_ERROR_PRINT("\n##### Warning: read %d rx bytes, but was expecting %d #####\n",
                                     tot_bytes_read,
                                     tot_len);
                }
                break;
            case HTTPS_RX_DONE:
                PICO_DEBUG_PRINT("\nRx done. Closing connection\n");
                vTaskDelay(pdMS_TO_TICKS(500));  // Allow tcpip task time to close connection
                // if TCPIP task closed connection OK we won't need to
                connection_state.pcb = NULL;
                in_progress = false;
                break;
            case HTTPS_RX_ERROR:
                PICO_ERROR_PRINT("%s: (%s). Aborting\n", https_status_str(e.status),
                                 lwip_errstr(connection_state.error));
                errc = tcpip_callback(tcpip_tls_abort, &connection_state);
                if (errc != ERR_OK) {
                    PICO_ERROR_PRINT("Error (%s) calling tcpip_callback(tcpip_tls_abort)\n", lwip_errstr(errc));
                }
                vTaskDelay(pdMS_TO_TICKS(500)); // Allow tcpip task time to abort connection
                in_progress = false;
                break;
            case HTTPS_WRITE_ERROR:
            case HTTPS_TLS_CONFIG_ERROR:
            case HTTPS_SET_HOSTNAME_ERROR:
            case HTTPS_CONNECTION_ERROR:
            case HTTPS_ERROR:
                PICO_ERROR_PRINT("%s (%s): aborting\n", https_status_str(e.status),
                                 lwip_errstr(connection_state.error));
                in_progress = false;
                errc = tcpip_callback(tcpip_tls_abort, &connection_state);
                if (errc != ERR_OK) {
                    PICO_ERROR_PRINT("Error (%s) calling tcpip_callback(tcpip_tls_abort)\n", lwip_errstr(errc));
                }
                vTaskDelay(pdMS_TO_TICKS(500)); // Allow tcpip task time to abort connection
                if (connection_state.pcb) {
                    PICO_DEBUG_PRINT("Setting PCB to null after TLS abort.\n");
                    connection_state.pcb = NULL;
                }
                break;
            default:
                PICO_ERROR_PRINT("%s (%d)\n", https_status_str(e.status), (int)e.status);
                in_progress = false;
                break;
            }
        }
    } else {
        PICO_ERROR_PRINT("tcpip_callback failed: %d\n", (int)errc);
    }
    pico_tls_free_config(&connection_state);
    if (connection_state.q) {
        vQueueDelete(connection_state.q);
        connection_state.q = NULL;
    }
    return errc;
}

/**
 * @brief FreeRTOS task that queues and sends sump-pump state updates over HTTPS.
 *
 * Creates the pump-state queue, formats HTTP POST requests, and sends an
 * initial state update after startup. Thereafter, it waits for pump-state
 * changes and periodically resends the current state to keep the remote
 * database synchronized.
 *
 * The task pauses while the network is unavailable, retries failed HTTPS
 * requests up to ten times, and periodically clears its watchdog flag while
 * waiting or retrying.
 *
 * @param arg Unused.
 */
static void https_task(void *arg) {
    (void)arg;

    circ_buffer_init();
    char https_req_str[HTTPS_REQUEST_SZ * 2]; // way more capacity then we'll ever need
    int https_req_content_len = 0;
    int pump_on = 0;
    int first_message_after_startup = 1;

    // Make sure that database has current pump state by sending
    // it every ksync_db_interval_ms. The database will only be updated
    // if the sent pump state differs from its latest entry or if this
    // is the first update since powerup/restart.
    TickType_t last_send_req_time = xTaskGetTickCount();
    const unsigned int ksync_db_interval_ms = 60 * 60 * 1000; // 1 hour

    pump_state_q = xQueueCreate(PUMP_STATE_QUEUE_LEN, sizeof(int));
    if (pump_state_q == NULL) {
        PICO_ERROR_PRINT("Error creating pump state queue\n");
        // Note that terminating this task will cause watchdog timeout
        // folllowed by reset.
        PICO_DEBUG_PRINT("\nTerminating https task\n");
        vTaskDelete(NULL);
    }

    // Calculate content length. snprintf will tell us how many characters
    // are needed to fit final string.
    // The size needed will not change as the vars will be either 0 or 1
    https_req_content_len = snprintf(https_req_str,
                                     LEN(https_req_str),
                                     HTTPS_REQ_CONTENT,
                                     pump_on,
                                     first_message_after_startup);

    for (;;) {
        https_task_heartbeat++;

        if (!net_connection_ok) {
            // wait for network connection
            vTaskDelay(pdMS_TO_TICKS(15000));
            continue;
        }

        // Wait for a pump state message for a finite time
        // so we can keep the watchdog timer happy.
        if (xQueueReceive(pump_state_q, &pump_on, pdMS_TO_TICKS(30000)) != pdPASS) {
            // Timed out waiting for message.
            // We'll send current pump state now if the system has just
            // (re)started, otherwise we'll try again from the top
            //
            if (first_message_after_startup == 0) {
                // Send current pump state to db if it's been
                // longer than the sync interval since last time
                // pump state sent.
                TickType_t now = xTaskGetTickCount();
                if ((now - last_send_req_time) < pdMS_TO_TICKS(ksync_db_interval_ms)) {
                    continue;
                }
            }
        }

        int https_req_str_len = snprintf(https_req_str,
                                         LEN(https_req_str),
                                         HTTPS_POST_REQ,
                                         https_req_content_len,
                                         pump_on,
                                         first_message_after_startup);

        PICO_DEBUG_PRINT("%s\n\nstr_len=%d\n\n", https_req_str, https_req_str_len);

        // Many a slip 'twixt the cup and the lip,
        // so we'll try up to 10 times to send https request
        for (int i = 1; i <= 10; i++) {
            err_t rc = send_https_request(https_req_str);
            if (rc == ERR_OK) {
                // restart timer until next update or sync current pump state
                last_send_req_time = xTaskGetTickCount();
                break;
            }


            PICO_ERROR_PRINT("send_https_request() returned %1d (%s) [Attempt %1d]\n",rc, lwip_errstr(rc), i);

            vTaskDelay(pdMS_TO_TICKS(10000));
            https_task_heartbeat++;

            while (!net_connection_ok) {
                // wait for network connection
                vTaskDelay(pdMS_TO_TICKS(15000));
                https_task_heartbeat++;
            }
        }

        first_message_after_startup = 0;
    } // end forever loop

    // Note that terminating this task will cause watchdog timeout
    // folllowed by reset.
    PICO_DEBUG_PRINT("\nTerminating https task\n");
    vTaskDelete(NULL);
}

/**
 * @brief Create the HTTPS logger FreeRTOS task.
 *
 * @param arg Optional task argument passed to the HTTPS task.
 */
void create_https_task(void* arg) {
    xTaskCreate(https_task,
                HTTPS_TASK_NAME,
                HTTPS_TASK_STACKSIZE,
                arg,
                HTTPS_TASK_PRIO,
                &https_task_h);
}


