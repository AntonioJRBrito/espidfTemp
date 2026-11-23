#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gptimer.h"
#include "event_bus.hpp"
#include "storage_manager.hpp"
namespace DeviceManager {
    constexpr gpio_num_t RELAY_GPIO  = GPIO_NUM_18;
    constexpr gpio_num_t LED_GPIO    = GPIO_NUM_19;
    constexpr gpio_num_t BUTTON_GPIO = GPIO_NUM_1;
    constexpr gpio_num_t PIN_ZERO_CROSS = GPIO_NUM_9;
    constexpr uint32_t DEBOUNCE_MS   = 200;
    esp_err_t init();
    void set_relay();
    void set_led(bool state);
    bool get_relay_state();
}