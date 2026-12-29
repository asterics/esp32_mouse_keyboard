/*
 * Name server of the Wi-Fi access point, see dns.h. Same function as in FabiWare (src/dns.cpp)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */
#include <errno.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "dns.h"
#include "eventlog.h"

#define DNS_PORT          53
#define DNS_HEADER_LENGTH 12
#define MAX_PACKET_LENGTH 512
#define VALID_TIME        10                      // seconds. Short, so that the real addresses are used again after leaving our network
#define TYPE_A            1
#define TYPE_ANY          255
#define LOGGED_NAMES      8                       // after the start, for troubleshooting

static int dnsSocket = -1;
static volatile bool running = false;
static SemaphoreHandle_t finished = NULL;
static uint8_t ownAddress[4];

uint16_t dnsCreateAnswer(uint8_t *data, uint16_t length, uint16_t size, const uint8_t address[4])
{
    if ((length < DNS_HEADER_LENGTH) || (data[2] & 0xf8) || data[4] || (data[5] != 1)) return 0;   // only normal requests for one name
    uint16_t end = DNS_HEADER_LENGTH;
    while ((end < length) && data[end]) {
        if (data[end] > 63) return 0;
        end += data[end] + 1;
    }
    end += 5;                                     // end of the name, type and class
    if (end > length) return 0;
    uint16_t type = (data[end - 4] << 8) | data[end - 3];

    // other types, e.g. IPv6 addresses: the name exists, but has no such address. (An error would mean that it doesn't exist at all)
    bool known = (type == TYPE_A) || (type == TYPE_ANY);
    data[2] = 0x84 | (data[2] & 1);               // answer, authoritative; recursion desired: copied
    data[3] = 0x80;                               // recursion available, no error
    memset(data + 6, 0, 6);                       // additional records of the request are not copied
    if (!known) return end;

    const uint8_t answer[] = {0xc0, DNS_HEADER_LENGTH, 0, TYPE_A, 0, 1, 0, 0, 0, VALID_TIME, 0, 4, address[0], address[1], address[2], address[3]};
    if (end + sizeof(answer) > size) return 0;
    data[7] = 1;
    memcpy(data + end, answer, sizeof(answer));
    return end + sizeof(answer);
}

/** The name in a request is stored in parts, each of them with its length before */
static void logName(const uint8_t *data, uint16_t length)
{
    char name[64];
    int n = 0;
    for (int i = DNS_HEADER_LENGTH; (i < length) && data[i]; i += data[i] + 1) {
        if (n) name[n++] = '.';
        for (int j = 1; (j <= data[i]) && (i + j < length) && (n < (int)sizeof(name) - 2); j++)
            name[n++] = ((data[i + j] > ' ') && (data[i + j] < 127)) ? data[i + j] : '?';
        if (n >= (int)sizeof(name) - 2) break;
    }
    name[n] = 0;
    logEvent(LOG_WIFI, "name requested: %s", name);
}

static void dnsTask(void *parameter)
{
    static uint8_t data[MAX_PACKET_LENGTH];
    int count = 0;
    while (running) {
        struct sockaddr_in sender;
        socklen_t senderLength = sizeof(sender);
        int length = recvfrom(dnsSocket, data, sizeof(data), 0, (struct sockaddr *)&sender, &senderLength);
        if (length <= 0) continue;                // timeout: checks if the server is still needed
        length = dnsCreateAnswer(data, length, sizeof(data), ownAddress);
        if (!length) continue;
        if (count++ < LOGGED_NAMES) logName(data, length);
        sendto(dnsSocket, data, length, 0, (struct sockaddr *)&sender, senderLength);
    }
    close(dnsSocket);
    dnsSocket = -1;
    xSemaphoreGive(finished);
    vTaskDelete(NULL);
}

bool dnsStart(const char *address)
{
    if (running) return true;
    if (!finished) finished = xSemaphoreCreateBinary();
    inet_pton(AF_INET, address, ownAddress);
    dnsSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (dnsSocket < 0) return false;
    struct timeval timeout = { .tv_usec = 200000 };
    setsockopt(dnsSocket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    struct sockaddr_in own = { .sin_family = AF_INET, .sin_port = htons(DNS_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    running = true;
    if (bind(dnsSocket, (struct sockaddr *)&own, sizeof(own)) || (xTaskCreate(dnsTask, "dns", 3072, NULL, 5, NULL) != pdPASS)) {
        running = false;
        close(dnsSocket);
        dnsSocket = -1;
        return false;
    }
    return true;
}

void dnsStop(void)
{
    if (!running) return;
    running = false;
    xSemaphoreTake(finished, portMAX_DELAY);
}
