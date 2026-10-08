#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "event_bus.hpp"
#include "sync_manager.hpp"
#include "net_manager.hpp"
#include "storage_manager.hpp"
// #include "socket_manager.hpp"
// #include "web_manager.hpp"
// #include "hue_manager.hpp"
// #include "mqtt_manager.hpp"
// #include "device_manager.hpp"
// #include "ota_manager.hpp"

extern "C" void app_main(void) {
    esp_log_level_set("*", ESP_LOG_INFO);
    ESP_LOGI("MAIN", "Starting...");
    EventBus::init();
    SyncManager::init();
    NetManager::init();
    StorageManager::init();
    // SocketManager::init();
    // WebManager::init();
    // HueManager::init();
    // MqttManager::init();
    // DeviceManager::init();
    // OtaManager::init();
}