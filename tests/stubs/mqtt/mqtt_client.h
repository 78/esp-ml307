#pragma once

#include "esp_err.h"

#include <cstdint>

// The subset of ESP-MQTT used by EspMqtt. The test keeps the registered
// handler and plays the client task by dispatching events to it.
using esp_event_base_t = const char*;
using esp_event_handler_t = void (*)(void*, esp_event_base_t, int32_t, void*);

enum esp_mqtt_event_id_t {
    MQTT_EVENT_ANY = -1,
    MQTT_EVENT_ERROR = 0,
    MQTT_EVENT_CONNECTED,
    MQTT_EVENT_DISCONNECTED,
    MQTT_EVENT_SUBSCRIBED,
    MQTT_EVENT_UNSUBSCRIBED,
    MQTT_EVENT_PUBLISHED,
    MQTT_EVENT_DATA,
    MQTT_EVENT_BEFORE_CONNECT,
};

enum esp_mqtt_transport_t { MQTT_TRANSPORT_OVER_TCP, MQTT_TRANSPORT_OVER_SSL };

struct esp_mqtt_error_codes_t {
    esp_err_t esp_tls_last_esp_err;
};

struct esp_mqtt_event_t {
    char* data;
    int data_len;
    int total_data_len;
    int current_data_offset;
    char* topic;
    int topic_len;
    esp_mqtt_error_codes_t* error_handle;
};

struct esp_mqtt_client_config_t {
    struct {
        struct {
            const char* hostname;
            uint32_t port;
            esp_mqtt_transport_t transport;
        } address;
        struct {
            esp_err_t (*crt_bundle_attach)(void*);
        } verification;
    } broker;
    struct {
        const char* client_id;
        const char* username;
        struct {
            const char* password;
        } authentication;
    } credentials;
    struct {
        int keepalive;
    } session;
};

struct HostMqttClient;
using esp_mqtt_client_handle_t = HostMqttClient*;

inline const char* esp_err_to_name(esp_err_t) { return "ESP_ERR"; }

esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t* config);
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t client, esp_mqtt_event_id_t event,
                                         esp_event_handler_t handler, void* handler_args);
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t client);
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t client);
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t client);
int esp_mqtt_client_publish(esp_mqtt_client_handle_t client, const char* topic, const char* data,
                            int len, int qos, int retain);
int esp_mqtt_client_subscribe_single(esp_mqtt_client_handle_t client, const char* topic, int qos);
int esp_mqtt_client_unsubscribe(esp_mqtt_client_handle_t client, const char* topic);
