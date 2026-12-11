#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <atomic>
#include <cmath>
#include "event_bus.hpp"
#include "storage_manager.hpp"

namespace DeviceManager {
    constexpr gpio_num_t I2C_SDA_GPIO   = GPIO_NUM_1;
    constexpr gpio_num_t I2C_SCL_GPIO   = GPIO_NUM_3;
    // Atenção: no ESP32-C3, GPIO18/19 são o USB D-/D+. Usá-los nos LEDs desliga o
    // USB-Serial-JTAG depois do boot (gravação e log só pela UART ou em modo download).
    constexpr gpio_num_t LED_RED_GPIO   = GPIO_NUM_18;
    constexpr gpio_num_t LED_GREEN_GPIO = GPIO_NUM_19;
    constexpr i2c_port_num_t I2C_PORT = I2C_NUM_0;
    constexpr uint8_t AHT10_I2C_ADDR  = 0x38;
    constexpr uint32_t I2C_FREQ_HZ    = 100000;
    esp_err_t init();
    void set_led(bool state);
    void force_read_and_publish();
}