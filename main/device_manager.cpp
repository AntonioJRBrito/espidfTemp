#include "device_manager.hpp"

static const char* TAG = "DeviceManager";
namespace DeviceManager {
    static QueueHandle_t button_queue = nullptr;
    static esp_timer_handle_t led_blink_timer = nullptr;
    static esp_timer_handle_t relay_timer = nullptr;
    static bool is_network_connected = false; 
    static bool hardware_initialized = false;
    static bool led_blink_state = false;
    #define LED_ON_STATE  1  
    #define LED_OFF_STATE 0  
    struct ButtonEvent {
        uint32_t timestamp_ms;
        int level;
    };
    static void led_blink_timer_cb(void* arg) {
        if (!is_network_connected) {
            led_blink_state = !led_blink_state;
            gpio_set_level(LED_GPIO, led_blink_state ? LED_ON_STATE : LED_OFF_STATE);
        }
    }
    static void start_led_blinking() {
        if (led_blink_timer != nullptr) {
            esp_timer_stop(led_blink_timer);
            esp_timer_start_periodic(led_blink_timer, 500 * 1000); 
        }
    }
    static void stop_led_blinking() {
        if (led_blink_timer != nullptr) {
            esp_timer_stop(led_blink_timer);
        }
        gpio_set_level(LED_GPIO, StorageManager::state.relay_state ? LED_ON_STATE : LED_OFF_STATE);
    }
    void set_led(bool state) {
        gpio_set_level(LED_GPIO, state ? LED_ON_STATE : LED_OFF_STATE);
    }
    static void apply_relay_state(bool save_to_nvs) {
        gpio_set_level(RELAY_GPIO, StorageManager::state.relay_state ? 1 : 0);
        if (is_network_connected) {
            set_led(StorageManager::state.relay_state);
        }
        EventBus::post(EventDomain::DEVICE, EventId::DEV_STATE, nullptr, 0, pdMS_TO_TICKS(100));
        if (save_to_nvs) {
            EventBus::post(EventDomain::DEVICE, EventId::DEV_RELAYCHANGE, nullptr, 0, pdMS_TO_TICKS(100));
        }
        ESP_LOGI(TAG, "Relé alterado fisicamente para: %s", StorageManager::state.relay_state ? "LIGADO (1)" : "DESLIGADO (0)");
    }
    static void relay_timer_cb(void* arg) {
        ESP_LOGI(TAG, "Tempo esgotado (Pulso/Temporizador). Desligando relé.");
        StorageManager::state.relay_state = false;
        apply_relay_state(false); 
    }
    static void process_hardware_rule(bool is_explicit_cmd = false, bool explicit_state = false) {
        DeviceType dev_type = StorageManager::config.dev_type; 
        if (dev_type == DeviceType::ON_OFF) { 
            if (is_explicit_cmd) {
                StorageManager::state.relay_state = explicit_state;
            } else {
                StorageManager::state.relay_state = !StorageManager::state.relay_state;
            }
            apply_relay_state(true); 
        }
        else { 
            if (is_explicit_cmd && !explicit_state) {
                if (relay_timer != nullptr) esp_timer_stop(relay_timer);
                StorageManager::state.relay_state = false;
                apply_relay_state(false);
                return;
            }
            StorageManager::state.relay_state = true;
            apply_relay_state(false); 
            if (relay_timer != nullptr) {
                esp_timer_stop(relay_timer);
                uint64_t timeout_us = (dev_type == DeviceType::PULSE) ? 
                                      (1000000ULL) : 
                                      (StorageManager::config.timer_time_sec * 1000000ULL);
                esp_timer_start_once(relay_timer, timeout_us);
            }
        }
    }
    void set_relay() {
        apply_relay_state(true); 
    }
    static void IRAM_ATTR button_isr_handler(void* arg) {
        BaseType_t xHigherPriorityTaskWoken = pdFALSE;
        ButtonEvent ev;
        ev.timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
        ev.level = gpio_get_level(BUTTON_GPIO);
        if (button_queue != nullptr) {
            xQueueSendFromISR(button_queue, &ev, &xHigherPriorityTaskWoken);
            if (xHigherPriorityTaskWoken) {
                portYIELD_FROM_ISR();
            }
        }
    }
    static void button_task(void* arg) {
        ButtonEvent ev;
        uint32_t last_press_time = 0;
        for (;;) {
            if (xQueueReceive(button_queue, &ev, portMAX_DELAY) == pdTRUE) {
                ButtonType btn_type = StorageManager::config.btn_type;
                if (btn_type == ButtonType::NO_BUTTON) continue;
                if ((ev.timestamp_ms - last_press_time) >= DEBOUNCE_MS) {
                    if (btn_type == ButtonType::PULSE_BUTTON) {
                        if (ev.level != 0) {
                            continue;
                        }
                        vTaskDelay(pdMS_TO_TICKS(10));
                        if (gpio_get_level(BUTTON_GPIO) != 0) {
                            continue;
                        }
                    }
                    last_press_time = ev.timestamp_ms;
                    ESP_LOGI(TAG, "Botão físico acionado com sucesso! Avaliando tabela...");
                    process_hardware_rule(false, false);
                }
            }
        }
    }
    static void init_gpios() {
        gpio_reset_pin(RELAY_GPIO);
        gpio_set_direction(RELAY_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(RELAY_GPIO, StorageManager::state.relay_state ? 1 : 0);
        gpio_reset_pin(LED_GPIO);
        gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(LED_GPIO, StorageManager::state.relay_state ? LED_ON_STATE : LED_OFF_STATE);
        ButtonType btn_type = StorageManager::config.btn_type;
        gpio_reset_pin(BUTTON_GPIO);
        gpio_set_direction(BUTTON_GPIO, GPIO_MODE_INPUT);
        // gpio_set_pull_mode(BUTTON_GPIO, GPIO_FLOATING); 
        gpio_set_pull_mode(BUTTON_GPIO, GPIO_PULLUP_ONLY); 
        if (btn_type == ButtonType::NO_BUTTON) {
            ESP_LOGI(TAG, "Botão desativado (NO_BUTTON). Sem interrupções.");
        } else {
            if (btn_type == ButtonType::SWITCH_BUTTON) {
                gpio_set_intr_type(BUTTON_GPIO, GPIO_INTR_ANYEDGE);
                ESP_LOGI(TAG, "Botão Interruptor (SWITCH_BUTTON): Interrupção ANYEDGE.");
            } else if (btn_type == ButtonType::PULSE_BUTTON) {
                gpio_set_intr_type(BUTTON_GPIO, GPIO_INTR_NEGEDGE);
                ESP_LOGI(TAG, "Botão Pulsador (PULSE_BUTTON): Interrupção NEGEDGE.");
            }
            button_queue = xQueueCreate(5, sizeof(ButtonEvent));
            xTaskCreate(button_task, "button_task", 2048, nullptr, 10, nullptr);
            esp_err_t isr_err = gpio_install_isr_service(0);
            if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "gpio_install_isr_service retornou: %d", isr_err);
            }
            gpio_isr_handler_add(BUTTON_GPIO, button_isr_handler, nullptr);
        }
    }
    static void onExternalEvent(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::NET_STAGOTIP) {
            ESP_LOGI(TAG, "Rede STA conectada (GOT_IP). Parando pisca do LED.");
            is_network_connected = true; 
            stop_led_blinking();
            ButtonType btn_type = StorageManager::config.btn_type;
            if (btn_type == ButtonType::NO_BUTTON) {
                ESP_LOGI(TAG, "Sem botão presente -> Aplicando estado da NVS após GOT_IP.");
                apply_relay_state(false); 
            }
        } 
        else if (evt == EventId::NET_STADISCONNECTED) {
            ESP_LOGW(TAG, "Rede STA desconectada. Iniciando pisca do LED.");
            is_network_connected = false;
            start_led_blinking();
        }
        else if (evt == EventId::MQT_SUBSCRIBED) {
            ESP_LOGI(TAG, "MQTT subscrito. Disparando sincronização.");
            EventBus::post(EventDomain::DEVICE, EventId::DEV_STATE, nullptr, 0, pdMS_TO_TICKS(100));
        }
        else if ((evt == EventId::WEB_RELAYNEEDCHANGE || evt == EventId::MQT_RELAYNEEDCHANGE) && event_data != nullptr) {
            bool requested_state = *reinterpret_cast<bool*>(event_data);
            process_hardware_rule(true, requested_state);
        }
    }
    static void onReadyEvent(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::SYS_READYALL && !hardware_initialized) {
            EventBus::unregHandler(EventDomain::READY, &onReadyEvent);
            init_gpios();
            hardware_initialized = true; 
            ButtonType btn_type = StorageManager::config.btn_type;
            DeviceType dev_type = StorageManager::config.dev_type;
            if (dev_type != DeviceType::ON_OFF) {
                StorageManager::state.relay_state = false;
            }
            if (btn_type != ButtonType::NO_BUTTON) {
                ESP_LOGI(TAG, "Botão configurado -> Aplicando estado inicial.");
                apply_relay_state(false); 
            } else {
                ESP_LOGW(TAG, "Sem botão (NO_BUTTON) -> Relé retido desligado até GOT_IP.");
                gpio_set_level(RELAY_GPIO, 0); // Garante o 0 físico no hardware
            }
            if (!is_network_connected) {
                start_led_blinking();
            }
        }
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando DeviceManager (DispOnOff)...");
        const esp_timer_create_args_t blink_timer_args = {
            .callback = &led_blink_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "led_blink_timer"
        };
        esp_timer_create(&blink_timer_args, &led_blink_timer);
        const esp_timer_create_args_t relay_timer_args = {
            .callback = &relay_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "relay_timer"
        };
        esp_timer_create(&relay_timer_args, &relay_timer);
        EventBus::regHandler(EventDomain::READY, &onReadyEvent, nullptr);
        EventBus::regHandler(EventDomain::NETWORK, &onExternalEvent, nullptr);
        EventBus::regHandler(EventDomain::MQTT, &onExternalEvent, nullptr);
        EventBus::regHandler(EventDomain::WEB, &onExternalEvent, nullptr);
        EventBus::post(EventDomain::READY, EventId::DEV_READY);
        return ESP_OK;
    }
}