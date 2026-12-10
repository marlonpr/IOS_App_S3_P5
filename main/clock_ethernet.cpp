#include "clock_ethernet.h"
#include "clock_board.h"

#include <string.h>
#include <errno.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_eth.h"
#include "esp_mac.h"

#include "driver/spi_master.h"

#include "esp_eth_mac.h"
#include "esp_eth_phy.h"
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"

#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
#include "lwip/ip4_addr.h"

#include "driver/gpio.h"

#include "clock_protocol_stream.h"

static const char *TAG = "CLOCK_ETHERNET";

// ================= W5500 PINS =================

#define ETH_SPI_HOST       SPI3_HOST

#define ETH_MOSI_GPIO      GPIO_NUM_11
#define ETH_MISO_GPIO      GPIO_NUM_12
#define ETH_SCLK_GPIO      GPIO_NUM_13
#define ETH_CS_GPIO        GPIO_NUM_14
#define ETH_INT_GPIO       GPIO_NUM_10
#define ETH_RST_GPIO       GPIO_NUM_9

#define ETH_SPI_CLOCK_MHZ  20

// ================= TCP SERVER =================

#define TCP_SERVER_PORT    5000

static constexpr EventBits_t ETH_GOT_IP_BIT = BIT0;
static constexpr EventBits_t ETH_ATTEMPT_FAILED_BIT = BIT1;
static constexpr EventBits_t ETH_STARTED_BIT = BIT2;

static esp_eth_handle_t s_eth_handle = NULL;
static esp_netif_t *s_eth_netif = NULL;
static EventGroupHandle_t s_eth_events = NULL;

static bool s_use_static_ip = true;
static bool s_initialized = false;
static clock_ethernet_rx_callback_t s_rx_callback = NULL;
static clock_network_interface_event_callback_t s_event_callback = NULL;
static void *s_event_context = NULL;

static portMUX_TYPE s_tcp_state_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_tcp_task_running = false;
static bool s_tcp_desired = false;
static uint32_t s_tcp_generation = 0;
static int s_tcp_listen_sock = -1;
static int s_tcp_client_sock = -1;

#define CLOCK_ETH_RETURN_ON_ERROR(expression)                              \
    do {                                                                   \
        const esp_err_t operation_result = (expression);                   \
        if (operation_result != ESP_OK) {                                  \
            ESP_LOGE(TAG, "%s failed: %s", #expression,                  \
                     esp_err_to_name(operation_result));                   \
            return operation_result;                                      \
        }                                                                  \
    } while (0)

// ================= EVENTS =================

static void notify_network(clock_network_interface_event_t event,
                           uint32_t detail = 0)
{
    if (s_event_callback != NULL) {
        s_event_callback(event, detail, s_event_context);
    }
}

static void eth_event_handler(void *arg,
                              esp_event_base_t event_base,
                              int32_t event_id,
                              void *event_data)
{
    switch (event_id) {
        case ETHERNET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Ethernet Link Up");
            if (s_eth_events != NULL) {
                xEventGroupClearBits(s_eth_events, ETH_ATTEMPT_FAILED_BIT);
            }
            notify_network(CLOCK_NETWORK_INTERFACE_EVENT_LINK_UP);
            break;

        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Ethernet Link Down");
            if (s_eth_events != NULL) {
                xEventGroupClearBits(s_eth_events, ETH_GOT_IP_BIT);
                xEventGroupSetBits(s_eth_events, ETH_ATTEMPT_FAILED_BIT);
            }
            notify_network(CLOCK_NETWORK_INTERFACE_EVENT_DISCONNECTED);
            break;

        case ETHERNET_EVENT_START:
            ESP_LOGI(TAG, "Ethernet Started");
            if (s_eth_events != NULL) {
                xEventGroupClearBits(s_eth_events, ETH_ATTEMPT_FAILED_BIT);
                xEventGroupSetBits(s_eth_events, ETH_STARTED_BIT);
            }
            notify_network(CLOCK_NETWORK_INTERFACE_EVENT_STARTED);
            break;

        case ETHERNET_EVENT_STOP:
            ESP_LOGI(TAG, "Ethernet Stopped");
            if (s_eth_events != NULL) {
                xEventGroupClearBits(s_eth_events,
                                     ETH_STARTED_BIT | ETH_GOT_IP_BIT);
                xEventGroupSetBits(s_eth_events, ETH_ATTEMPT_FAILED_BIT);
            }
            notify_network(CLOCK_NETWORK_INTERFACE_EVENT_STOPPED);
            break;

        default:
            break;
    }
}

