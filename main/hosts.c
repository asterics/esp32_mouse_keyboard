/*
 * Connected and paired Bluetooth devices, see hosts.h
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
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_gattc_api.h"
#include "nvs.h"
#include "eventlog.h"
#include "hosts.h"

// the limits of the Bluetooth library and of the controller can be different
#if CONFIG_BTDM_CTRL_BLE_MAX_CONN < CONFIG_BT_ACL_CONNECTIONS
  #define MAX_CONNECTIONS   CONFIG_BTDM_CTRL_BLE_MAX_CONN
#else
  #define MAX_CONNECTIONS   CONFIG_BT_ACL_CONNECTIONS
#endif
#define MAX_PAIRINGS        CONFIG_BT_SMP_MAX_BONDS     // if exceeded, the Bluetooth library deletes the oldest one
#define MAX_REMOVED_HOSTS   8
#define NAME_LENGTH         40
#define KEY_LENGTH          12                          // address as hex digits
#define PAIRING_MODE_TIME   120000                      // the pairing mode ends after this time or as soon as a host was paired (ms)
#define REMOVED_HOST_TIME   5000                        // a removed host is refused until it has not tried to connect for this time (ms)
#define OLD_KEY_REPORT_TIME 30000                       // time in which a host with an old key is reported (ms)
#define READ_NAME_DELAY     3000                        // a new connection should not be disturbed by reading the name of the host (ms)
#define READ_NAME_TIMEOUT   30000                       // the Bluetooth library looks for all services of the host before
#define ADVERTISING_RETRY   2000                        // if advertising could not be started (ms)
#define IDLE_INTERVAL       200                         // an empty mouse report is sent if nothing else was sent for this time (ms)
#define NAMES_STORAGE       "btnames"                   // NVS: address -> name
#define RULES_STORAGE       "btrules"                   // NVS: address -> rule_t

#define ADDRESS_FORMAT "%02X%02X%02X%02X%02X%02X"
#define ADDRESS(a) (a)[0], (a)[1], (a)[2], (a)[3], (a)[4], (a)[5]

typedef enum { RULE_ALLOW, RULE_PREFER, RULE_BLOCK } rule_t;
static const char *const RULE_NAMES[] = { "allow", "prefer", "block" };

/** Address which does not change, even if the host uses changing addresses for its connections */
typedef struct {
    uint8_t type;                       // 0: public, 1: random
    esp_bd_addr_t address;
} identity_t;

typedef struct {
    bool used;
    uint16_t id;                        // of the GATT server
    esp_bd_addr_t address;              // which is used by the Bluetooth library for this host
    esp_ble_addr_type_t addressType;
    identity_t identity;                // only different from the address if the host is paired
    bool paired;
    bool pairingStarted, newPairing;    // during this connection
    bool encrypted;
    bool refused;
    bool active;                        // receives the reports
    rule_t rule;
    int64_t start;
    bool nameRequested;
    char name[NAME_LENGTH + 1];
} connection_t;

static connection_t connections[MAX_CONNECTIONS];
static struct { bool used; identity_t identity; int64_t time; } removedHosts[MAX_REMOVED_HOSTS];
static int selectedId = -1;             // $SW
static bool advertising = false, ready = false;
static int64_t advertisingFailed = -ADVERTISING_RETRY;
static bool wifiActive = false, paused = false;
static bool pairingMode = false;
static int64_t pairingModeStart = 0;
static identity_t oldKeyHost;
static int64_t oldKeyTime = -OLD_KEY_REPORT_TIME;
static int64_t lastReport = 0;
static uint8_t mouseButtons = 0;
static nvs_handle_t names, rules;

static struct {                         // reading the name of a host, only one at a time
    esp_gatt_if_t client;
    bool active;
    int id;                             // of the GATT client, -1: not open yet
    esp_bd_addr_t address;
    int64_t start;
} reader = { .client = ESP_GATT_IF_NONE };

