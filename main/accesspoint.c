/*
 * Wi-Fi access point, see accesspoint.h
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
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/tcpip.h"
#include "accesspoint.h"
#include "dns.h"
#include "eventlog.h"
#include "hosts.h"
#include "webserver.h"

static bool active = false;
static int64_t lastUse = 0;                       // time of the start or of the last connection
static char networkName[33];
static esp_netif_t *interface = NULL;
static SemaphoreHandle_t mutex;                   // starting and stopping: command or timeout

static int64_t now(void) { return esp_timer_get_time() / 1000; }

static void logMemory(const char *text)
{
    logEvent(LOG_WIFI, "%s, free memory: %u, minimum %u, largest block %u", text, (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}


//
//  Second address
//

static struct netif portal;

/** Answers which are sent with the address of the portal */
static err_t sendViaAccessPoint(struct netif *netif, struct pbuf *packet, const ip4_addr_t *address)
{
    struct netif *target = interface ? esp_netif_get_netif_impl(interface) : NULL;
    return (target && netif_is_up(target)) ? target->output(target, packet, address) : ERR_IF;
}

static err_t initPortal(struct netif *netif)
{
    netif->name[0] = 'c';
    netif->name[1] = 'p';
    netif->mtu = 1500;
    netif->output = sendViaAccessPoint;
    return ERR_OK;
}

/** The network library accepts packets for the address of any interface. Therefore this one, which has no hardware, only adds an address. The
    phones send these packets to us because we are the gateway of the network. */
static void addPortalAddress(void)
{
    static bool added = false;
    if (added) return;
    added = true;
    ip4_addr_t address, mask, gateway;
    ip4addr_aton(PORTAL_ADDRESS, &address);
    ip4addr_aton("255.255.255.255", &mask);
    ip4_addr_set_zero(&gateway);
    LOCK_TCPIP_CORE();
    netif_add(&portal, &address, &mask, &gateway, NULL, initPortal, tcpip_input);
    netif_set_up(&portal);
    netif_set_link_up(&portal);
    UNLOCK_TCPIP_CORE();
}


//
//  Hardware
//

static void networkEvent(void *argument, esp_event_base_t base, int32_t id, void *data)
{
    if ((base == IP_EVENT) && (id == IP_EVENT_ASSIGNED_IP_TO_CLIENT)) {
        ip_event_assigned_ip_to_client_t *event = data;
        logEvent(LOG_WIFI, "address assigned: " IPSTR, IP2STR(&event->ip));
        return;
    }
    if (base != WIFI_EVENT) return;
    switch (id) {
        case WIFI_EVENT_AP_START: logEvent(LOG_WIFI, "radio on"); break;
        case WIFI_EVENT_AP_STOP: logEvent(LOG_WIFI, "radio off"); break;
        case WIFI_EVENT_AP_STACONNECTED: {
            wifi_event_ap_staconnected_t *event = data;
            logEvent(LOG_WIFI, "phone or computer connected: " MACSTR, MAC2STR(event->mac));
            break;
        }
        case WIFI_EVENT_AP_STADISCONNECTED: {
            wifi_event_ap_stadisconnected_t *event = data;
            logEvent(LOG_WIFI, "phone or computer disconnected: " MACSTR ", reason %u", MAC2STR(event->mac), event->reason);
            break;
        }
    }
}

#define CHECK(call) do { esp_err_t error = (call); if (error != ESP_OK) { \
    logEvent(LOG_WIFI, "error: %.50s: %s", #call, esp_err_to_name(error)); return false; } } while (0)

static bool setAddress(void)
{
    esp_netif_ip_info_t info = {0};
    esp_netif_dns_info_t dns = {0};
    uint8_t offerDns = 1;
    info.ip.addr = info.gw.addr = esp_ip4addr_aton(ACCESSPOINT_ADDRESS);
    info.netmask.addr = esp_ip4addr_aton(ACCESSPOINT_NETMASK);
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = info.ip.addr;
    esp_netif_dhcps_stop(interface);
    CHECK(esp_netif_set_ip_info(interface, &info));
    CHECK(esp_netif_dhcps_option(interface, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offerDns, sizeof(offerDns)));
    CHECK(esp_netif_set_dns_info(interface, ESP_NETIF_DNS_MAIN, &dns));
    CHECK(esp_netif_dhcps_start(interface));
    return true;
}

static bool radioStart(void)
{
    if (!interface) {
        interface = esp_netif_create_default_wifi_ap();
        if (!interface || !setAddress()) return false;
    }
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0;
    CHECK(esp_wifi_init(&init));
    wifi_config_t config = { .ap = {
        .channel = ACCESSPOINT_CHANNEL,
        .authmode = WIFI_AUTH_OPEN,
        .max_connection = ACCESSPOINT_DEVICES,
        .beacon_interval = 100,
        .dtim_period = 1,
    } };
    config.ap.ssid_len = strlen(networkName);
    memcpy(config.ap.ssid, networkName, config.ap.ssid_len);
    CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    CHECK(esp_wifi_start());
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20);     // leaves more room for Bluetooth
    esp_wifi_set_inactive_time(WIFI_IF_AP, 60);           // a phone which has left without notice must not block the others for long (s)
    return true;
}

