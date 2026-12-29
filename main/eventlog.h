/*
 * Log of the last Bluetooth and Wi-Fi events, for troubleshooting with different phones and computers.
 *
 * It is always active and kept in memory, so that it can be read afterwards: $BP log, $WF log.
 * After $LG1, every event is also printed immediately, together with the log output of ESP-IDF.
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
#ifndef _EVENTLOG_H_
#define _EVENTLOG_H_

#include "link.h"

typedef enum { LOG_BLUETOOTH, LOG_WIFI, LOG_TOPICS } log_topic_t;

/** Can be called by all tasks, but not by interrupts */
void logEvent(log_topic_t topic, const char *format, ...) __attribute__((format(printf, 2, 3)));

/** Prints the last events (time in milliseconds since the start, event), followed by OK */
void printEvents(log_topic_t topic, print_t print);

#endif