/** Protects the variables above. Must not be kept while calling the Bluetooth library, which might wait for one of our callbacks */
static SemaphoreHandle_t mutex;
static void lock(void) { xSemaphoreTake(mutex, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(mutex); }

/** Reports are sent one after the other */
static SemaphoreHandle_t reportMutex;

static int64_t now(void) { return esp_timer_get_time() / 1000; }


//
//  Pairings, names and rules
//

/** Hosts with changing addresses have told us their real one while pairing */
static identity_t bondIdentity(const esp_ble_bond_dev_t *bond)
{
    static const esp_bd_addr_t empty = {0};
    identity_t identity = { .type = bond->bd_addr_type & 1 };
    memcpy(identity.address, bond->bd_addr, sizeof(esp_bd_addr_t));
    if ((bond->bond_key.key_mask & ESP_BLE_ID_KEY_MASK) && memcmp(bond->bond_key.pid_key.static_addr, empty, sizeof(empty))) {
        identity.type = bond->bond_key.pid_key.addr_type & 1;
        memcpy(identity.address, bond->bond_key.pid_key.static_addr, sizeof(esp_bd_addr_t));
    }
    return identity;
}

/** @return list which has to be released by free(), or NULL */
static esp_ble_bond_dev_t *readBonds(int *count)
{
    *count = esp_ble_get_bond_device_num();
    if (*count <= 0) { *count = 0; return NULL; }
    esp_ble_bond_dev_t *bonds = calloc(*count, sizeof(esp_ble_bond_dev_t));
    if (!bonds || (esp_ble_get_bond_device_list(count, bonds) != ESP_OK)) {
        logEvent(LOG_BLUETOOTH, "error: pairings can't be read");
        free(bonds);
        *count = 0;
        return NULL;
    }
    return bonds;
}

static bool sameIdentity(const identity_t *a, const identity_t *b)
{
    return (a->type == b->type) && !memcmp(a->address, b->address, sizeof(esp_bd_addr_t));
}

/** @return true if the host with this address is paired */
static bool findIdentity(const esp_bd_addr_t address, identity_t *identity)
{
    int count;
    esp_ble_bond_dev_t *bonds = readBonds(&count);
    bool found = false;
    for (int i = 0; (i < count) && !found; i++) {
        identity_t bond = bondIdentity(&bonds[i]);
        found = !memcmp(bonds[i].bd_addr, address, sizeof(esp_bd_addr_t)) || !memcmp(bond.address, address, sizeof(esp_bd_addr_t));
        if (found) *identity = bond;
    }
    free(bonds);
    return found;
}

static void storageKey(const identity_t *identity, char key[KEY_LENGTH + 1])
{
    snprintf(key, KEY_LENGTH + 1, ADDRESS_FORMAT, ADDRESS(identity->address));
}

static rule_t readRule(const identity_t *identity)
{
    char key[KEY_LENGTH + 1];
    uint8_t rule = RULE_ALLOW;
    storageKey(identity, key);
    nvs_get_u8(rules, key, &rule);
    return (rule <= RULE_BLOCK) ? rule : RULE_ALLOW;
}

static bool saveRule(const identity_t *identity, rule_t rule)
{
    if (readRule(identity) == rule) return true;
    char key[KEY_LENGTH + 1];
    storageKey(identity, key);
    esp_err_t error = (rule == RULE_ALLOW) ? nvs_erase_key(rules, key) : nvs_set_u8(rules, key, rule);
    if (error == ESP_OK) error = nvs_commit(rules);
    if (error != ESP_OK) logEvent(LOG_BLUETOOTH, "error: rule can't be stored: %s", esp_err_to_name(error));
    return error == ESP_OK;
}

static void readName(const identity_t *identity, char name[NAME_LENGTH + 1])
{
    char key[KEY_LENGTH + 1];
    size_t length = NAME_LENGTH + 1;
    storageKey(identity, key);
    if (nvs_get_str(names, key, name, &length) != ESP_OK) name[0] = 0;
}

static void saveName(const identity_t *identity, const char *name)
{
    char key[KEY_LENGTH + 1], former[NAME_LENGTH + 1];
    readName(identity, former);
    if (!name[0] || !strcmp(former, name)) return;
    storageKey(identity, key);
    esp_err_t error = nvs_set_str(names, key, name);
    if (error == ESP_OK) error = nvs_commit(names);
    if (error != ESP_OK) logEvent(LOG_BLUETOOTH, "error: name can't be stored: %s", esp_err_to_name(error));
}

/** Copies a name (UTF-8) without characters which would have to be encoded in JSON, too long names are cut off */
static void copyName(char name[NAME_LENGTH + 1], const uint8_t *source, int length)
{
    int n = 0;
    for (int i = 0; (i < length) && source[i]; ) {
        int bytes = (source[i] < 0x80) ? 1 : ((source[i] & 0xe0) == 0xc0) ? 2 : ((source[i] & 0xf0) == 0xe0) ? 3 : ((source[i] & 0xf8) == 0xf0) ? 4 : 0;
        bool valid = bytes && (i + bytes <= length);
        for (int j = 1; valid && (j < bytes); j++) valid = (source[i + j] & 0xc0) == 0x80;
        if (!valid) { i++; continue; }
        if (n + bytes > NAME_LENGTH) break;
        if ((source[i] >= ' ') && (source[i] != 127) && (source[i] != '"') && (source[i] != '\\')) {
            memcpy(name + n, source + i, bytes);
            n += bytes;
        }
        i += bytes;
    }
    while (n && (name[n - 1] == ' ')) n--;
    name[n] = 0;
}

/** Address as it is used by the commands: type, 12 hex digits */
static bool parseIdentity(const char *text, identity_t *identity)
{
    if (((text[0] != '0') && (text[0] != '1')) || (text[1] != '-')) return false;
    identity->type = text[0] - '0';
    text += 2;
    if (strspn(text, "0123456789abcdefABCDEF") != KEY_LENGTH) return false;
    for (int i = 0; i < 6; i++) {
        char digits[3] = { text[2 * i], text[2 * i + 1], 0 };
        identity->address[i] = strtol(digits, NULL, 16);
    }
    return !text[KEY_LENGTH + strspn(text + KEY_LENGTH, " ")];
}


//
//  Connections
//

static connection_t *findConnection(const esp_bd_addr_t address)
{
    for (int i = 0; i < MAX_CONNECTIONS; i++)
        if (connections[i].used && !memcmp(connections[i].address, address, sizeof(esp_bd_addr_t))) return &connections[i];
    return NULL;
}

static connection_t *findHost(const identity_t *identity)
{
    for (int i = 0; i < MAX_CONNECTIONS; i++)
        if (connections[i].used && !connections[i].refused && sameIdentity(&connections[i].identity, identity)) return &connections[i];
    return NULL;
}

static int countConnections(void)
{
    int count = 0;
    for (int i = 0; i < MAX_CONNECTIONS; i++) count += connections[i].used;
    return count;
}

bool hostsConnected(void)
{
    for (int i = 0; i < MAX_CONNECTIONS; i++) if (connections[i].used && !connections[i].refused) return true;
    return false;
}

/** Decides which hosts receive the reports. A host which does not receive them any more must not keep a key or mouse button pressed */
static void updateTargets(void)
{
    uint16_t released[MAX_CONNECTIONS];
    int releasedCount = 0;
    lock();
    bool selected = false, preferred = false;
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        connection_t *c = &connections[i];
        if (!c->used || c->refused) continue;
        if (c->id == selectedId) selected = true;
        if (c->rule == RULE_PREFER) preferred = true;
    }
    if (!selected) selectedId = -1;
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        connection_t *c = &connections[i];
        bool active = c->used && !c->refused && (selected ? (c->id == selectedId) : (!preferred || (c->rule == RULE_PREFER)));
        if (c->used && c->active && !active) released[releasedCount++] = c->id;
        c->active = active;
    }
    unlock();
    for (int i = 0; i < releasedCount; i++) {
        uint8_t keys[6] = {0};
        esp_hidd_send_mouse_value(released[i], 0, 0, 0, 0);
        esp_hidd_send_keyboard_value(released[i], 0, keys, sizeof(keys));
    }
}

