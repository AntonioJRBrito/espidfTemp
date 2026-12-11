#include "device_manager.hpp"

static const char* TAG = "DeviceManager";

namespace DeviceManager {
    static esp_timer_handle_t led_blink_timer = nullptr;
    static i2c_master_bus_handle_t i2c_bus_handle = nullptr;
    static i2c_master_dev_handle_t aht10_dev_handle = nullptr;
    static TaskHandle_t sensor_task_handle = nullptr;
    static std::atomic<bool> is_network_connected{false};
    static bool hardware_initialized = false;
    static std::atomic<bool> led_phase{false};
    static std::atomic<bool> force_sync_next{true};
    #define LED_ON_STATE  0
    #define LED_OFF_STATE 1
    static constexpr uint32_t SAMPLE_PERIOD_SEC = 10;
    // Histerese do alarme em °C: evita liga/desliga a cada leitura perto do setpoint.
    static constexpr int ALARM_HYSTERESIS = 1;
    // Leituras seguidas com erro até declarar falha do sensor (3 x 10 s).
    static constexpr int FAULT_THRESHOLD = 3;
    static int consecutive_failures = 0;
    static void write_leds(bool red, bool green) {
        gpio_set_level(LED_RED_GPIO, red ? LED_ON_STATE : LED_OFF_STATE);
        gpio_set_level(LED_GREEN_GPIO, green ? LED_ON_STATE : LED_OFF_STATE);
    }
    // Prioridade: falha do sensor (vermelho/verde alternados) > sem rede (pisca) > fixo.
    static void update_status_led() {
        if (!hardware_initialized) return;
        bool alarm_active = (StorageManager::state.alarm_state == 1);
        if (StorageManager::state.sensor_fault) {
            write_leds(led_phase, !led_phase);
        } else if (!is_network_connected && !led_phase) {
            write_leds(false, false);
        } else {
            write_leds(alarm_active, !alarm_active);
        }
    }
    static void led_blink_timer_cb(void* arg) {
        led_phase = !led_phase;
        update_status_led();
    }
    // O timer só roda quando há algo piscando (sem rede ou sensor em falha).
    static void refresh_led_mode() {
        bool blinking = StorageManager::state.sensor_fault || !is_network_connected;
        if (led_blink_timer != nullptr) {
            if (blinking && !esp_timer_is_active(led_blink_timer)) {
                esp_timer_start_periodic(led_blink_timer, 500 * 1000);
            } else if (!blinking && esp_timer_is_active(led_blink_timer)) {
                esp_timer_stop(led_blink_timer);
            }
        }
        if (!blinking) led_phase = true;
        update_status_led();
    }
    void set_led(bool state) {
        if (!hardware_initialized) return;
        if (!state) {
            write_leds(false, false);
        } else {
            update_status_led();
        }
    }
    static void init_gpio() {
        gpio_reset_pin(LED_RED_GPIO);
        gpio_set_direction(LED_RED_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(LED_RED_GPIO, LED_OFF_STATE);
        gpio_reset_pin(LED_GREEN_GPIO);
        gpio_set_direction(LED_GREEN_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(LED_GREEN_GPIO, LED_OFF_STATE);
    }
    static bool aht_ready = false;
    static constexpr int I2C_TIMEOUT_MS = 100;
    static esp_err_t aht_write(const uint8_t* data, size_t len) {
        return i2c_master_transmit(aht10_dev_handle, data, len, I2C_TIMEOUT_MS);
    }
    static esp_err_t aht_read(uint8_t* data, size_t len) {
        return i2c_master_receive(aht10_dev_handle, data, len, I2C_TIMEOUT_MS);
    }
    static bool aht_init_sequence() {
        vTaskDelay(pdMS_TO_TICKS(100));
        const uint8_t soft_reset = 0xBA;
        esp_err_t r = aht_write(&soft_reset, 1);
        ESP_LOGI(TAG, "AHT soft reset (0xBA): %s", esp_err_to_name(r));
        vTaskDelay(pdMS_TO_TICKS(30));
        uint8_t status = 0xFF;
        r = aht_read(&status, 1);
        ESP_LOGI(TAG, "AHT status inicial: %s, 0x%02X", esp_err_to_name(r), status);
        if (r == ESP_OK && (status & 0x08)) {
            return true;   // bit 3 = calibrado, não precisa de init
        }
        const uint8_t init_cmds[2][3] = { {0xE1, 0x08, 0x00}, {0xBE, 0x08, 0x00} };
        for (int i = 0; i < 2; i++) {
            r = aht_write(init_cmds[i], 3);
            ESP_LOGI(TAG, "AHT init 0x%02X: %s", init_cmds[i][0], esp_err_to_name(r));
            if (r != ESP_OK) continue;
            vTaskDelay(pdMS_TO_TICKS(30));
            status = 0xFF;
            r = aht_read(&status, 1);
            ESP_LOGI(TAG, "AHT status apos init: %s, 0x%02X", esp_err_to_name(r), status);
            return true;
        }
        return false;
    }
    static esp_err_t init_i2c_aht10() {
        i2c_master_bus_config_t bus_cfg = {};
        bus_cfg.i2c_port = I2C_PORT;
        bus_cfg.sda_io_num = I2C_SDA_GPIO;
        bus_cfg.scl_io_num = I2C_SCL_GPIO;
        bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_cfg.glitch_ignore_cnt = 7;
        bus_cfg.flags.enable_internal_pullup = true;
        esp_err_t ret = i2c_new_master_bus(&bus_cfg, &i2c_bus_handle);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao criar barramento I2C: %s", esp_err_to_name(ret));
            return ret;
        }
        ESP_LOGW(TAG, "Barramento I2C criado");
        int found = 0;
        for (uint8_t addr = 1; addr < 127; addr++) {
            if (i2c_master_probe(i2c_bus_handle, addr, 50) == ESP_OK) {
                ESP_LOGI(TAG, "Dispositivo I2C encontrado no endereco: 0x%02X", addr);
                found++;
            }
        }
        if (found == 0) {
            ESP_LOGE(TAG, "Nenhum dispositivo respondeu (SDA=GPIO%d, SCL=GPIO%d). Verifique alimentacao, fiacao e pull-ups.",
                     (int)I2C_SDA_GPIO, (int)I2C_SCL_GPIO);
        }
        i2c_device_config_t dev_cfg = {};
        dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        dev_cfg.device_address = AHT10_I2C_ADDR;
        dev_cfg.scl_speed_hz = I2C_FREQ_HZ;
        ret = i2c_master_bus_add_device(i2c_bus_handle, &dev_cfg, &aht10_dev_handle);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao adicionar AHT no I2C: %s", esp_err_to_name(ret));
            return ret;
        }
        aht_ready = aht_init_sequence();
        if (aht_ready) {
            ESP_LOGI(TAG, "Sensor AHT inicializado.");
        } else {
            ESP_LOGW(TAG, "Sensor AHT nao respondeu a inicializacao. Nova tentativa na proxima leitura.");
        }
        return ESP_OK;
    }
    static bool read_aht10(int8_t& out_temp, int8_t& out_hum) {
        if (aht10_dev_handle == nullptr) return false;
        if (!aht_ready) {
            aht_ready = aht_init_sequence();
            if (!aht_ready) {
                ESP_LOGE(TAG, "AHT sem resposta na inicializacao.");
                return false;
            }
        }
        const uint8_t trigger_cmd[3] = {0xAC, 0x33, 0x00};
        if (aht_write(trigger_cmd, sizeof(trigger_cmd)) != ESP_OK) {
            ESP_LOGE(TAG, "Erro ao disparar leitura do AHT.");
            aht_ready = false;
            return false;
        }
        uint8_t data[6] = {0};
        bool ok = false;
        vTaskDelay(pdMS_TO_TICKS(80));
        for (int i = 0; i < 6; i++) {
            esp_err_t r = aht_read(data, sizeof(data));
            if (r == ESP_OK && !(data[0] & 0x80)) {
                ok = true;
                break;
            }
            ESP_LOGW(TAG, "AHT leitura tentativa %d: %s, status=0x%02X", i + 1, esp_err_to_name(r), data[0]);
            vTaskDelay(pdMS_TO_TICKS(15));
        }
        if (!ok) {
            ESP_LOGE(TAG, "Erro ao ler dados do AHT.");
            aht_ready = false;
            return false;
        }
        uint32_t raw_hum = ((uint32_t)data[1] << 12) | ((uint32_t)data[2] << 4) | ((data[3] >> 4) & 0x0F);
        uint32_t raw_temp = (((uint32_t)data[3] & 0x0F) << 16) | ((uint32_t)data[4] << 8) | data[5];
        float humidity = ((float)raw_hum * 100.0f) / 1048576.0f;
        float temperature = (((float)raw_temp * 200.0f) / 1048576.0f) - 50.0f;
        if (humidity < 0.0f) humidity = 0.0f;
        if (humidity > 100.0f) humidity = 100.0f;
        out_temp = static_cast<int8_t>(std::lround(temperature));
        out_hum  = static_cast<int8_t>(std::lround(humidity));
        return true;
    }
    static uint8_t evaluate_alarm(int8_t current_temp, uint8_t current_state) {
        AlarmMode mode = StorageManager::config.alarm_mode;
        int setpoint = StorageManager::config.alarm_temp;
        int t = current_temp;
        if (mode == AlarmMode::ABOVE) {
            if (t > setpoint) return 1;
            if (t <= setpoint - ALARM_HYSTERESIS) return 0;
            return current_state;
        }
        if (mode == AlarmMode::BELOW) {
            if (t < setpoint) return 1;
            if (t >= setpoint + ALARM_HYSTERESIS) return 0;
            return current_state;
        }
        return 0; // AlarmMode::NO_ALARM
    }
    static void set_sensor_fault(bool fault) {
        if (StorageManager::state.sensor_fault == fault) return;
        StorageManager::state.sensor_fault = fault;
        if (fault) {
            ESP_LOGE(TAG, "Sensor AHT sem resposta: sinalizando falha no LED.");
        } else {
            ESP_LOGI(TAG, "Sensor AHT voltou a responder.");
        }
        refresh_led_mode();
        EventBus::post(EventDomain::DEVICE, EventId::DEV_FAULTCHANGE, nullptr, 0, pdMS_TO_TICKS(100));
    }
    static void register_read_failure() {
        if (++consecutive_failures >= FAULT_THRESHOLD) set_sensor_fault(true);
    }
    static void perform_initial_reading() {
        int8_t temp = 0;
        int8_t hum = 0;
        if (read_aht10(temp, hum)) {
            StorageManager::state.temperature = temp;
            StorageManager::state.humidity    = hum;
            StorageManager::state.alarm_state = evaluate_alarm(temp, 0);
            ESP_LOGI(TAG, "Leitura inicial AHT -> Temp: %d°C | Umid: %d%% | SNA: %u",
                     temp, hum, StorageManager::state.alarm_state.load());
        } else {
            register_read_failure();
            ESP_LOGW(TAG, "Falha na leitura inicial do AHT10; aguardando primeiro ciclo da task.");
        }
    }
    static bool process_sensor_cycle(bool force_all) {
        int8_t temp = 0;
        int8_t hum = 0;
        if (!read_aht10(temp, hum)) {
            register_read_failure();
            return false;
        }
        consecutive_failures = 0;
        if (StorageManager::state.sensor_fault) {
            set_sensor_fault(false);
            force_all = true;  // Republica tudo ao sair da falha.
        }
        uint8_t new_alarm = evaluate_alarm(temp, StorageManager::state.alarm_state);
        bool alarm_changed  = (new_alarm != StorageManager::state.alarm_state);
        bool values_changed = (temp != StorageManager::state.temperature) ||
                              (hum  != StorageManager::state.humidity);
        StorageManager::state.temperature = temp;
        StorageManager::state.humidity    = hum;
        StorageManager::state.alarm_state = new_alarm;
        if (force_all || alarm_changed) {
            update_status_led();
        }
        SensorTelemetry telemetry = {
            .temperature = temp,
            .humidity    = hum,
            .alarm       = new_alarm
        };
        if (!force_all && !alarm_changed && !values_changed) {
            ESP_LOGD(TAG, "Leitura AHT -> Temp: %d°C | Umid: %d%% | SNA: %u (sem alteracao)", temp, hum, new_alarm);
            return true;
        }
        ESP_LOGI(TAG, "Leitura AHT -> Temp: %d°C | Umid: %d%% | SNA: %u%s%s", temp, hum, new_alarm,
                 alarm_changed ? " [alarme mudou]" : "", values_changed ? " [valor mudou]" : "");
        if (force_all || alarm_changed) {
            EventBus::post(EventDomain::DEVICE, EventId::DEV_ALARMCHANGE, &telemetry, sizeof(telemetry), pdMS_TO_TICKS(100));
        }
        if (force_all || values_changed) {
            EventBus::post(EventDomain::DEVICE, EventId::DEV_TEMPCHANGE, &telemetry, sizeof(telemetry), pdMS_TO_TICKS(100));
            EventBus::post(EventDomain::DEVICE, EventId::DEV_HUMCHANGE, &telemetry, sizeof(telemetry), pdMS_TO_TICKS(100));
        }
        return true;
    }
    void force_read_and_publish() {
        force_sync_next = true;
        if (sensor_task_handle != nullptr) {
            xTaskNotifyGive(sensor_task_handle);
        }
    }
    static void sensor_task(void* arg) {
        while (true) {
            bool do_force = force_sync_next.exchange(false);
            bool ok = process_sensor_cycle(do_force);
            if (!ok && do_force) {
                force_sync_next = true;
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SAMPLE_PERIOD_SEC * 1000));
        }
    }
    static void onExternalEvent(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::NET_STAGOTIP) {
            ESP_LOGI(TAG, "Rede STA conectada (GOT_IP). Parando pisca do LED.");
            is_network_connected = true;
            refresh_led_mode();
        }
        else if (evt == EventId::NET_STADISCONNECTED) {
            ESP_LOGW(TAG, "Rede STA desconectada. Iniciando pisca do LED.");
            is_network_connected = false;
            refresh_led_mode();
        }
        else if (evt == EventId::MQT_READYTOPUBLISH || evt == EventId::STO_DEVSAVED) {
            ESP_LOGI(TAG, "Sincronização/Reavaliação solicitada. Forçando leitura imediata.");
            force_read_and_publish();
        }
    }
    static void onReadyEvent(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::SYS_READYALL && sensor_task_handle == nullptr) {
            EventBus::unregHandler(EventDomain::READY, &onReadyEvent);
            xTaskCreate(sensor_task, "aht10_sensor_task", 3072, nullptr, 5, &sensor_task_handle);
            refresh_led_mode();
        }
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando DeviceManager (Sensor AHT10)...");
        const esp_timer_create_args_t blink_timer_args = {
            .callback = &led_blink_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "led_blink_timer",
            .skip_unhandled_events = true
        };
        esp_timer_create(&blink_timer_args, &led_blink_timer);
        init_gpio();
        init_i2c_aht10();
        hardware_initialized = true;
        perform_initial_reading();
        refresh_led_mode();
        EventBus::regHandler(EventDomain::READY, &onReadyEvent, nullptr);
        EventBus::regHandler(EventDomain::NETWORK, &onExternalEvent, nullptr);
        EventBus::regHandler(EventDomain::MQTT, &onExternalEvent, nullptr);
        EventBus::regHandler(EventDomain::STORAGE, &onExternalEvent, nullptr);
        EventBus::post(EventDomain::READY, EventId::DEV_READY);
        return ESP_OK;
    }
}