/*
 * Serial connection to the FLipMouse / FABI: writes complete lines, so that answers, messages and log output of different tasks are not mixed up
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
#ifndef _LINK_H_
#define _LINK_H_

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

/** Prints one or more complete lines, like printf(). Commands use it for their answers: linkPrintf() or consolePrintf() */
typedef void (*print_t)(const char *format, ...) __attribute__((format(printf, 1, 2)));

/** To be called after installing the UART driver.
    @param logging  true if the log output of ESP-IDF uses the same UART (Arduino Nano RP2040 Connect) */
void linkInit(int uart, bool logging);

/** Text of any length for the FLipMouse / FABI, is not interrupted by other tasks */
void linkPrintf(const char *format, ...) __attribute__((format(printf, 1, 2)));

/** Answers to commands which were entered at the debug console */
void consolePrintf(const char *format, ...) __attribute__((format(printf, 1, 2)));

/** Several calls of linkPrintf() which belong together, e.g. for a long line. Can be nested */
void linkLock(void);
void linkUnlock(void);

#endif