static void startAdvertising(void)
{
    lock();
    bool start = ready && !paused && !advertising && (countConnections() < MAX_CONNECTIONS) && (now() - advertisingFailed >= ADVERTISING_RETRY);
    if (start) advertising = true;
    unlock();
    if (!start) return;
    esp_ble_adv_params_t parameters = {
        .adv_int_min = wifiActive ? 0x100 : 0x20,        // unit: 0.625 ms
        .adv_int_max = wifiActive ? 0x140 : 0x30,
        .adv_type = ADV_TYPE_IND,
        .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
        .channel_map = ADV_CHNL_ALL,
        .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
    };
    esp_err_t error = esp_ble_gap_start_advertising(&parameters);
    if (error != ESP_OK) {
        advertisingFailed = now();
        advertising = false;
        logEvent(LOG_BLUETOOTH, "error: advertising can't be started: %s", esp_err_to_name(error));
    }
}

/** Some hosts use long intervals at first, which leads to delayed mouse movements. While Wi-Fi is active, it needs some time, too */
static void requestInterval(const esp_bd_addr_t address)
{
    esp_ble_conn_update_params_t parameters = {
        .min_int = wifiActive ? 24 : 6,                  // unit: 1.25 ms
        .max_int = wifiActive ? 40 : 6,
        .latency = 0,
        .timeout = 500,                                  // unit: 10 ms
    };
    memcpy(parameters.bda, address, sizeof(esp_bd_addr_t));
    esp_ble_gap_update_conn_params(&parameters);
}

/** @return true if this host was removed and is still trying to connect */
static bool wasRemoved(const identity_t *identity)
{
    for (int i = 0; i < MAX_REMOVED_HOSTS; i++) {
        if (!removedHosts[i].used || !sameIdentity(&removedHosts[i].identity, identity)) continue;
        bool returned = now() - removedHosts[i].time < REMOVED_HOST_TIME;
        removedHosts[i].time = now();                    // it is accepted as soon as it has stopped trying
        removedHosts[i].used = returned;
        return returned;
    }
    return false;
}

static void rememberRemovedHost(const identity_t *identity)
{
    int index = 0;
    for (int i = 0; i < MAX_REMOVED_HOSTS; i++) {
        if (!removedHosts[i].used || sameIdentity(&removedHosts[i].identity, identity)) { index = i; break; }
        if (removedHosts[i].time < removedHosts[index].time) index = i;
    }
    removedHosts[index].used = true;
    removedHosts[index].identity = *identity;
    removedHosts[index].time = now();
}

