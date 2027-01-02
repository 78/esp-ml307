#include "ml307_udp.h"

#include <esp_log.h>
#include <new>

#define TAG "Ml307Udp"


Ml307Udp::Ml307Udp(std::shared_ptr<AtUart> at_uart, int udp_id) : at_uart_(at_uart), udp_id_(udp_id) {
    event_group_handle_ = xEventGroupCreate();
    local_port_ = 0;

    // Lower priority than the modem_event task (configMAX_PRIORITIES - 3) so
    // application-level parsing never preempts AT event processing.
    rx_queue_ = xQueueCreate(ML307_UDP_RX_QUEUE_LENGTH, sizeof(std::string*));
    if (rx_queue_ != nullptr) {
        xEventGroupClearBits(event_group_handle_, ML307_UDP_RX_TASK_EXIT);
        if (xTaskCreate(TaskReceive, "ml307_udp_rx", 4096, this, 5, &rx_task_handle_) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create UDP rx task");
            rx_task_handle_ = nullptr;
            vQueueDelete(rx_queue_);
            rx_queue_ = nullptr;
        }
    } else {
        ESP_LOGE(TAG, "Failed to create UDP rx queue");
    }

    urc_callback_it_ = at_uart_->RegisterUrcCallback([this](const std::string& command, const std::vector<AtArgumentValue>& arguments) {
        if (command == "MIPOPEN" && arguments.size() == 2) {
            if (arguments[0].int_value == udp_id_) {
                connected_ = arguments[1].int_value == 0;
                if (connected_) {
                    instance_active_ = true;
                    xEventGroupClearBits(event_group_handle_, ML307_UDP_DISCONNECTED | ML307_UDP_ERROR);
                    xEventGroupSetBits(event_group_handle_, ML307_UDP_CONNECTED);
                } else {
                    last_error_ = NetworkError::FromMl307Socket(arguments[1].int_value);
                    xEventGroupSetBits(event_group_handle_, ML307_UDP_ERROR);
                }
            }
        } else if (command == "MIPCLOSE" && arguments.size() == 1) {
            if (arguments[0].int_value == udp_id_) {
                instance_active_ = false;
                xEventGroupSetBits(event_group_handle_, ML307_UDP_DISCONNECTED);
            }
        } else if (command == "MIPSEND" && arguments.size() == 2) {
            if (arguments[0].int_value == udp_id_) {
                xEventGroupSetBits(event_group_handle_, ML307_UDP_SEND_COMPLETE);
            }
        } else if (command == "MIPURC" && arguments.size() >= 2) {
            // +MIPURC: "disconn",<id>,<reason> has only 3 arguments
            if (arguments[1].int_value == udp_id_) {
                if (arguments[0].string_value == "rudp") {
                    // +MIPURC: "rudp",<id>,<len>,<data>
                    if (arguments.size() < 4) {
                        ESP_LOGE(TAG, "Malformed MIPURC rudp");
                        return;
                    }
                    if (connected_ && message_callback_ && rx_queue_ != nullptr) {
                        // arguments are only valid during this URC callback; decode first
                        // and hand the heap buffer to TaskReceive for user parsing.
                        auto* payload = new (std::nothrow) std::string(at_uart_->DecodeHex(arguments[3].string_value));
                        if (payload == nullptr) {
                            ESP_LOGE(TAG, "Failed to allocate UDP rx payload");
                        } else if (xQueueSend(rx_queue_, &payload, 0) != pdTRUE) {
                            ESP_LOGW(TAG, "UDP rx queue full, packet dropped");
                            delete payload;
                        }
                    }
                } else if (arguments[0].string_value == "disconn") {
                    connected_ = false;
                    instance_active_ = false;
                    xEventGroupSetBits(event_group_handle_, ML307_UDP_DISCONNECTED);
                } else {
                    ESP_LOGE(TAG, "Unknown MIPURC command: %s", arguments[0].string_value.c_str());
                }
            }
        } else if (command == "MIPSTATE" && arguments.size() == 5) {
            if (arguments[0].int_value == udp_id_) {
                connected_ = arguments[4].string_value == "CONNECTED";
                instance_active_ = arguments[4].string_value != "INITIAL";
                xEventGroupSetBits(event_group_handle_, ML307_UDP_INITIALIZED);
            }
        } else if (command == "FIFO_OVERFLOW") {
            // Runs on the AT event task: sending AT+MIPCLOSE here would wait on
            // this task until timeout. Disconnect()/Connect() close the socket.
            xEventGroupSetBits(event_group_handle_, ML307_UDP_ERROR);
            connected_ = false;
        }
    });
}

