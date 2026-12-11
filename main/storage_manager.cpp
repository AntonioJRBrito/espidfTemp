#include "storage_manager.hpp"

static const char* TAG = "STORAGE_MANAGER";
static const char* NVS_NAMESPACE = "sen_store";
static const char* KEY_WIFI_SSID = "w_ssid";
static const char* KEY_WIFI_PASS = "w_pass";
static const char* KEY_DEV_NAME  = "d_name";
static const char* KEY_ALM_MODE  = "a_mode";
static const char* KEY_ALM_TEMP  = "a_temp";
static const char* KEY_DEV_UPASS = "d_upass";
static const char* KEY_DEV_IPASS = "d_ipass";
static const char* KEY_CENTRAL   = "c_id";

namespace StorageManager {
    struct StorageCmd {
        EventId id;
        DispConfig config;
        StorageCmd() : id(EventId::NONE) {}
    };
    DispConfig config;
    DispState state;
    std::atomic<bool> disp_connected{false};
    char current_ip[16] = "0.0.0.0";
    char central_ip[16] = "0.0.0.0";
    static QueueHandle_t storage_queue = nullptr;
    static SemaphoreHandle_t nvs_mutex = nullptr;

    // Comprimento de uma sequência UTF-8 válida começando em s (0 se inválida).
    static size_t utf8SeqLen(const unsigned char* s) {
        if (s[0] < 0x80) return 1;
        size_t n = (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
        if (n == 0 || (n == 2 && s[0] < 0xC2)) return 0;
        for (size_t i = 1; i < n; ++i) {
            if ((s[i] & 0xC0) != 0x80) return 0;
        }
        return n;
    }
    bool isValidDeviceName(const char* name) {
        if (!name) return false;
        size_t len = strlen(name);
        if (len == 0 || len >= sizeof(config.device_name)) return false;
        if (name[0] == ' ' || name[len - 1] == ' ') return false;
        const unsigned char* p = reinterpret_cast<const unsigned char*>(name);
        while (*p) {
            if (*p < 0x80) {
                if (*p < 0x20 || *p == 0x7F || strchr("\"\\:|<>&'", *p)) return false;
                ++p;
                continue;
            }
            size_t n = utf8SeqLen(p);
            if (n == 0) return false;
            p += n;
        }
        return true;
    }
    std::string hostnameFromName(const char* name) {
        // Letras acentuadas do português (UTF-8 de 2 bytes, prefixo 0xC3) -> ASCII.
        static const char* const latin1 =
            "AAAAAAACEEEEIIII" "DNOOOOO*OUUUUYTs"   // 0xC0..0xDF
            "aaaaaaaceeeeiiii" "dnooooo/ouuuuyty";  // 0xE0..0xFF
        std::string out;
        const unsigned char* p = reinterpret_cast<const unsigned char*>(name ? name : "");
        bool last_dash = true;
        while (*p && out.size() < 31) {
            char c = 0;
            if (*p < 0x80) {
                c = static_cast<char>(*p++);
            } else {
                size_t n = utf8SeqLen(p);
                if (n == 2 && p[0] == 0xC3) c = latin1[p[1] & 0x3F];  // U+00C0..U+00FF
                p += (n ? n : 1);
            }
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                out.push_back(c);
                last_dash = false;
            } else if (!last_dash && (c == ' ' || c == '-' || c == '_' || c == '.')) {
                out.push_back('-');
                last_dash = true;
            }
        }
        while (!out.empty() && out.back() == '-') out.pop_back();
        if (out.empty()) out = std::string("sen-") + config.device_id;
        return out;
    }
    static void init_device_identity() {
        uint8_t mac[6];
        esp_efuse_mac_get_default(mac);
        snprintf(config.device_mac, sizeof(config.device_mac),
                 "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        snprintf(config.device_id, sizeof(config.device_id),
                 "%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    static void set_default_values() {
        init_device_identity();
        snprintf(config.device_name, sizeof(config.device_name), "SEN_%s", config.device_id);
        config.alarm_mode = AlarmMode::NO_ALARM;
        config.alarm_temp = 30;
        config.use_internal_pass = false;
        config.wifi_ssid[0] = '\0';
        config.wifi_pass[0] = '\0';
        config.internal_pass[0] = '\0';
        config.central_id[0] = '\0';
        state.temperature = 0;
        state.humidity = 0;
        state.alarm_state = 0;
        state.sensor_fault = false;
    }
    template <size_t N>
    static bool update_str(nvs_handle_t handle, const char* key, char (&dst)[N], const char* src) {
        if (strcmp(dst, src) == 0) return false;
        nvs_set_str(handle, key, src);
        strncpy(dst, src, N - 1);
        dst[N - 1] = '\0';
        return true;
    }
    static void save_wifi_to_nvs(const DispConfig& new_config) {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                bool need_commit = false;
                need_commit |= update_str(handle, KEY_WIFI_SSID, config.wifi_ssid, new_config.wifi_ssid);
                need_commit |= update_str(handle, KEY_WIFI_PASS, config.wifi_pass, new_config.wifi_pass);
                if (need_commit) {
                    nvs_commit(handle);
                    ESP_LOGI(TAG, "Credenciais Wi-Fi salvas na NVS.");
                }
                nvs_close(handle);
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_WIFISAVED, nullptr, 0, portMAX_DELAY);
    }
    static void save_dev_params_to_nvs(const DispConfig& new_config) {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                bool need_commit = false;
                need_commit |= update_str(handle, KEY_DEV_NAME, config.device_name, new_config.device_name);
                if (config.alarm_mode != new_config.alarm_mode) {
                    nvs_set_u8(handle, KEY_ALM_MODE, static_cast<uint8_t>(new_config.alarm_mode));
                    config.alarm_mode = new_config.alarm_mode;
                    need_commit = true;
                }
                if (config.alarm_temp != new_config.alarm_temp) {
                    nvs_set_i8(handle, KEY_ALM_TEMP, new_config.alarm_temp);
                    config.alarm_temp = new_config.alarm_temp;
                    need_commit = true;
                }
                if (config.use_internal_pass != new_config.use_internal_pass) {
                    nvs_set_u8(handle, KEY_DEV_UPASS, new_config.use_internal_pass ? 1 : 0);
                    config.use_internal_pass = new_config.use_internal_pass;
                    need_commit = true;
                }
                need_commit |= update_str(handle, KEY_DEV_IPASS, config.internal_pass, new_config.internal_pass);
                if (need_commit) {
                    nvs_commit(handle);
                    ESP_LOGI(TAG, "Parâmetros do sensor salvos na NVS.");
                }
                nvs_close(handle);
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_DEVSAVED, nullptr, 0, portMAX_DELAY);
    }
    void setPairedCentral(const char* central_id) {
        if (!central_id) central_id = "";
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) != pdTRUE) return;
        nvs_handle_t handle;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
            if (update_str(handle, KEY_CENTRAL, config.central_id, central_id)) {
                nvs_commit(handle);
                ESP_LOGI(TAG, "Central pareada: %s", central_id[0] ? central_id : "(nenhuma)");
            }
            nvs_close(handle);
        }
        xSemaphoreGive(nvs_mutex);
    }
    static void execute_factory_reset() {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                nvs_erase_all(handle);
                nvs_commit(handle);
                nvs_close(handle);
            }
            set_default_values();
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                nvs_set_str(handle, KEY_WIFI_SSID, config.wifi_ssid);
                nvs_set_str(handle, KEY_WIFI_PASS, config.wifi_pass);
                nvs_set_str(handle, KEY_DEV_NAME, config.device_name);
                nvs_set_u8(handle, KEY_ALM_MODE, static_cast<uint8_t>(config.alarm_mode));
                nvs_set_i8(handle, KEY_ALM_TEMP, config.alarm_temp);
                nvs_set_u8(handle, KEY_DEV_UPASS, 0);
                nvs_set_str(handle, KEY_DEV_IPASS, config.internal_pass);
                nvs_set_str(handle, KEY_CENTRAL, config.central_id);
                nvs_commit(handle);
                nvs_close(handle);
                ESP_LOGI(TAG, "Factory reset concluído.");
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_RESETCOMPLETE, nullptr, 0, portMAX_DELAY);
    }
    static void storage_task(void* arg) {
        StorageCmd cmd;
        while (true) {
            if (xQueueReceive(storage_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                switch (cmd.id) {
                    case EventId::SYS_READYALL:
                        EventBus::post(EventDomain::STORAGE, EventId::STO_COMPLETE, nullptr, 0, portMAX_DELAY);
                        break;
                    case EventId::NET_SSIDNEEDCHANGE:
                        save_wifi_to_nvs(cmd.config);
                        break;
                    case EventId::SOC_DEVNEEDCHANGE:
                        save_dev_params_to_nvs(cmd.config);
                        break;
                    case EventId::OTA_FACTORYRESET:
                        execute_factory_reset();
                        break;
                    default:
                        break;
                }
            }
        }
    }
    static void storage_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        StorageCmd cmd;
        cmd.id = static_cast<EventId>(id);
        switch (cmd.id) {
            case EventId::SYS_READYALL:
            case EventId::OTA_FACTORYRESET:
                break;
            case EventId::NET_SSIDNEEDCHANGE:
            case EventId::SOC_DEVNEEDCHANGE:
                if (event_data == nullptr) return;
                memcpy(&cmd.config, event_data, sizeof(DispConfig));
                break;
            default:
                return;  // Evento sem interesse: não ocupa a fila.
        }
        // Handler roda dentro de um event loop: nunca bloquear indefinidamente.
        if (xQueueSend(storage_queue, &cmd, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGE(TAG, "Fila do storage cheia; evento %d descartado", static_cast<int>(id));
        }
    }
    template <size_t N>
    static bool load_str(nvs_handle_t handle, const char* key, char (&dst)[N]) {
        size_t size = N;
        if (nvs_get_str(handle, key, dst, &size) == ESP_OK) return false;
        nvs_set_str(handle, key, dst);
        return true;
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Iniciando StorageManager...");
        nvs_mutex = xSemaphoreCreateMutex();
        if (!nvs_mutex) return ESP_ERR_NO_MEM;
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_ERROR_CHECK(nvs_flash_erase());
            err = nvs_flash_init();
        }
        if (err != ESP_OK) return err;
        set_default_values();
        nvs_handle_t handle;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
            bool need_commit = false;
            need_commit |= load_str(handle, KEY_WIFI_SSID, config.wifi_ssid);
            need_commit |= load_str(handle, KEY_WIFI_PASS, config.wifi_pass);
            need_commit |= load_str(handle, KEY_DEV_NAME, config.device_name);
            need_commit |= load_str(handle, KEY_DEV_IPASS, config.internal_pass);
            need_commit |= load_str(handle, KEY_CENTRAL, config.central_id);
            if (!isValidDeviceName(config.device_name)) {
                // Nome gravado por versões antigas sem validação: volta ao padrão.
                ESP_LOGW(TAG, "Nome do sensor inválido na NVS. Restaurando o padrão.");
                snprintf(config.device_name, sizeof(config.device_name), "SEN_%s", config.device_id);
                nvs_set_str(handle, KEY_DEV_NAME, config.device_name);
                need_commit = true;
            }
            uint8_t alarm_mode_val = 0;
            if (nvs_get_u8(handle, KEY_ALM_MODE, &alarm_mode_val) == ESP_OK) {
                if (alarm_mode_val <= 2) {
                    config.alarm_mode = static_cast<AlarmMode>(alarm_mode_val);
                } else {
                    ESP_LOGW(TAG, "AlarmMode corrompido (%d). Forçando NO_ALARM (0).", alarm_mode_val);
                    config.alarm_mode = AlarmMode::NO_ALARM;
                    nvs_set_u8(handle, KEY_ALM_MODE, 0);
                    need_commit = true;
                }
            } else {
                nvs_set_u8(handle, KEY_ALM_MODE, static_cast<uint8_t>(config.alarm_mode));
                need_commit = true;
            }
            if (nvs_get_i8(handle, KEY_ALM_TEMP, &config.alarm_temp) != ESP_OK ||
                config.alarm_temp < ALARM_TEMP_MIN || config.alarm_temp > ALARM_TEMP_MAX) {
                config.alarm_temp = 30;
                nvs_set_i8(handle, KEY_ALM_TEMP, config.alarm_temp);
                need_commit = true;
            }
            uint8_t upass_val = 0;
            if (nvs_get_u8(handle, KEY_DEV_UPASS, &upass_val) == ESP_OK) {
                config.use_internal_pass = (upass_val != 0);
            } else {
                nvs_set_u8(handle, KEY_DEV_UPASS, config.use_internal_pass ? 1 : 0);
                need_commit = true;
            }
            if (need_commit) {
                nvs_commit(handle);
                ESP_LOGI(TAG, "Chaves padrão e/ou recuperadas gravadas na NVS.");
            }
            nvs_close(handle);
        }
        storage_queue = xQueueCreate(8, sizeof(StorageCmd));
        xTaskCreate(storage_task, "storage_task", 3072, nullptr, 3, nullptr);
        EventBus::regHandler(EventDomain::READY, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::NETWORK, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::OTA, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::SOCKET, storage_event_handler, nullptr);
        EventBus::post(EventDomain::READY, EventId::STO_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}
