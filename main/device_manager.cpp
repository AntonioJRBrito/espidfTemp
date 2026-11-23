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
    volatile int estado_dimmer = 0;
    volatile uint64_t atraso_pulso_us = 0;
    static gptimer_handle_t timer_dimmer = nullptr;
    constexpr uint64_t SEMICICLO_US = 8333;
    constexpr uint64_t PULSO_LARGURA_US = 50;
    struct ButtonEvent {
        uint32_t timestamp_ms;
        int level;
    };
    static bool IRAM_ATTR timer_dimmer_isr(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *user_ctx) {
        gptimer_alarm_config_t alarm_config = {};
        switch (estado_dimmer) {
            case 0:
                gpio_set_level(RELAY_GPIO, 1);
                estado_dimmer = 1;
                alarm_config.alarm_count = edata->alarm_value + PULSO_LARGURA_US;
                gptimer_set_alarm_action(timer, &alarm_config);
                break;
            case 1:
                gpio_set_level(RELAY_GPIO, 0);
                estado_dimmer = 2;
                alarm_config.alarm_count = (edata->alarm_value - PULSO_LARGURA_US) + SEMICICLO_US;
                gptimer_set_alarm_action(timer, &alarm_config);
                break;
            case 2:
                gpio_set_level(RELAY_GPIO, 1);
                estado_dimmer = 3;
                alarm_config.alarm_count = edata->alarm_value + PULSO_LARGURA_US;
                gptimer_set_alarm_action(timer, &alarm_config);
                break;
            case 3:
                gpio_set_level(RELAY_GPIO, 0);
                break;
        }
        return false; 
    }
    static void IRAM_ATTR zero_cross_isr(void* arg) {
        if (!StorageManager::state.relay_state || StorageManager::config.timer_time_sec == 0) {
            gpio_set_level(RELAY_GPIO, 0);
            return;
        }
        if (StorageManager::config.timer_time_sec >= 100) {
            gpio_set_level(RELAY_GPIO, 1);
            return;
        }
        uint64_t current_count = 0;
        gptimer_get_raw_count(timer_dimmer, &current_count);
        uint64_t atraso_pulso = (100 - StorageManager::config.timer_time_sec) * SEMICICLO_US / 100;
        estado_dimmer = 0;
        gptimer_alarm_config_t alarm_config = {};
        alarm_config.alarm_count = current_count + atraso_pulso;
        gptimer_set_alarm_action(timer_dimmer, &alarm_config);
    }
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
        if (StorageManager::config.dev_type != DeviceType::DIMMER) {
            gpio_set_level(RELAY_GPIO, StorageManager::state.relay_state ? 1 : 0);
        }
        else if (!StorageManager::state.relay_state) {
            gpio_set_level(RELAY_GPIO, 0);
        }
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
        else if (dev_type == DeviceType::DIMMER) {
            if (is_explicit_cmd) {
                StorageManager::state.relay_state = explicit_state;
            } else {
                uint32_t brilho_atual = StorageManager::config.timer_time_sec;
                if (!StorageManager::state.relay_state) {
                    brilho_atual = 30;
                } else {
                    if (brilho_atual < 30)       brilho_atual = 30;
                    else if (brilho_atual < 60)  brilho_atual = 60;
                    else if (brilho_atual < 100) brilho_atual = 100;
                    else                         brilho_atual = 0;
                }
                StorageManager::config.timer_time_sec = brilho_atual;
                StorageManager::state.relay_state = (brilho_atual > 0);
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
        DeviceType dev_type = StorageManager::config.dev_type;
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
        if (dev_type == DeviceType::DIMMER) {
            ESP_LOGI(TAG, "Modo DIMMER ativo. Configurando Zero-Cross e GPTimer...");
            gpio_config_t zc_conf = {};
            zc_conf.pin_bit_mask = (1ULL << PIN_ZERO_CROSS);
            zc_conf.mode = GPIO_MODE_INPUT;
            zc_conf.pull_up_en = GPIO_PULLUP_ENABLE;
            zc_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
            zc_conf.intr_type = GPIO_INTR_POSEDGE;
            gpio_config(&zc_conf);
            esp_err_t isr_err = gpio_install_isr_service(0);
            if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "gpio_install_isr_service retornou: %d", isr_err);
            }
            gpio_isr_handler_add(PIN_ZERO_CROSS, zero_cross_isr, nullptr);
            gptimer_config_t timer_config = {};
            timer_config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
            timer_config.direction = GPTIMER_COUNT_UP;
            timer_config.resolution_hz = 1000000; // 1MHz (1 tick = 1 us)
            ESP_ERROR_CHECK(gptimer_new_timer(&timer_config, &timer_dimmer));
            gptimer_event_callbacks_t cbs = {};
            cbs.on_alarm = timer_dimmer_isr;
            ESP_ERROR_CHECK(gptimer_register_event_callbacks(timer_dimmer, &cbs, nullptr));
            ESP_ERROR_CHECK(gptimer_enable(timer_dimmer));
            ESP_ERROR_CHECK(gptimer_start(timer_dimmer));
        }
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
        else if ((evt == EventId::WEB_DIMMERNEEDCHANGE || evt == EventId::MQT_DIMMERNEEDCHANGE) && event_data != nullptr) {
            int requested_brightness = *reinterpret_cast<int*>(event_data);
            if (requested_brightness < 0) requested_brightness = 0;
            if (requested_brightness > 100) requested_brightness = 100;
            StorageManager::config.timer_time_sec = requested_brightness;
            StorageManager::state.relay_state = (requested_brightness > 0);
            apply_relay_state(true);
            ESP_LOGI(TAG, "Brilho alterado externamente para: %d%%", requested_brightness);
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
                gpio_set_level(RELAY_GPIO, 0);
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