void Ml307Udp::TaskReceive(void* param) {
    auto* self = static_cast<Ml307Udp*>(param);
    std::string* payload = nullptr;
    while (xQueueReceive(self->rx_queue_, &payload, portMAX_DELAY) == pdTRUE) {
        if (payload == nullptr) {  // stop sentinel
            break;
        }
        if (self->message_callback_) {
            self->message_callback_(*payload);
        }
        delete payload;
    }
    xEventGroupSetBits(self->event_group_handle_, ML307_UDP_RX_TASK_EXIT);
    self->rx_task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

Ml307Udp::~Ml307Udp() {
    Disconnect();
    // Unregister first so the URC callback cannot enqueue after this point.
    at_uart_->UnregisterUrcCallback(urc_callback_it_);
    if (rx_task_handle_ != nullptr) {
        std::string* stop = nullptr;
        if (xQueueSendToFront(rx_queue_, &stop, pdMS_TO_TICKS(100)) == pdTRUE) {
            EventBits_t bits = xEventGroupWaitBits(event_group_handle_, ML307_UDP_RX_TASK_EXIT,
                                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
            if ((bits & ML307_UDP_RX_TASK_EXIT) == 0) {
                ESP_LOGE(TAG, "UDP rx task did not exit in time, deleting it");
                vTaskDelete(rx_task_handle_);
            }
        } else {
            ESP_LOGE(TAG, "Failed to signal UDP rx task, deleting it");
            vTaskDelete(rx_task_handle_);
        }
        rx_task_handle_ = nullptr;
    }
    if (rx_queue_ != nullptr) {
        std::string* pending = nullptr;
        while (xQueueReceive(rx_queue_, &pending, 0) == pdTRUE) {
            delete pending;
        }
        vQueueDelete(rx_queue_);
        rx_queue_ = nullptr;
    }
    if (event_group_handle_) {
        vEventGroupDelete(event_group_handle_);
    }
}

NetworkResult<> Ml307Udp::Connect(const std::string& host, int port, int local_port) {
    local_port_ = local_port;
    return Connect(host, port);
}

NetworkResult<> Ml307Udp::Connect(const std::string& host, int port) {
    // Clear bits
    xEventGroupClearBits(event_group_handle_, ML307_UDP_CONNECTED | ML307_UDP_DISCONNECTED | ML307_UDP_ERROR);

    // 检查这个 id 是否已经连接
    std::string command = "AT+MIPSTATE=" + std::to_string(udp_id_);
    static_cast<void>(at_uart_->SendCommand(command));
    auto bits = xEventGroupWaitBits(event_group_handle_, ML307_UDP_INITIALIZED, pdTRUE, pdFALSE, pdMS_TO_TICKS(UDP_CONNECT_TIMEOUT_MS));
    if (!(bits & ML307_UDP_INITIALIZED)) {
        ESP_LOGE(TAG, "Failed to initialize UDP connection");
        return Fail(NetworkError::Timeout());
    }

    // 断开之前的连接
    if (instance_active_) {
        command = "AT+MIPCLOSE=" + std::to_string(udp_id_);
        if (at_uart_->SendCommand(command)) {
            // 等待断开完成
            xEventGroupWaitBits(event_group_handle_, ML307_UDP_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(UDP_CONNECT_TIMEOUT_MS));
        }
    }

    // Send binary receive HEX
    command = "AT+MIPCFG=\"encoding\"," + std::to_string(udp_id_) + ",0,1";
    if (auto result = at_uart_->SendCommand(command); !result) {
        ESP_LOGE(TAG, "Failed to set HEX encoding: %s", result.error().ToString().c_str());
        return Fail(result.error().ToNetworkError());
    }
    command = "AT+MIPCFG=\"ssl\"," + std::to_string(udp_id_) + ",0,0";
    if (auto result = at_uart_->SendCommand(command); !result) {
        ESP_LOGE(TAG, "Failed to set SSL configuration: %s", result.error().ToString().c_str());
        return Fail(result.error().ToNetworkError());
    }

    // 打开 UDP 连接
    if (local_port_ == 0) {
        command = "AT+MIPOPEN=" + std::to_string(udp_id_) + ",\"UDP\",\"" + host + "\"," + std::to_string(port) + ",,0";
    } else {
        command = "AT+MIPOPEN=" + std::to_string(udp_id_) + ",\"UDP\",\"" + host + "\"," + std::to_string(port) + ","
         + std::to_string(local_port_) + ",0";
    }
    if (auto result = at_uart_->SendCommand(command); !result) {
        ESP_LOGE(TAG, "Failed to open UDP connection: %s", result.error().ToString().c_str());
        return Fail(result.error().ToNetworkError());
    }

    // 等待连接完成
    bits = xEventGroupWaitBits(event_group_handle_, ML307_UDP_CONNECTED | ML307_UDP_ERROR, pdTRUE, pdFALSE, UDP_CONNECT_TIMEOUT_MS / portTICK_PERIOD_MS);
    if (bits & ML307_UDP_ERROR) {
        ESP_LOGE(TAG, "Failed to connect to %s:%d", host.c_str(), port);
        return Fail(last_error_);
    }
    if (!(bits & ML307_UDP_CONNECTED)) {
        ESP_LOGE(TAG, "Timeout connecting to %s:%d", host.c_str(), port);
        return Fail(NetworkError::Timeout());
    }
    return {};
}


void Ml307Udp::Disconnect() {
    if (!instance_active_) {
        return;
    }

    static_cast<void>(at_uart_->SendCommand("AT+MIPCLOSE=" + std::to_string(udp_id_)));
    connected_ = false;
}

int Ml307Udp::Send(const std::string& data) {
    if (!connected_) {
        ESP_LOGE(TAG, "Not connected");
        return -1;
    }

    std::string command = "AT+MIPSEND=" + std::to_string(udp_id_) + "," + std::to_string(data.size());
    if (!at_uart_->SendCommandWithData(command, 1000, true, data.data(), data.size())) {
        ESP_LOGE(TAG, "Failed to send data chunk");
        return -1;
    }
    return data.size();
}
