/*
 * Hosts the web GUI and exchanges AT commands with it, see webserver.h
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
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "eventlog.h"
#include "link.h"
#include "webserver.h"

#define START_PATH       "/start"        // small page which forwards to the web GUI
#define PING_INTERVAL    4000            // checks if the web GUI is still there (ms)
#define SOCKET_TIMEOUT   12000           // connection is lost if nothing was received for this time (ms)
#define SEND_TIMEOUT     8000            // connection is lost if no data can be sent for this time (ms)
#define WRITE_TIMEOUT    2000            // maximum time for waiting until there is space in the buffer (ms)
#define BUFFER_SIZE      6144            // text for the web GUI
#define PACKET_SIZE      1400            // one network packet
#define COMMAND_LENGTH   1024            // maximum length of an AT command
#define STREAM_ID_LENGTH 16
#define CLOSE_REPLACED   4000            // code for the web GUI: another one was connected, see wscomm.js of the web GUI
#define STREAM_REPLACED  "\x04"          // the same for a stream
#define LIVE_REPORT      "LIVE "         // beginning of a live report

extern const uint8_t pageStart[] asm("_binary_webgui_html_gz_start");
extern const uint8_t pageEnd[] asm("_binary_webgui_html_gz_end");

#define STOP_DELAY 150                   // ms, for sending the last data before Wi-Fi is switched off

static httpd_handle_t server = NULL;
static const char *ownAddress = "";
static char pageVersion[12];

static struct {                          // web GUI
    volatile bool open;
    bool stream;                         // GET /stream instead of a WebSocket
    char streamId[STREAM_ID_LENGTH + 1];
    int socket;
    int64_t lastReceived, lastPing;
    volatile bool blocked;               // does not accept text any more, is about to be closed
    const char *closeReason;             // if it was closed by us or by the browser
    char command[COMMAND_LENGTH + 1];
    int commandLength;
} gui;

static struct {                          // text for the web GUI, ring buffer
    char *data;
    int start, count;
    bool sending;                        // sendBuffer() was requested
    char lineStart[sizeof(LIVE_REPORT)];
    int position;                        // in the current line
    bool skip;                           // the current line is not sent
} buffer;

static SemaphoreHandle_t mutex = NULL;   // protects the buffer
static void lock(void) { xSemaphoreTake(mutex, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(mutex); }

static int64_t now(void) { return esp_timer_get_time() / 1000; }

bool webConnected(void) { return gui.open; }


//
//  Connection to the web GUI. All functions with "Gui" run in the task of the web server
//

/** Replaces the function of the web server, which might only send a part of the data if the connection is slow */
static int sendGuiData(httpd_handle_t handle, int socket, const char *data, size_t length, int flags)
{
    size_t sent = 0;
    int64_t lastSent = now();
    while (sent < length) {
        int result = send(socket, data + sent, length - sent, flags | MSG_DONTWAIT);
        if (result > 0) {
            sent += result;
            lastSent = now();
            continue;
        }
        bool wait = (result < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK));
        if (!wait || gui.blocked || (now() - lastSent >= SEND_TIMEOUT)) return HTTPD_SOCK_ERR_FAIL;
        vTaskDelay(1);
    }
    return length;
}

static esp_err_t sendGuiFrame(httpd_ws_type_t type, const void *data, int length)
{
    if (gui.stream) return (!length || (httpd_socket_send(server, gui.socket, data, length, 0) == length)) ? ESP_OK : ESP_FAIL;
    httpd_ws_frame_t frame = { .final = true, .type = type, .payload = (uint8_t *)data, .len = length };
    return httpd_ws_send_frame_async(server, gui.socket, &frame);
}

/** @param code  is sent to the web GUI, 0: none */
static void closeGui(const char *reason, uint16_t code)
{
    if (!gui.open) return;
    gui.open = false;
    logEvent(LOG_WIFI, "web GUI disconnected: %s", reason);
    linkPrintf("WIFI:disconnected\r\n");
    if (code) {
        uint8_t content[2] = { code >> 8, code & 0xff };
        if (gui.stream) sendGuiFrame(HTTPD_WS_TYPE_BINARY, STREAM_REPLACED, 1);
        else sendGuiFrame(HTTPD_WS_TYPE_CLOSE, content, sizeof(content));
    }
    httpd_sess_trigger_close(server, gui.socket);
}

