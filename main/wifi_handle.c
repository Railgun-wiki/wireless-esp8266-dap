#include "sdkconfig.h"

#include <string.h>
#include <stdlib.h>

#include "main/wifi_handle.h"

#include "esp_eap_client.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *const TAG = "wifi";
static EventGroupHandle_t connection_events;
static esp_timer_handle_t reconnect_timer;
static unsigned int reconnect_attempt;

#define WIFI_CONNECTED_BIT BIT0

#if CONFIG_WLAN_EAP_CA_CERT_EMBED
/* The private CA file must be named enterprise-ca.pem (see README). */
extern const uint8_t enterprise_ca_pem_start[] asm("_binary_enterprise_ca_pem_start");
extern const uint8_t enterprise_ca_pem_end[] asm("_binary_enterprise_ca_pem_end");
#endif

static bool credentials_configured(void)
{
    return strlen(CONFIG_WLAN_EAP_SSID) > 0 &&
           strlen(CONFIG_WLAN_EAP_IDENTITY) > 0 &&
           strlen(CONFIG_WLAN_EAP_USERNAME) > 0 &&
           strlen(CONFIG_WLAN_EAP_PASSWORD) > 0;
}

static void reconnect_timer_callback(void *arg)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());
}

static void schedule_reconnect(void)
{
    const unsigned int capped_attempt = reconnect_attempt < 5 ? reconnect_attempt++ : 5;
    const uint64_t delay_us = (uint64_t)(1U << capped_attempt) * 1000U * 1000U;

    ESP_LOGW(TAG, "Wi-Fi disconnected; reconnecting in %u seconds", 1U << capped_attempt);
    (void)esp_timer_stop(reconnect_timer);
    ESP_ERROR_CHECK(esp_timer_start_once(reconnect_timer, delay_us));
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base != WIFI_EVENT) {
        return;
    }

    switch (event_id) {
    case WIFI_EVENT_STA_START:
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        xEventGroupClearBits(connection_events, WIFI_CONNECTED_BIT);
        schedule_reconnect();
        break;
    default:
        break;
    }
}

static void ip_event_handler(void *arg, esp_event_base_t event_base,
                             int32_t event_id, void *event_data)
{
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = event_data;
        reconnect_attempt = 0;
        xEventGroupSetBits(connection_events, WIFI_CONNECTED_BIT);
        ESP_LOGI(TAG, "DHCP address acquired: " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

static void configure_eap(void)
{
    wifi_config_t station_config = { 0 };
    strlcpy((char *)station_config.sta.ssid, CONFIG_WLAN_EAP_SSID,
            sizeof(station_config.sta.ssid));
    station_config.sta.pmf_cfg.capable = true;
    station_config.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station_config));
    ESP_ERROR_CHECK(esp_eap_client_set_eap_methods(ESP_EAP_TYPE_PEAP));
    ESP_ERROR_CHECK(esp_eap_client_set_identity(
        (const unsigned char *)CONFIG_WLAN_EAP_IDENTITY, strlen(CONFIG_WLAN_EAP_IDENTITY)));
    ESP_ERROR_CHECK(esp_eap_client_set_username(
        (const unsigned char *)CONFIG_WLAN_EAP_USERNAME, strlen(CONFIG_WLAN_EAP_USERNAME)));
    ESP_ERROR_CHECK(esp_eap_client_set_password(
        (const unsigned char *)CONFIG_WLAN_EAP_PASSWORD, strlen(CONFIG_WLAN_EAP_PASSWORD)));

#if CONFIG_WLAN_EAP_CA_CERT_EMBED
    ESP_ERROR_CHECK(esp_eap_client_set_ca_cert(enterprise_ca_pem_start,
                                                enterprise_ca_pem_end - enterprise_ca_pem_start));
#else
    ESP_LOGE(TAG, "Enterprise CA certificate is not embedded; refusing to connect insecurely");
    abort();
#endif

    ESP_ERROR_CHECK(esp_wifi_sta_enterprise_enable());
}

void wifi_init(void)
{
    if (!credentials_configured()) {
        ESP_LOGE(TAG, "Enterprise Wi-Fi credentials are not configured");
        abort();
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    connection_events = xEventGroupCreate();
    if (connection_events == NULL) {
        abort();
    }

    const esp_timer_create_args_t reconnect_timer_args = {
        .callback = reconnect_timer_callback,
        .name = "wifi_reconnect",
    };
    ESP_ERROR_CHECK(esp_timer_create(&reconnect_timer_args, &reconnect_timer));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                          &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                          &ip_event_handler, NULL, NULL));

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    configure_eap();
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Waiting for PEAP authentication and DHCP");
    xEventGroupWaitBits(connection_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}