static void got_ip_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data)
{
    if (event_base != IP_EVENT) {
        return;
    }

    if (event_id == IP_EVENT_ETH_LOST_IP) {
        if (s_eth_events != NULL) {
            xEventGroupClearBits(s_eth_events, ETH_GOT_IP_BIT);
            xEventGroupSetBits(s_eth_events, ETH_ATTEMPT_FAILED_BIT);
        }
        ESP_LOGW(TAG, "Ethernet lost its local IP address");
        notify_network(CLOCK_NETWORK_INTERFACE_EVENT_LOST_IP);
        return;
    }

    if (event_id != IP_EVENT_ETH_GOT_IP) {
        return;
    }

    auto *event =
        static_cast<ip_event_got_ip_t *>(event_data);
    if (event == NULL) {
        return;
    }

    const esp_netif_ip_info_t *ip_info =
        &event->ip_info;

    ESP_LOGI(TAG, "Ethernet Got IP Address");
    ESP_LOGI(TAG, "ETHIP: " IPSTR, IP2STR(&ip_info->ip));
    ESP_LOGI(TAG, "ETHMASK: " IPSTR, IP2STR(&ip_info->netmask));
    ESP_LOGI(TAG, "ETHGW: " IPSTR, IP2STR(&ip_info->gw));

    esp_netif_dns_info_t dns_info = {};
    esp_err_t dns_err = esp_netif_get_dns_info(s_eth_netif,
                                                ESP_NETIF_DNS_MAIN,
                                                &dns_info);

    if (dns_err != ESP_OK ||
        dns_info.ip.type != ESP_IPADDR_TYPE_V4 ||
        dns_info.ip.u_addr.ip4.addr == 0) {
        ESP_LOGW(TAG, "Ethernet DNS is not ready");
    } else if (dns_info.ip.type == ESP_IPADDR_TYPE_V4) {
        ESP_LOGI(TAG,
                 "ETHDNS: " IPSTR,
                 IP2STR(&dns_info.ip.u_addr.ip4));
    }

    if (s_eth_events != NULL && ip_info->ip.addr != 0) {
        xEventGroupClearBits(s_eth_events, ETH_ATTEMPT_FAILED_BIT);
        xEventGroupSetBits(s_eth_events, ETH_GOT_IP_BIT);
        notify_network(CLOCK_NETWORK_INTERFACE_EVENT_GOT_IP,
                       ip_info->ip.addr);
    }
}

static void log_tcp_packet(const uint8_t *data, int len)
{
    if (data == NULL || len <= 0) {
        return;
    }

    char hex_line[128];
    char ascii_line[32];

    for (int offset = 0; offset < len; offset += 16) {
        int chunk_len = len - offset;

        if (chunk_len > 16) {
            chunk_len = 16;
        }

        int hex_pos = 0;

        for (int i = 0; i < chunk_len; i++) {
            hex_pos += snprintf(&hex_line[hex_pos],
                                sizeof(hex_line) - hex_pos,
                                "%02X ",
                                data[offset + i]);
        }

        for (int i = chunk_len; i < 16; i++) {
            hex_pos += snprintf(&hex_line[hex_pos],
                                sizeof(hex_line) - hex_pos,
                                "   ");
        }

        for (int i = 0; i < chunk_len; i++) {
            uint8_t c = data[offset + i];

            if (c >= 32 && c <= 126) {
                ascii_line[i] = (char)c;
            } else {
                ascii_line[i] = '.';
            }
        }

        ascii_line[chunk_len] = '\0';

        ESP_LOGI(TAG, "%04X  %-48s  |%s|", offset, hex_line, ascii_line);
    }
}

static bool send_all(int socket_fd, const uint8_t *data, size_t length)
{
    size_t offset = 0;

    while (offset < length) {
        int sent = send(socket_fd, data + offset, length - offset, 0);

        if (sent < 0 && errno == EINTR) {
            continue;
        }

        if (sent <= 0) {
            ESP_LOGE(TAG, "TCP send failed: errno %d", errno);
            return false;
        }

        offset += (size_t)sent;
    }

    return true;
}

