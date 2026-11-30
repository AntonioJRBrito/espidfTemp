#include "mqtt_manager.hpp"
#include "freertos/queue.h"

static const char* TAG = "MqttManager";

namespace MqttManager {
    constexpr uint8_t SENSOR_TYPE_TEMP_HUM = 7;
    constexpr uint64_t READY_PUBLISH_DELAY_US = 8000 * 1000ULL;
    constexpr uint32_t PUBLISH_PACING_MS = 200; // Intervalo mínimo entre publicações MQTT

    struct MqttOutMsg {
        char payload[128];
    };

    static esp_mqtt_client_handle_t mqtt_client = nullptr;
    static esp_timer_handle_t ready_timer = nullptr;
    static QueueHandle_t publish_queue = nullptr;
    static bool is_connected = false;

    static void ready_timer_cb(void* arg) {
        if (is_connected) {
            ESP_LOGI(TAG, "Timer pós-SEN concluído. Publicando MQT_READYTOPUBLISH.");
            EventBus::post(EventDomain::MQTT, EventId::MQT_READYTOPUBLISH, nullptr, 0, portMAX_DELAY);
        }
    }

    static void enqueue_publish(const std::string& message) {
        if (!is_connected || publish_queue == nullptr) {
            ESP_LOGW(TAG, "Tentativa de enfileirar publicação ignorada (MQTT desconectado)");
            return;
        }
        MqttOutMsg item;
        strncpy(item.payload, message.c_str(), sizeof(item.payload) - 1);
        item.payload[sizeof(item.payload) - 1] = '\0';

        if (xQueueSend(publish_queue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "Fila de publicação MQTT cheia; descartando '%s'", item.payload);
        }
    }

    static void mqtt_publish_task(void* arg) {
        MqttOutMsg item;
        char topic[64];
        while (true) {
            if (xQueueReceive(publish_queue, &item, portMAX_DELAY) == pdTRUE) {
                if (mqtt_client != nullptr && is_connected) {
                    snprintf(topic, sizeof(topic), "CTR/%s", StorageManager::config.device_id);
                    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, item.payload, 0, 0, 0);
                    if (msg_id < 0) {
                        ESP_LOGE(TAG, "Falha ao publicar '%s' no tópico '%s'", item.payload, topic);
                    } else {
                        ESP_LOGI(TAG, "Publicado: Tópico='%s', Payload='%s'", topic, item.payload);
                    }
                    // Cadencia o envio para não atropelar o receptor da CentralHome
                    vTaskDelay(pdMS_TO_TICKS(PUBLISH_PACING_MS));
                }
            }
        }
    }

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
            snprintf(msg, sizeof(msg), "SEN:%u:%.32s:%d:%u:°C|%%",
                SENSOR_TYPE_TEMP_HUM,
                StorageManager::config.device_name,
                StorageManager::state.temperature,
                StorageManager::state.alarm_state);
            enqueue_publish(msg);

            if (ready_timer != nullptr) {
                esp_timer_stop(ready_timer);
                esp_timer_start_once(ready_timer, READY_PUBLISH_DELAY_US);
            }
        }
    }

    static void mqtt_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data) {
        esp_mqtt_event_handle_t event = static_cast<esp_mqtt_event_handle_t>(event_data);
        switch (event->event_id) {
            case MQTT_EVENT_CONNECTED:
                ESP_LOGI(TAG, "Conectado fisicamente ao Broker MQTT!");
                is_connected = true;
                if (publish_queue != nullptr) {
                    xQueueReset(publish_queue);
                }
                {
                    char topic[64];
                    snprintf(topic, sizeof(topic), "DSP/%s", StorageManager::config.device_id);
                    esp_mqtt_client_subscribe(mqtt_client, topic, 0);
                    enqueue_publish("REG");
                }
                break;
            case MQTT_EVENT_DISCONNECTED:
                ESP_LOGI(TAG, "Desconectado do Broker MQTT");
                is_connected = false;
                if (ready_timer != nullptr) {
                    esp_timer_stop(ready_timer);
                }
                if (publish_queue != nullptr) {
                    xQueueReset(publish_queue);
                }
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
                if (ready_timer != nullptr) {
                    esp_timer_stop(ready_timer);
                }
                if (publish_queue != nullptr) {
                    xQueueReset(publish_queue);
                }
                if (mqtt_client != nullptr) {
                    ESP_LOGW(TAG, "Rede STA perdida. Destruindo instância MQTT...");
                    esp_mqtt_client_stop(mqtt_client);
                    esp_mqtt_client_destroy(mqtt_client);
                    mqtt_client = nullptr;
                    is_connected = false;
                }
                break;

            case EventId::DEV_TEMPCHANGE:
                if (is_connected) {
                    int8_t temp = (event_data != nullptr) 
                        ? reinterpret_cast<const SensorTelemetry*>(event_data)->temperature 
                        : StorageManager::state.temperature;
                    char msg[16];
                    snprintf(msg, sizeof(msg), "STM:%d", temp);
                    enqueue_publish(msg);
                }
                break;

            case EventId::DEV_HUMCHANGE:
                if (is_connected) {
                    int8_t hum = (event_data != nullptr) 
                        ? reinterpret_cast<const SensorTelemetry*>(event_data)->humidity 
                        : StorageManager::state.humidity;
                    char msg[16];
                    snprintf(msg, sizeof(msg), "SHM:%d", hum);
                    enqueue_publish(msg);
                }
                break;

            case EventId::DEV_ALARMCHANGE:
                if (is_connected) {
                    uint8_t alarm = (event_data != nullptr) 
                        ? reinterpret_cast<const SensorTelemetry*>(event_data)->alarm 
                        : StorageManager::state.alarm_state;
                    char msg[16];
                    snprintf(msg, sizeof(msg), "SNA:%u", alarm);
                    enqueue_publish(msg);
                }
                break;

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
            .name = "mqtt_ready_timer"
        };
        esp_timer_create(&ready_timer_args, &ready_timer);

        EventBus::regHandler(EventDomain::NETWORK, on_system_event, nullptr);
        EventBus::regHandler(EventDomain::DEVICE, on_system_event, nullptr);
        EventBus::regHandler(EventDomain::HUE, on_system_event, nullptr);
        EventBus::post(EventDomain::READY, EventId::MQT_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}