static void addConnection(esp_hidd_cb_param_t *param)
{
    const uint8_t *address = param->connect.remote_bda;
    connection_t new = { .used = true, .id = param->connect.conn_id, .addressType = param->connect.addr_type, .start = now() };
    memcpy(new.address, address, sizeof(esp_bd_addr_t));
    memcpy(new.identity.address, address, sizeof(esp_bd_addr_t));
    new.identity.type = param->connect.addr_type & 1;
    new.paired = findIdentity(address, &new.identity);
    if (new.paired) {
        new.rule = readRule(&new.identity);
        readName(&new.identity, new.name);
    }

    lock();
    advertising = false;                                 // is stopped by the controller
    bool removed = !new.paired && wasRemoved(&new.identity);
    new.refused = (new.rule == RULE_BLOCK) || removed || paused;
    connection_t *c = findConnection(address);
    for (int i = 0; (i < MAX_CONNECTIONS) && !c; i++) if (!connections[i].used) c = &connections[i];
    if (c) *c = new;
    int count = countConnections();
    unlock();

    logEvent(LOG_BLUETOOTH, "%d: connected %u-" ADDRESS_FORMAT ", %s%s%s, address type %d, %d of %d connections", new.id, new.identity.type,
             ADDRESS(new.identity.address), new.paired ? "paired" : "not paired", new.name[0] ? ", " : "", new.name, new.addressType, count, MAX_CONNECTIONS);
    if (!c || new.refused) {
        logEvent(LOG_BLUETOOTH, "%d: refused: %s", new.id, !c ? "too many connections" : removed ? "was removed, still tries to connect" :
                 paused ? "Bluetooth is paused" : "blocked");
        esp_ble_gap_disconnect(new.address);
    } else {
        esp_ble_set_encryption(new.address, ESP_BLE_SEC_ENCRYPT_NO_MITM);
        requestInterval(new.address);
    }
    updateTargets();
    startAdvertising();                                  // for further hosts
}

static const char *reasonText(int reason)
{
    switch (reason) {
        case ESP_GATT_CONN_TIMEOUT:              return "signal lost";
        case ESP_GATT_CONN_TERMINATE_PEER_USER:  return "closed by the host";
        case ESP_GATT_CONN_TERMINATE_LOCAL_HOST: return "closed by this device";
        case ESP_GATT_CONN_FAIL_ESTABLISH:       return "not established";
        case ESP_GATT_CONN_LMP_TIMEOUT:          return "host does not answer";
        case 0x05: case 0x06: case 0x3d:         return "wrong or missing key";
        case 0x3b:                               return "interval not accepted";
        default:                                 return "other reason";
    }
}

static void removeConnection(esp_hidd_cb_param_t *param)
{
    lock();
    connection_t *c = findConnection(param->disconnect.remote_bda), old = {0};
    if (c) {
        old = *c;
        memset(c, 0, sizeof(connection_t));
    }
    // a new host would have started pairing
    bool oldKey = old.used && !old.paired && !old.pairingStarted && !old.refused && !old.encrypted;
    if (oldKey) {
        oldKeyHost = old.identity;
        oldKeyTime = now();
    }
    unlock();
    logEvent(LOG_BLUETOOTH, "%d: disconnected after %d ms: %s (0x%02x)%s", param->disconnect.conn_id, old.used ? (int)(now() - old.start) : 0,
             reasonText(param->disconnect.reason), param->disconnect.reason,
             oldKey ? ", without pairing: host might use an old pairing" : "");
    updateTargets();
    startAdvertising();
}

void hostsHidEvent(esp_hidd_cb_event_t event, esp_hidd_cb_param_t *param)
{
    switch (event) {
        case ESP_HIDD_EVENT_BLE_CONNECT:
            addConnection(param);
            break;
        case ESP_HIDD_EVENT_BLE_DISCONNECT:
            removeConnection(param);
            break;
        case ESP_HIDD_EVENT_BLE_CONGEST:
            if (param->congest.congested) logEvent(LOG_BLUETOOTH, "%d: too many reports, host is too slow", param->congest.conn_id);
            break;
        default:
            break;
    }
}

/** Pairing was completed, or a paired host has returned */
static void authenticationComplete(const esp_ble_auth_cmpl_t *result)
{
    if (!result->success) {
        logEvent(LOG_BLUETOOTH, "pairing or encryption failed: " ADDRESS_FORMAT ", reason 0x%02x", ADDRESS(result->bd_addr), result->fail_reason);
        return;
    }
    identity_t identity = {0};
    bool paired = findIdentity(result->bd_addr, &identity);
    char name[NAME_LENGTH + 1] = "";
    rule_t rule = RULE_ALLOW;
    if (paired) {
        rule = readRule(&identity);
        readName(&identity, name);
    }
    lock();
    connection_t *c = findConnection(result->bd_addr);
    bool newPairing = false, blocked = false;
    int id = -1;
    if (c) {
        id = c->id;
        c->encrypted = true;
        newPairing = c->newPairing;
        c->newPairing = false;
        c->paired = paired;
        if (paired) {
            c->identity = identity;
            c->rule = rule;
            blocked = (rule == RULE_BLOCK) && !c->refused;
            if (blocked) c->refused = true;
            if (!c->name[0]) strcpy(c->name, name);
        }
    }
    if (newPairing && paired) {
        pairingMode = false;
        oldKeyTime = -OLD_KEY_REPORT_TIME;
    }
    unlock();
    logEvent(LOG_BLUETOOTH, "%d: %s%s", id, newPairing ? "paired" : "encrypted with the stored key", paired ? "" : ", but the pairing is not stored");
    if (newPairing && paired) logEvent(LOG_BLUETOOTH, "%d: real address %u-" ADDRESS_FORMAT, id, identity.type, ADDRESS(identity.address));
    if (blocked) {
        logEvent(LOG_BLUETOOTH, "%d: refused: blocked", id);
        esp_ble_gap_disconnect((uint8_t *)result->bd_addr);
    }
    updateTargets();
}