/** Also releases the memory */
static void radioStop(void)
{
    esp_wifi_stop();
    esp_wifi_deinit();
}


//
//  Start and stop
//

static bool start(bool pauseBluetooth)
{
    if (active) {
        hostsShareRadio(true, pauseBluetooth);
        return true;
    }
    logMemory("starting");
    hostsShareRadio(true, pauseBluetooth);
    if (!radioStart()) {
        radioStop();
        hostsShareRadio(false, false);
        logMemory("not started");
        return false;
    }
    addPortalAddress();
    if (!dnsStart(PORTAL_ADDRESS)) logEvent(LOG_WIFI, "error: name server not started, the web GUI does not open automatically");
    if (!webStart(ACCESSPOINT_ADDRESS)) {
        dnsStop();
        radioStop();
        hostsShareRadio(false, false);
        logMemory("not started");
        return false;
    }
    active = true;
    lastUse = now();
    logEvent(LOG_WIFI, "Wi-Fi on: %s, Bluetooth %s", networkName, pauseBluetooth ? "paused" : "active");
    logMemory("started");
    linkPrintf("WIFI:on\r\n");
    return true;
}

static void stop(const char *reason)
{
    if (!active) return;
    active = false;
    webStop();
    dnsStop();
    radioStop();
    hostsShareRadio(false, false);
    logEvent(LOG_WIFI, "Wi-Fi off: %s", reason);
    logMemory("stopped");
    linkPrintf("WIFI:off\r\n");
}

void accessPointInit(const char *name)
{
    uint8_t mac[6] = {0};
    mutex = xSemaphoreCreateMutex();
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(networkName, sizeof(networkName), "%.27s-%02X%02X", name, mac[4], mac[5]);
    for (char *c = networkName; *c; c++) if ((*c == '"') || (*c == '\\') || (*c < ' ')) *c = '_';     // would have to be encoded in JSON
    esp_netif_init();
    esp_event_loop_create_default();
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, networkEvent, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, networkEvent, NULL);
}

void accessPointUpdate(void)
{
    if (!active) return;
    webUpdate();
    if (webConnected()) lastUse = now();
    if (now() - lastUse < ACCESSPOINT_TIMEOUT) return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    stop("no web GUI was connected for 10 minutes");
    xSemaphoreGive(mutex);
}

static void printState(print_t print)
{
    int64_t remaining = active ? (ACCESSPOINT_TIMEOUT - (now() - lastUse)) / 1000 : 0;
    print("{\"wifi\":%s,\"name\":\"%s\",\"address\":\"http://" ACCESSPOINT_ADDRESS "\",\"connected\":%s,\"timeout\":%d}\r\n",
          active ? "true" : "false", networkName, webConnected() ? "true" : "false", (int)((remaining > 0) ? remaining : 0));
}

void accessPointCommand(const char *parameter, print_t print)
{
    while (*parameter == ' ') parameter++;
    bool pauseBluetooth = !strcasecmp(parameter, "on nobt");
    if (!strcasecmp(parameter, "state")) { printState(print); return; }
    if (!strcasecmp(parameter, "log")) { printEvents(LOG_WIFI, print); return; }

    xSemaphoreTake(mutex, portMAX_DELAY);
    if (!strcasecmp(parameter, "on") || pauseBluetooth || (!*parameter && !active)) {
        print(start(pauseBluetooth) ? "OK\r\n" : "E: Wi-Fi not available\r\n");
    } else if (!strcasecmp(parameter, "off") || !*parameter) {
        print("OK\r\n");                                  // before the connection is closed
        stop("command");
    } else print("?\r\n");
    xSemaphoreGive(mutex);
}
