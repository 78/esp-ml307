// Exercises the production EspMqtt and Ml307Mqtt reassembly of messages that
// arrive in several pieces, including a link that drops halfway through one.
#include "esp/esp_mqtt.h"
#undef MQTT_CONNECT_TIMEOUT_MS
#undef MQTT_INITIALIZED_EVENT
#undef MQTT_CONNECTED_EVENT
#undef MQTT_DISCONNECTED_EVENT
#undef MQTT_ERROR_EVENT
#include "ml307/ml307_mqtt.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

const char* NetworkError::Name() const { return "NetworkError"; }
const char* NetworkError::Message() const { return ""; }
std::string NetworkError::ToString() const { return std::to_string(static_cast<int>(code)); }
NetworkError NetworkError::FromEsp(esp_err_t err) { return Unknown(err); }
NetworkError NetworkError::FromMl307Mqtt(int code) { return Unknown(code); }

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                         #condition);                                           \
            std::abort();                                                       \
        }                                                                       \
    } while (0)

struct HostMqttClient {
    esp_event_handler_t handler = nullptr;
    void* args = nullptr;
};
static HostMqttClient* client = nullptr;

static void Dispatch(int32_t id, esp_mqtt_event_t event = {}) {
    client->handler(client->args, "MQTT_EVENTS", id, &event);
}

esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t*) {
    return client = new HostMqttClient();
}
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t c, esp_mqtt_event_id_t,
                                         esp_event_handler_t handler, void* args) {
    c->handler = handler;
    c->args = args;
    return ESP_OK;
}
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t) {
    Dispatch(MQTT_EVENT_CONNECTED);
    return ESP_OK;
}
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t) { return ESP_OK; }
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t c) {
    delete c;
    client = nullptr;
    return ESP_OK;
}
int esp_mqtt_client_publish(esp_mqtt_client_handle_t, const char*, const char*, int, int, int) { return 0; }
int esp_mqtt_client_subscribe_single(esp_mqtt_client_handle_t, const char*, int) { return 1; }
int esp_mqtt_client_unsubscribe(esp_mqtt_client_handle_t, const char*) { return 1; }

static constexpr size_t kChunk = 1000;

// Delivers the pieces of one message; stops early to model a lost link.
static void EspPublish(std::string message, size_t max_bytes = SIZE_MAX) {
    char topic[] = "topic";
    for (size_t offset = 0; offset < message.size() && offset < max_bytes; offset += kChunk) {
        esp_mqtt_event_t event = {};
        event.data = message.data() + offset;
        event.data_len = std::min(kChunk, message.size() - offset);
        event.total_data_len = message.size();
        event.current_data_offset = offset;
        // ESP-MQTT only reports the topic with the first piece
        event.topic = offset == 0 ? topic : nullptr;
        event.topic_len = offset == 0 ? 5 : 0;
        Dispatch(MQTT_EVENT_DATA, event);
    }
}

static AtArgumentValue Int(int value) { return {std::to_string(value), value}; }
static AtArgumentValue Str(const std::string& value) { return {value, 0}; }

static void Ml307Publish(AtUart& uart, const std::string& message, size_t max_bytes = SIZE_MAX) {
    for (size_t offset = 0; offset < message.size() && offset < max_bytes; offset += kChunk) {
        const std::string piece = message.substr(offset, kChunk);
        uart.Urc("MQTTURC", {Str("publish"), Int(0), Int(1), Str("topic"), Int(message.size()),
                             Int(piece.size()), Str(piece)});
    }
}

int main() {
    const std::string small = "{\"small\":1}";
    const std::string lost(2500, 'x');
    const std::string first(2500, 'a');
    const std::string second(3200, 'b');
    std::vector<std::string> received;
    auto on_message = [&](const std::string&, const std::string& payload) { received.push_back(payload); };
    const std::vector<std::string> expected = {small, first, small, first, second};

    {
        EspMqtt mqtt;
        mqtt.OnMessage(on_message);
        CHECK(mqtt.Connect("host", 1883, "id", "user", "password"));
        EspPublish(small);
        EspPublish(first);
        // The link drops after two of three pieces. ESP-MQTT reconnects by
        // itself and keeps using the same EspMqtt.
        EspPublish(lost, 2 * kChunk);
        Dispatch(MQTT_EVENT_DISCONNECTED);
        Dispatch(MQTT_EVENT_CONNECTED);
        EspPublish(small);
        EspPublish(first);
        EspPublish(second);
        CHECK(received == expected);
    }

    received.clear();
    {
        auto uart = std::make_shared<AtUart>();
        Ml307Mqtt mqtt(uart, 0);
        mqtt.OnMessage(on_message);
        uart->Urc("MQTTURC", {Str("conn"), Int(0), Int(0)});
        Ml307Publish(*uart, small);
        Ml307Publish(*uart, first);
        Ml307Publish(*uart, lost, 2 * kChunk);
        uart->Urc("MQTTURC", {Str("conn"), Int(0), Int(1)});
        uart->Urc("MQTTURC", {Str("conn"), Int(0), Int(0)});
        Ml307Publish(*uart, small);
        Ml307Publish(*uart, first);
        Ml307Publish(*uart, second);
        CHECK(received == expected);
    }

    std::puts("MQTT tests passed");
    return 0;
}
