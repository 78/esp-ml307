#ifndef ML307_UDP_H
#define ML307_UDP_H

#include "udp.h"
#include "at_uart.h"

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/queue.h>

#define ML307_UDP_CONNECTED BIT0
#define ML307_UDP_DISCONNECTED BIT1
#define ML307_UDP_ERROR BIT2
#define ML307_UDP_RECEIVE BIT3
#define ML307_UDP_SEND_COMPLETE BIT4
#define ML307_UDP_INITIALIZED BIT5
#define ML307_UDP_RX_TASK_EXIT BIT6

#define UDP_CONNECT_TIMEOUT_MS 10000
#define ML307_UDP_RX_QUEUE_LENGTH 8

class Ml307Udp : public Udp {
public:
    Ml307Udp(std::shared_ptr<AtUart> at_uart, int udp_id);
    ~Ml307Udp();

    NetworkResult<> Connect(const std::string& host, int port) override;
    NetworkResult<> Connect(const std::string& host, int port, int local_port);
    void Disconnect() override;
    int Send(const std::string& data) override;

private:
    // URC callbacks run on the AT event task. Decode and enqueue there, and
    // invoke message_callback_ from TaskReceive so user parsing cannot stall AT.
    static void TaskReceive(void* param);

    std::shared_ptr<AtUart> at_uart_;
    int udp_id_;
    int local_port_;
    bool instance_active_ = false;
    EventGroupHandle_t event_group_handle_;
    std::list<UrcCallback>::iterator urc_callback_it_;
    QueueHandle_t rx_queue_ = nullptr;      // std::string* items, nullptr = stop sentinel
    TaskHandle_t rx_task_handle_ = nullptr;
};

#endif // ML307_UDP_H
