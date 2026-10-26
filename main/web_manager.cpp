#include "web_manager.hpp"

static const char* TAG = "WebManager";

// HTML
extern const uint8_t index_html_start[]              asm("_binary_index_html_start");
extern const uint8_t index_html_end[]                asm("_binary_index_html_end");

// CSS (Compactado GZIP)
extern const uint8_t bootstrap_min_css_gz_start[]   asm("_binary_bootstrap_min_css_gz_start");
extern const uint8_t bootstrap_min_css_gz_end[]     asm("_binary_bootstrap_min_css_gz_end");

// Imagens
extern const uint8_t favicon_ico_start[]             asm("_binary_favicon_ico_start");
extern const uint8_t favicon_ico_end[]               asm("_binary_favicon_ico_end");
extern const uint8_t logomarca_png_start[]           asm("_binary_logomarca_png_start");
extern const uint8_t logomarca_png_end[]             asm("_binary_logomarca_png_end");

// Alexa / UPnP XML
extern const uint8_t description_xml_start[]         asm("_binary_description_xml_start");
extern const uint8_t description_xml_end[]           asm("_binary_description_xml_end");

namespace WebManager {

    static httpd_handle_t server = nullptr;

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
    static const EmbeddedFile file_desc_xml    = { description_xml_start, description_xml_end, "application/xml" };

    static esp_err_t serve_embedded_file_handler(httpd_req_t* req) {
        const EmbeddedFile* file = static_cast<const EmbeddedFile*>(req->user_ctx);
        if (!file) {
            httpd_resp_send_404(req);
            return ESP_ERR_NOT_FOUND;
        }

        size_t file_size = file->end - file->start;
        httpd_resp_set_type(req, file->content_type);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");

        if (file->is_gzipped) {
            httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
        }

        httpd_resp_send(req, reinterpret_cast<const char*>(file->start), file_size);
        return ESP_OK;
    }

    static esp_err_t redirect_to_root_handler(httpd_req_t* req) {
        ESP_LOGI(TAG, "Redirecionando requisição (%s) para a raiz /", req->uri);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send(req, nullptr, 0);
        return ESP_OK;
    }

    static esp_err_t error_404_catch_all_handler(httpd_req_t* req, httpd_err_code_t error) {
        ESP_LOGW(TAG, "404 Not Found: %s. Acionando Captive Portal.", req->uri);
        return redirect_to_root_handler(req);
    }

    static esp_err_t nocontent_handler(httpd_req_t* req) {
        httpd_resp_set_status(req, "204 No Content");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send(req, nullptr, 0);
        return ESP_OK;
    }

    static void registerFileUri(const char* uri_str, const EmbeddedFile* file_ctx) {
        httpd_uri_t uri = {
            .uri      = uri_str,
            .method   = HTTP_GET,
            .handler  = serve_embedded_file_handler,
            .user_ctx = const_cast<EmbeddedFile*>(file_ctx)
        };
        esp_err_t ret = httpd_register_uri_handler(server, &uri);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao registrar URI '%s': %s", uri_str, esp_err_to_name(ret));
        }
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

        if (httpd_start(&server, &config) != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao iniciar servidor HTTP");
            return;
        }

        ESP_LOGI(TAG, "Servidor HTTP executando na porta %d", config.server_port);

        // HTML
        registerFileUri("/", &file_index);
        registerFileUri("/index.html", &file_index);

        // CSS
        registerFileUri("/css/bootstrap.min.css", &file_bootstrap);

        // Imagens
        registerFileUri("/img/favicon.ico", &file_favicon);
        registerFileUri("/img/logomarca.png", &file_logomarca);
        registerFileUri("/favicon.ico", &file_favicon);

        // HA / Alexa
        registerFileUri("/description.xml", &file_desc_xml);

        // Captive Portal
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

        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, error_404_catch_all_handler);

        // Notifica inicio do servidor repassando handle
        EventBus::post(EventDomain::WEB, EventId::WEB_STARTED, &server, sizeof(httpd_handle_t));
    }

    static void onNetworkEvent(void*, esp_event_base_t, int32_t id, void*) {
        if (static_cast<EventId>(id) == EventId::NET_IFOK) {
            ESP_LOGI(TAG, "NET_IFOK -> Iniciando servidor HTTP");
            startServer();
            EventBus::unregHandler(EventDomain::NETWORK, &onNetworkEvent);
        }
    }

    httpd_handle_t get_server_handle() {
        return server;
    }

    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando WebManager...");
        EventBus::regHandler(EventDomain::NETWORK, &onNetworkEvent, nullptr);
        EventBus::post(EventDomain::READY, EventId::WEB_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}