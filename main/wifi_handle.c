#include "sdkconfig.h"

#include <string.h>
#include <stdlib.h>

#include "main/rgb_led.h"
#include "main/wifi_handle.h"

#include "esp_eap_client.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_smartconfig.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *const TAG = "wifi";
static EventGroupHandle_t connection_events;
static esp_timer_handle_t reconnect_timer;
static unsigned int network_index;
static unsigned int connection_retries;
static uint32_t authentication_failed_networks;
static bool smartconfig_started;

#define WIFI_CONNECTED_BIT BIT0

#if CONFIG_WLAN_EAP_CA_CERT_EMBED
extern const uint8_t enterprise_ca_pem_start[] asm("_binary_enterprise_ca_pem_start");
extern const uint8_t enterprise_ca_pem_end[] asm("_binary_enterprise_ca_pem_end");
#endif

static bool psk_configured(void)
{
    return strlen(CONFIG_WLAN_PSK_SSID) > 0 && strlen(CONFIG_WLAN_PSK_PASSWORD) > 0;
}

static bool eap_configured(void)
{
    return strlen(CONFIG_WLAN_EAP_SSID) > 0 && strlen(CONFIG_WLAN_EAP_IDENTITY) > 0 &&
           strlen(CONFIG_WLAN_EAP_USERNAME) > 0 && strlen(CONFIG_WLAN_EAP_PASSWORD) > 0;
}

static unsigned int configured_network_count(void)
{
    return (psk_configured() ? 1U : 0U) + (eap_configured() ? 1U : 0U);
}

static const char *current_network_name(void)
{
    return psk_configured() && network_index == 0 ? CONFIG_WLAN_PSK_SSID : CONFIG_WLAN_EAP_SSID;
}

static bool current_network_is_psk(void)
{
    return psk_configured() && network_index == 0;
}

static bool all_networks_rejected_authentication(void)
{
    const unsigned int count = configured_network_count();
    const uint32_t configured_mask = (1U << count) - 1U;
    return (authentication_failed_networks & configured_mask) == configured_mask;
}

static void select_next_available_network(void)
{
    const unsigned int count = configured_network_count();
    for (unsigned int offset = 1; offset <= count; ++offset) {
        const unsigned int candidate = (network_index + offset) % count;
        if ((authentication_failed_networks & (1U << candidate)) == 0) {
            network_index = candidate;
            return;
        }
    }
}

static const char *disconnect_reason_name(wifi_err_reason_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_FAIL:
        return "authentication rejected";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        return "WPA 4-way handshake timeout";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "WPA handshake timeout";
    case WIFI_REASON_802_1X_AUTH_FAILED:
        return "802.1X authentication rejected";
    case WIFI_REASON_NO_AP_FOUND:
        return "access point not found";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "beacon timeout";
    default:
        return "other/disconnect";
    }
}

static void configure_psk(void)
{
    wifi_config_t config = { 0 };
    strlcpy((char *)config.sta.ssid, CONFIG_WLAN_PSK_SSID, sizeof(config.sta.ssid));
    strlcpy((char *)config.sta.password, CONFIG_WLAN_PSK_PASSWORD, sizeof(config.sta.password));
    config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_sta_enterprise_disable());
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
}

static void configure_eap(void)
{
    wifi_config_t config = { 0 };
    strlcpy((char *)config.sta.ssid, CONFIG_WLAN_EAP_SSID, sizeof(config.sta.ssid));
    config.sta.pmf_cfg.capable = true;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_eap_client_set_eap_methods(ESP_EAP_TYPE_PEAP));
    ESP_ERROR_CHECK(esp_eap_client_set_identity((const unsigned char *)CONFIG_WLAN_EAP_IDENTITY,
                                                 strlen(CONFIG_WLAN_EAP_IDENTITY)));
    ESP_ERROR_CHECK(esp_eap_client_set_username((const unsigned char *)CONFIG_WLAN_EAP_USERNAME,
                                                 strlen(CONFIG_WLAN_EAP_USERNAME)));
    ESP_ERROR_CHECK(esp_eap_client_set_password((const unsigned char *)CONFIG_WLAN_EAP_PASSWORD,
                                                 strlen(CONFIG_WLAN_EAP_PASSWORD)));
#if CONFIG_WLAN_EAP_CA_CERT_EMBED
    ESP_ERROR_CHECK(esp_eap_client_set_ca_cert(enterprise_ca_pem_start,
                                                enterprise_ca_pem_end - enterprise_ca_pem_start));
#else
    ESP_LOGW(TAG, "No CA certificate configured; EAP server certificate is not validated");
#endif
    ESP_ERROR_CHECK(esp_wifi_sta_enterprise_enable());
}

