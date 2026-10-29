#include "ota_manager.hpp"

static const char* TAG = "OtaManager";

namespace OtaManager {
    // Reduzido para caber perfeitamente na RAM interna do ESP32-C3
    #define OTA_CHUNK_SIZE 4096 
    #define OTA_TIMEOUT_MS 90000
    #define OTA_BUFFER_SIZE 4096
    
    std::string frmVersion = "sendFrmAtual(Versão Atual do Firmware: v1_0_000)";
    
    struct OtaTaskParams {
        std::string filename;
        int client_fd;
    };

    // ==============================================================================
    // 1. LISTAGEM DE FIRMWARES
    // ==============================================================================
    static std::vector<std::string> fetchFirmwareList() {
        std::vector<std::string> firmware_list;
        
        char* response_buffer = (char*)malloc(OTA_BUFFER_SIZE);
        if (!response_buffer) {
            ESP_LOGE(TAG, "fetchFirmwareList: falha ao alocar buffer na RAM");
            return firmware_list;
        }

        esp_http_client_config_t config = {};
        config.url = "https://ia.srv.br/firmware/dof/version.vrs";
        config.timeout_ms = 10000;
        config.buffer_size = 1024;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.transport_type = HTTP_TRANSPORT_OVER_SSL;
        
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) {
            ESP_LOGE(TAG, "fetchFirmwareList: falha ao inicializar cliente HTTP");
            free(response_buffer);
            return firmware_list;
        }
        
        esp_err_t ret = esp_http_client_open(client, 0);
        if(ret != ESP_OK) {
            ESP_LOGE(TAG, "FList: falhou - %s", esp_err_to_name(ret));
            esp_http_client_cleanup(client);
            free(response_buffer);
            return firmware_list;
        }
        
        int content_length = esp_http_client_fetch_headers(client);
        if (content_length > OTA_BUFFER_SIZE) {
            ESP_LOGW(TAG, "FList: content_length (%d) maior que buffer. Pode ser truncado.", content_length);
        }
        
        int total_read = 0;
        int bytes_read = 0;
        // Lê em chunks para evitar overruns
        while((bytes_read = esp_http_client_read(client, response_buffer + total_read, OTA_BUFFER_SIZE - total_read - 1)) > 0) {
            total_read += bytes_read;
        }
        
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        
        if(total_read <= 0) {
            ESP_LOGE(TAG, "FList: nenhum dado recebido");
            free(response_buffer);
            return firmware_list;
        }
        
        response_buffer[total_read] = '\0';
        ESP_LOGI(TAG, "FList: resposta recebida (%d bytes)", total_read);
        
