#include "web_manager.hpp"

static const char* TAG = "WebManager";
static const char* HUE_DESCRIPTION_XML_TEMPLATE = 
    "<?xml version=\"1.0\" ?>\r\n"
    "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\r\n"
    "  <specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
    "  <URLBase>http://%s/</URLBase>\r\n"                   //IP
    "  <device>\r\n"
    "    <deviceType>urn:schemas-upnp-org:device:basic:1</deviceType>\r\n"
    "    <friendlyName>IA hue</friendlyName>\r\n"
    "    <manufacturer>Royal Philips Electronics</manufacturer>\r\n"
    "    <manufacturerURL>http://www.philips.com</manufacturerURL>\r\n"
    "    <modelDescription>Philips hue Personal Wireless Lighting</modelDescription>\r\n"
    "    <modelName>Philips hue bridge 2012</modelName>\r\n"
    "    <modelNumber>929000226503</modelNumber>\r\n"
    "    <modelURL>http://www.meethue.com</modelURL>\r\n"
    "    <serialNumber>%s</serialNumber>\r\n"               // ID
    "    <UDN>uuid:2f402f80-da50-11e1-9b23-%s</UDN>\r\n"    // ID
    "    <presentationURL>setup.html</presentationURL>\r\n"
    "  </device>\r\n"
    "</root>";
