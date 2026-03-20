#include "dns_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <string.h>

#define TAG      "dns_srv"
#define DNS_PORT 53
#define BUF_SIZE 512

static TaskHandle_t s_task = NULL;
static int s_sock = -1;

/*
 * Skip past a DNS QNAME (labels) and the following QTYPE+QCLASS fields.
 * Returns the offset of the first byte after the question entry.
 */
static int question_end (const uint8_t *buf, int len, int off)
{
    while (off < len)
    {
        uint8_t label_len = buf[off];
        if (label_len == 0)
        {
            off++;
            break;
        } // root label
        if ((label_len & 0xC0) == 0xC0)
        {
            off += 2;
            break;
        } // pointer
        off += label_len + 1;
    }
    return off + 4; // QTYPE (2) + QCLASS (2)
}

static void dns_task (void *arg)
{
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0)
    {
        ESP_LOGE(TAG, "socket() failed");
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        ESP_LOGE(TAG, "bind() failed on port 53");
        close(s_sock);
        s_sock = -1;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "DNS hijack server listening on port 53");

    static uint8_t buf[BUF_SIZE];
    static uint8_t resp[BUF_SIZE];

    while (1)
    {
        struct sockaddr_in src;
        socklen_t src_len = sizeof(src);

        int n = recvfrom(s_sock, buf, sizeof(buf), 0, (struct sockaddr *)&src, &src_len);
        if (n < 0)
            break; // socket closed by dns_server_stop()
        if (n < 12)
            continue; // too short for a DNS header

        // Ignore responses (QR=1)
        if (buf[2] & 0x80)
            continue;

        uint16_t qdcount = (buf[4] << 8) | buf[5];
        if (qdcount == 0)
            continue;

        int q_end = question_end(buf, n, 12);
        if (q_end < 0 || q_end + 16 > BUF_SIZE)
            continue;

        // Copy header + question section verbatim, then patch header fields
        memcpy(resp, buf, q_end);

        // Flags: QR=1, AA=1, RD copied from query, RCODE=0
        resp[2] = 0x84 | (buf[2] & 0x01);
        resp[3] = 0x00;
        resp[4] = 0x00;
        resp[5] = 0x01; // QDCOUNT = 1
        resp[6] = 0x00;
        resp[7] = 0x01; // ANCOUNT = 1
        resp[8] = 0x00;
        resp[9] = 0x00; // NSCOUNT = 0
        resp[10] = 0x00;
        resp[11] = 0x00; // ARCOUNT = 0

        // Answer record
        int a = q_end;
        resp[a++] = 0xC0;
        resp[a++] = 0x0C; // NAME: pointer to offset 12
        resp[a++] = 0x00;
        resp[a++] = 0x01; // TYPE: A
        resp[a++] = 0x00;
        resp[a++] = 0x01; // CLASS: IN
        resp[a++] = 0x00;
        resp[a++] = 0x00;
        resp[a++] = 0x00;
        resp[a++] = 0x3C; // TTL: 60 s
        resp[a++] = 0x00;
        resp[a++] = 0x04; // RDLENGTH: 4
        resp[a++] = 192;
        resp[a++] = 168;
        resp[a++] = 4;
        resp[a++] = 1; // RDATA: 192.168.4.1

        sendto(s_sock, resp, a, 0, (struct sockaddr *)&src, src_len);
    }

    close(s_sock);
    s_sock = -1;
    vTaskDelete(NULL);
}

void dns_server_start (void)
{
    xTaskCreate(dns_task, "dns_srv", 4096, NULL, 5, &s_task);
}

void dns_server_stop (void)
{
    // Closing the socket unblocks recvfrom and causes the task to exit
    if (s_sock >= 0)
    {
        close(s_sock);
        s_sock = -1;
    }
    s_task = NULL;
}
