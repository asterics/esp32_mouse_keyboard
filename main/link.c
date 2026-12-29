/*
 * Serial connection to the FLipMouse / FABI, see link.h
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
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "link.h"

static int linkUart = -1;
static SemaphoreHandle_t mutex = NULL;

void linkLock(void) { if (mutex) xSemaphoreTakeRecursive(mutex, portMAX_DELAY); }
void linkUnlock(void) { if (mutex) xSemaphoreGiveRecursive(mutex); }

static int printText(const char *format, va_list arguments)
{
    if (linkUart < 0) return 0;
    char shortText[128];
    char *text = shortText;
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf(shortText, sizeof(shortText), format, arguments);
    if (length >= (int)sizeof(shortText)) {
        text = malloc(length + 1);
        if (text) vsnprintf(text, length + 1, format, copy);
        else { text = shortText; length = sizeof(shortText) - 1; }
    }
    va_end(copy);
    if (length > 0) {
        linkLock();
        uart_write_bytes(linkUart, text, length);
        linkUnlock();
    }
    if (text != shortText) free(text);
    return length;
}

void linkPrintf(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    printText(format, arguments);
    va_end(arguments);
}

void consolePrintf(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    fflush(stdout);
}

void linkInit(int uart, bool logging)
{
    mutex = xSemaphoreCreateRecursiveMutex();
    linkUart = uart;
    if (logging) esp_log_set_vprintf(printText);
}
