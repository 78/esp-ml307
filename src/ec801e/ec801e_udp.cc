#include "ec801e_udp.h"

#include <esp_log.h>
#include <new>

#define TAG "Ec801EUdp"


Ec801EUdp::Ec801EUdp(std::shared_ptr<AtUart> at_uart, int udp_id) : at_uart_(at_uart), udp_id_(udp_id) {
    event_group_handle_ = xEventGroupCreate();

    // Lower priority than the modem_event task (configMAX_PRIORITIES - 3) so
    // application-level parsing never preempts AT event processing.
    rx_queue_ = xQueueCreate(EC801E_UDP_RX_QUEUE_LENGTH, sizeof(std::string*));
    if (rx_queue_ != nullptr) {
        xEventGroupClearBits(event_group_handle_, EC801E_UDP_RX_TASK_EXIT);
        if (xTaskCreate(TaskReceive, "ec801e_udp_rx", 4096, this, 5, &rx_task_handle_) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create UDP rx task");
            rx_task_handle_ = nullptr;
            vQueueDelete(rx_queue_);
            rx_queue_ = nullptr;
        }
    } else {
        ESP_LOGE(TAG, "Failed to create UDP rx queue");
    }

    urc_callback_it_ = at_uart_->RegisterUrcCallback([this](const std::string& command, const std::vector<AtArgumentValue>& arguments) {
        if (command == "QIOPEN" && arguments.size() == 2) {
            if (arguments[0].int_value == udp_id_) {
                connected_ = arguments[1].int_value == 0;
                if (connected_) {
                    instance_active_ = true;
                    xEventGroupClearBits(event_group_handle_, EC801E_UDP_DISCONNECTED | EC801E_UDP_ERROR);
                    xEventGroupSetBits(event_group_handle_, EC801E_UDP_CONNECTED);
                } else {
                    last_error_ = NetworkError::FromEc801ESocket(arguments[1].int_value);
                    xEventGroupSetBits(event_group_handle_, EC801E_UDP_ERROR);
                }
            }
        } else if (command == "QISEND" && arguments.size() == 3) {
            if (arguments[0].int_value == udp_id_) {
                if (arguments[1].int_value == 0) {
                    xEventGroupSetBits(event_group_handle_, EC801E_UDP_SEND_COMPLETE);
                } else {
                    xEventGroupSetBits(event_group_handle_, EC801E_UDP_SEND_FAILED);
                }
            }
        } else if (command == "QIURC" && arguments.size() >= 2) {
            if (arguments[1].int_value == udp_id_) {
                if (arguments[0].string_value == "recv" && arguments.size() >= 4) {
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
                } else if (arguments[0].string_value == "closed") {
                    connected_ = false;
                    instance_active_ = false;
                    xEventGroupSetBits(event_group_handle_, EC801E_UDP_DISCONNECTED);
                } else {
                    ESP_LOGE(TAG, "Unknown QIURC command: %s", arguments[0].string_value.c_str());
                }
            }
        } else if (command == "QISTATE" && arguments.size() > 5) {
            if (arguments[0].int_value == udp_id_) {
                connected_ = arguments[5].int_value == 2;
                instance_active_ = true;
                xEventGroupSetBits(event_group_handle_, EC801E_UDP_INITIALIZED);
            }
        } else if (command == "FIFO_OVERFLOW") {
            // Runs on the AT event task: sending AT+QICLOSE here would wait on
            // this task until timeout. Disconnect()/Connect() close the socket.
            xEventGroupSetBits(event_group_handle_, EC801E_UDP_ERROR);
            connected_ = false;
        }
    });
}