static void openGui(int socket, const char *streamId)
{
    closeGui("replaced by another one", CLOSE_REPLACED);
    int on = 1;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    httpd_sess_set_send_override(server, socket, sendGuiData);
    lock();
    buffer.start = buffer.count = buffer.position = 0;
    buffer.skip = true;                  // the line which is currently received might be incomplete
    unlock();
    gui.stream = streamId != NULL;
    snprintf(gui.streamId, sizeof(gui.streamId), "%s", streamId ? streamId : "");
    gui.socket = socket;
    gui.lastReceived = gui.lastPing = now();
    gui.closeReason = NULL;
    gui.blocked = false;
    gui.commandLength = 0;
    gui.open = true;
    logEvent(LOG_WIFI, "web GUI connected (%s)", streamId ? "stream" : "WebSocket");
    linkPrintf("WIFI:connected\r\n");
}

/** Sends the buffer as binary frames. (Text frames must not end within a character, which can't be guaranteed here) */
static void sendGuiBuffer(void *parameter)
{
    static char packet[PACKET_SIZE];
    while (true) {
        lock();
        int length = gui.open ? ((buffer.count < PACKET_SIZE) ? buffer.count : PACKET_SIZE) : 0;
        for (int i = 0; i < length; i++) packet[i] = buffer.data[(buffer.start + i) % BUFFER_SIZE];
        buffer.start = (buffer.start + length) % BUFFER_SIZE;
        buffer.count = gui.open ? buffer.count - length : 0;
        if (!length) buffer.sending = false;
        unlock();
        if (!length) return;
        if (sendGuiFrame(HTTPD_WS_TYPE_BINARY, packet, length) != ESP_OK) closeGui(gui.blocked ? "connection too slow" : "data can't be sent", 0);
    }
}

/** Commands of the web GUI are sent to the FLipMouse as complete lines, because it also receives other messages from us */
static void receiveGuiText(const char *text, int length)
{
    for (int i = 0; i < length; i++) {
        if (text[i] == '\r') continue;
        if (text[i] != '\n') {
            if (gui.commandLength <= COMMAND_LENGTH) gui.command[gui.commandLength++] = text[i];
            continue;
        }
        if (gui.commandLength > COMMAND_LENGTH) logEvent(LOG_WIFI, "error: command of the web GUI is too long");
        else if (gui.commandLength) {
            gui.command[gui.commandLength] = 0;
            linkPrintf("WEB:%s\r\n", gui.command);
        }
        gui.commandLength = 0;
    }
}

static void pingGui(void *parameter)
{
    if (!gui.open) return;
    httpd_sess_update_lru_counter(server, gui.socket);       // this connection must not be closed if others are needed
    if (!gui.stream) sendGuiFrame(HTTPD_WS_TYPE_PING, NULL, 0);
}

/** Checks again, because another web GUI might have been connected since this function was requested */
static void timeoutGui(void *parameter)
{
    if (gui.blocked) closeGui("connection too slow", 0);
    else if (now() - gui.lastReceived >= SOCKET_TIMEOUT) closeGui("no answer", 0);
}

void webUpdate(void)
{
    if (!server || !gui.open) return;
    if (gui.blocked || (now() - gui.lastReceived >= SOCKET_TIMEOUT)) httpd_queue_work(server, timeoutGui, NULL);
    else if (now() - gui.lastPing >= PING_INTERVAL) {
        gui.lastPing = now();
        httpd_queue_work(server, pingGui, NULL);
    }
}


//
//  Text from the FLipMouse
//

static bool store(char character)
{
    lock();
    bool stored = buffer.count < BUFFER_SIZE;
    if (stored) buffer.data[(buffer.start + buffer.count++) % BUFFER_SIZE] = character;
    unlock();
    return stored;
}