void hostsGapEvent(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
        case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
            logEvent(LOG_BLUETOOTH, "Bluetooth ready, status %d, %d pairings", param->adv_data_cmpl.status, esp_ble_get_bond_device_num());
            ready = true;
            startAdvertising();
            break;

        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            if (param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS) logEvent(LOG_BLUETOOTH, "advertising: device is visible");
            else {
                advertisingFailed = now();
                advertising = false;                     // next attempt: hostsUpdate()
                logEvent(LOG_BLUETOOTH, "error: advertising not started, status %d", param->adv_start_cmpl.status);
            }
            break;

        case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
            advertising = false;                         // started again with new parameters: hostsUpdate()
            break;

        case ESP_GAP_BLE_SEC_REQ_EVT: {                  // the host starts pairing
            esp_bd_addr_t address;
            memcpy(address, param->ble_security.ble_req.bd_addr, sizeof(address));
            lock();
            connection_t *c = findConnection(address);
            bool accept = !c || !c->refused;
            int id = c ? c->id : -1;
            if (c) c->pairingStarted = true;
            unlock();
            logEvent(LOG_BLUETOOTH, "%d: host starts pairing: %s", id, accept ? "accepted" : "refused");
            esp_ble_gap_security_rsp(address, accept);
            break;
        }

        case ESP_GAP_BLE_KEY_EVT: {                      // only while pairing, one event for each key
            lock();
            connection_t *c = findConnection(param->ble_security.ble_key.bd_addr);
            if (c) c->pairingStarted = c->newPairing = true;
            unlock();
            logEvent(LOG_BLUETOOTH, "%d: key exchanged, type 0x%02x", c ? c->id : -1, param->ble_security.ble_key.key_type);
            break;
        }

        case ESP_GAP_BLE_AUTH_CMPL_EVT:
            authenticationComplete(&param->ble_security.auth_cmpl);
            break;

        case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
            logEvent(LOG_BLUETOOTH, "interval %u.%02u ms, latency %u, timeout %u ms, status %d", param->update_conn_params.conn_int * 5 / 4,
                     param->update_conn_params.conn_int * 125 % 100, param->update_conn_params.latency, param->update_conn_params.timeout * 10,
                     param->update_conn_params.status);
            break;

        case ESP_GAP_BLE_REMOVE_BOND_DEV_COMPLETE_EVT:
            logEvent(LOG_BLUETOOTH, "pairing removed: " ADDRESS_FORMAT ", status %d", ADDRESS(param->remove_bond_dev_cmpl.bd_addr),
                     param->remove_bond_dev_cmpl.status);
            break;

        default:
            break;
    }
}

void hostsShareRadio(bool wifi, bool pause)
{
    esp_bd_addr_t addresses[MAX_CONNECTIONS];
    int count = 0;
    lock();
    bool changed = (wifiActive != wifi) || (paused != pause);
    wifiActive = wifi;
    paused = pause;
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        if (!connections[i].used || connections[i].refused) continue;
        connections[i].refused = pause;
        memcpy(addresses[count++], connections[i].address, sizeof(esp_bd_addr_t));
    }
    bool stop = advertising;
    unlock();
    if (!changed || !ready) return;
    logEvent(LOG_BLUETOOTH, "%s", pause ? "paused while Wi-Fi is active" : wifi ? "longer intervals while Wi-Fi is active" : "normal intervals");
    for (int i = 0; i < count; i++) {
        if (pause) esp_ble_gap_disconnect(addresses[i]);
        else requestInterval(addresses[i]);
    }
    if (stop) esp_ble_gap_stop_advertising();            // the new parameters are used when it is started again
    updateTargets();
}


//
//  Reading the name of a host: device name of its GAP service. We are a client for this purpose
//
//  The client must not be closed afterwards: for connections which were established by the host, the Bluetooth library would disconnect the host
//  as soon as there is no client any more. Therefore it remains open until the host disconnects, and is only used if the name is not known yet.
//

