/*
 * Hosts the web GUI and exchanges AT commands with it
 *
 * - The web GUI is part of the firmware, as a single compressed page (webgui.html.gz, created by update_webgui.py)
 * - Requests for any other server are redirected to this page. Together with dns.h, this is a "captive portal": phones and computers open
 *   the web GUI automatically after connecting to the network
 * - AT commands of the web GUI are received via a WebSocket connection (address /ws) and sent to the FLipMouse as "WEB:<command>".
 *   Its answers and reports are received as "$WT <line>" and sent to the web GUI.
 *   There is only one such connection: a new one replaces the former one, which can be left over e.g. from a tablet in standby
 * - Phones open the web GUI in a restricted window, where WebSockets might not be available. Alternative for this case:
 *   GET /stream?<id> is answered by a text which never ends, POST /send?<id> transfers commands
 *
 * Web pages of other servers can't use the connection: address and origin of the page are checked.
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
#ifndef _WEBSERVER_H_
#define _WEBSERVER_H_

#include <stdbool.h>

/** @param address  of this device as used by the browser. Must remain valid */
bool webStart(const char *address);
void webStop(void);

/** To be called periodically: checks if the web GUI is still there */
void webUpdate(void);

/** true if a web GUI is connected */
bool webConnected(void);

/** Text for the web GUI, character by character. Live reports are skipped if the connection is too slow, for all other lines this function
    waits until there is space in the buffer; the connection is closed if this takes too long. */
void webWrite(char character);

/** To be called after the last character which is currently available: sends the buffer */
void webFlush(void);

#endif