static void storeOrWait(char character)
{
    if (store(character)) return;
    webFlush();
    int64_t start = now();
    while (gui.open && !store(character)) {
        if (now() - start >= WRITE_TIMEOUT) {
            gui.blocked = buffer.skip = true;    // the mouse must not be delayed again by the next line
            return;
        }
        vTaskDelay(1);
    }
}

void webWrite(char character)
{
    const int prefixLength = strlen(LIVE_REPORT);
    bool end = character == '\n';
    if (buffer.position == 0) buffer.skip = !gui.open || gui.blocked;
    if (!buffer.skip) {
        if (buffer.position < prefixLength) buffer.lineStart[buffer.position] = character;
        // the type of the line is known after its first characters
        bool complete = (buffer.position == prefixLength - 1) || (end && (buffer.position < prefixLength));
        if (complete) {
            int length = buffer.position + 1;
            if ((length == prefixLength) && !memcmp(buffer.lineStart, LIVE_REPORT, prefixLength) && (buffer.count > BUFFER_SIZE / 4)) buffer.skip = true;
            for (int i = 0; (i < length) && !buffer.skip; i++) storeOrWait(buffer.lineStart[i]);
        }
        else if (buffer.position >= prefixLength) storeOrWait(character);
    }
    buffer.position = end ? 0 : buffer.position + 1;
}

void webFlush(void)
{
    if (!server || !gui.open) return;
    lock();
    bool send = buffer.count && !buffer.sending;
    if (send) buffer.sending = true;
    unlock();
    if (send && (httpd_queue_work(server, sendGuiBuffer, NULL) != ESP_OK)) {
        lock();
        buffer.sending = false;          // next attempt with the next text
        unlock();
    }
}


//
//  Requests
//

static void logRequest(httpd_req_t *request, const char *result)
{
    char host[40] = "";
    httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host));
    logEvent(LOG_WIFI, "%s %.24s%.28s: %s", (request->method == HTTP_GET) ? "GET" : (request->method == HTTP_POST) ? "POST" : "?", host, request->uri, result);
}

static bool hostValid(httpd_req_t *request)
{
    char host[24];
    return (httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) == ESP_OK) && !strcmp(host, ownAddress);
}

/** The origin is only sent if it matters */
static bool originValid(httpd_req_t *request)
{
    char origin[32];
    if (!httpd_req_get_hdr_value_len(request, "Origin")) return true;
    return (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) == ESP_OK) && !strncmp(origin, "http://", 7) &&
           !strcmp(origin + 7, ownAddress);
}

/** Only a few connections are possible at the same time, therefore they are closed after the answer except for the web GUI itself */
static esp_err_t sendAndClose(httpd_req_t *request, const char *status, const char *content)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "text/html");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Connection", "close");
    httpd_resp_sendstr(request, content);
    httpd_sess_trigger_close(request->handle, httpd_req_to_sockfd(request));
    return ESP_OK;
}

static esp_err_t sendError(httpd_req_t *request, const char *status)
{
    logRequest(request, status);
    return sendAndClose(request, status, "");
}

/** Phones and computers check after connecting to a network if there is internet access, by requesting a page with known content. If they get
    this answer instead, they open a window with the web GUI, like for signing in to the network of a hotel.
    Many programs in the background also request pages and follow the redirection. Therefore it leads to a very small page, only browsers go on
    from there to the web GUI. */
static esp_err_t redirect(httpd_req_t *request)
{
    char location[48], content[96];
    snprintf(location, sizeof(location), "http://%s" START_PATH, ownAddress);
    snprintf(content, sizeof(content), "<html><body><a href=\"http://%s/\">Start</a></body></html>", ownAddress);
    logRequest(request, "redirected");
    httpd_resp_set_hdr(request, "Location", location);
    return sendAndClose(request, "302 Found", content);
}

