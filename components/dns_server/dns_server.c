#include <sys/param.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_check.h"
#include "esp_netif.h"
#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/netdb.h"
#include "dns_server.h"

#define DNS_PORT (53)
#define DNS_MAX_LEN (256)
#define OPCODE_MASK (0x7800)
#define QR_FLAG (1 << 7)
#define QD_TYPE_A (0x0001)
#define ANS_TTL_SEC (300)
static const char *TAG = "DNS";
typedef struct __attribute__((__packed__))
{
    uint16_t id;
    uint16_t flags;
    uint16_t qd_count;
    uint16_t an_count;
    uint16_t ns_count;
    uint16_t ar_count;
} dns_header_t;
typedef struct {
    uint16_t type;
    uint16_t class;
} dns_question_t;
typedef struct __attribute__((__packed__))
{
    uint16_t ptr_offset;
    uint16_t type;
    uint16_t class;
    uint32_t ttl;
    uint16_t addr_len;
    uint32_t ip_addr;
} dns_answer_t;
struct dns_server_handle {
    bool started;
    TaskHandle_t task;
    int num_of_entries;
    dns_entry_pair_t entry[];
};
// Converte o nome em formato DNS (labels) para texto. Nunca lê além de 'end'.
static char *parse_dns_name(char *raw_name, const char *end, char *parsed_name, size_t parsed_name_max_len)
{
    char *label = raw_name;
    size_t name_len = 0;
    while (true) {
        if (label >= end) {
            return NULL;
        }
        uint8_t sub_name_len = (uint8_t)*label;
        if (sub_name_len == 0) {
            break;
        }
        if ((sub_name_len & 0xC0) != 0 || label + 1 + sub_name_len > end) {
            return NULL;  // Ponteiros de compressão não são esperados em perguntas.
        }
        if (name_len + sub_name_len + 1 > parsed_name_max_len) {
            return NULL;
        }
        memcpy(parsed_name + name_len, label + 1, sub_name_len);
        name_len += sub_name_len;
        parsed_name[name_len++] = '.';
        label += sub_name_len + 1;
    }
    parsed_name[name_len ? name_len - 1 : 0] = '\0';
    return label + 1;
}
static int parse_dns_request(char *req, size_t req_len, char *dns_reply, size_t dns_reply_max_len, dns_server_handle_t h)
{
    if (req_len < sizeof(dns_header_t) || req_len > dns_reply_max_len) {
        return -1;
    }
    memset(dns_reply, 0, dns_reply_max_len);
    memcpy(dns_reply, req, req_len);
    dns_header_t *header = (dns_header_t *)dns_reply;
    ESP_LOGD(TAG, "DNS query with header id: 0x%X, flags: 0x%X, qd_count: %d",
             ntohs(header->id), ntohs(header->flags), ntohs(header->qd_count));
    if ((header->flags & QR_FLAG) != 0) {return 0;}       // Já é uma resposta.
    if ((header->flags & OPCODE_MASK) != 0) {return 0;}
    header->flags |= QR_FLAG;
    uint16_t qd_count = ntohs(header->qd_count);
    const char *req_end = dns_reply + req_len;
    char *cur_ans_ptr = dns_reply + req_len;
    char *cur_qd_ptr = dns_reply + sizeof(dns_header_t);
    uint16_t an_count = 0;
    char name[128];
    for (int qd_i = 0; qd_i < qd_count; qd_i++) {
        char *name_end_ptr = parse_dns_name(cur_qd_ptr, req_end, name, sizeof(name));
        if (name_end_ptr == NULL || name_end_ptr + sizeof(dns_question_t) > req_end) {
            ESP_LOGD(TAG, "Failed to parse DNS question");
            return -1;
        }
        dns_question_t question;
        memcpy(&question, name_end_ptr, sizeof(question));
        uint16_t qd_type = ntohs(question.type);
        uint16_t qd_class = ntohs(question.class);
        ESP_LOGD(TAG, "Received type: %d | Class: %d | Question for: %s", qd_type, qd_class, name);
        if (qd_type == QD_TYPE_A) {
            esp_ip4_addr_t ip = { .addr = IPADDR_ANY };
            for (int i = 0; i < h->num_of_entries; ++i) {
                if (strcmp(h->entry[i].name, "*") == 0 || strcmp(h->entry[i].name, name) == 0) {
                    if (h->entry[i].if_key) {
                        esp_netif_ip_info_t ip_info = {0};
                        esp_netif_t *netif = esp_netif_get_handle_from_ifkey(h->entry[i].if_key);
                        if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
                            ip.addr = ip_info.ip.addr;
                        }
                        break;
                    } else if (h->entry[i].ip.addr != IPADDR_ANY) {
                        ip.addr = h->entry[i].ip.addr;
                        break;
                    }
                }
            }
            if (ip.addr != IPADDR_ANY) {
                if (cur_ans_ptr + sizeof(dns_answer_t) > dns_reply + dns_reply_max_len) {
                    return -1;
                }
                dns_answer_t answer = {
                    .ptr_offset = htons(0xC000 | (cur_qd_ptr - dns_reply)),
                    .type = htons(qd_type),
                    .class = htons(qd_class),
                    .ttl = htonl(ANS_TTL_SEC),
                    .addr_len = htons(sizeof(ip.addr)),
                    .ip_addr = ip.addr,
                };
                memcpy(cur_ans_ptr, &answer, sizeof(answer));
                cur_ans_ptr += sizeof(answer);
                an_count++;
            }
        }
        cur_qd_ptr = name_end_ptr + sizeof(dns_question_t);
    }
    header->an_count = htons(an_count);
    return cur_ans_ptr - dns_reply;
}
void dns_server_task(void *pvParameters)
{
    char rx_buffer[128];
    char addr_str[128];
    int addr_family;
    int ip_protocol;
    dns_server_handle_t handle = pvParameters;
    while (handle->started) {
        struct sockaddr_in dest_addr;
        // Só atende na interface do primeiro item (o SoftAP): nunca responde na LAN da casa.
        dest_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (handle->num_of_entries > 0 && handle->entry[0].if_key) {
            esp_netif_ip_info_t ip_info = {0};
            esp_netif_t *netif = esp_netif_get_handle_from_ifkey(handle->entry[0].if_key);
            if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                dest_addr.sin_addr.s_addr = ip_info.ip.addr;
            }
        }
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(DNS_PORT);
        addr_family = AF_INET;
        ip_protocol = IPPROTO_IP;
        inet_ntoa_r(dest_addr.sin_addr, addr_str, sizeof(addr_str) - 1);
        int sock = socket(addr_family, SOCK_DGRAM, ip_protocol);
        if (sock < 0) {
            ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
            break;
        }
        ESP_LOGD(TAG, "Socket created");
        int err = bind(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        if (err < 0) {
            ESP_LOGE(TAG, "Socket unable to bind: errno %d", errno);
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        ESP_LOGI(TAG, "Socket bound, port %d", DNS_PORT);
        while (handle->started) {
            ESP_LOGD(TAG, "Waiting for data");
            struct sockaddr_in6 source_addr; // Large enough for both IPv4 or IPv6
            socklen_t socklen = sizeof(source_addr);
            int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0, (struct sockaddr *)&source_addr, &socklen);
            if (len < 0) {
                ESP_LOGE(TAG, "recvfrom failed: errno %d", errno);
                break;
            }
            else {
                if (source_addr.sin6_family == PF_INET) {
                    inet_ntoa_r(((struct sockaddr_in *)&source_addr)->sin_addr.s_addr, addr_str, sizeof(addr_str) - 1);
                } else if (source_addr.sin6_family == PF_INET6) {
                    inet6_ntoa_r(source_addr.sin6_addr, addr_str, sizeof(addr_str) - 1);
                }
                rx_buffer[len] = 0;
                char reply[DNS_MAX_LEN];
                int reply_len = parse_dns_request(rx_buffer, len, reply, DNS_MAX_LEN, handle);
                ESP_LOGD(TAG, "Received %d bytes from %s | DNS reply with len: %d", len, addr_str, reply_len);
                if (reply_len <= 0) {
                    ESP_LOGD(TAG, "Failed to prepare a DNS reply");
                } else {
                    int err = sendto(sock, reply, reply_len, 0, (struct sockaddr *)&source_addr, sizeof(source_addr));
                    if (err < 0) {
                        ESP_LOGE(TAG, "Error occurred during sending: errno %d", errno);
                        break;
                    }
                }
            }
        }

        if (sock != -1) {
            ESP_LOGW(TAG, "Shutting down socket");
            shutdown(sock, 0);
            close(sock);
        }
    }
    vTaskDelete(NULL);
}
dns_server_handle_t start_dns_server(dns_server_config_t *config)
{
    dns_server_handle_t handle = calloc(1, sizeof(struct dns_server_handle) + config->num_of_entries * sizeof(dns_entry_pair_t));
    ESP_RETURN_ON_FALSE(handle, NULL, TAG, "Failed to allocate dns server handle");
    handle->started = true;
    handle->num_of_entries = config->num_of_entries;
    memcpy(handle->entry, config->item, config->num_of_entries * sizeof(dns_entry_pair_t));
    xTaskCreate(dns_server_task, "dns_server", 4096, handle, 5, &handle->task);
    return handle;
}
void stop_dns_server(dns_server_handle_t handle)
{
    if (handle) {
        handle->started = false;
        vTaskDelete(handle->task);
        free(handle);
    }
}
