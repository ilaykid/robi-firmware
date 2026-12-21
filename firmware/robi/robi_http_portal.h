#ifndef ROBI_HTTP_PORTAL_H_
#define ROBI_HTTP_PORTAL_H_

#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <mutex>
#include <string>

class RobiHttpPortal {
public:
    static RobiHttpPortal& GetInstance();

    void Start();
    void Stop();
    std::string GetCsrfToken() const;

private:
    RobiHttpPortal() = default;
    void MdnsResponderLoop();

    mutable std::mutex mutex_;
    httpd_handle_t server_ = nullptr;
    std::string csrf_token_;
    TaskHandle_t mdns_task_ = nullptr;
    StackType_t* mdns_stack_ = nullptr;
    StaticTask_t* mdns_tcb_ = nullptr;
    std::atomic<bool> mdns_running_{false};
    int mdns_sock_ = -1;
};

#endif  // ROBI_HTTP_PORTAL_H_