/** @return id of a stream: parameter of the address, NULL if there is none */
static const char *streamParameter(httpd_req_t *request)
{
    const char *parameter = strchr(request->uri, '?');
    return (parameter && parameter[1] && (strlen(parameter + 1) <= STREAM_ID_LENGTH)) ? parameter + 1 : NULL;
}

static esp_err_t streamRequest(httpd_req_t *request)
{
    static const char header[] = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    if (!hostValid(request)) return redirect(request);
    if (!originValid(request) || !streamParameter(request)) return sendError(request, "403 Forbidden");
    if (httpd_send(request, header, strlen(header)) < 0) return ESP_FAIL;
    openGui(httpd_req_to_sockfd(request), streamParameter(request));
    return ESP_OK;
}

/** Commands for the stream, also empty: tells that the web GUI is still there */
static esp_err_t sendRequest(httpd_req_t *request)
{
    if (!hostValid(request)) return sendError(request, "404 Not Found");
    const char *id = streamParameter(request);
    if (!originValid(request)) return sendError(request, "403 Forbidden");
    if (!gui.open || !gui.stream || !id || strcmp(gui.streamId, id)) return sendError(request, "410 Gone");
    gui.lastReceived = now();
    char data[128];
    for (size_t remaining = request->content_len; remaining; ) {
        int length = httpd_req_recv(request, data, (remaining < sizeof(data)) ? remaining : sizeof(data));
        if (length <= 0) return ESP_FAIL;
        receiveGuiText(data, length);
        remaining -= length;
    }
    httpd_resp_set_status(request, "204 No Content");
    return httpd_resp_send(request, NULL, 0);
}

static esp_err_t checkSocketRequest(httpd_req_t *request)
{
    if (hostValid(request) && originValid(request)) return ESP_OK;
    sendError(request, "403 Forbidden");
    return ESP_FAIL;
}

static esp_err_t socketOpened(httpd_req_t *request)
{
    openGui(httpd_req_to_sockfd(request), NULL);
    return ESP_OK;
}

/** Called for every frame. If an error is returned, the web server closes the connection */
static esp_err_t socketRequest(httpd_req_t *request)
{
    int socket = httpd_req_to_sockfd(request);
    bool current = gui.open && !gui.stream && (socket == gui.socket);
    httpd_ws_frame_t frame = {0};
    if (httpd_ws_recv_frame(request, &frame, 0) != ESP_OK) {
        if (current) gui.closeReason = "invalid data, or connection lost";
        return ESP_FAIL;
    }
    if (frame.type == HTTPD_WS_TYPE_CLOSE) {
        if (current) gui.closeReason = "closed by the browser";
        return ESP_FAIL;
    }
    uint8_t data[128];
    frame.payload = data;
    while (frame.left_len) {
        size_t former = frame.left_len;
        if (httpd_ws_recv_frame_part(request, &frame, sizeof(data)) != ESP_OK) return ESP_FAIL;
        if (current && (frame.type <= HTTPD_WS_TYPE_BINARY)) receiveGuiText((const char *)data, former - frame.left_len);
    }
    if (current) gui.lastReceived = now();
    if (current && (frame.type == HTTPD_WS_TYPE_PING)) return sendGuiFrame(HTTPD_WS_TYPE_PONG, NULL, 0);
    return ESP_OK;
}

static esp_err_t sendPage(httpd_req_t *request)
{
    char known[64] = "";
    httpd_req_get_hdr_value_str(request, "If-None-Match", known, sizeof(known));
    bool upToDate = strstr(known, pageVersion);
    logRequest(request, upToDate ? "known" : "sending");
    // the browser can keep the page, but has to ask if it is still valid: "no-cache"
    httpd_resp_set_hdr(request, "ETag", pageVersion);
    httpd_resp_set_hdr(request, "Cache-Control", "no-cache");
    if (upToDate) {
        httpd_resp_set_status(request, "304 Not Modified");
        return httpd_resp_send(request, NULL, 0);
    }
    int64_t start = now();
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
    esp_err_t error = httpd_resp_send(request, (const char *)pageStart, pageEnd - pageStart);
    if (error == ESP_OK) logEvent(LOG_WIFI, "page sent in %d ms", (int)(now() - start));
    else logEvent(LOG_WIFI, "page aborted after %d ms: %s", (int)(now() - start), esp_err_to_name(error));
    return error;
}

