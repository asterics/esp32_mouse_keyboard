/*
 * Name server of the Wi-Fi access point: every name leads to this device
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
#ifndef _DNS_H_
#define _DNS_H_

#include <stdbool.h>
#include <stdint.h>

bool dnsStart(const char *address);
void dnsStop(void);

/** Changes a request into its answer.  @return length of the answer, 0 if the request is not answered */
uint16_t dnsCreateAnswer(uint8_t *data, uint16_t length, uint16_t size, const uint8_t address[4]);

#endif
