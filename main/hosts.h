/*
 * Connected and paired Bluetooth devices ("hosts": computers, phones, tablets)
 *
 * Several hosts can be connected at the same time. Mouse, keyboard and joystick reports are sent to
 * - the host which was selected by $SW, otherwise
 * - the preferred host if it is connected ($BP prefer), otherwise
 * - all connected hosts
 *
 * Connections are always established by the host. Phones change their address regularly, therefore the controller can't filter them. Instead,
 * the Bluetooth library identifies a paired host as soon as it connects, and we close the connection if the host is blocked.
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
#ifndef _HOSTS_H_
#define _HOSTS_H_

#include <stdbool.h>
#include <stdint.h>
#include "esp_gap_ble_api.h"
#include "esp_hidd_prf_api.h"
#include "link.h"

/** To be called after nvs_flash_init(), before Bluetooth is started */
void hostsInit(void);

/** To be called after registering the HID profile: is needed for reading the names of the hosts */
void hostsStartClient(void);

/** To be called periodically, about every 100 ms */
void hostsUpdate(void);

/** Bluetooth events */
void hostsHidEvent(esp_hidd_cb_event_t event, esp_hidd_cb_param_t *param);
void hostsGapEvent(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);

/** Performs "$BP <parameter>" */
void hostsCommand(const char *parameter, print_t print);

/** $GC, $GP: lists for older versions of the FLipMouse / FABI firmware */
void hostsPrintConnected(print_t print);
void hostsPrintPaired(print_t print);

/** $DP  @param index  position in the list of $GP, -1: all.  @return false if there is no such pairing */
bool hostsRemove(int index);

/** $SW  @param address  12 hex digits, or an empty text for all hosts.  @return false if this host is not connected */
bool hostsSelect(const char *address);

bool hostsConnected(void);

/** Bluetooth and Wi-Fi share one radio.
    @param wifi    true while Wi-Fi is active: Bluetooth uses longer intervals
    @param paused  true: no Bluetooth connections at all */
void hostsShareRadio(bool wifi, bool paused);

// reports for the connected hosts, see above
void hostsSendMouse(uint8_t buttons, int8_t x, int8_t y, int8_t wheel);
void hostsSendKeyboard(uint8_t modifiers, uint8_t keys[6]);
void hostsSendJoystick(uint8_t report[11]);
void hostsSendConsumer(uint8_t command);

#endif