static void clientEvent(esp_gattc_cb_event_t event, esp_gatt_if_t client, esp_ble_gattc_cb_param_t *param)
{
    switch (event) {
        case ESP_GATTC_REG_EVT:
            if (param->reg.status == ESP_GATT_OK) reader.client = client;
            else logEvent(LOG_BLUETOOTH, "error: names of hosts can't be read, status %d", param->reg.status);
            break;

        case ESP_GATTC_OPEN_EVT: {
            if (!reader.active || memcmp(param->open.remote_bda, reader.address, sizeof(esp_bd_addr_t))) break;
            if ((param->open.status != ESP_GATT_OK) && (param->open.status != ESP_GATT_ALREADY_OPEN)) {
                logEvent(LOG_BLUETOOTH, "name of the host can't be read, status 0x%02x", param->open.status);
                reader.active = false;
                break;
            }
            reader.id = param->open.conn_id;
            esp_bt_uuid_t uuid = { .len = ESP_UUID_LEN_16, .uuid = { .uuid16 = ESP_GATT_UUID_GAP_DEVICE_NAME } };
            if (esp_ble_gattc_read_by_type(client, reader.id, 1, 0xffff, &uuid, ESP_GATT_AUTH_REQ_NONE) != ESP_OK) reader.active = false;
            break;
        }

        case ESP_GATTC_READ_CHAR_EVT: {
            if (!reader.active || (param->read.conn_id != reader.id)) break;
            char name[NAME_LENGTH + 1] = "";
            if (param->read.status == ESP_GATT_OK) copyName(name, param->read.value, param->read.value_len);
            identity_t identity;
            bool save = false;
            lock();
            connection_t *c = findConnection(reader.address);
            if (c && name[0]) {
                strcpy(c->name, name);
                identity = c->identity;
                save = c->paired;
            }
            unlock();
            logEvent(LOG_BLUETOOTH, "name of the host: %s (status 0x%02x)", name, param->read.status);
            if (save) saveName(&identity, name);
            reader.active = false;
            break;
        }

        case ESP_GATTC_CLOSE_EVT:
        case ESP_GATTC_DISCONNECT_EVT: {
            const uint8_t *address = (event == ESP_GATTC_CLOSE_EVT) ? param->close.remote_bda : param->disconnect.remote_bda;
            if (memcmp(address, reader.address, sizeof(esp_bd_addr_t))) break;
            reader.active = false;
            break;
        }

        default:
            break;
    }
}

static void requestNames(void)
{
    if (reader.client == ESP_GATT_IF_NONE) return;
    if (reader.active) {
        if (now() - reader.start < READ_NAME_TIMEOUT) return;
        logEvent(LOG_BLUETOOTH, "name of the host: no answer");
        reader.active = false;
        return;
    }
    esp_ble_gatt_creat_conn_params_t parameters = { .is_direct = true, .own_addr_type = BLE_ADDR_TYPE_PUBLIC, .phy_mask = 0 };
    bool found = false;
    lock();
    for (int i = 0; (i < MAX_CONNECTIONS) && !found; i++) {
        connection_t *c = &connections[i];
        if (!c->used || c->refused || !c->encrypted || c->name[0] || c->nameRequested || (now() - c->start < READ_NAME_DELAY)) continue;
        found = c->nameRequested = true;
        memcpy(parameters.remote_bda, c->address, sizeof(esp_bd_addr_t));
        parameters.remote_addr_type = c->addressType;
        memcpy(reader.address, c->address, sizeof(esp_bd_addr_t));
        reader.start = now();
        reader.id = -1;
        reader.active = true;
    }
    unlock();
    if (found && (esp_ble_gattc_enh_open(reader.client, &parameters) != ESP_OK)) reader.active = false;
}


//
//  Reports
//

/** Performs the statement for all hosts which receive reports, "id" is the connection */
#define FOR_ACTIVE_HOSTS(statement) \
    for (int i = 0; i < MAX_CONNECTIONS; i++) { uint16_t id = connections[i].id; if (connections[i].active) statement; } \
    lastReport = now()

/** Repeats the state of the mouse buttons. A button which is pressed in the meantime must not be released by this report */
static void sendIdleReport(void)
{
    xSemaphoreTake(reportMutex, portMAX_DELAY);
    if (now() - lastReport >= IDLE_INTERVAL) { FOR_ACTIVE_HOSTS(esp_hidd_send_mouse_value(id, mouseButtons, 0, 0, 0)); }
    xSemaphoreGive(reportMutex);
}

void hostsSendMouse(uint8_t buttons, int8_t x, int8_t y, int8_t wheel)
{
    xSemaphoreTake(reportMutex, portMAX_DELAY);
    mouseButtons = buttons;
    FOR_ACTIVE_HOSTS(esp_hidd_send_mouse_value(id, buttons, x, y, wheel));
    xSemaphoreGive(reportMutex);
}

void hostsSendKeyboard(uint8_t modifiers, uint8_t keys[6])
{
    FOR_ACTIVE_HOSTS(esp_hidd_send_keyboard_value(id, modifiers, keys, 6));
}

void hostsSendJoystick(uint8_t report[11])
{
#if CONFIG_MODULE_USEJOYSTICK
    FOR_ACTIVE_HOSTS(esp_hidd_send_joy_report(id, report));
#endif
}

