#include "mqtt_manager.hpp"

static const char* TAG = "MqttManager";
namespace MqttManager {
    static esp_mqtt_client_handle_t mqtt_client = nullptr;
    static bool is_connected = false;
    static void configure_mqtt_client() {
        if (mqtt_client != nullptr) return;
        char uri_buffer[64];
        snprintf(uri_buffer, sizeof(uri_buffer), "mqtt://%s:1884", StorageManager::central_ip);
        esp_mqtt_client_config_t mqtt_cfg = {};
        mqtt_cfg.broker.address.uri = uri_buffer;
        mqtt_cfg.credentials.username = "iacentral";
        mqtt_cfg.credentials.authentication.password = "iapass";
        mqtt_cfg.credentials.client_id = StorageManager::config.device_id;
        mqtt_cfg.session.keepalive = 60; 
        mqtt_cfg.network.reconnect_timeout_ms = 5000;
        mqtt_cfg.network.disable_auto_reconnect = false;
        mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
        if (mqtt_client == nullptr) {
            ESP_LOGE(TAG, "Falha ao inicializar o cliente MQTT nativo");
        }
    }
    static void publish_to_broker(const std::string& message) {
        if (!mqtt_client || !is_connected) {
            ESP_LOGW(TAG, "Tentativa de publicação ignorada (MQTT desconectado)");
            return;
        }
        char topic[64];
        snprintf(topic, sizeof(topic), "CTR/%s", StorageManager::config.device_id);
        int msg_id = esp_mqtt_client_publish(mqtt_client, topic, message.c_str(), 0, 0, 0);
        if (msg_id < 0) {
            ESP_LOGE(TAG, "Falha ao publicar '%s' no tópico '%s'", message.c_str(), topic);
        } else {
            ESP_LOGI(TAG, "Publicado: Tópico='%s', Payload='%s'", topic, message.c_str());
        }
    }
    static void handle_incoming_mqtt_message(const char* topic, int topic_len, const char* data, int data_len) {
        std::string topic_str(topic, topic_len);
        std::string payload_str(data, data_len);
        ESP_LOGI(TAG, "Recebido do broker: Tópico='%s', Payload='%s'", topic_str.c_str(), payload_str.c_str());
        std::string expected_topic = std::string("DSP/") + StorageManager::config.device_id;
        if (topic_str != expected_topic) {
            ESP_LOGW(TAG, "Mensagem descartada: Tópico inesperado.");
            return;
        }
        if (payload_str == "INF") {
            char msg[128];
            snprintf(msg, sizeof(msg), "INF:%d:%.32s:%lu:%d:%d",
                static_cast<int>(StorageManager::config.dev_type),
                StorageManager::config.device_name,
                StorageManager::config.timer_time_sec,
                StorageManager::state.relay_state ? 1 : 0,
                static_cast<int>(StorageManager::config.btn_type));
            publish_to_broker(msg);
        }
        else if (payload_str.rfind("ACT:", 0) == 0) {
            std::string state_str = payload_str.substr(4);
            bool new_state = (state_str == "1");
            EventBus::post(EventDomain::MQTT, EventId::MQT_RELAYNEEDCHANGE, &new_state, sizeof(bool), pdMS_TO_TICKS(100));
        }
        else if (payload_str.rfind("BRG:", 0) == 0) {
            std::string brg_str = payload_str.substr(4);
            int new_brightness = atoi(brg_str.c_str());
            if (new_brightness < 0) new_brightness = 0;
            if (new_brightness > 100) new_brightness = 100;
            EventBus::post(EventDomain::MQTT, EventId::MQT_DIMMERNEEDCHANGE, &new_brightness, sizeof(int), pdMS_TO_TICKS(100));
        }
    }
    static void mqtt_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data) {
        esp_mqtt_event_handle_t event = static_cast<esp_mqtt_event_handle_t>(event_data);
        switch (event->event_id) {
            case MQTT_EVENT_CONNECTED:
                ESP_LOGI(TAG, "Conectado fisicamente ao Broker MQTT!");
                is_connected = true;
                {
                    char topic[64];
                    snprintf(topic, sizeof(topic), "DSP/%s", StorageManager::config.device_id);
                    esp_mqtt_client_subscribe(mqtt_client, topic, 0);
                    publish_to_broker("REG");
                }
                break;
            case MQTT_EVENT_DISCONNECTED:
                ESP_LOGI(TAG, "Desconectado do Broker MQTT");
                is_connected = false;
                if (mqtt_client != nullptr) {
                    esp_mqtt_client_reconnect(mqtt_client);
                }
                break;
            case MQTT_EVENT_SUBSCRIBED:
                ESP_LOGI(TAG, "Inscrição de tópico confirmada (msg_id=%d)", event->msg_id);
                EventBus::post(EventDomain::MQTT, EventId::MQT_SUBSCRIBED, nullptr, 0, portMAX_DELAY);
                break;
            case MQTT_EVENT_DATA:
                handle_incoming_mqtt_message(event->topic, event->topic_len, event->data, event->data_len);
                break;
            case MQTT_EVENT_ERROR:
                ESP_LOGE(TAG, "Erro nativo no cliente MQTT");
                break;
            default:
                break;
        }
    }
    static void on_system_event(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        switch (evt) {
            case EventId::HUE_CENTRALIP:
                if (strcmp(StorageManager::central_ip, "0.0.0.0") != 0 && mqtt_client == nullptr) {
                    configure_mqtt_client();
                    if (mqtt_client != nullptr) {
                        esp_mqtt_client_register_event(mqtt_client, MQTT_EVENT_ANY, mqtt_event_handler, nullptr);
                        esp_mqtt_client_start(mqtt_client);
                        ESP_LOGI(TAG, "Conectando MQTT à CentralHome (%s)...", StorageManager::central_ip);
                    }
                }
                break;
            case EventId::NET_STADISCONNECTED:
                if (mqtt_client != nullptr) {
                    ESP_LOGW(TAG, "Rede STA perdida. Destruindo instância MQTT...");
                    esp_mqtt_client_stop(mqtt_client);
                    esp_mqtt_client_destroy(mqtt_client);
                    mqtt_client = nullptr;
                    is_connected = false;
                }
                break;
            case EventId::DEV_STATE:
                if (is_connected) {
                    char msg[16];
                    snprintf(msg, sizeof(msg), "STA:%d", StorageManager::state.relay_state ? 1 : 0);
                    publish_to_broker(msg);
                    if (StorageManager::config.dev_type == DeviceType::DIMMER) {
                        char msg_brg[16];
                        snprintf(msg_brg, sizeof(msg_brg), "BRG:%lu", StorageManager::config.timer_time_sec);
                        publish_to_broker(msg_brg);
                    }
                }
                break;
            default:
                break;
        }
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando MqttManager...");
        EventBus::regHandler(EventDomain::NETWORK, on_system_event, nullptr);
        EventBus::regHandler(EventDomain::DEVICE, on_system_event, nullptr);
        EventBus::regHandler(EventDomain::HUE, on_system_event, nullptr);
        EventBus::post(EventDomain::READY, EventId::MQT_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}