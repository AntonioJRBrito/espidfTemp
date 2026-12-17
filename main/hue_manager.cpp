#include "hue_manager.hpp"
#include "esp_random.h"
#include "lwip/etharp.h"
#include "lwip/ip4.h"

static const char* TAG = "HueManager";
namespace HueManager {
    // As tasks SSDP vivem o tempo todo; a rede só liga/desliga a atividade delas.
    // Assim não há corrida entre uma task terminando e outra sendo criada.
    static std::atomic<bool> ssdp_active(false);
    static TaskHandle_t announcer_task_handle = nullptr;
    static TaskHandle_t listener_task_handle  = nullptr;
    static const char* SSDP_NOTIFY_TEMPLATE =
        "NOTIFY * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "CACHE-CONTROL: max-age=1800\r\n"
        "LOCATION: http://%s:80/description.xml\r\n"
        "NT: upnp:rootdevice\r\n"
        "NTS: ssdp:alive\r\n"
        "SERVER: Linux/3.14 UPnP/1.0 IpBridge/1.24\r\n"
        "USN:%s::upnp:rootdevice\r\n"
        "MAN: TRUEIADSP\r\n"
        "\r\n";
    static const char* SSDP_MSEARCH_TEMPLATE =
        "HTTP/1.1 200 OK\r\n"
        "EXT:\r\n"
        "CACHE-CONTROL: max-age=100\r\n"
        "LOCATION: http://%s:80/description.xml\r\n"
        "SERVER: FreeRTOS/6.0.5, UPnP/1.0, IpBridge/1.17.0\r\n"
        "hue-bridgeid: %s\r\n"
        "ST: urn:schemas-upnp-org:device:basic:1\r\n"
        "USN: uuid:2f402f80-da50-11e1-9b23-%s::upnp:rootdevice\r\n"
        "\r\n";

