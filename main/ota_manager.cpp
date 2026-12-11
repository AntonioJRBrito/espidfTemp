#include "ota_manager.hpp"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_timer.h"
#include <atomic>

static const char* TAG = "OtaManager";

namespace OtaManager {
    static constexpr int OTA_CHUNK_SIZE = 4096;
    static constexpr int OTA_TIMEOUT_MS = 90000;
    static constexpr int LIST_BUFFER_SIZE = 4096;
    static constexpr size_t MAX_FILENAME_LEN = 64;
    static const char* FIRMWARE_BASE_URL = "https://ia.srv.br/firmware/tmp/";
    // Rollback: firmware novo precisa provar que funciona.
    static constexpr uint64_t VERIFY_NO_WIFI_US = 60ULL * 1000000ULL;      // sem Wi-Fi salvo: 1 min no ar
    static constexpr uint64_t VERIFY_WIFI_US    = 5ULL * 60ULL * 1000000ULL; // com Wi-Fi: obter IP em 5 min
    static std::atomic<bool> ota_busy{false};
    static std::atomic<bool> list_busy{false};
    static std::atomic<bool> pending_verify{false};
    static esp_timer_handle_t verify_timer = nullptr;
    struct OtaTaskParams {
        char filename[MAX_FILENAME_LEN + 1];
        int client_fd;
    };

