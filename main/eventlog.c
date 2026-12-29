/*
 * Log of the last Bluetooth and Wi-Fi events, see eventlog.h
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
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "eventlog.h"

#define ENTRIES 48
#define LENGTH  88

typedef struct {
    uint32_t time;
    char text[LENGTH];
} entry_t;

static entry_t entries[LOG_TOPICS][ENTRIES];
static uint32_t count[LOG_TOPICS];
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

void logEvent(log_topic_t topic, const char *format, ...)
{
    entry_t entry = { .time = esp_timer_get_time() / 1000 };
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(entry.text, sizeof(entry.text), format, arguments);
    va_end(arguments);

    portENTER_CRITICAL(&lock);
    entries[topic][count[topic]++ % ENTRIES] = entry;
    portEXIT_CRITICAL(&lock);

    if (topic == LOG_BLUETOOTH) ESP_LOGI("BLUETOOTH", "%s", entry.text);
    else ESP_LOGI("WIFI_GUI", "%s", entry.text);
}

void printEvents(log_topic_t topic, print_t print)
{
    portENTER_CRITICAL(&lock);
    uint32_t end = count[topic];
    portEXIT_CRITICAL(&lock);
    for (uint32_t i = (end > ENTRIES) ? end - ENTRIES : 0; i < end; i++) {
        portENTER_CRITICAL(&lock);
        entry_t entry = entries[topic][i % ENTRIES];
        portEXIT_CRITICAL(&lock);
        print("%lu %s\r\n", (unsigned long)entry.time, entry.text);
    }
    print("OK\r\n");
}