static bool send_protocol_ack(int client_sock, const uint8_t *rx, int len)
{
    if (rx == NULL || len < 6) {
        return false;
    }

    /*
     * Expected command format:
     * /TA <ID> <CMD1> <CMD2> ... \
     */
    if (rx[0] != '/' || rx[1] != 'T' || rx[2] != 'A') {
        return false;
    }

    uint8_t id = rx[3];
    uint8_t cmd1 = rx[4];
    uint8_t cmd2 = rx[5];

    uint8_t ack[7];

    ack[0] = '/';
    ack[1] = 't';
    ack[2] = 'a';
    ack[3] = id;
    ack[4] = (uint8_t)(cmd1 + 0x20);  // uppercase to lowercase
    ack[5] = (uint8_t)(cmd2 + 0x20);  // uppercase to lowercase
    ack[6] = '\\';

    ESP_LOGI(TAG,
             "Sending ACK: /ta ID=0x%02X %c%c \\",
             id,
             ack[4],
             ack[5]);

    return send_all(client_sock, ack, sizeof(ack));
}

// ================= TCP SERVER TASK =================

typedef struct {
    int client_sock;
} tcp_frame_context_t;

static void dispatch_protocol_frame(const uint8_t *frame,
                                    size_t length,
                                    void *context)
{
    if (frame == nullptr || context == nullptr || length == 0 ||
        length > CLOCK_PROTOCOL_STREAM_CAPACITY) {
        return;
    }

    auto *frame_context = static_cast<tcp_frame_context_t *>(context);
    uint8_t tx_buffer[CLOCK_PROTOCOL_STREAM_CAPACITY] = {};
    int tx_len = -1;

    if (s_rx_callback != nullptr) {
        tx_len = s_rx_callback(frame,
                               (int)length,
                               tx_buffer,
                               sizeof(tx_buffer));
    }

    if (tx_len > 0) {
        if ((size_t)tx_len > sizeof(tx_buffer)) {
            ESP_LOGE(TAG,
                     "Protocol response exceeds TX capacity: %d",
                     tx_len);
            return;
        }

        ESP_LOGI(TAG, "Sending custom response: %d bytes", tx_len);
        log_tcp_packet(tx_buffer, tx_len);
        send_all(frame_context->client_sock, tx_buffer, (size_t)tx_len);
    } else if (tx_len == 0) {
        send_protocol_ack(frame_context->client_sock,
                          frame,
                          (int)length);
    } else {
        ESP_LOGI(TAG, "No response sent");
    }
}

static bool tcp_generation_is_current(uint32_t generation)
{
    portENTER_CRITICAL(&s_tcp_state_lock);
    const bool current = s_tcp_desired && s_tcp_task_running &&
                         generation == s_tcp_generation;
    portEXIT_CRITICAL(&s_tcp_state_lock);
    return current;
}

static bool tcp_publish_socket(uint32_t generation,
                               int socket_fd,
                               bool listener)
{
    portENTER_CRITICAL(&s_tcp_state_lock);
    const bool current = s_tcp_desired && s_tcp_task_running &&
                         generation == s_tcp_generation;
    if (current) {
        if (listener) {
            s_tcp_listen_sock = socket_fd;
        } else {
            s_tcp_client_sock = socket_fd;
        }
    }
    portEXIT_CRITICAL(&s_tcp_state_lock);
    return current;
}

static bool tcp_release_socket(uint32_t generation,
                               int socket_fd,
                               bool listener)
{
    bool owned = false;
    portENTER_CRITICAL(&s_tcp_state_lock);
    if (generation == s_tcp_generation) {
        int *published = listener ? &s_tcp_listen_sock : &s_tcp_client_sock;
        if (*published == socket_fd) {
            *published = -1;
            owned = true;
        }
    }
    portEXIT_CRITICAL(&s_tcp_state_lock);
    return owned;
}

static void tcp_finish_task(uint32_t generation,
                            int listen_sock,
                            int client_sock)
{
    const bool close_client = client_sock >= 0 &&
                              tcp_release_socket(generation,
                                                 client_sock,
                                                 false);
    const bool close_listener = listen_sock >= 0 &&
                                tcp_release_socket(generation,
                                                   listen_sock,
                                                   true);

    if (close_client) {
        shutdown(client_sock, SHUT_RDWR);
        close(client_sock);
    }
    if (close_listener) {
        shutdown(listen_sock, SHUT_RDWR);
        close(listen_sock);
    }

    portENTER_CRITICAL(&s_tcp_state_lock);
    s_tcp_task_running = false;
    if (generation == s_tcp_generation) {
        s_tcp_desired = false;
    }
    portEXIT_CRITICAL(&s_tcp_state_lock);
}