static bool hasPath(httpd_req_t *request, const char *path)
{
    size_t length = strcspn(request->uri, "?");
    return (length == strlen(path)) && !strncmp(request->uri, path, length);
}

static esp_err_t pageRequest(httpd_req_t *request)
{
    if (!hostValid(request)) {
        if (request->method == HTTP_POST) return sendError(request, "404 Not Found");      // data for another server, no browser window
        return redirect(request);
    }
    if (request->method != HTTP_GET) return sendError(request, "405 Method Not Allowed");
    if (hasPath(request, "/")) return sendPage(request);
    if (hasPath(request, START_PATH)) {
        logRequest(request, "forwarding");
        return sendAndClose(request, "200 OK",
            "<!DOCTYPE html><html><head><meta http-equiv=\"refresh\" content=\"0;url=/\"></head><body><a href=\"/\">Start</a></body></html>");
    }
    if (hasPath(request, "/ws")) return sendError(request, "400 Bad Request");             // no WebSocket request
    return sendError(request, "404 Not Found");
}


//
//  Start and stop
//

static void connectionClosed(httpd_handle_t handle, int socket)
{
    if (gui.open && (socket == gui.socket)) {
        int error = 0;
        socklen_t length = sizeof(error);
        getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &length);
        closeGui(gui.closeReason ? gui.closeReason : ((error == ECONNRESET) || (error == ECONNABORTED)) ? "connection aborted" :
                 "connection ended by the other side", 0);
    }
    close(socket);
}

bool webStart(const char *address)
{
    if (server) return true;
    if (!mutex) mutex = xSemaphoreCreateMutex();
    ownAddress = address;
    snprintf(pageVersion, sizeof(pageVersion), "\"%08lx\"", (unsigned long)esp_rom_crc32_le(0, pageStart, pageEnd - pageStart));
    memset(&buffer, 0, sizeof(buffer));
    buffer.data = malloc(BUFFER_SIZE);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    config.max_open_sockets = 10;        // CONFIG_LWIP_MAX_SOCKETS has to be higher by at least 4: web server and name server
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 10;       // lost packets can be repeated several times
    config.close_fn = connectionClosed;
    esp_err_t error = buffer.data ? httpd_start(&server, &config) : ESP_ERR_NO_MEM;
    if (error != ESP_OK) {
        logEvent(LOG_WIFI, "error: web server not started: %s", esp_err_to_name(error));
        server = NULL;
        free(buffer.data);
        buffer.data = NULL;
        return false;
    }
    const httpd_uri_t handlers[] = {     // the first one which fits is used
        { .uri = "/ws", .method = HTTP_GET, .handler = socketRequest, .is_websocket = true, .handle_ws_control_frames = true,
          .ws_pre_handshake_cb = checkSocketRequest, .ws_post_handshake_cb = socketOpened },
        { .uri = "/stream", .method = HTTP_GET, .handler = streamRequest },
        { .uri = "/send", .method = HTTP_POST, .handler = sendRequest },
        { .uri = "/*", .method = HTTP_ANY, .handler = pageRequest },
    };
    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
        error = httpd_register_uri_handler(server, &handlers[i]);
        if (error != ESP_OK) logEvent(LOG_WIFI, "error: %s not available: %s", handlers[i].uri, esp_err_to_name(error));
    }
    return true;
}

void webStop(void)
{
    if (!server) return;
    if (gui.open) {                      // it should still receive the answer to the command which has switched off Wi-Fi
        webFlush();
        vTaskDelay(pdMS_TO_TICKS(STOP_DELAY));
    }
    gui.closeReason = "Wi-Fi off";
    httpd_handle_t old = server;
    httpd_stop(old);                     // closes all connections
    server = NULL;
    lock();
    free(buffer.data);
    buffer.data = NULL;
    buffer.count = 0;
    unlock();
}
