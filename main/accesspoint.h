/*
 * Wi-Fi access point for configuring the device without USB connection
 *
 * The device creates its own Wi-Fi network and hosts the web GUI (see webserver.h). Phones and computers open it automatically after
 * connecting ("captive portal"). The network has no password, but accepts only one phone or computer at the same time.
 * It is only active on request ($WF on) and switched off if no web GUI has been connected for some time.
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
#ifndef _ACCESSPOINT_H_
#define _ACCESSPOINT_H_

#include "link.h"

#define ACCESSPOINT_DEVICES 1                     // several users must not change the settings at the same time
#define ACCESSPOINT_CHANNEL 11                    // does not overlap with the three advertising channels of Bluetooth
#define ACCESSPOINT_TIMEOUT (10 * 60 * 1000)      // time without connected web GUI until the access point is switched off (ms)
// Two addresses are necessary for opening the web GUI automatically:
// - the web GUI has a private address, because browsers warn about unencrypted pages with a public address
// - all names lead to a public address, because newer versions of Android ignore the answers of private ones. From there, the web server
//   redirects to the web GUI.
#define ACCESSPOINT_ADDRESS "10.1.1.1"
#define ACCESSPOINT_NETMASK "255.255.255.0"
#define PORTAL_ADDRESS      "4.3.2.1"

/** @param name  of the Bluetooth device, is also used for the network */
void accessPointInit(const char *name);

/** To be called periodically */
void accessPointUpdate(void);

/** Performs "$WF <parameter>" */
void accessPointCommand(const char *parameter, print_t print);

#endif
