#include "web_manager.hpp"

static const char* TAG = "WebManager";

static const char* HUE_DESCRIPTION_XML_TEMPLATE = 
    "<?xml version=\"1.0\" ?>\r\n"
    "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\r\n"
    "  <specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
    "  <URLBase>http://%s/</URLBase>\r\n"
    "  <device>\r\n"
    "    <deviceType>urn:schemas-upnp-org:device:basic:1</deviceType>\r\n"
    "    <friendlyName>IA hue</friendlyName>\r\n"
    "    <manufacturer>Royal Philips Electronics</manufacturer>\r\n"
    "    <manufacturerURL>http://www.philips.com</manufacturerURL>\r\n"
    "    <modelDescription>Philips hue Personal Wireless Lighting</modelDescription>\r\n"
    "    <modelName>Philips hue bridge 2012</modelName>\r\n"
    "    <modelNumber>929000226503</modelNumber>\r\n"
    "    <modelURL>http://www.meethue.com</modelURL>\r\n"
    "    <serialNumber>%s</serialNumber>\r\n"
    "    <UDN>uuid:2f402f80-da50-11e1-9b23-%s</UDN>\r\n"
    "    <presentationURL>setup.html</presentationURL>\r\n"
    "  </device>\r\n"
    "</root>";

static const char* HUE_API_GET_LIGHTS_TEMPLATE = "{\"1\":{\"type\":\"On/off light\",\"name\":\"%s\",\"uniqueid\":\"00:%s:01:00\"}}";
static const char* HUE_API_GET_LIGHT_ID_TEMPLATE = "{\"type\":\"On/off light\",\"name\":\"%s\",\"uniqueid\":\"00:%s:01:00\",\"modelid\":\"HASS321\",\"manufacturer\":\"IA Solucoes\",\"productname\":\"E4\",\"state\":{\"on\":%s,\"mode\":\"homeautomation\",\"reachable\":true},\"capabilities\":{\"certified\":false,\"streaming\":{\"renderer\":true,\"proxy\":false}},\"swversion\":\"5.105.0.21169\"}";

extern const uint8_t index_html_start[]              asm("_binary_index_html_start");
extern const uint8_t index_html_end[]                asm("_binary_index_html_end");
extern const uint8_t bootstrap_min_css_gz_start[]    asm("_binary_bootstrap_min_css_gz_start");
extern const uint8_t bootstrap_min_css_gz_end[]      asm("_binary_bootstrap_min_css_gz_end");
extern const uint8_t favicon_ico_start[]             asm("_binary_favicon_ico_start");
extern const uint8_t favicon_ico_end[]               asm("_binary_favicon_ico_end");
extern const uint8_t logomarca_png_start[]           asm("_binary_logomarca_png_start");
extern const uint8_t logomarca_png_end[]             asm("_binary_logomarca_png_end");