void hostsSendConsumer(uint8_t command)
{
    FOR_ACTIVE_HOSTS({
        esp_hidd_send_consumer_value(id, command, true);
        esp_hidd_send_consumer_value(id, command, false);
    });
}


//
//  Initialisation, periodic tasks
//

void hostsInit(void)
{
    mutex = xSemaphoreCreateMutex();
    reportMutex = xSemaphoreCreateMutex();
    if (nvs_open(NAMES_STORAGE, NVS_READWRITE, &names) != ESP_OK) logEvent(LOG_BLUETOOTH, "error: storage for names not available");
    if (nvs_open(RULES_STORAGE, NVS_READWRITE, &rules) != ESP_OK) logEvent(LOG_BLUETOOTH, "error: storage for rules not available");
}

void hostsStartClient(void)
{
    esp_ble_gattc_register_callback(clientEvent);
    esp_ble_gattc_app_register(0);
}

void hostsUpdate(void)
{
    if (pairingMode && (now() - pairingModeStart >= PAIRING_MODE_TIME)) {
        pairingMode = false;
        logEvent(LOG_BLUETOOTH, "pairing mode ended: no new host");
    }
    if (!ready) return;
    startAdvertising();
    requestNames();
    sendIdleReport();
}


//
//  Commands
//

static void printHost(print_t print, bool *first, const identity_t *identity, const char *name, rule_t rule, const connection_t *c, bool stored)
{
    print("%s{\"address\":\"%u-" ADDRESS_FORMAT "\",\"name\":\"%s\",\"rule\":\"%s\",\"connected\":%s,\"stored\":%s,\"active\":%s}", *first ? "" : ",",
          identity->type, ADDRESS(identity->address), name, RULE_NAMES[rule], c ? "true" : "false", stored ? "true" : "false",
          (c && c->active) ? "true" : "false");
    *first = false;
}

static void printHosts(print_t print)
{
    int count;
    bool first = true;
    esp_ble_bond_dev_t *bonds = readBonds(&count);
    connection_t copy[MAX_CONNECTIONS];
    lock();
    memcpy(copy, connections, sizeof(copy));
    identity_t oldKey = oldKeyHost;
    bool oldKeyUsed = now() - oldKeyTime < OLD_KEY_REPORT_TIME;
    unlock();

    linkLock();
    print("{\"devices\":[");
    for (int i = 0; i < count; i++) {
        identity_t identity = bondIdentity(&bonds[i]);
        char name[NAME_LENGTH + 1];
        readName(&identity, name);
        const connection_t *c = NULL;
        for (int j = 0; j < MAX_CONNECTIONS; j++)
            if (copy[j].used && !copy[j].refused && sameIdentity(&copy[j].identity, &identity)) c = &copy[j];
        printHost(print, &first, &identity, name, readRule(&identity), c, true);
    }
    for (int j = 0; j < MAX_CONNECTIONS; j++)            // connected and encrypted, but the pairing could not be stored
        if (copy[j].used && !copy[j].refused && !copy[j].paired && copy[j].encrypted)
            printHost(print, &first, &copy[j].identity, copy[j].name, RULE_ALLOW, &copy[j], false);
    print("],\"max\":%d,\"pairing\":%s,\"oldKey\":\"", MAX_PAIRINGS, pairingMode ? "true" : "false");
    if (oldKeyUsed) print("%u-" ADDRESS_FORMAT, oldKey.type, ADDRESS(oldKey.address));
    print("\"}\r\n");
    linkUnlock();
    free(bonds);
}

/** The Bluetooth library closes the connection if necessary */
static void removeBond(const esp_ble_bond_dev_t *bond)
{
    identity_t identity = bondIdentity(bond);
    char key[KEY_LENGTH + 1];
    lock();
    rememberRemovedHost(&identity);                      // it will try to return
    connection_t *c = findHost(&identity);
    if (c) c->refused = true;
    unlock();
    logEvent(LOG_BLUETOOTH, "removing %u-" ADDRESS_FORMAT "%s", identity.type, ADDRESS(identity.address), c ? " (connected)" : "");
    updateTargets();
    esp_ble_remove_bond_device((uint8_t *)bond->bd_addr);
    storageKey(&identity, key);
    nvs_erase_key(names, key);
    nvs_erase_key(rules, key);
    nvs_commit(names);
    nvs_commit(rules);
}

bool hostsRemove(int index)
{
    int count;
    esp_ble_bond_dev_t *bonds = readBonds(&count);
    for (int i = 0; i < count; i++) if ((index < 0) || (index == i)) removeBond(&bonds[i]);
    free(bonds);
    return index < count;
}

bool hostsSelect(const char *address)
{
    char digits[2 + KEY_LENGTH + 1];
    identity_t identity;
    if (!address[0]) selectedId = -1;
    else {
        snprintf(digits, sizeof(digits), "0-%s", address);
        if (!parseIdentity(digits, &identity)) return false;
        lock();
        connection_t *found = NULL;
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            connection_t *c = &connections[i];
            if (c->used && !c->refused && (!memcmp(c->address, identity.address, sizeof(esp_bd_addr_t)) ||
                                           !memcmp(c->identity.address, identity.address, sizeof(esp_bd_addr_t)))) found = c;
        }
        if (found) selectedId = found->id;
        unlock();
        if (!found) return false;
    }
    updateTargets();
    return true;
}

