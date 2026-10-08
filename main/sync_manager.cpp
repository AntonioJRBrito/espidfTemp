#include "sync_manager.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char* TAG = "SyncManager";

namespace SyncManager
{
    constexpr uint32_t BIT_NET = 1u << 0;
    // constexpr uint32_t BIT_DEV = 1u << 1;
    // constexpr uint32_t BIT_SOC = 1u << 2;
    // constexpr uint32_t BIT_WEB = 1u << 3;
    // constexpr uint32_t BIT_HUE = 1u << 4;
    // constexpr uint32_t BIT_MQT = 1u << 5;
    constexpr uint32_t BIT_STO = 1u << 6;
    // constexpr uint32_t BIT_OTA = 1u << 7;
    static constexpr uint32_t ALL_MASK =
        BIT_STO | BIT_NET;
        //  | BIT_DEV | BIT_SOC | BIT_WEB | BIT_HUE | BIT_MQT | BIT_STO | BIT_OTA;
    static uint32_t ready_mask = 0;
    static void onReady(void* domain, esp_event_base_t base, int32_t id, void* arg)
    {
        EventId eventId = static_cast<EventId>(id);
        ESP_LOGI(TAG, "Recebido evento base=%s id=%d", base ? (const char*)base : "(null)", (int)id);
        if (eventId == EventId::READY_ALL) return;
        if (
            eventId == EventId::NET_READY  ||
            // eventId == EventId::DEV_READY  ||
            // eventId == EventId::SOC_READY  ||
            // eventId == EventId::WEB_READY  ||
            // eventId == EventId::HUE_READY  ||
            // eventId == EventId::MQT_READY  ||
            eventId == EventId::STO_READY
            // || eventId == EventId::OTA_READY
           )
        {
            switch (eventId)
            {
                case EventId::NET_READY:  ready_mask |= BIT_NET; break;
                // case EventId::DEV_READY:  ready_mask |= BIT_DEV; break;
                // case EventId::SOC_READY:  ready_mask |= BIT_SOC; break;
                // case EventId::WEB_READY:  ready_mask |= BIT_WEB; break;
                // case EventId::HUE_READY:  ready_mask |= BIT_HUE; break;
                // case EventId::MQT_READY:  ready_mask |= BIT_MQT; break;
                case EventId::STO_READY:  ready_mask |= BIT_STO; break;
                // case EventId::OTA_READY:  ready_mask |= BIT_OTA; break;
                default:
                    return;
            }
            ESP_LOGI(TAG, "Mask=0x%08X", ready_mask);
        }
        if (ready_mask == ALL_MASK)
        {
            ESP_LOGI(TAG, "→ Todos os domínios prontos: publicando READY_ALL");
            // OtaManager::print_running_partition();
            EventBus::post(EventDomain::READY, EventId::READY_ALL);
            deinit();
        }
    }
    esp_err_t init()
    {
        EventBus::regHandler(EventDomain::READY, &onReady, nullptr);
        return ESP_OK;
    }
    esp_err_t deinit()
    {
        ESP_LOGW(TAG, "Encerrando SyncManager e removendo handlers...");
        EventBus::unregHandler(EventDomain::READY, &onReady);
        ESP_LOGI(TAG, "SyncManager fora da fila de evento");
        return ESP_OK;
    }
}