namespace WebManager {
    static httpd_handle_t server = nullptr;
    // Nome validado (StorageManager::isValidDeviceName), mas escapado mesmo assim.
    static std::string jsonEscaped(const char* value) {
        std::string out;
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(value ? value : ""); *p; ++p) {
            if (*p == '"' || *p == '\\') { out.push_back('\\'); out.push_back(static_cast<char>(*p)); }
            else if (*p >= 0x20) out.push_back(static_cast<char>(*p));
        }
        return out;
    }
    static const char* deviceNameOrDefault() {
        const char* name = StorageManager::config.device_name;
        return (strlen(name) > 0) ? name : "Sensor";
    }
    static std::string uri_lights;
    static std::string uri_light_wildcard;

    struct EmbeddedFile {
        const uint8_t* start;
        const uint8_t* end;
        const char* content_type;
        bool is_gzipped = false;
    };

    static const EmbeddedFile file_index     = { index_html_start, index_html_end, "text/html" };
    static const EmbeddedFile file_bootstrap = { bootstrap_min_css_gz_start, bootstrap_min_css_gz_end, "text/css", true };
    static const EmbeddedFile file_favicon   = { favicon_ico_start, favicon_ico_end, "image/x-icon" };
    static const EmbeddedFile file_logomarca = { logomarca_png_start, logomarca_png_end, "image/png" };

    static esp_err_t serve_embedded_file_handler(httpd_req_t* req) {
        const EmbeddedFile* file = static_cast<const EmbeddedFile*>(req->user_ctx);
        if (!file) { httpd_resp_send_404(req); return ESP_ERR_NOT_FOUND; }
        size_t file_size = file->end - file->start;
        httpd_resp_set_type(req, file->content_type);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
        if (file->is_gzipped) { httpd_resp_set_hdr(req, "Content-Encoding", "gzip"); }
        // Arquivos estáticos: libera o socket logo, preservando vagas para o WebSocket.
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send(req, reinterpret_cast<const char*>(file->start), file_size);
        return ESP_OK;
    }

    static esp_err_t redirect_to_root_handler(httpd_req_t* req) {
        // Portal cativo só faz sentido para quem está no AP; pela LAN o endereço do AP não existe.
        if (!NetManager::isApSocket(httpd_req_to_sockfd(req))) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
            return ESP_OK;
        }
        char location[32];
        char ap_ip[16];
        NetManager::get_ap_ip(ap_ip, sizeof(ap_ip));
        snprintf(location, sizeof(location), "http://%s/", ap_ip);
        ESP_LOGD(TAG, "Redirecionando (%s) para a raiz (Captive Portal)", req->uri);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", location);
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send(req, nullptr, 0);
        return ESP_OK;
    }

    static esp_err_t nocontent_handler(httpd_req_t* req) {
        httpd_resp_set_status(req, "204 No Content");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send(req, nullptr, 0);
        return ESP_OK;
    }

    static void registerFileUri(const char* uri_str, const EmbeddedFile* file_ctx) {
        httpd_uri_t uri = {
            .uri = uri_str,
            .method = HTTP_GET,
            .handler = serve_embedded_file_handler,
            .user_ctx = const_cast<EmbeddedFile*>(file_ctx)
        };
        httpd_register_uri_handler(server, &uri);
    }

    static esp_err_t error_404_catch_all_handler(httpd_req_t* req, httpd_err_code_t error) {
        return redirect_to_root_handler(req);
    }

    static esp_err_t hue_description_handler(httpd_req_t* req) {
        const char* ip = StorageManager::current_ip;
        const char* id = StorageManager::config.device_id;
        char buffer[1024];
        snprintf(buffer, sizeof(buffer), HUE_DESCRIPTION_XML_TEMPLATE, ip, id, id);
        httpd_resp_set_type(req, "application/xml");
        httpd_resp_send(req, buffer, HTTPD_RESP_USE_STRLEN);
        ESP_LOGI(TAG, "Alexa: GET /description.xml (ID: %s)", id);
        return ESP_OK;
    }

    static esp_err_t create_user_handler(httpd_req_t* req) {
        std::string username = std::string(StorageManager::config.device_id);
        std::string response = "[{\"success\":{\"username\":\"" + username + "\"}}]";
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, response.c_str(), response.length());
        ESP_LOGI(TAG, "Alexa: POST /api -> Username gerado: %s", username.c_str());
        return ESP_OK;
    }

    static esp_err_t list_lights_handler(httpd_req_t* req) {
        const char* mac = StorageManager::config.device_mac;
        char response[512];
        snprintf(response, sizeof(response), HUE_API_GET_LIGHTS_TEMPLATE,
                 jsonEscaped(deviceNameOrDefault()).c_str(), mac);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
        ESP_LOGD(TAG, "Alexa: GET Lista de Dispositivos (%s)", req->uri);
        return ESP_OK;
    }

    static esp_err_t get_light_handler(httpd_req_t* req) {
        std::string uri(req->uri);
        size_t last_slash = uri.rfind('/');
        if (last_slash == std::string::npos) { httpd_resp_send_404(req); return ESP_OK; }

        int device_id = atoi(uri.substr(last_slash + 1).c_str());
        if (device_id != 1) { httpd_resp_send_404(req); return ESP_OK; }

        const char* mac = StorageManager::config.device_mac;
        bool alarm_active = (StorageManager::state.alarm_state == 1);

        char response[512];
        snprintf(response, sizeof(response), HUE_API_GET_LIGHT_ID_TEMPLATE,
                 jsonEscaped(deviceNameOrDefault()).c_str(), mac, alarm_active ? "true" : "false");

        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
        ESP_LOGD(TAG, "Alexa: Estado do alarme retornado (%s)", alarm_active ? "ON" : "OFF");
        return ESP_OK;
    }

    static esp_err_t set_light_handler(httpd_req_t* req) {
        // Sensor é somente leitura: drena o payload e devolve o estado real do alarme
        char buf[128] = {0};
        httpd_req_recv(req, buf, sizeof(buf) - 1);

        bool alarm_active = (StorageManager::state.alarm_state == 1);
        std::string response = std::string("[{\"success\":{\"/lights/1/state/on\":") + (alarm_active ? "true" : "false") + "}}]";

        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, response.c_str(), response.length());
        ESP_LOGI(TAG, "Alexa: PUT ignorado (sensor somente leitura). Mantido: %s", alarm_active ? "ON" : "OFF");
        return ESP_OK;
    }

    static void startServer() {
        if (server) return;
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = 80;
        config.max_uri_handlers = 24;
        // LWIP_MAX_SOCKETS=15: httpd usa 3 internos; DNS, SSDP(2), MQTT e OTA usam outros 5.
        config.max_open_sockets = 7;
        config.lru_purge_enable = true;
        config.backlog_conn = 4;
        config.recv_wait_timeout = 5;
        config.send_wait_timeout = 5;
        config.task_priority = tskIDLE_PRIORITY + 2;
        config.stack_size = 4096;
        config.uri_match_fn = httpd_uri_match_wildcard;

        if (httpd_start(&server, &config) != ESP_OK) { ESP_LOGE(TAG, "Falha ao iniciar servidor HTTP"); return; }
        ESP_LOGI(TAG, "Servidor HTTP executando na porta %d", config.server_port);

        registerFileUri("/", &file_index);
        registerFileUri("/index.html", &file_index);
        registerFileUri("/css/bootstrap.min.css", &file_bootstrap);
        registerFileUri("/img/favicon.ico", &file_favicon);
        registerFileUri("/img/logomarca.png", &file_logomarca);
        registerFileUri("/favicon.ico", &file_favicon);

        httpd_uri_t uri_gen204      = { .uri = "/generate_204", .method = HTTP_GET, .handler = redirect_to_root_handler, .user_ctx = nullptr };
        httpd_uri_t uri_hotspot     = { .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = redirect_to_root_handler, .user_ctx = nullptr };
        httpd_uri_t uri_ncsi        = { .uri = "/ncsi.txt", .method = HTTP_GET, .handler = redirect_to_root_handler, .user_ctx = nullptr };
        httpd_uri_t uri_connecttest = { .uri = "/connecttest.txt", .method = HTTP_GET, .handler = redirect_to_root_handler, .user_ctx = nullptr };
        httpd_uri_t uri_redirect    = { .uri = "/redirect", .method = HTTP_GET, .handler = redirect_to_root_handler, .user_ctx = nullptr };
        httpd_uri_t uri_crl         = { .uri = "/anynet_rootca_4.crl", .method = HTTP_GET, .handler = nocontent_handler, .user_ctx = nullptr };

        httpd_register_uri_handler(server, &uri_gen204);
        httpd_register_uri_handler(server, &uri_hotspot);
        httpd_register_uri_handler(server, &uri_ncsi);
        httpd_register_uri_handler(server, &uri_connecttest);
        httpd_register_uri_handler(server, &uri_redirect);
        httpd_register_uri_handler(server, &uri_crl);

        std::string username = std::string(StorageManager::config.device_id);
        uri_lights = "/api/" + username + "/lights";
        uri_light_wildcard = "/api/" + username + "/lights/*";

        httpd_uri_t uri_desc         = { .uri = "/description.xml", .method = HTTP_GET, .handler = hue_description_handler, .user_ctx = nullptr };
        httpd_uri_t uri_api_post     = { .uri = "/api", .method = HTTP_POST, .handler = create_user_handler, .user_ctx = nullptr };
        httpd_uri_t uri_api_lights   = { .uri = uri_lights.c_str(), .method = HTTP_GET, .handler = list_lights_handler, .user_ctx = nullptr };
        httpd_uri_t uri_api_getlight = { .uri = uri_light_wildcard.c_str(), .method = HTTP_GET, .handler = get_light_handler, .user_ctx = nullptr };
        httpd_uri_t uri_api_setlight = { .uri = uri_light_wildcard.c_str(), .method = HTTP_PUT, .handler = set_light_handler, .user_ctx = nullptr };

        httpd_register_uri_handler(server, &uri_desc);
        httpd_register_uri_handler(server, &uri_api_post);
        httpd_register_uri_handler(server, &uri_api_lights);
        httpd_register_uri_handler(server, &uri_api_getlight);
        httpd_register_uri_handler(server, &uri_api_setlight);

        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, error_404_catch_all_handler);
        EventBus::post(EventDomain::WEB, EventId::WEB_STARTED, &server, sizeof(httpd_handle_t));
    }

    static void onNetworkEvent(void*, esp_event_base_t, int32_t id, void*) {
        if (static_cast<EventId>(id) == EventId::NET_IFOK) {
            ESP_LOGI(TAG, "NET_IFOK -> Iniciando servidor HTTP");
            startServer();
            EventBus::unregHandler(EventDomain::NETWORK, &onNetworkEvent);
        }
    }

    httpd_handle_t get_server_handle() { return server; }

    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando WebManager...");
        EventBus::regHandler(EventDomain::NETWORK, &onNetworkEvent, nullptr);
        EventBus::post(EventDomain::READY, EventId::WEB_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}