static bool setRule(const identity_t *identity, rule_t rule, const esp_ble_bond_dev_t *bonds, int count)
{
    if (rule == RULE_PREFER) {                           // only one host can be preferred
        selectedId = -1;
        for (int i = 0; i < count; i++) {
            identity_t other = bondIdentity(&bonds[i]);
            if (!sameIdentity(&other, identity) && (readRule(&other) == RULE_PREFER)) saveRule(&other, RULE_ALLOW);
        }
    }
    bool saved = saveRule(identity, rule), close = false;
    esp_bd_addr_t address;
    lock();
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        connection_t *c = &connections[i];
        if (!c->used || !c->paired) continue;
        if (!sameIdentity(&c->identity, identity)) {
            if ((rule == RULE_PREFER) && (c->rule == RULE_PREFER)) c->rule = RULE_ALLOW;
            continue;
        }
        c->rule = rule;
        close = (rule == RULE_BLOCK) && !c->refused;
        if (close) c->refused = true;
        memcpy(address, c->address, sizeof(esp_bd_addr_t));
    }
    unlock();
    logEvent(LOG_BLUETOOTH, "%s %u-" ADDRESS_FORMAT, RULE_NAMES[rule], identity->type, ADDRESS(identity->address));
    updateTargets();
    if (close) esp_ble_gap_disconnect(address);
    return saved;
}

/** Several hosts can be connected, therefore the others only have to make room if there is no free connection */
static void startPairingMode(void)
{
    esp_bd_addr_t address;
    connection_t *oldest = NULL;
    lock();
    pairingMode = true;
    pairingModeStart = now();
    if (countConnections() == MAX_CONNECTIONS) {
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            connection_t *c = &connections[i];
            if (!c->refused && (c->rule != RULE_PREFER) && (!oldest || (c->start < oldest->start))) oldest = c;
        }
        if (oldest) memcpy(address, oldest->address, sizeof(esp_bd_addr_t));
    }
    unlock();
    logEvent(LOG_BLUETOOTH, "pairing mode started%s", oldest ? ", oldest connection is closed" : "");
    if (oldest) esp_ble_gap_disconnect(address);
    startAdvertising();
}

void hostsCommand(const char *parameter, print_t print)
{
    while (*parameter == ' ') parameter++;
    if (!*parameter || !strcasecmp(parameter, "list")) { printHosts(print); return; }
    if (!strcasecmp(parameter, "log")) { printEvents(LOG_BLUETOOTH, print); return; }
    if (!strcasecmp(parameter, "pair")) { startPairingMode(); print("OK\r\n"); return; }
    if (!strcasecmp(parameter, "pair stop")) { pairingMode = false; print("OK\r\n"); return; }

    const char *separator = strchr(parameter, ' ');
    identity_t identity;
    int count = 0;
    esp_ble_bond_dev_t *bonds = NULL, *found = NULL;
    if (separator && parseIdentity(separator + 1, &identity)) bonds = readBonds(&count);
    for (int i = 0; (i < count) && !found; i++) {
        identity_t bond = bondIdentity(&bonds[i]);
        if (sameIdentity(&bond, &identity)) found = &bonds[i];
    }

    size_t length = separator ? separator - parameter : 0;
    int rule = -1;
    for (int i = 0; i <= RULE_BLOCK; i++) if ((strlen(RULE_NAMES[i]) == length) && !strncasecmp(parameter, RULE_NAMES[i], length)) rule = i;
    bool removal = (length == 6) && !strncasecmp(parameter, "remove", 6);

    if (!removal && (rule < 0)) print("?\r\n");
    else if (!found) print("E: not found\r\n");
    else if (removal) { removeBond(found); print("OK\r\n"); }
    else print(setRule(&identity, rule, bonds, count) ? "OK\r\n" : "E: storage full\r\n");
    free(bonds);
}

static void printAddressList(print_t print, const char *title, const esp_bd_addr_t address, const char *name)
{
    print("%s%02X %02X %02X %02X %02X %02X %s%s\r\n", title, ADDRESS(address), name[0] ? " - " : "", name);
}

void hostsPrintConnected(print_t print)
{
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        lock();
        connection_t c = connections[i];
        unlock();
        if (c.used && !c.refused) printAddressList(print, "CONNECTED:", c.address, "");
    }
}

void hostsPrintPaired(print_t print)
{
    int count;
    esp_ble_bond_dev_t *bonds = readBonds(&count);
    for (int i = 0; i < count; i++) {
        identity_t identity = bondIdentity(&bonds[i]);
        char name[NAME_LENGTH + 1];
        readName(&identity, name);
        printAddressList(print, "PAIRING:", bonds[i].bd_addr, name);
    }
    free(bonds);
    print("END\r\n");
}