static void configure_tcp_keepalive(int socket_fd)
{
    int enable = 1;
    int idle_seconds = 60;
    int interval_seconds = 15;
    int probe_count = 4;

    if (setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE,
                   &enable, sizeof(enable)) != 0 ||
        setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE,
                   &idle_seconds, sizeof(idle_seconds)) != 0 ||
        setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL,
                   &interval_seconds, sizeof(interval_seconds)) != 0 ||
        setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPCNT,
                   &probe_count, sizeof(probe_count)) != 0) {
        ESP_LOGW(TAG, "TCP keepalive configuration failed: errno %d", errno);
    }
}

static void tcp_server_task(void *pvParameters)
{
    const uint32_t generation =
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pvParameters));
    uint8_t rx_buffer[CLOCK_PROTOCOL_STREAM_CAPACITY];

    struct sockaddr_in server_addr = {};
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(TCP_SERVER_PORT);

    int listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_sock < 0) {
        ESP_LOGE(TAG, "Unable to create TCP socket: errno %d", errno);
        tcp_finish_task(generation, -1, -1);
        vTaskDelete(NULL);
        return;
    }

    if (!tcp_publish_socket(generation, listen_sock, true)) {
        close(listen_sock);
        tcp_finish_task(generation, -1, -1);
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    int err = bind(listen_sock,
                   (struct sockaddr *)&server_addr,
                   sizeof(server_addr));

    if (err != 0) {
        if (tcp_generation_is_current(generation)) {
            ESP_LOGE(TAG, "Socket bind failed: errno %d", errno);
        }
        tcp_finish_task(generation, listen_sock, -1);
        vTaskDelete(NULL);
        return;
    }

    err = listen(listen_sock, 1);
    if (err != 0) {
        if (tcp_generation_is_current(generation)) {
            ESP_LOGE(TAG, "Socket listen failed: errno %d", errno);
        }
        tcp_finish_task(generation, listen_sock, -1);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "TCP server listening on port %d", TCP_SERVER_PORT);

    while (tcp_generation_is_current(generation)) {
        struct sockaddr_in client_addr = {};
        socklen_t client_addr_len = sizeof(client_addr);

        ESP_LOGI(TAG, "Waiting for TCP client...");

        int client_sock = accept(listen_sock,
                                 (struct sockaddr *)&client_addr,
                                 &client_addr_len);

        if (client_sock < 0) {
            if (!tcp_generation_is_current(generation)) {
                break;
            }
            ESP_LOGE(TAG, "Unable to accept connection: errno %d", errno);
            continue;
        }

        if (!tcp_publish_socket(generation, client_sock, false)) {
            shutdown(client_sock, SHUT_RDWR);
            close(client_sock);
            break;
        }

        configure_tcp_keepalive(client_sock);

        ESP_LOGI(TAG,
                 "TCP client connected from %s:%d",
                 inet_ntoa(client_addr.sin_addr),
                 ntohs(client_addr.sin_port));

        /*
         * Do not send welcome text to the Zeit software.
         * It expects binary protocol only.
         */

        clock_protocol_stream_t stream = {};
        clock_protocol_stream_init(&stream);
        tcp_frame_context_t frame_context = {
            .client_sock = client_sock,
        };

        while (tcp_generation_is_current(generation)) {
            int len = recv(client_sock,
                           rx_buffer,
                           sizeof(rx_buffer),
                           0);

            if (len < 0) {
                ESP_LOGE(TAG, "recv failed: errno %d", errno);
                break;
            }

            if (len == 0) {
                ESP_LOGI(TAG, "TCP client disconnected");
                break;
            }

            ESP_LOGI(TAG, "TCP RX %d bytes", len);
            log_tcp_packet(rx_buffer, len);

            clock_protocol_stream_result_t stream_result =
                clock_protocol_stream_consume(&stream,
                                              rx_buffer,
                                              (size_t)len,
                                              dispatch_protocol_frame,
                                              &frame_context);

            if (stream_result.overflowed) {
                ESP_LOGW(TAG, "RX frame overflow, accumulator reset");
            }
        }

        if (tcp_release_socket(generation, client_sock, false)) {
            shutdown(client_sock, SHUT_RDWR);
            close(client_sock);
        }
    }

    tcp_finish_task(generation, listen_sock, -1);
    vTaskDelete(NULL);
}