void Ec801EUdp::TaskReceive(void* param) {
    auto* self = static_cast<Ec801EUdp*>(param);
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
    xEventGroupSetBits(self->event_group_handle_, EC801E_UDP_RX_TASK_EXIT);
    self->rx_task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

Ec801EUdp::~Ec801EUdp() {
    Disconnect();
    // Unregister first so the URC callback cannot enqueue after this point.
    at_uart_->UnregisterUrcCallback(urc_callback_it_);
    if (rx_task_handle_ != nullptr) {
        std::string* stop = nullptr;
        if (xQueueSendToFront(rx_queue_, &stop, pdMS_TO_TICKS(100)) == pdTRUE) {
            EventBits_t bits = xEventGroupWaitBits(event_group_handle_, EC801E_UDP_RX_TASK_EXIT,
                                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
            if ((bits & EC801E_UDP_RX_TASK_EXIT) == 0) {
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

NetworkResult<> Ec801EUdp::Connect(const std::string& host, int port) {
    // Clear bits
    xEventGroupClearBits(event_group_handle_, EC801E_UDP_CONNECTED | EC801E_UDP_DISCONNECTED | EC801E_UDP_ERROR);

    // Keep data in one line; Use HEX encoding in response
    static_cast<void>(at_uart_->SendCommand("AT+QICFG=\"close/mode\",1;+QICFG=\"viewmode\",1;+QICFG=\"sendinfo\",1;+QICFG=\"dataformat\",0,1"));

    // 检查这个 id 是否已经连接
    std::string command = "AT+QISTATE=1," + std::to_string(udp_id_);
    static_cast<void>(at_uart_->SendCommand(command));

    // 断开之前的连接（不触发回调事件）
    if (instance_active_) {
        static_cast<void>(at_uart_->SendCommand("AT+QICLOSE=" + std::to_string(udp_id_)));
        xEventGroupWaitBits(event_group_handle_, EC801E_UDP_DISCONNECTED, pdTRUE, pdFALSE, UDP_CONNECT_TIMEOUT_MS / portTICK_PERIOD_MS);
        instance_active_ = false;
    }

    // 打开 UDP 连接
    command = "AT+QIOPEN=1," + std::to_string(udp_id_) + ",\"UDP\",\"" + host + "\"," + std::to_string(port) + ",0,1";
    if (auto result = at_uart_->SendCommand(command); !result) {
        ESP_LOGE(TAG, "Failed to open UDP connection: %s", result.error().ToString().c_str());
        return Fail(result.error().ToNetworkError());
    }

    // 等待连接完成
    auto bits = xEventGroupWaitBits(event_group_handle_, EC801E_UDP_CONNECTED | EC801E_UDP_ERROR, pdTRUE, pdFALSE, UDP_CONNECT_TIMEOUT_MS / portTICK_PERIOD_MS);
    if (bits & EC801E_UDP_ERROR) {
        ESP_LOGE(TAG, "Failed to connect to %s:%d", host.c_str(), port);
        return Fail(last_error_);
    }
    if (!(bits & EC801E_UDP_CONNECTED)) {
        ESP_LOGE(TAG, "Timeout connecting to %s:%d", host.c_str(), port);
        return Fail(NetworkError::Timeout());
    }
    return {};
}


void Ec801EUdp::Disconnect() {
    if (!instance_active_) {
        return;
    }

    if (at_uart_->SendCommand("AT+QICLOSE=" + std::to_string(udp_id_))) {
        instance_active_ = false;
    }
}

int Ec801EUdp::Send(const std::string& data) {
    const size_t MAX_PACKET_SIZE = 1460;

    if (!connected_) {
        ESP_LOGE(TAG, "Not connected");
        return -1;
    }

    if (data.size() > MAX_PACKET_SIZE) {
        ESP_LOGE(TAG, "Data block exceeds maximum limit");
        return -1;
    }

    // 在循环外预先分配command
    std::string command = "AT+QISEND=" + std::to_string(udp_id_) + "," + std::to_string(data.size());
    if (!at_uart_->SendCommandWithData(command, 1000, true, data.data(), data.size())) {
        ESP_LOGE(TAG, "Failed to send command");
        return -1;
    }

    auto bits = xEventGroupWaitBits(event_group_handle_, EC801E_UDP_SEND_COMPLETE | EC801E_UDP_SEND_FAILED, pdTRUE, pdFALSE, pdMS_TO_TICKS(UDP_CONNECT_TIMEOUT_MS));
    if (bits & EC801E_UDP_SEND_FAILED) {
        ESP_LOGE(TAG, "Failed to send data");
        return -1;
    } else if (!(bits & EC801E_UDP_SEND_COMPLETE)) {
        ESP_LOGE(TAG, "Send timeout");
        return -1;
    }

    return data.size();
}
