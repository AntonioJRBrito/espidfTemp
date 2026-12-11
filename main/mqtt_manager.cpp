#include "mqtt_manager.hpp"
#include "freertos/queue.h"
#include <atomic>
#include <mutex>

static const char* TAG = "MqttManager";
namespace MqttManager {
    constexpr uint8_t SENSOR_TYPE_TEMP_HUM = 7;
    constexpr uint32_t SENSOR_PROFILE = 13;
    constexpr uint64_t READY_PUBLISH_DELAY_US = 8000 * 1000ULL;
    constexpr uint32_t PUBLISH_PACING_MS = 200; // Intervalo mínimo entre publicações MQTT
    struct MqttOutMsg {
        char payload[128];
    };
    // mqtt_client só é criado, usado pela task de publicação e destruído com client_mutex.
    static std::mutex client_mutex;
    static esp_mqtt_client_handle_t mqtt_client = nullptr;
    static char client_central_ip[16] = "";
    static esp_timer_handle_t ready_timer = nullptr;
    static QueueHandle_t publish_queue = nullptr;
    static std::atomic<bool> is_connected{false};
    static void ready_timer_cb(void* arg) {
        if (is_connected) {
            ESP_LOGI(TAG, "Timer pós-SEN concluído. Publicando MQT_READYTOPUBLISH.");
            EventBus::post(EventDomain::MQTT, EventId::MQT_READYTOPUBLISH, nullptr, 0, pdMS_TO_TICKS(500));
        }
    }
    static void enqueue_publish(const char* message) {
        if (!is_connected || publish_queue == nullptr) {
            ESP_LOGD(TAG, "Publicação ignorada (MQTT desconectado)");
            return;
        }
        MqttOutMsg item;
        strncpy(item.payload, message, sizeof(item.payload) - 1);
        item.payload[sizeof(item.payload) - 1] = '\0';
        if (xQueueSend(publish_queue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "Fila de publicação MQTT cheia; descartando '%s'", item.payload);
        }
    }
    static void mqtt_publish_task(void* arg) {
        MqttOutMsg item;
        char topic[64];
        snprintf(topic, sizeof(topic), "CTR/%s", StorageManager::config.device_id);
        while (true) {
            if (xQueueReceive(publish_queue, &item, portMAX_DELAY) != pdTRUE) continue;
            bool published = false;
            {
                std::lock_guard<std::mutex> lk(client_mutex);
                if (mqtt_client != nullptr && is_connected) {
                    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, item.payload, 0, 0, 0);
                    if (msg_id < 0) {
                        ESP_LOGE(TAG, "Falha ao publicar '%s' no tópico '%s'", item.payload, topic);
                    } else {
                        ESP_LOGI(TAG, "Publicado: Tópico='%s', Payload='%s'", topic, item.payload);
                        published = true;
                    }
                }
            }
            if (published) vTaskDelay(pdMS_TO_TICKS(PUBLISH_PACING_MS));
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
            snprintf(msg, sizeof(msg), "SEN:%u:%.31s:%d:%u:%lu:°C|%%",
                SENSOR_TYPE_TEMP_HUM,
                StorageManager::config.device_name,
                StorageManager::state.temperature.load(),
                StorageManager::state.alarm_state.load(),
                static_cast<unsigned long>(SENSOR_PROFILE));
            enqueue_publish(msg);
            if (ready_timer != nullptr) {
                esp_timer_stop(ready_timer);
                esp_timer_start_once(ready_timer, READY_PUBLISH_DELAY_US);
            }
        }
    }
    // Roda na task do cliente MQTT: usa event->client e nunca toma client_mutex
    // (destroy_client segura o mutex enquanto espera esta task terminar).
    static void mqtt_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data) {
        esp_mqtt_event_handle_t event = static_cast<esp_mqtt_event_handle_t>(event_data);
        switch (event->event_id) {
            case MQTT_EVENT_CONNECTED: {
                ESP_LOGI(TAG, "Conectado ao Broker MQTT!");
                if (publish_queue != nullptr) xQueueReset(publish_queue);
                is_connected = true;
                char topic[64];
                snprintf(topic, sizeof(topic), "DSP/%s", StorageManager::config.device_id);
                esp_mqtt_client_subscribe(event->client, topic, 0);
                enqueue_publish("REG");
                break;
            }
            case MQTT_EVENT_DISCONNECTED:
                // A reconexão é automática (reconnect_timeout_ms).
                ESP_LOGI(TAG, "Desconectado do Broker MQTT");
                is_connected = false;
                if (ready_timer != nullptr) esp_timer_stop(ready_timer);
                if (publish_queue != nullptr) xQueueReset(publish_queue);
                break;
            case MQTT_EVENT_SUBSCRIBED:
                ESP_LOGI(TAG, "Inscrição de tópico confirmada (msg_id=%d)", event->msg_id);
                EventBus::post(EventDomain::MQTT, EventId::MQT_SUBSCRIBED, nullptr, 0, pdMS_TO_TICKS(500));
                break;
            case MQTT_EVENT_DATA:
                handle_incoming_mqtt_message(event->topic, event->topic_len, event->data, event->data_len);
                break;
            case MQTT_EVENT_ERROR:
                ESP_LOGE(TAG, "Erro no cliente MQTT");
                break;
            default:
                break;
        }
    }
    static void destroy_client_locked() {
        is_connected = false;
        if (ready_timer != nullptr) esp_timer_stop(ready_timer);
        if (publish_queue != nullptr) xQueueReset(publish_queue);
        if (mqtt_client != nullptr) {
            esp_mqtt_client_stop(mqtt_client);
            esp_mqtt_client_destroy(mqtt_client);
            mqtt_client = nullptr;
        }
        client_central_ip[0] = '\0';
    }
    static void connect_to_central(const char* central_ip) {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (mqtt_client != nullptr && strcmp(client_central_ip, central_ip) == 0) return;
        if (mqtt_client != nullptr) {
            ESP_LOGW(TAG, "Central mudou de IP (%s -> %s). Recriando cliente MQTT.", client_central_ip, central_ip);
            destroy_client_locked();
        }
        char uri_buffer[64];
        snprintf(uri_buffer, sizeof(uri_buffer), "mqtt://%s:1884", central_ip);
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
            ESP_LOGE(TAG, "Falha ao inicializar o cliente MQTT");
            return;
        }
        strncpy(client_central_ip, central_ip, sizeof(client_central_ip) - 1);
        client_central_ip[sizeof(client_central_ip) - 1] = '\0';
        esp_mqtt_client_register_event(mqtt_client, MQTT_EVENT_ANY, mqtt_event_handler, nullptr);
        esp_mqtt_client_start(mqtt_client);
        ESP_LOGI(TAG, "Conectando MQTT à CentralHome (%s)...", central_ip);
    }
    static void on_system_event(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        switch (evt) {
            case EventId::HUE_CENTRALIP: {
                char ip[16];
                strncpy(ip, StorageManager::central_ip, sizeof(ip) - 1);
                ip[sizeof(ip) - 1] = '\0';
                if (strcmp(ip, "0.0.0.0") != 0) connect_to_central(ip);
                break;
            }
            case EventId::NET_STADISCONNECTED: {
                std::lock_guard<std::mutex> lk(client_mutex);
                if (mqtt_client != nullptr) ESP_LOGW(TAG, "Rede STA perdida. Destruindo instância MQTT...");
                destroy_client_locked();
                break;
            }
            case EventId::DEV_TEMPCHANGE:
            case EventId::DEV_HUMCHANGE:
            case EventId::DEV_ALARMCHANGE: {
                if (!is_connected || event_data == nullptr) break;
                const SensorTelemetry* t = static_cast<const SensorTelemetry*>(event_data);
                char msg[16];
                if (evt == EventId::DEV_TEMPCHANGE) snprintf(msg, sizeof(msg), "STM:%d", t->temperature);
                else if (evt == EventId::DEV_HUMCHANGE) snprintf(msg, sizeof(msg), "SHM:%d", t->humidity);
                else snprintf(msg, sizeof(msg), "SNA:%u", t->alarm);
                enqueue_publish(msg);
                break;
            }
            default:
                break;
        }
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando MqttManager...");
        publish_queue = xQueueCreate(12, sizeof(MqttOutMsg));
        xTaskCreate(mqtt_publish_task, "mqtt_pub_task", 3072, nullptr, 4, nullptr);
        const esp_timer_create_args_t ready_timer_args = {
            .callback = &ready_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "mqtt_ready_timer",
            .skip_unhandled_events = true
        };
        esp_timer_create(&ready_timer_args, &ready_timer);
        EventBus::regHandler(EventDomain::NETWORK, on_system_event, nullptr);
        EventBus::regHandler(EventDomain::DEVICE, on_system_event, nullptr);
        EventBus::regHandler(EventDomain::HUE, on_system_event, nullptr);
        EventBus::post(EventDomain::READY, EventId::MQT_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}