// ================= INIT =================

static esp_err_t clock_ethernet_init_common(bool use_static_ip)
{
    if (!clock_board_has_ethernet()) {
        ESP_LOGE(TAG, "No W5500 on this board: GPIO %d-%d drive the HUB75 panel",
                 9, 14);
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (s_initialized) {
        if (s_use_static_ip != use_static_ip) {
            ESP_LOGE(TAG, "Cannot change Ethernet IP mode without reinitializing");
            return ESP_ERR_INVALID_STATE;
        }

        xEventGroupClearBits(s_eth_events,
                             ETH_GOT_IP_BIT | ETH_ATTEMPT_FAILED_BIT);

        if ((xEventGroupGetBits(s_eth_events) & ETH_STARTED_BIT) != 0) {
            const esp_err_t stop_result = esp_eth_stop(s_eth_handle);
            if (stop_result != ESP_OK) {
                ESP_LOGW(TAG, "Ethernet recovery stop failed: %s",
                         esp_err_to_name(stop_result));
                return stop_result;
            }
        }

        ESP_LOGI(TAG, "Restarting W5500 for another connection attempt");
        return esp_eth_start(s_eth_handle);
    }

    s_use_static_ip = use_static_ip;

	ESP_LOGI(TAG, "Initializing W5500 Ethernet");
    ESP_LOGI(TAG,
             "W5500 SPI host=%d MOSI=%d MISO=%d SCLK=%d CS=%d",
             ETH_SPI_HOST,
             ETH_MOSI_GPIO,
             ETH_MISO_GPIO,
             ETH_SCLK_GPIO,
             ETH_CS_GPIO);

/*
esp_err_t isr_ret = gpio_install_isr_service(0);

if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "Failed to install GPIO ISR service: %s", esp_err_to_name(isr_ret));
    return isr_ret;
}
*/

    esp_err_t netif_ret = esp_netif_init();
    if (netif_ret != ESP_OK && netif_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s",
                 esp_err_to_name(netif_ret));
        return netif_ret;
    }

    esp_err_t event_ret = esp_event_loop_create_default();
    if (event_ret != ESP_OK && event_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s",
                 esp_err_to_name(event_ret));
        return event_ret;
    }

    if (s_eth_events == NULL) {
        s_eth_events = xEventGroupCreate();
        if (s_eth_events == NULL) {
            ESP_LOGE(TAG, "Failed to create Ethernet event group");
            return ESP_ERR_NO_MEM;
        }
    }
    xEventGroupClearBits(s_eth_events, ETH_GOT_IP_BIT);

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);
    if (s_eth_netif == NULL) {
        ESP_LOGE(TAG, "Failed to create Ethernet netif");
        return ESP_FAIL;
    }

    spi_bus_config_t buscfg = {};
    buscfg.mosi_io_num = ETH_MOSI_GPIO;
    buscfg.miso_io_num = ETH_MISO_GPIO;
    buscfg.sclk_io_num = ETH_SCLK_GPIO;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;

    CLOCK_ETH_RETURN_ON_ERROR(
        spi_bus_initialize(ETH_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t devcfg = {};
    devcfg.command_bits = 16;
    devcfg.address_bits = 8;
    devcfg.mode = 0;
    devcfg.clock_speed_hz = ETH_SPI_CLOCK_MHZ * 1000 * 1000;
    devcfg.spics_io_num = ETH_CS_GPIO;
    devcfg.queue_size = 20;

    eth_w5500_config_t w5500_config =
        ETH_W5500_DEFAULT_CONFIG(ETH_SPI_HOST, &devcfg);

    w5500_config.int_gpio_num = ETH_INT_GPIO;

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();

    phy_config.phy_addr = 1;
    phy_config.reset_gpio_num = ETH_RST_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_config);

    if (mac == NULL || phy == NULL) {
        ESP_LOGE(TAG, "Failed to allocate W5500 MAC/PHY");
        return ESP_ERR_NO_MEM;
    }

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);

    CLOCK_ETH_RETURN_ON_ERROR(
        esp_eth_driver_install(&eth_config, &s_eth_handle));

    uint8_t mac_addr[6] = {0};

    CLOCK_ETH_RETURN_ON_ERROR(esp_read_mac(mac_addr, ESP_MAC_WIFI_STA));

    /*
     * Local administered unicast MAC for Ethernet.
     */
    mac_addr[0] = (mac_addr[0] & 0xFE) | 0x02;

    CLOCK_ETH_RETURN_ON_ERROR(esp_eth_ioctl(s_eth_handle,
                                            ETH_CMD_S_MAC_ADDR,
                                            mac_addr));

    ESP_LOGI(TAG,
             "W5500 MAC: %02X:%02X:%02X:%02X:%02X:%02X",
             mac_addr[0],
             mac_addr[1],
             mac_addr[2],
             mac_addr[3],
             mac_addr[4],
             mac_addr[5]);

    esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(s_eth_handle);
    if (glue == NULL) {
        ESP_LOGE(TAG, "Failed to create W5500 netif glue");
        return ESP_ERR_NO_MEM;
    }
    CLOCK_ETH_RETURN_ON_ERROR(esp_netif_attach(s_eth_netif, glue));

    if (s_use_static_ip) {
        CLOCK_ETH_RETURN_ON_ERROR(esp_netif_dhcpc_stop(s_eth_netif));

        esp_netif_ip_info_t ip_info = {};

        //ip_info.ip.addr      = ESP_IP4TOADDR(192, 168, 10, 51);
		ip_info.ip.addr      = ESP_IP4TOADDR(192, 168, 137, 205);
        //ip_info.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);
		ip_info.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0); 
        //ip_info.gw.addr      = ESP_IP4TOADDR(192, 168, 10, 1);
		ip_info.gw.addr      = ESP_IP4TOADDR(192, 168, 137, 1);

        CLOCK_ETH_RETURN_ON_ERROR(
            esp_netif_set_ip_info(s_eth_netif, &ip_info));

        ESP_LOGI(TAG, "Static Ethernet IP configured: 192.168.137.205");
    }

    CLOCK_ETH_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT,
                                                         ESP_EVENT_ANY_ID,
                                                         &eth_event_handler,
                                                         NULL));

    CLOCK_ETH_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT,
                                                         ESP_EVENT_ANY_ID,
                                                         &got_ip_event_handler,
                                                         NULL));

    s_initialized = true;
    const esp_err_t start_result = esp_eth_start(s_eth_handle);
    if (start_result != ESP_OK) {
        ESP_LOGE(TAG, "esp_eth_start failed: %s",
                 esp_err_to_name(start_result));
        return start_result;
    }
	ESP_LOGI(TAG, "W5500 Ethernet init done");

    return ESP_OK;
}