static void configure_current_network(void)
{
    ESP_LOGI(TAG, "Wi-Fi candidate %u/%u: SSID '%s'", network_index + 1,
             configured_network_count(), current_network_name());
    if (current_network_is_psk()) {
        configure_psk();
    } else {
        configure_eap();
    }
}

static void start_smartconfig(void)
{
#if CONFIG_WLAN_SMARTCONFIG_FALLBACK
    if (!smartconfig_started) {
        smartconfig_started = true;
        rgb_led_set(0, 0, 32);
        ESP_LOGW(TAG, "All credentials were rejected; starting ESPTouch SmartConfig");
        ESP_ERROR_CHECK(esp_smartconfig_set_type(SC_TYPE_ESPTOUCH));
        ESP_ERROR_CHECK(esp_smartconfig_start(&(smartconfig_start_config_t)SMARTCONFIG_START_CONFIG_DEFAULT()));
    }
#else
    ESP_LOGE(TAG, "All configured networks failed and SmartConfig is disabled");
#endif
}

static void reconnect_timer_callback(void *arg)
{
    ESP_LOGI(TAG, "Connecting to SSID '%s' (retry %u/%u)", current_network_name(),
             connection_retries, CONFIG_WLAN_CONNECT_RETRY_COUNT);
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());
}

static void schedule_reconnect(void)
{
    rgb_led_set(32, 16, 0);
    (void)esp_timer_stop(reconnect_timer);
    ESP_ERROR_CHECK(esp_timer_start_once(reconnect_timer, 1000U * 1000U));
}

static bool is_authentication_failure(wifi_err_reason_t reason)
{
    return reason == WIFI_REASON_AUTH_FAIL ||
           reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_802_1X_AUTH_FAILED;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_id == WIFI_EVENT_STA_START && configured_network_count() > 0) {
        ESP_LOGI(TAG, "Wi-Fi station started; connecting to SSID '%s' (initial attempt)", current_network_name());
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = event_data;
        xEventGroupClearBits(connection_events, WIFI_CONNECTED_BIT);
        if (smartconfig_started) return;
        ESP_LOGW(TAG, "SSID '%s' disconnected: %s (reason %d)", current_network_name(),
                 disconnect_reason_name(event->reason), event->reason);
        if (connection_retries < CONFIG_WLAN_CONNECT_RETRY_COUNT) {
            ++connection_retries;
            ESP_LOGI(TAG, "Retrying current network before switching candidates");
            schedule_reconnect();
        } else if (is_authentication_failure(event->reason)) {
            authentication_failed_networks |= (1U << network_index);
            connection_retries = 0;
            if (all_networks_rejected_authentication()) {
                ESP_LOGW(TAG, "All configured networks rejected authentication");
                start_smartconfig();
                return;
            }
            select_next_available_network();
            ESP_LOGW(TAG, "Authentication remained rejected; trying the next configured network");
            configure_current_network();
            schedule_reconnect();
        } else {
            connection_retries = 0;
            select_next_available_network();
            ESP_LOGW(TAG, "Connection remained unavailable; rotating candidates without SmartConfig");
            configure_current_network();
            schedule_reconnect();
        }
    }
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    const ip_event_got_ip_t *event = event_data;
    rgb_led_set(0, 32, 0);
    connection_retries = 0;
    xEventGroupSetBits(connection_events, WIFI_CONNECTED_BIT);
    ESP_LOGI(TAG, "DHCP address acquired: " IPSTR, IP2STR(&event->ip_info.ip));
}

static void smartconfig_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    if (event_id != SC_EVENT_GOT_SSID_PSWD) return;
    const smartconfig_event_got_ssid_pswd_t *event = event_data;
    wifi_config_t config = { 0 };
    memcpy(config.sta.ssid, event->ssid, sizeof(config.sta.ssid));
    memcpy(config.sta.password, event->password, sizeof(config.sta.password));
    ESP_ERROR_CHECK(esp_smartconfig_stop());
    ESP_LOGI(TAG, "SmartConfig received a Wi-Fi configuration; attempting connection");
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_sta_enterprise_disable());
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_connect());
}

void wifi_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    connection_events = xEventGroupCreate();
    if (connection_events == NULL) abort();
    rgb_led_init();
    rgb_led_set(32, 16, 0);

    ESP_LOGI(TAG, "Wi-Fi diagnostics enabled on UART0 at 115200 baud");

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(SC_EVENT, ESP_EVENT_ANY_ID, smartconfig_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_timer_create(&(esp_timer_create_args_t){ .callback = reconnect_timer_callback, .name = "wifi_reconnect" }, &reconnect_timer));

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    if (configured_network_count() > 0) configure_current_network();
    ESP_ERROR_CHECK(esp_wifi_start());
    if (configured_network_count() == 0) start_smartconfig();
    xEventGroupWaitBits(connection_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}