    static void close_socket(int& sock) {
        if (sock >= 0) {
            shutdown(sock, SHUT_RDWR);
            close(sock);
            sock = -1;
        }
    }
    static void ssdp_announce_task(void* pvParameters) {
        int sock = -1;
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = inet_addr(SSDP_ADDR);
        addr.sin_port = htons(SSDP_PORT);
        char buffer[512];
        while (true) {
            if (!ssdp_active) {
                close_socket(sock);
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            if (sock < 0) {
                sock = socket(AF_INET, SOCK_DGRAM, 0);
                if (sock < 0) {
                    ESP_LOGE(TAG, "Falha ao criar announcer socket");
                    vTaskDelay(pdMS_TO_TICKS(5000));
                    continue;
                }
                int reuse = 1;
                setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
                uint8_t ttl = 2;
                setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
                ESP_LOGI(TAG, "SSDP announcer ativo");
            }
            int len = snprintf(buffer, sizeof(buffer), SSDP_NOTIFY_TEMPLATE,
                               StorageManager::current_ip, StorageManager::config.device_id);
            if (len > 0) {
                sendto(sock, buffer, len, 0, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
            }
            for (int i = 0; i < 30 && ssdp_active; ++i) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
    }
    static bool is_upper_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'); }
    // Extrai o ID (12 hex = MAC STA) que a CentralHome publica em "hue-bridgeid:" ou no USN.
    static bool extract_central_id(const char* packet, char (&out)[13]) {
        const char* p = strstr(packet, "hue-bridgeid:");
        if (p) {
            p += strlen("hue-bridgeid:");
            while (*p == ' ') ++p;
        } else {
            const char* usn = strstr(packet, "USN:");
            const char* sep = usn ? strstr(usn, "::") : nullptr;
            const char* eol = usn ? strstr(usn, "\r\n") : nullptr;
            if (!sep || (eol && sep > eol) || sep - usn < 4 + 12) return false;
            p = sep - 12;
        }
        for (int i = 0; i < 12; ++i) {
            if (!is_upper_hex(p[i])) return false;
            out[i] = p[i];
        }
        out[12] = '\0';
        return true;
    }
    struct ArpQuery {
        ip4_addr_t ip;
        uint8_t mac[6];
        bool found;
        bool request;   // Sem entrada: pede a resolução ARP (etharp_query)
    };
    static esp_err_t arp_lookup_cb(void* ctx) {
        ArpQuery* q = static_cast<ArpQuery*>(ctx);
        for (size_t i = 0; i < ARP_TABLE_SIZE; ++i) {
            ip4_addr_t* ip = nullptr;
            struct netif* nif = nullptr;
            struct eth_addr* eth = nullptr;
            if (etharp_get_entry(i, &ip, &nif, &eth) && ip && ip4_addr_eq(ip, &q->ip)) {
                memcpy(q->mac, eth->addr, sizeof(q->mac));
                q->found = true;
                break;
            }
        }
        if (!q->found && q->request) {
            // Pede o ARP direto pela interface que alcança o IP. O datagrama vazio que era
            // usado antes podia não sair (lwIP), e um anúncio multicast recebido não cria
            // entrada ARP: sem isso a central nunca era aceita.
            struct netif* out = ip4_route(&q->ip);
            if (out) etharp_query(out, &q->ip, nullptr);
        }
        return ESP_OK;
    }
    // Confere na tabela ARP se o IP que anunciou pertence mesmo ao MAC do ID anunciado.
    // Forjar isso exige envenenar o ARP da rede, não basta mandar um pacote UDP.
    static bool mac_matches_id(int sock, const struct sockaddr_in& src, const char* id) {
        ArpQuery q{};
        q.ip.addr = src.sin_addr.s_addr;
        for (int attempt = 0; attempt < 10; ++attempt) {
            q.found = false;
            q.request = (attempt % 3 == 0);   // Repete o pedido ARP a cada ~600 ms
            esp_netif_tcpip_exec(arp_lookup_cb, &q);
            if (q.found) break;
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        if (!q.found) {
            ESP_LOGW(TAG, "Sem resposta ARP de %s em 2 s; anúncio ignorado (tenta no próximo)", inet_ntoa(src.sin_addr));
            return false;
        }
        char mac_hex[13];
        snprintf(mac_hex, sizeof(mac_hex), "%02X%02X%02X%02X%02X%02X",
                 q.mac[0], q.mac[1], q.mac[2], q.mac[3], q.mac[4], q.mac[5]);
        if (strcmp(mac_hex, id) != 0) {
            ESP_LOGW(TAG, "Anúncio de central recusado: ID %s mas MAC %s", id, mac_hex);
            return false;
        }
        return true;
    }
    static void handle_central_announce(int sock, const char* packet, const struct sockaddr_in& src) {
        char ip_detectado[16];
        snprintf(ip_detectado, sizeof(ip_detectado), "%s", inet_ntoa(src.sin_addr));
        if (strcmp(StorageManager::central_ip, ip_detectado) == 0) return;  // Nada mudou.
        char central_id[13];
        if (!extract_central_id(packet, central_id)) {
            ESP_LOGW(TAG, "Anúncio TRUEIACTR sem ID válido de %s; ignorado", ip_detectado);
            return;
        }
        const char* paired = StorageManager::config.central_id;
        if (paired[0] != '\0' && strcmp(paired, central_id) != 0) {
            ESP_LOGD(TAG, "Anúncio de outra central (%s); pareada com %s", central_id, paired);
            return;
        }
        if (!mac_matches_id(sock, src, central_id)) return;
        if (paired[0] == '\0') {
            ESP_LOGI(TAG, "Pareando com a CentralHome %s", central_id);
            StorageManager::setPairedCentral(central_id);
        }
        strncpy(StorageManager::central_ip, ip_detectado, sizeof(StorageManager::central_ip) - 1);
        StorageManager::central_ip[sizeof(StorageManager::central_ip) - 1] = '\0';
        ESP_LOGI(TAG, "CentralHome %s em %s", central_id, StorageManager::central_ip);
        EventBus::post(EventDomain::HUE, EventId::HUE_CENTRALIP, nullptr, 0, pdMS_TO_TICKS(500));
    }
    static int open_listener_socket() {
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock < 0) return -1;
        int reuse = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(SSDP_PORT);
        struct ip_mreq mreq{};
        mreq.imr_multiaddr.s_addr = inet_addr(SSDP_ADDR);
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        if (bind(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0 ||
            setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
            close(sock);
            return -1;
        }
        return sock;
    }
    static void ssdp_listener_task(void* pvParameters) {
        int sock = -1;
        char rx_buffer[1024];
        char tx_buffer[512];
        while (true) {
            if (!ssdp_active) {
                close_socket(sock);
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            if (sock < 0) {
                sock = open_listener_socket();
                if (sock < 0) {
                    ESP_LOGE(TAG, "Falha ao abrir listener SSDP");
                    vTaskDelay(pdMS_TO_TICKS(5000));
                    continue;
                }
                ESP_LOGI(TAG, "SSDP listener ativo na porta 1900");
            }
            fd_set readfds;
            FD_ZERO(&readfds);
            FD_SET(sock, &readfds);
            struct timeval timeout{};
            timeout.tv_sec = 1;
            if (select(sock + 1, &readfds, nullptr, nullptr, &timeout) <= 0 || !FD_ISSET(sock, &readfds)) continue;
            struct sockaddr_in src_addr{};
            socklen_t src_addr_len = sizeof(src_addr);
            int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0, reinterpret_cast<struct sockaddr*>(&src_addr), &src_addr_len);
            if (len <= 0) continue;
            rx_buffer[len] = '\0';
            if (strstr(rx_buffer, "TRUEIACTR")) {
                handle_central_announce(sock, rx_buffer, src_addr);
            }
            if (strstr(rx_buffer, "M-SEARCH") && strstr(rx_buffer, "ssdp:discover") &&
               (strstr(rx_buffer, "ssdp:all") || strstr(rx_buffer, "upnp:rootdevice") || strstr(rx_buffer, "urn:schemas-upnp-org:device:basic:1"))) {
                vTaskDelay(pdMS_TO_TICKS(esp_random() % 100));
                const char* id = StorageManager::config.device_id;
                int tx_len = snprintf(tx_buffer, sizeof(tx_buffer), SSDP_MSEARCH_TEMPLATE, StorageManager::current_ip, id, id);
                ESP_LOGD(TAG, "M-SEARCH de %s:%d -> Respondendo...", inet_ntoa(src_addr.sin_addr), ntohs(src_addr.sin_port));
                if (tx_len > 0) {
                    sendto(sock, tx_buffer, tx_len, 0, reinterpret_cast<struct sockaddr*>(&src_addr), src_addr_len);
                }
            }
        }
    }
    void start_ssdp() {
        if (announcer_task_handle == nullptr) {
            xTaskCreate(ssdp_announce_task, "ssdp_announce", 3072, nullptr, 5, &announcer_task_handle);
        }
        if (listener_task_handle == nullptr) {
            xTaskCreate(ssdp_listener_task, "ssdp_listener", 4096, nullptr, 5, &listener_task_handle);
        }
        ssdp_active = true;
    }
    void stop_ssdp() {
        ssdp_active = false;
    }
    static void onEventNetworkBus(void* handler_args, esp_event_base_t base, int32_t id, void* data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::NET_STAGOTIP) {
            ESP_LOGI(TAG, "IP pronto! Ativando SSDP...");
            start_ssdp();
        } else if (evt == EventId::NET_STADISCONNECTED) {
            ESP_LOGI(TAG, "Rede caiu! Pausando SSDP...");
            stop_ssdp();
        }
    }
    void init() {
        ESP_LOGI(TAG, "Inicializando HueManager...");
        EventBus::regHandler(EventDomain::NETWORK, &onEventNetworkBus, nullptr);
        EventBus::post(EventDomain::READY, EventId::HUE_READY);
    }
}