esp_err_t clock_ethernet_init_static(void)
{
    return clock_ethernet_init_common(true);
}

esp_err_t clock_ethernet_init_dhcp(void)
{
    return clock_ethernet_init_common(false);
}

bool clock_ethernet_wait_for_ip(uint32_t timeout_ms)
{
    if (s_eth_events == NULL) {
        return false;
    }

    const EventBits_t bits = xEventGroupWaitBits(
        s_eth_events,
        ETH_GOT_IP_BIT | ETH_ATTEMPT_FAILED_BIT,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(timeout_ms));

    if ((bits & ETH_GOT_IP_BIT) == 0) {
        if ((bits & ETH_ATTEMPT_FAILED_BIT) != 0) {
            ESP_LOGW(TAG, "Ethernet attempt ended without a local IP");
        } else {
            ESP_LOGW(TAG, "Ethernet connection timed out after %u ms",
                     static_cast<unsigned>(timeout_ms));
        }
        return false;
    }

    return true;
}

bool clock_ethernet_route_is_ready(void)
{
    if (s_eth_netif == NULL) {
        return false;
    }

    esp_netif_ip_info_t ip_info = {};
    esp_netif_dns_info_t dns_info = {};

    return esp_netif_get_ip_info(s_eth_netif, &ip_info) == ESP_OK &&
           ip_info.ip.addr != 0 &&
           ip_info.gw.addr != 0 &&
           esp_netif_get_dns_info(s_eth_netif,
                                  ESP_NETIF_DNS_MAIN,
                                  &dns_info) == ESP_OK &&
           dns_info.ip.type == ESP_IPADDR_TYPE_V4 &&
           dns_info.ip.u_addr.ip4.addr != 0;
}