    // Aceita só nomes simples terminados em .bin: letras, dígitos, '_', '-' e '.'.
    static bool isValidFirmwareName(const std::string& name) {
        if (name.size() < 5 || name.size() > MAX_FILENAME_LEN) return false;
        if (name.compare(name.size() - 4, 4, ".bin") != 0) return false;
        if (name.find("..") != std::string::npos || name[0] == '.' || name[0] == '-') return false;
        for (char c : name) {
            bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                      c == '_' || c == '-' || c == '.';
            if (!ok) return false;
        }
        return true;
    }
    static void sendVersion(int fd) {
        std::string msg = "FWVER\x1F";
        msg += esp_app_get_description()->version;
        SocketManager::sendToClient(fd, msg.c_str());
    }
    static std::vector<std::string> fetchFirmwareList() {
        std::vector<std::string> firmware_list;
        char* response_buffer = static_cast<char*>(malloc(LIST_BUFFER_SIZE));
        if (!response_buffer) {
            ESP_LOGE(TAG, "fetchFirmwareList: falha ao alocar buffer na RAM");
            return firmware_list;
        }
        std::string url = std::string(FIRMWARE_BASE_URL) + "version.vrs";
        esp_http_client_config_t config = {};
        config.url = url.c_str();
        config.timeout_ms = 10000;
        config.buffer_size = 1024;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.transport_type = HTTP_TRANSPORT_OVER_SSL;
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) {
            free(response_buffer);
            return firmware_list;
        }
        int total_read = 0;
        if (esp_http_client_open(client, 0) == ESP_OK) {
            esp_http_client_fetch_headers(client);
            int bytes_read = 0;
            while (total_read < LIST_BUFFER_SIZE - 1 &&
                   (bytes_read = esp_http_client_read(client, response_buffer + total_read, LIST_BUFFER_SIZE - total_read - 1)) > 0) {
                total_read += bytes_read;
            }
            esp_http_client_close(client);
        } else {
            ESP_LOGE(TAG, "FList: falha ao abrir conexão");
        }
        esp_http_client_cleanup(client);
        response_buffer[total_read > 0 ? total_read : 0] = '\0';
        const char* pos = response_buffer;
        while (*pos != '\0') {
            const char* line_end = strchr(pos, '\n');
            if (!line_end) line_end = pos + strlen(pos);
            std::string line(pos, line_end - pos);
            size_t start = line.find_first_not_of(" \t\r");
            size_t end = line.find_last_not_of(" \t\r");
            if (start != std::string::npos && line[start] != '#') {
                std::string name = line.substr(start, end - start + 1);
                if (isValidFirmwareName(name) &&
                    std::find(firmware_list.begin(), firmware_list.end(), name) == firmware_list.end()) {
                    firmware_list.push_back(name);
                }
            }
            if (*line_end == '\0') break;
            pos = line_end + 1;
        }
        free(response_buffer);
        return firmware_list;
    }
    static void ota_list_task(void* pvParameters) {
        int fd = static_cast<int>(reinterpret_cast<intptr_t>(pvParameters));
        sendVersion(fd);
        std::vector<std::string> firmware_list = fetchFirmwareList();
        std::string response = "FWLIST";
        for (const auto& filename : firmware_list) {
            response += '\x1F';
            response += filename;
        }
        ESP_LOGI(TAG, "Lista de firmwares: %u item(ns)", static_cast<unsigned>(firmware_list.size()));
        SocketManager::sendToClient(fd, response.c_str());
        list_busy = false;
        vTaskDelete(nullptr);
    }
    void listFirmwareAsync(int client_fd) {
        bool expected = false;
        if (!list_busy.compare_exchange_strong(expected, true)) return;
        // TLS precisa de pilha: 8 KB, como no download.
        if (xTaskCreate(ota_list_task, "ota_list", 8192, reinterpret_cast<void*>(static_cast<intptr_t>(client_fd)), 5, nullptr) != pdPASS) {
            list_busy = false;
        }
    }
    static void sendProgress(int client_fd, int percentage) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "progress%d", percentage);
        SocketManager::sendToClient(client_fd, buffer);
    }
    static int getFileSize(const std::string& url) {
        esp_http_client_config_t config = {};
        config.url = url.c_str();
        config.timeout_ms = OTA_TIMEOUT_MS;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.transport_type = HTTP_TRANSPORT_OVER_SSL;
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) return -1;
        esp_http_client_set_method(client, HTTP_METHOD_HEAD);
        int content_length = -1;
        if (esp_http_client_perform(client) == ESP_OK && esp_http_client_get_status_code(client) == 200) {
            content_length = static_cast<int>(esp_http_client_get_content_length(client));
        }
        esp_http_client_cleanup(client);
        return content_length;
    }
    // O início da imagem traz o esp_app_desc_t: tem de ser deste projeto e deste chip.
    static bool imageMatchesProject(const uint8_t* data, size_t len) {
        constexpr size_t desc_offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
        if (len < desc_offset + sizeof(esp_app_desc_t)) return false;
        esp_image_header_t header;
        memcpy(&header, data, sizeof(header));
        if (header.magic != ESP_IMAGE_HEADER_MAGIC || header.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
            ESP_LOGE(TAG, "Imagem recusada: cabeçalho inválido ou de outro chip");
            return false;
        }
        esp_app_desc_t desc;
        memcpy(&desc, data + desc_offset, sizeof(desc));
        const esp_app_desc_t* running = esp_app_get_description();
        if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD ||
            strncmp(desc.project_name, running->project_name, sizeof(desc.project_name)) != 0) {
            ESP_LOGE(TAG, "Imagem recusada: projeto '%.32s' (esperado '%s')", desc.project_name, running->project_name);
            return false;
        }
        ESP_LOGI(TAG, "Imagem aceita: %.32s versão %.32s", desc.project_name, desc.version);
        return true;
    }
    static bool performOtaDownload(const std::string& url, int client_fd) {
        const esp_partition_t* ota_partition = esp_ota_get_next_update_partition(nullptr);
        if (!ota_partition) return false;
        int total_size = getFileSize(url);
        if (total_size <= 0 || static_cast<uint32_t>(total_size) > ota_partition->size) {
            ESP_LOGE(TAG, "Tamanho do firmware inválido (%d)", total_size);
            return false;
        }
        esp_http_client_config_t config = {};
        config.url = url.c_str();
        config.timeout_ms = OTA_TIMEOUT_MS;
        config.buffer_size = 2048;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.transport_type = HTTP_TRANSPORT_OVER_SSL;
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) return false;
        uint8_t* chunk_buffer = static_cast<uint8_t*>(malloc(OTA_CHUNK_SIZE));
        esp_ota_handle_t ota_handle = 0;
        bool ota_started = false;
        bool ok = false;
        if (chunk_buffer && esp_http_client_open(client, 0) == ESP_OK) {
            esp_http_client_fetch_headers(client);
            int bytes_downloaded = 0;
            int last_progress = -1;
            int filled = 0;
            bool header_checked = false;
            ok = true;
            while (ok) {
                int bytes_read = esp_http_client_read(client, reinterpret_cast<char*>(chunk_buffer) + filled, OTA_CHUNK_SIZE - filled);
                if (bytes_read < 0) { ok = false; break; }
                filled += bytes_read;
                bool finished = (bytes_read == 0);
                // Acumula o primeiro bloco inteiro para validar o cabeçalho antes de gravar.
                if (!header_checked && !finished && filled < OTA_CHUNK_SIZE) continue;
                if (!header_checked) {
                    header_checked = true;
                    if (!imageMatchesProject(chunk_buffer, filled) ||
                        esp_ota_begin(ota_partition, total_size, &ota_handle) != ESP_OK) {
                        ok = false;
                        break;
                    }
                    ota_started = true;
                }
                if (filled > 0) {
                    if (esp_ota_write(ota_handle, chunk_buffer, filled) != ESP_OK) { ok = false; break; }
                    bytes_downloaded += filled;
                    filled = 0;
                    int progress = static_cast<int>((static_cast<int64_t>(bytes_downloaded) * 100) / total_size);
                    if (progress > 100) progress = 100;
                    if (progress != last_progress) {
                        sendProgress(client_fd, progress);
                        last_progress = progress;
                    }
                }
                if (finished) break;
            }
            if (ok && bytes_downloaded != total_size) {
                ESP_LOGE(TAG, "Download incompleto: %d de %d bytes", bytes_downloaded, total_size);
                ok = false;
            }
            esp_http_client_close(client);
        }
        if (ota_started) {
            if (ok) {
                ok = (esp_ota_end(ota_handle) == ESP_OK) && (esp_ota_set_boot_partition(ota_partition) == ESP_OK);
            } else {
                esp_ota_abort(ota_handle);
            }
        } else {
            ok = false;
        }
        free(chunk_buffer);
        esp_http_client_cleanup(client);
        return ok;
    }
    static void ota_download_task(void* pvParameters) {
        OtaTaskParams* params = static_cast<OtaTaskParams*>(pvParameters);
        ESP_LOGI(TAG, "downloadFirmware: iniciado para %s", params->filename);
        SocketManager::sendToClient(params->client_fd, "msgFirmwareIniciando atualização de firmware!");
        std::string url = std::string(FIRMWARE_BASE_URL) + params->filename;
        if (!performOtaDownload(url, params->client_fd)) {
            SocketManager::sendToClient(params->client_fd, "msgFirmwareErro na instalação!");
            ota_busy = false;
        } else {
            SocketManager::sendToClient(params->client_fd, "msgFirmwareInstalação concluída, reiniciando!");
            vTaskDelay(pdMS_TO_TICKS(2000));
            esp_restart();
        }
        delete params;
        vTaskDelete(nullptr);
    }
    void downloadFirmwareAsync(const std::string& filename, int client_fd) {
        if (!isValidFirmwareName(filename)) {
            SocketManager::sendToClient(client_fd, "msgFirmwareNome de firmware inválido.");
            return;
        }
        bool expected = false;
        if (!ota_busy.compare_exchange_strong(expected, true)) {
            SocketManager::sendToClient(client_fd, "msgFirmwareJá existe uma atualização em andamento.");
            return;
        }
        OtaTaskParams* params = new OtaTaskParams{};
        strncpy(params->filename, filename.c_str(), MAX_FILENAME_LEN);
        params->client_fd = client_fd;
        if (xTaskCreate(ota_download_task, "ota_download", 8192, params, 5, nullptr) != pdPASS) {
            delete params;
            ota_busy = false;
            SocketManager::sendToClient(client_fd, "msgFirmwareErro na instalação!");
        }
    }
    static void ota_factory_task(void* pvParameters) {
        int fd = static_cast<int>(reinterpret_cast<intptr_t>(pvParameters));
        ESP_LOGI(TAG, "Resetando para factory...");
        const esp_partition_t *factory = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
        if (!factory || esp_ota_set_boot_partition(factory) != ESP_OK) {
            ESP_LOGE(TAG, "Não foi possível selecionar a partição factory");
            SocketManager::sendToClient(fd, "sendFabricaERR");
            ota_busy = false;
            vTaskDelete(nullptr);
            return;
        }
        ESP_LOGI(TAG, "Iniciando sequência de restauração de variáveis para fábrica via EventBus...");
        EventBus::post(EventDomain::OTA, EventId::OTA_FACTORYRESET, nullptr, 0, portMAX_DELAY);
        vTaskDelete(nullptr);
    }
    void factoryAsync(int client_fd) {
        bool expected = false;
        if (!ota_busy.compare_exchange_strong(expected, true)) {
            SocketManager::sendToClient(client_fd, "sendFabricaERR");
            return;
        }
        if (xTaskCreate(ota_factory_task, "ota_factory", 4096, reinterpret_cast<void*>(static_cast<intptr_t>(client_fd)), 5, nullptr) != pdPASS) {
            ota_busy = false;
            SocketManager::sendToClient(client_fd, "sendFabricaERR");
        }
    }
    void print_running_partition() {
        const esp_partition_t *running = esp_ota_get_running_partition();
        if (running) {
            ESP_LOGI(TAG, "Partição ativa: %s (offset: 0x%08x) | firmware %s",
                     running->label, static_cast<unsigned>(running->address), esp_app_get_description()->version);
        } else {
            ESP_LOGE(TAG, "Falha ao obter partição ativa");
        }
    }
    static void mark_valid(const char* reason) {
        bool expected = true;
        if (!pending_verify.compare_exchange_strong(expected, false)) return;
        if (verify_timer) esp_timer_stop(verify_timer);
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "Firmware confirmado (%s). Rollback cancelado.", reason);
    }
    static void verify_timer_cb(void*) {
        if (!pending_verify) return;
        if (StorageManager::config.wifi_ssid[0] == '\0') {
            mark_valid("sem Wi-Fi configurado, estável por 1 minuto");
            return;
        }
        ESP_LOGE(TAG, "Firmware novo não obteve IP em 5 minutos. Voltando à versão anterior.");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
    static void start_verification() {
        esp_ota_img_states_t img_state;
        const esp_partition_t* running = esp_ota_get_running_partition();
        if (!running || esp_ota_get_state_partition(running, &img_state) != ESP_OK ||
            img_state != ESP_OTA_IMG_PENDING_VERIFY) {
            return;
        }
        pending_verify = true;
        const esp_timer_create_args_t args = {
            .callback = &verify_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ota_verify",
            .skip_unhandled_events = true
        };
        if (esp_timer_create(&args, &verify_timer) == ESP_OK) {
            bool has_wifi = StorageManager::config.wifi_ssid[0] != '\0';
            esp_timer_start_once(verify_timer, has_wifi ? VERIFY_WIFI_US : VERIFY_NO_WIFI_US);
        }
        ESP_LOGW(TAG, "Firmware em verificação: será confirmado ao obter IP.");
    }
    static void ota_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId event_id = static_cast<EventId>(id);
        if (event_id == EventId::SYS_READYALL) {
            start_verification();
        } else if (event_id == EventId::NET_STAGOTIP && pending_verify) {
            mark_valid("IP obtido");
        }
    }
    esp_err_t init() {
        EventBus::regHandler(EventDomain::READY, ota_event_handler, nullptr);
        EventBus::regHandler(EventDomain::NETWORK, ota_event_handler, nullptr);
        EventBus::post(EventDomain::READY, EventId::OTA_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}