static const char* HUE_API_GET_LIGHTS_TEMPLATE = "{\"1\":{\"type\":\"On/off light\",\"name\":\"%s\",\"uniqueid\":\"00:%s:01:00\"}}";  // NAME MAC
static const char* HUE_API_GET_LIGHT_ID_TEMPLATE = "{\"type\":\"On/off light\",\"name\":\"%s\",\"uniqueid\":\"00:%s:01:00\",\"modelid\":\"HASS321\",\"manufacturer\":\"IA Solucoes\",\"productname\":\"E4\",\"state\":{\"on\":%s,\"mode\":\"homeautomation\",\"reachable\":true},\"capabilities\":{\"certified\":false,\"streaming\":{\"renderer\":true,\"proxy\":false}},\"swversion\":\"5.105.0.21169\"}";
static const char* HUE_API_GET_DIMMER_ID_TEMPLATE = "{\"type\":\"On/off light\",\"name\":\"%s\",\"uniqueid\":\"00:%s:01:00\",\"modelid\":\"HASS321\",\"manufacturer\":\"IA Solucoes\",\"productname\":\"E4\",\"state\":{\"on\":%s,\"bri\":%d,\"mode\":\"homeautomation\",\"reachable\":true},\"capabilities\":{\"certified\":false,\"streaming\":{\"renderer\":true,\"proxy\":false}},\"swversion\":\"5.105.0.21169\"}";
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
    static std::string uri_lights;
    static std::string uri_light_wildcard;
    struct EmbeddedFile {
        const uint8_t* start;
        const uint8_t* end;
        const char* content_type;
        bool is_gzipped = false;
    };
    static const EmbeddedFile file_index       = { index_html_start, index_html_end, "text/html" };
    static const EmbeddedFile file_bootstrap   = { bootstrap_min_css_gz_start, bootstrap_min_css_gz_end, "text/css", true };
    static const EmbeddedFile file_favicon     = { favicon_ico_start, favicon_ico_end, "image/x-icon" };
    static const EmbeddedFile file_logomarca   = { logomarca_png_start, logomarca_png_end, "image/png" };
    static esp_err_t serve_embedded_file_handler(httpd_req_t* req) {
        const EmbeddedFile* file = static_cast<const EmbeddedFile*>(req->user_ctx);
        if (!file) { httpd_resp_send_404(req); return ESP_ERR_NOT_FOUND; }
        size_t file_size = file->end - file->start;
        httpd_resp_set_type(req, file->content_type);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
        if (file->is_gzipped) { httpd_resp_set_hdr(req, "Content-Encoding", "gzip"); }
        httpd_resp_send(req, reinterpret_cast<const char*>(file->start), file_size);
        return ESP_OK;
    }
    static esp_err_t redirect_to_root_handler(httpd_req_t* req) {
        ESP_LOGI(TAG, "Redirecionando (%s) para a raiz (Captive Portal)", req->uri);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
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
        httpd_uri_t uri = { .uri = uri_str, .method = HTTP_GET, .handler = serve_embedded_file_handler, .user_ctx = const_cast<EmbeddedFile*>(file_ctx) };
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
        const char* name = StorageManager::config.device_name;
        const char* mac = StorageManager::config.device_mac;
        char response[512];
        snprintf(response, sizeof(response), HUE_API_GET_LIGHTS_TEMPLATE,
                 (strlen(name) > 0) ? name : "Interruptor", mac);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
        ESP_LOGI(TAG, "Alexa: GET Lista de Luzes (%s)", req->uri);
        return ESP_OK;
    }
    static esp_err_t get_light_handler(httpd_req_t* req) {
        std::string uri(req->uri);
        size_t last_slash = uri.rfind('/');
        if(last_slash == std::string::npos) { httpd_resp_send_404(req); return ESP_OK; }
        std::string device_id_str = uri.substr(last_slash + 1);
        int device_id = atoi(device_id_str.c_str());
        if(device_id != 1) { httpd_resp_send_404(req); return ESP_OK; }
        const char* name = StorageManager::config.device_name;
        const char* mac = StorageManager::config.device_mac;
        bool is_on = StorageManager::state.relay_state;
        const int dimmer_brightness = (StorageManager::config.timer_time_sec * 254 + 50) / 100;
        char response[512];
        if(StorageManager::config.dev_type == DeviceType::DIMMER) {
            snprintf(response, sizeof(response), HUE_API_GET_DIMMER_ID_TEMPLATE,
                     (strlen(name) > 0) ? name : "Interruptor", mac, is_on ? "true" : "false", dimmer_brightness);
        } else {
            snprintf(response, sizeof(response), HUE_API_GET_LIGHT_ID_TEMPLATE,
                     (strlen(name) > 0) ? name : "Interruptor", mac, is_on ? "true" : "false");
        }
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
        ESP_LOGI(TAG, "Alexa: Estado do device %d retornado", device_id);
        return ESP_OK;
    }
    static esp_err_t set_light_handler(httpd_req_t* req) {
        std::string uri(req->uri);
        if(uri.find("/state") == std::string::npos) { httpd_resp_send_404(req); return ESP_OK; }
        size_t last_slash = uri.rfind('/');
        if(last_slash == std::string::npos || uri.substr(last_slash) != "/state") { httpd_resp_send_404(req); return ESP_OK; }
        size_t second_last_slash = uri.rfind('/', last_slash - 1);
        if(second_last_slash == std::string::npos) { httpd_resp_send_404(req); return ESP_OK; }
        std::string device_id_str = uri.substr(second_last_slash + 1, last_slash - second_last_slash - 1);
        int device_id = atoi(device_id_str.c_str());
        if (device_id != 1) { httpd_resp_send_404(req); return ESP_OK; }
        char buf[128] = {0};
        int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
        if (ret <= 0) { httpd_resp_send_404(req); return ESP_FAIL; }
        bool new_state_val = false, state_found = false;
        if (strstr(buf, "\"on\":true") || strstr(buf, "\"on\": true")) { new_state_val = true; state_found = true; } 
        else if (strstr(buf, "\"on\":false") || strstr(buf, "\"on\": false")) { new_state_val = false; state_found = true; }
        if (state_found) {
            bool state_payload = new_state_val;
            EventBus::post(EventDomain::WEB, EventId::WEB_RELAYNEEDCHANGE, &state_payload, sizeof(bool), portMAX_DELAY);
            std::string response = "[{\"success\": {\"/lights/" + device_id_str + "/state/on\": " + (new_state_val ? "true" : "false") + "}}]";
            httpd_resp_set_type(req, "application/json");
            httpd_resp_send(req, response.c_str(), response.length());
            ESP_LOGI(TAG, "Alexa: Device %d alterado para %s", device_id, new_state_val ? "ON" : "OFF");
            if (StorageManager::config.dev_type == DeviceType::DIMMER && strstr(buf, "bri")) {
                int new_brightness = 0;
                const char* bri_ptr = strstr(buf, "\"bri\":");
                if (bri_ptr) { sscanf(bri_ptr, "\"bri\":%d", &new_brightness); }
                if (new_brightness < 0) new_brightness = 0;
                if (new_brightness > 254) new_brightness = 254;
                new_brightness = (new_brightness * 100 + 127) / 254;
                EventBus::post(EventDomain::WEB, EventId::WEB_DIMMERNEEDCHANGE, &new_brightness, sizeof(int), portMAX_DELAY);
                ESP_LOGI(TAG, "Alexa: Device %d brilho alterado para %d", device_id, new_brightness);
            }
        } else {
            httpd_resp_send(req, "[{\"success\":{\"/lights/1/state/on\":true}}]", HTTPD_RESP_USE_STRLEN);
        }
        return ESP_OK;
    }
    static void startServer() {
        if (server) return;
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = 80;
        config.max_uri_handlers = 24;
        config.max_open_sockets = 4;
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
        httpd_uri_t uri_desc         = { .uri = "/description.xml", .method = HTTP_GET, .handler = hue_description_handler, .user_ctx = nullptr};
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