bool clock_ethernet_get_local_ipv4(uint32_t *address)
{
    if (address == NULL || s_eth_netif == NULL) {
        return false;
    }

    esp_netif_ip_info_t ip_info = {};
    if (esp_netif_get_ip_info(s_eth_netif, &ip_info) != ESP_OK ||
        ip_info.ip.addr == 0) {
        *address = 0;
        return false;
    }

    *address = ip_info.ip.addr;
    return true;
}

esp_err_t clock_ethernet_stop(void)
{
    if (s_eth_handle == NULL) {
        return ESP_OK;
    }

    if (s_eth_events != NULL) {
        xEventGroupClearBits(s_eth_events,
                             ETH_GOT_IP_BIT | ETH_ATTEMPT_FAILED_BIT);
    }

    const esp_err_t result = esp_eth_stop(s_eth_handle);
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Failed to stop W5500: %s", esp_err_to_name(result));
    }
    return result;
}

void clock_ethernet_set_event_callback(
    clock_network_interface_event_callback_t callback,
    void *context)
{
    s_event_callback = callback;
    s_event_context = context;
}

esp_err_t clock_ethernet_start_tcp_server(clock_ethernet_rx_callback_t rx_callback)
{
    if (rx_callback == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_rx_callback = rx_callback;

    portENTER_CRITICAL(&s_tcp_state_lock);
    if (s_tcp_task_running || s_tcp_desired) {
        const bool current_listener = s_tcp_desired;
        portEXIT_CRITICAL(&s_tcp_state_lock);
        if (current_listener) {
            ESP_LOGI(TAG, "TCP server already running; duplicate start ignored");
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Previous TCP server generation is still stopping");
        return ESP_ERR_INVALID_STATE;
    }

    ++s_tcp_generation;
    const uint32_t generation = s_tcp_generation;
    s_tcp_desired = true;
    s_tcp_task_running = true;
    s_tcp_listen_sock = -1;
    s_tcp_client_sock = -1;
    portEXIT_CRITICAL(&s_tcp_state_lock);

    BaseType_t ret = xTaskCreatePinnedToCore(
        tcp_server_task,
        "TcpServerTask",
        4096,
        reinterpret_cast<void *>(static_cast<uintptr_t>(generation)),
        4,
        NULL,
        0
    );

    if (ret != pdPASS) {
        portENTER_CRITICAL(&s_tcp_state_lock);
        if (generation == s_tcp_generation) {
            s_tcp_desired = false;
            s_tcp_task_running = false;
        }
        portEXIT_CRITICAL(&s_tcp_state_lock);
        ESP_LOGE(TAG, "Failed to create TCP server task");
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t clock_ethernet_stop_tcp_server(void)
{
    int listen_sock = -1;
    int client_sock = -1;

    portENTER_CRITICAL(&s_tcp_state_lock);
    if (!s_tcp_task_running && !s_tcp_desired) {
        portEXIT_CRITICAL(&s_tcp_state_lock);
        return ESP_OK;
    }

    s_tcp_desired = false;
    ++s_tcp_generation;
    listen_sock = s_tcp_listen_sock;
    client_sock = s_tcp_client_sock;
    s_tcp_listen_sock = -1;
    s_tcp_client_sock = -1;
    portEXIT_CRITICAL(&s_tcp_state_lock);

    if (client_sock >= 0) {
        shutdown(client_sock, SHUT_RDWR);
        close(client_sock);
    }
    if (listen_sock >= 0) {
        shutdown(listen_sock, SHUT_RDWR);
        close(listen_sock);
    }

    for (uint32_t waited_ms = 0; waited_ms < 1000; waited_ms += 10) {
        portENTER_CRITICAL(&s_tcp_state_lock);
        const bool running = s_tcp_task_running;
        portEXIT_CRITICAL(&s_tcp_state_lock);

        if (!running) {
            ESP_LOGI(TAG, "TCP listener and client sockets invalidated");
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Timed out waiting for TCP server task to stop");
    return ESP_ERR_TIMEOUT;
}