        const char* pos = response_buffer;
        while (*pos != '\0') {
            const char* line_end = strchr(pos, '\n');
            if (!line_end) { line_end = response_buffer + total_read; }
            
            const char* actual_end = line_end;
            if (actual_end > pos && *(actual_end - 1) == '\r') { actual_end--; }
            
            size_t line_len = actual_end - pos;
            if (line_len > 0 && *pos != '#') {
                std::string filename(pos, line_len);
                if (filename.length() >= 4 && filename.substr(filename.length() - 4) == ".bin") {
                    size_t start = filename.find_first_not_of(" \t");
                    size_t end = filename.find_last_not_of(" \t");
                    if (start != std::string::npos && end != std::string::npos) {
                        std::string clean_filename = filename.substr(start, end - start + 1);
                        if (std::find(firmware_list.begin(), firmware_list.end(), clean_filename) == firmware_list.end()) {
                            firmware_list.push_back(clean_filename);
                            ESP_LOGI(TAG, "Encontrado: %s", clean_filename.c_str());
                        }
                    }
                }
            }
            if (*line_end == '\0') break;
            pos = line_end + 1;
        }
        free(response_buffer);
        return firmware_list;
    }

    static void ota_list_task(void* pvParameters) {
        int fd = (int)(intptr_t)pvParameters;
        ESP_LOGI(TAG, "handleFrmCommand (Async): iniciado para fd=%d", fd);
        
        SocketManager::sendToClient(fd, frmVersion.c_str());
        std::vector<std::string> firmware_list = fetchFirmwareList();
        std::string response;
        
        if (firmware_list.empty()) {
            response = "msgFirmware: Não existem firmwares disponíveis";
            ESP_LOGW(TAG, "handleFrmCommand: lista vazia");
        } else {
            response = "firmware";
            for (const auto& filename : firmware_list) {
                response += "<a href=\"#\" class=\"ota-link\" data-filename=\"";
                response += filename;
                response += "\">";
                response += filename;
                response += "</a><br>\n";
            }
            ESP_LOGI(TAG, "handleFrmCommand: %zu firmwares montados", firmware_list.size());
        }
        
        SocketManager::sendToClient(fd, response.c_str());
        vTaskDelete(nullptr);
    }

    void listFirmwareAsync(int client_fd) {
        xTaskCreate(ota_list_task, "ota_list", 4096, (void*)(intptr_t)client_fd, 5, nullptr);
    }

    // ==============================================================================
    // 2. DOWNLOAD E INSTALAÇÃO
    // ==============================================================================
    static int calculateProgress(int bytes_downloaded, int total_bytes) {
        if (total_bytes <= 0) return 0;
        return (bytes_downloaded * 100) / total_bytes;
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
        
        // Adicione estas linhas para o getFileSize também aceitar HTTPS:
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.transport_type = HTTP_TRANSPORT_OVER_SSL;

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) return -1;
        
        esp_http_client_set_method(client, HTTP_METHOD_HEAD);
        esp_err_t ret = esp_http_client_perform(client);
        int content_length = -1;
        if (ret == ESP_OK) { 
            content_length = esp_http_client_get_content_length(client); 
        } else {
            ESP_LOGE(TAG, "getFileSize: falha no perform - %s", esp_err_to_name(ret));
        }
        esp_http_client_cleanup(client);
        return content_length;
    }

    static bool performOtaDownload(const std::string& url, int client_fd) {
        ESP_LOGI(TAG, "performOtaDownload: iniciado para %s", url.c_str());
        int total_size = getFileSize(url);
        if (total_size <= 0) {
            ESP_LOGE(TAG, "performOtaDownload: falha ao obter tamanho do arquivo (verifique se o URL/nome existe)");
            return false;
        }
        
        esp_http_client_config_t config = {};
        config.url = url.c_str();
        config.timeout_ms = OTA_TIMEOUT_MS;
        config.buffer_size = 2048; 
        config.crt_bundle_attach = esp_crt_bundle_attach; // Essencial para HTTPS
        config.transport_type = HTTP_TRANSPORT_OVER_SSL;  // Força SSL
        
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) return false;
        
        esp_err_t ret = esp_http_client_open(client, 0);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "performOtaDownload: falha ao abrir conexão - %s", esp_err_to_name(ret));
            esp_http_client_cleanup(client);
            return false;
        }
        
        esp_http_client_fetch_headers(client);
        
        uint8_t* chunk_buffer = (uint8_t*)malloc(OTA_CHUNK_SIZE);
        if (!chunk_buffer) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        
        esp_ota_handle_t ota_handle = 0;
        const esp_partition_t* ota_partition = esp_ota_get_next_update_partition(nullptr);
        if (!ota_partition) {
            free(chunk_buffer);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        
        ret = esp_ota_begin(ota_partition, OTA_SIZE_UNKNOWN, &ota_handle);
        if (ret != ESP_OK) {
            free(chunk_buffer);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        
        int bytes_downloaded = 0;
        int last_progress = -1;
        
        while (true) {
            int bytes_read = esp_http_client_read(client, (char*)chunk_buffer, OTA_CHUNK_SIZE);
            if (bytes_read < 0) {
                esp_ota_abort(ota_handle);
                free(chunk_buffer);
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return false;
            }
            if (bytes_read == 0) break;
            
            ret = esp_ota_write(ota_handle, chunk_buffer, bytes_read);
            if (ret != ESP_OK) {
                esp_ota_abort(ota_handle);
                free(chunk_buffer);
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return false;
            }
            
            bytes_downloaded += bytes_read;
            int progress = calculateProgress(bytes_downloaded, total_size);
            if (progress != last_progress) {
                sendProgress(client_fd, progress);
                last_progress = progress;
            }
        }
        
        ret = esp_ota_end(ota_handle);
        if (ret != ESP_OK) {
            free(chunk_buffer);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        
        ret = esp_ota_set_boot_partition(ota_partition);
        free(chunk_buffer);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        
        return (ret == ESP_OK);
    }

    static void ota_download_task(void* pvParameters) {
        OtaTaskParams* params = static_cast<OtaTaskParams*>(pvParameters);
        
        ESP_LOGI(TAG, "downloadFirmware: iniciado para %s", params->filename.c_str());
        SocketManager::sendToClient(params->client_fd, "msgFirmwareIniciando atualização de firmware!");
        
        // Corrigido para HTTPS e domínio principal
        std::string url = "https://ia.srv.br/firmware/dof/" + params->filename;
        
        if (!performOtaDownload(url, params->client_fd)) {
            SocketManager::sendToClient(params->client_fd, "msgFirmwareErro na instalação!");
        } else {
            SocketManager::sendToClient(params->client_fd, "msgFirmwareInstalação concluída, reiniciando!");
            vTaskDelay(pdMS_TO_TICKS(2000));
            esp_restart();
        }

        delete params;
        vTaskDelete(nullptr);
    }

    void downloadFirmwareAsync(const std::string& filename, int client_fd) {
        OtaTaskParams* params = new OtaTaskParams{filename, client_fd};
        xTaskCreate(ota_download_task, "ota_download", 8192, params, 5, nullptr);
    }

    // ==============================================================================
    // 3. RESET DE FÁBRICA
    // ==============================================================================
    static void ota_factory_task(void* pvParameters) {
        ESP_LOGI(TAG, "Resetando para factory...");
        const esp_partition_t *factory = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
        if (!factory) {
            ESP_LOGE(TAG, "Partição factory não encontrada");
            vTaskDelete(nullptr);
            return;
        }
        esp_err_t err = esp_ota_set_boot_partition(factory);
        if(err == ESP_OK) {
            ESP_LOGI(TAG, "factory redirecionado");
        } else {
            ESP_LOGW(TAG, "factory não redirecionado");
        }
        
        ESP_LOGI(TAG, "Iniciando sequência de restauração de variáveis para fábrica via EventBus...");
        EventBus::post(EventDomain::OTA, EventId::OTA_FACTORYRESET, nullptr, 0, portMAX_DELAY);
        
        vTaskDelete(nullptr);
    }

    void factoryAsync(int client_fd){
        xTaskCreate(ota_factory_task, "ota_factory", 4096, (void*)(intptr_t)client_fd, 5, nullptr);
    }

    // ==============================================================================
    // INICIALIZAÇÃO E UTILITÁRIOS
    // ==============================================================================
    void print_running_partition() {
        const esp_partition_t *running = esp_ota_get_running_partition();
        if (running) {
            ESP_LOGI(TAG, "Partição ativa: %s (tipo: %d, subtipo: %d, offset: 0x%08x, tamanho: %u bytes)",
                    running->label, running->type, running->subtype,
                    (unsigned int)running->address, (unsigned int)running->size);
        } else {
            ESP_LOGE(TAG, "Falha ao obter partição ativa");
        }
    }

    static void ota_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId event_id = static_cast<EventId>(id);
        if (event_id == EventId::SYS_READYALL) {
            print_running_partition();
        }
    }

    esp_err_t init(){
        EventBus::regHandler(EventDomain::READY, ota_event_handler, nullptr);
        EventBus::post(EventDomain::READY, EventId::OTA_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}