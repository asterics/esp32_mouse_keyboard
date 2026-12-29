/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
 * MA 02110-1301, USA.
 *
 * Copyright 2023:
 * Benjamin Aigner <beni@asterics-foundation.org>,<aignerb@technikum-wien.at>
 * 
 * Copyright 2020-2021:
 * Benjamin Aigner <beni@asterics-foundation.org>,<aignerb@technikum-wien.at>, 
 * Junaid Khan <junaid.khan.wien@gmail.com>
 *
 * This file is mostly based on the Espressif ESP32 BLE HID example.
 * Adaption were made for:
 * * UART interface
 * * console input for testing purposes
 * * Joystick support (replacing vendor report)
 * * command input via UART for controlling the BLE interface (get & delete pairings,...)
 * * Firmware update possible via UART (factory partition required)
 * * several connected hosts, rules for paired hosts: see hosts.h
 * * web GUI via Wi-Fi: see accesspoint.h, webserver.h
 *
 */

/* Original license text:
   This example code is in the Public Domain (or CC0 licensed, at your option.)
   Unless required by applicable law or agreed to in writing, this software is
   distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_bt.h"

#include "esp_hidd_prf_api.h"
#include "esp_bt_defs.h"
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_gatt_defs.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "hid_dev.h"
#include "config.h"
#include "esp_ota_ops.h"
#include "esp_flash.h"
#include "eventlog.h"
#include "hosts.h"
#include "link.h"
#if CONFIG_MODULE_WIFI
  #include "accesspoint.h"
  #include "webserver.h"
#endif

/**
 * Brief:
 * This example Implemented BLE HID device profile related functions, in which the HID device
 * has 4 Reports (1 is mouse, 2 is keyboard and LED, 3 is Consumer Devices, 4 is Vendor devices).
 * Users can choose different reports according to their own application scenarios.
 * BLE HID profile inheritance and USB HID class.
 */

/**
 * Note:
 * 1. Update connection parameters are not allowed during iPhone HID encryption, slave turns
 * off the ability to automatically update connection parameters during encryption.
 * 2. After our HID device is connected, the iPhones write 1 to the Report Characteristic Configuration Descriptor,
 * even if the HID encryption is not completed. This should actually be written 1 after the HID encryption is completed.
 * we modify the permissions of the Report Characteristic Configuration Descriptor to `ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE_ENCRYPTED`.
 * if you got `GATT_INSUF_ENCRYPTION` error, please ignore.
 */

#define HID_DEMO_TAG "HID_DEMO"



/** @warning Currently (07.2020) whitelisting devices is still not possible for all devices,
 * because many BT devices use resolvable random addresses, this seems to unsupported:
 * https://github.com/espressif/esp-idf/issues/1368
 * https://github.com/espressif/esp-idf/issues/2262
 * Therefore, if we enable pairing only on request, it is not possible to connect
 * to the ESP32 anymore. Either the ESP32 is visible by all devices or none.
 *
 * To circumvent any problems with this repository, if the config for
 * disabled pairing by default is active, we throw an error here.
 * @todo Check regularily for updates on the above mentioned issues.
 **/
#if CONFIG_MODULE_BT_PAIRING
#error "Sorry, currently the BT controller of the ESP32 does NOT support whitelisting. Please deactivate the pairing on demand option in make menuconfig!"
#endif

/** @brief NVS handle to store key/value pairs via UART
 * 
 * In NVS, we store arbitrary values, which are sent via UART.
 * This can(will) be used for storing different values from the
 * GUI on the ESP32. */
nvs_handle nvs_storage_h;

/** 2nd UART unit number for RX/TX of commands
 * Previously we used a define via KConfig to set the UART number.
 * Because we need to detect on the fly if we are on an Arduino RP2040 Connect
 * or on a Bluetooth addon, this value is set in a variable now. */
int ext_uart_num = 0;

/** 2nd UART unit RX pin */
int ext_uart_rx = -1;

/** 2nd UART unit TX pin */
int ext_uart_tx = -1;

/** pin number for indicator LED
 * Was also a KConfig define for all available builds, now it is fixed
 * for FABI/FM/FP builds depending on Arduino or addon board.
 * For other modules or custom builds, it can be defined via idf.py menuconfig. */
int indicator_led = -1;

#define MOUSE_SPEED 30
#define MAX_CMDLEN  100
#define UART_RX_BUFFER  4096   // answers for the web GUI are received at full speed
#define UART_TX_BUFFER  1024

#define EXT_UART_TAG "EXT_UART"
#define CONSOLE_UART_TAG "CONSOLE_UART"

static config_data_t config;

#define CMDSTATE_IDLE 0
#define CMDSTATE_GET_RAW 1
#define CMDSTATE_GET_ASCII 2
#define CMDSTATE_WEB_TEXT 3    // a line for the web GUI: is passed on immediately, can have any length

struct cmdBuf {
	//current state of the parser, CMD_STATE*
    int state;
    //if a fixed length command is issued, we store expected length here
    int expectedBytes;
    int bufferLength;
    //answers are sent to the external UART (-> FLipMouse/FABI GUI on PC) or to the debug console
    print_t print;
    uint8_t buf[MAX_CMDLEN];
};

static uint8_t hidd_service_uuid128[] = {
    /* LSB <--------------------------------------------------------------------------------> MSB */
    //first uuid, 16bit, [12],[13] is the value
    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0x12, 0x18, 0x00, 0x00,
};

static esp_ble_adv_data_t hidd_adv_data = {
    .set_scan_rsp = false,
    //it's always that crappy iOS stuff:
    //09.2026->include name & include TX power set to false, otherwise it is not found at all (but works on every other platform)
    .include_name = true,
    .include_txpower = false,
    .min_interval = 0x000A, //slave connection min interval, Time = min_interval * 1.25 msec
    .max_interval = 0x0010, //slave connection max interval, Time = max_interval * 1.25 msec
    /** @note: HID generic appearance does not work on some iOS/Amazon FireTV Sticks, see https://github.com/asterics/esp32_mouse_keyboard/issues/52 */
    .appearance = 0x03c2,       //HID Mouse (keyboard: 0x03c1)
    .manufacturer_len = 0,
    .p_manufacturer_data =  NULL,
    .service_data_len = 0,
    .p_service_data = NULL,
    .service_uuid_len = sizeof(hidd_service_uuid128),
    .p_service_uuid = hidd_service_uuid128,
    .flag = 0x6,
};

int get_int(const char * input, int index, int * value)
{
    int sign=1, result=0, valid=0;

    while (input[index]==' ') index++;   // skip leading spaces
    if (input[index]=='-') {
        sign=-1;
        index++;
    }
    while ((input[index]>='0') && (input[index]<='9'))
    {
        result= result*10+input[index]-'0';
        valid=1;
        index++;
    }
    while (input[index]==' ') index++;  // skip trailing spaces
    if (input[index]==',') index++;     // or a comma

    if (valid) {
        *value = result*sign;
        return (index);
    }
    return(0);
}

void update_config()
{
    nvs_handle my_handle;
    esp_err_t err = nvs_open("config_c", NVS_READWRITE, &my_handle);
    if(err != ESP_OK) ESP_LOGE("MAIN","error opening NVS");
    err = nvs_set_str(my_handle, "btname", config.bt_device_name);
    if(err != ESP_OK) ESP_LOGE("MAIN","error saving NVS - bt name");
    err = nvs_set_u8(my_handle, "locale", config.locale);
    if(err != ESP_OK) ESP_LOGE("MAIN","error saving NVS - locale");
    err = nvs_set_u8(my_handle, "joyactive", config.joystick_active);
    if(err != ESP_OK) ESP_LOGE("MAIN","error saving NVS - joystick state");
    err = nvs_commit(my_handle);
    if(err != ESP_OK) ESP_LOGE("MAIN","error committing NVS");
    nvs_close(my_handle);
}


static void hidd_event_callback(esp_hidd_cb_event_t event, esp_hidd_cb_param_t *param)
{
    if ((event == ESP_HIDD_EVENT_REG_FINISH) && (param->init_finish.state == ESP_HIDD_INIT_OK)) {
        esp_ble_gap_set_device_name(config.bt_device_name);
        esp_ble_gap_config_adv_data(&hidd_adv_data);   // advertising is started afterwards by hosts.c
    }
    hostsHidEvent(event, param);
}

/** Tasks which are not triggered by a command or event */
static void manager_task(void *parameter)
{
    while (true) {
        hostsUpdate();
#if CONFIG_MODULE_WIFI
        accessPointUpdate();
#endif
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/** $GV <key> */
static void getValue(const char *key, print_t print)
{
    char *value = NULL;
    size_t size;
    esp_err_t error = nvs_get_str(nvs_storage_h, key, NULL, &size);
    if (error == ESP_OK) {
        value = malloc(size);
        error = value ? nvs_get_str(nvs_storage_h, key, value, &size) : ESP_ERR_NO_MEM;
    }
    print("NVS:%s\r\n", (error == ESP_OK) ? value : esp_err_to_name(error));
    free(value);
}

/** $SV <key> <value> */
static void setValue(char *parameter, print_t print)
{
    char *value = strchr(parameter, ' ');
    if (!value) {
        print("NVS:ESP_ERR_NVS_NO_VALUE\r\n");
        return;
    }
    *value++ = 0;
    esp_err_t error = nvs_set_str(nvs_storage_h, parameter, value);
    if (error == ESP_OK) error = nvs_commit(nvs_storage_h);
    if (error != ESP_OK) {
        print("NVS:%s\r\n", esp_err_to_name(error));
        return;
    }
    nvs_stats_t stats;
    nvs_get_stats(NULL, &stats);
    print("NVS:OK %d/%d - used/free\r\n", (int)stats.used_entries, (int)stats.free_entries);
}

/** $UG: restarts into the "factory partition", which contains the updater */
static void startUpdate(print_t print)
{
    const esp_partition_t *factory = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if (!factory || (esp_ota_set_boot_partition(factory) != ESP_OK)) {
        print("OTA:not possible\r\n");
        return;
    }
    print("OTA:start\r\n");
    uart_wait_tx_done(ext_uart_num, pdMS_TO_TICKS(100));
    //LED off
    #if CONFIG_MODULE_NANO
    gpio_set_level(indicator_led, 1);
    #endif
    #if CONFIG_MODULE_MINIBT
    gpio_set_level(indicator_led, 0);
    #endif
    esp_restart();
}

/** @return parameter of the command, NULL if it is another command */
static char *getParameter(char *input, const char *command)
{
    size_t length = strlen(command);
    if (strncmp(input, command, length) || (input[length] && (input[length] != ' '))) return NULL;
    input += length;
    while (*input == ' ') input++;
    return input;
}

void processCommand(struct cmdBuf *cmdBuffer)
{
  //commands:
  // $ID
  // $BP <list, pair, pair stop, remove <address>, prefer <address>, block <address>, allow <address>, log>: paired devices, see README.md
  // $WF <on, on nobt, off, state, log>: Wi-Fi access point with web GUI, see README.md
  // $WT <text> line for the web GUI: answer to a command, or a report. See uart_parse_command
  // $GP get paired devices
  // $DPx (number of paired device, starting with 0. Without number: all)
  // $SW aabbccddeeff (select a BT addr to send the HID commands to. Without address: all connected devices)
  // $GC get connected devices
  // $NAME set name of bluetooth device
  // $JPx (0,1) en- / disable the joystick interface (for iOS compatibility) [available if compiled with Joystick support]
  // $APx (0-4) Set the appearance value for advertising (0x03C0 - 0x03C4; default is mouse). See https://specificationrefs.bluetooth.com/assigned-values/Appearance%20Values.pdf page 8
  // $GV <key>  get the value of the given key from NVS. Note: no spaces in <key>! max. key length: 15
  // $SV <key> <value> set the value of the given key & store to NVS. Note: no spaces in <key>!
  // $CV clear all key/value pairs set with $SV
  // $UG start flash update by searching for factory partition and rebooting there. Warning: not possible to boot back without flashing!
  // $LGx (0,1,2): enable / disable logging system of ESP32.0 is level error, 1 is level info, 2 is level debug

  if(cmdBuffer->bufferLength < 2) return;
  char *input = (char *) cmdBuffer->buf;
  char *parameter;
  print_t print = cmdBuffer->print;

  #if CONFIG_MODULE_USEJOYSTICK
  if(strncmp(input,"JP",2) == 0)
  {
    config.joystick_active = (input[2] && (input[2] != '0')) ? 1 : 0;   //used after the next start
    update_config();
    print("JS:%d\r\n", config.joystick_active);
    return;
  }
  #endif

  if(strncmp(input,"AP", 2) == 0)
  {
    uint8_t appv = input[2] - '0';
    if(appv <= 4)
    {
      nvs_set_u8(nvs_storage_h,"BLEAPPEAR",appv);                        //used after the next start
      nvs_commit(nvs_storage_h);
      print("AP:%d\r\n", appv);
    }
    else print("AP:invalid number, AP0-AP4\r\n");
    return;
  }

  if((strncmp(input,"LG",2) == 0) && (input[2] >= '0') && (input[2] <= '2'))
  {
    static const esp_log_level_t levels[] = {ESP_LOG_ERROR, ESP_LOG_INFO, ESP_LOG_DEBUG};
    esp_log_level_set("*", levels[input[2] - '0']);
    print("LOG:%c\r\n", input[2]);
    return;
  }

  if(strncmp(input,"CV", 2) == 0)
  {
    nvs_erase_all(nvs_storage_h);
    nvs_commit(nvs_storage_h);
    print("NVS:OK\r\n");
    return;
  }
  if((parameter = getParameter(input,"GV"))) { getValue(parameter, print); return; }
  if((parameter = getParameter(input,"SV"))) { setValue(parameter, print); return; }

  if(strcmp(input,"ID") == 0) { print("%s\r\n", MODULE_ID); return; }

  if((parameter = getParameter(input,"BP"))) { hostsCommand(parameter, print); return; }
  #if CONFIG_MODULE_WIFI
  if((parameter = getParameter(input,"WF"))) { accessPointCommand(parameter, print); return; }
  #endif
  if(strcmp(input,"GC") == 0) { hostsPrintConnected(print); return; }
  if(strcmp(input,"GP") == 0) { hostsPrintPaired(print); return; }
  if((parameter = getParameter(input,"SW")))
  {
    if(!hostsSelect(parameter)) ESP_LOGW(EXT_UART_TAG,"SW: this device is not connected");
    return;
  }
  if(strncmp(input,"DP", 2) == 0)
  {
    int index;
    if(!get_int(input,2,&index)) index = -1;                             //all
    if(!hostsRemove(index)) ESP_LOGW(EXT_UART_TAG,"DP: number out of range");
    return;
  }

  if((parameter = getParameter(input,"NAME")))
  {
    if((strlen(parameter) >= 2) && (strlen(parameter) < MAX_BT_DEVICENAME_LENGTH))
    {
      strcpy(config.bt_device_name, parameter);                          //used after the next start
      update_config();
    }
    else ESP_LOGW(EXT_UART_TAG,"NAME: given bt name is too long or too short");
    return;
  }

  if(strcmp(input, "UG") == 0) { startUpdate(print); return; }

  ESP_LOGW(EXT_UART_TAG,"No command executed with: %s",input);
}

/** Mouse, keyboard or joystick report: 0xFD, followed by these bytes */
static void processReport(uint8_t *report)
{
    if (!hostsConnected()) return;
    switch (report[1]) {
        case 0x00: hostsSendKeyboard(report[0], &report[2]); break;
        case 0x01: hostsSendJoystick(&report[2]); break;
        case 0x03: hostsSendMouse(report[2], report[3], report[4], report[5]); break;
        default: ESP_LOGW(EXT_UART_TAG,"Unknown RAW HID packet");
    }
}

void uart_parse_command (uint8_t character, struct cmdBuf * cmdBuffer)
{
    switch (cmdBuffer->state) {

    case CMDSTATE_IDLE:
        if (character==0xfd) {
            cmdBuffer->bufferLength=0;
            cmdBuffer->expectedBytes=8;   // 8 bytes for raw report size
            cmdBuffer->state=CMDSTATE_GET_RAW;
        }
        else if (character == '$') {
            cmdBuffer->bufferLength=0;   // we will read an ASCII-command until CR or LF
            cmdBuffer->state=CMDSTATE_GET_ASCII;
        }
        break;

    case CMDSTATE_GET_RAW:
        cmdBuffer->buf[cmdBuffer->bufferLength]=character;
        if ((cmdBuffer->bufferLength == 1) && (character==0x01)) { // we have a joystick report: increase by 5 bytes
            cmdBuffer->expectedBytes += 5;
            //ESP_LOGI(EXT_UART_TAG,"expecting 5 more bytes for joystick");
        }

        cmdBuffer->bufferLength++;
        cmdBuffer->expectedBytes--;
        if (!cmdBuffer->expectedBytes) {
            processReport(cmdBuffer->buf);
            cmdBuffer->state=CMDSTATE_IDLE;
        }
        break;

    case CMDSTATE_GET_ASCII:
        // collect a command string until CR or LF are received
        if ((character==0x0d) || (character==0x0a))  {
            cmdBuffer->buf[cmdBuffer->bufferLength]=0;
            processCommand(cmdBuffer);
            cmdBuffer->state=CMDSTATE_IDLE;
        } else {
            if (cmdBuffer->bufferLength < MAX_CMDLEN-1)
                cmdBuffer->buf[cmdBuffer->bufferLength++]=character;
#if CONFIG_MODULE_WIFI
            if ((cmdBuffer->bufferLength == 3) && (memcmp(cmdBuffer->buf, "WT ", 3) == 0)) cmdBuffer->state=CMDSTATE_WEB_TEXT;
#endif
        }
        break;

#if CONFIG_MODULE_WIFI
    case CMDSTATE_WEB_TEXT:
        webWrite(character);
        if (character == '\n') cmdBuffer->state=CMDSTATE_IDLE;
        break;
#endif

    default:
        cmdBuffer->state=CMDSTATE_IDLE;
    }
}


void uart_external_task(void *pvParameters)
{
    static uint8_t data[256];
    struct cmdBuf cmdBuffer;
    QueueHandle_t events;
    #if CONFIG_MODULE_MINIBT
      int changePinning = 0;
      /*  determine if we should switch RX/TX pins.  */
      /*   we enable the RX pin as GPIO with pull-down.
       * 	 if "1" is read, this is the "real" RX pin. If not, it
       *   should be the TX pin. */
      
      gpio_config_t io_conf;
      //disable interrupt
      io_conf.intr_type = GPIO_INTR_DISABLE;
      //set as output mode
      io_conf.mode = GPIO_MODE_INPUT;
      //bit mask, we want to set the RX pin as input
      io_conf.pin_bit_mask = (1ULL<<ext_uart_rx);
      //disable pull-down mode
      io_conf.pull_down_en = 1;
      //disable pull-up mode
      io_conf.pull_up_en = 0;
      //configure GPIO with the given settings
      gpio_config(&io_conf);
      
      vTaskDelay(1);
      
      if(!gpio_get_level(ext_uart_rx))
      {
        ESP_LOGW(EXT_UART_TAG,"Switching pins!");
        changePinning = 1;
      }
    #endif


    //Install UART driver, and get the queue.
    esp_err_t ret = ESP_OK;
    uart_config_t uart_config = {
	/** on esp32miniBT module we use 9k6 for backwards compatibility
	 * on Arduino Nano Connect with the uBlox Nina module we use
	 * UART0 at 115k2 */
        .baud_rate = 9600,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    
    #if CONFIG_MODULE_NANO
      uart_config.baud_rate = 115200;
    #endif
    
    //update UART config
    ret = uart_param_config(ext_uart_num, &uart_config);
    if(ret != ESP_OK)
    {
        ESP_LOGE(EXT_UART_TAG,"external UART param config failed");
    }

    //set IO pins
    #if CONFIG_MODULE_MINIBT
      if(changePinning) ret = uart_set_pin(ext_uart_num, ext_uart_rx, ext_uart_tx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
      else ret = uart_set_pin(ext_uart_num, ext_uart_tx, ext_uart_rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
      if(ret != ESP_OK)
      {
        ESP_LOGE(EXT_UART_TAG,"external UART set pin failed");
      }
    #endif
    uart_driver_install(ext_uart_num, UART_RX_BUFFER, UART_TX_BUFFER, 10, &events, 0);
    #if CONFIG_MODULE_NANO
      linkInit(ext_uart_num, true);     //the log output uses the same UART
    #else
      linkInit(ext_uart_num, false);
    #endif

    ESP_LOGI(EXT_UART_TAG,"external UART processing task started");
    cmdBuffer.state=CMDSTATE_IDLE;
    cmdBuffer.print = linkPrintf;

    while(1)
    {
        // waits for one byte, then reads everything which is available
        int length = uart_read_bytes(ext_uart_num, data, 1, portMAX_DELAY);
        size_t available = 0;
        uart_get_buffered_data_len(ext_uart_num, &available);
        if((length == 1) && available) length += uart_read_bytes(ext_uart_num, data + 1, (available < sizeof(data)) ? available : sizeof(data) - 1, 0);
        for(int i = 0; i < length; i++) uart_parse_command(data[i], &cmdBuffer);
#if CONFIG_MODULE_WIFI
        webFlush();
#endif
        uart_event_t event;
        while(xQueueReceive(events, &event, 0))
        {
            if((event.type != UART_FIFO_OVF) && (event.type != UART_BUFFER_FULL)) continue;
            logEvent(LOG_WIFI, "error: serial data from the FLipMouse / FABI lost");
        }
    }
}

void blink_task(void *pvParameter)
{
    // Initialize GPIO pins
    //gpio_pad_select_gpio(indicator_led);
    gpio_set_direction(indicator_led, GPIO_MODE_OUTPUT);
    int blinkTime;

    while(1) {
		
        if (hostsConnected()) blinkTime=1000;
        else blinkTime=250;

        /* Blink off (output low) */
        gpio_set_level(indicator_led, 0);
        vTaskDelay(blinkTime / portTICK_PERIOD_MS);
        /* Blink on (output high) */
        gpio_set_level(indicator_led, 1);
        vTaskDelay(blinkTime / portTICK_PERIOD_MS);
    }
}

#if CONFIG_MODULE_MINIBT
void uart_console_task(void *pvParameters)
{
    char character;
    uint8_t key[6] = {28}, noKey[6] = {0};
		//use input as HID test OR as input to processCommand (test commands)
		uint8_t hid_or_command = 0;
    struct cmdBuf commands;
    commands.print = consolePrintf;
    commands.state=CMDSTATE_IDLE;
    #if CONFIG_MODULE_USEJOYSTICK
		uint8_t joy[11] = {0};
    #endif

    //Install UART driver, and get the queue.
    uart_driver_install(CONSOLE_UART_NUM, UART_HW_FIFO_LEN(CONSOLE_UART_NUM) * 2, UART_HW_FIFO_LEN(CONSOLE_UART_NUM) * 2, 0, NULL, 0);

    ESP_LOGI("UART","console UART processing task started");

    while(1)
    {
        // read single byte
        uart_read_bytes(CONSOLE_UART_NUM, (uint8_t*) &character, 1, portMAX_DELAY);
          //enable character forwarding to command parser (used to test the commands)
          if(character == '$' && hid_or_command == 0) hid_or_command = 1;
          //if command mode is enabled, forward to uart_parse_command and continue with next character receiving.
          if(hid_or_command == 1)
          {
            uart_parse_command(character,&commands);
            if(commands.state == CMDSTATE_IDLE) hid_or_command = 0;
            continue;
          }

        //if not in command mode, issue HID test commands.
        if(!hostsConnected()) {
            ESP_LOGI(CONSOLE_UART_TAG,"Not connected, ignoring '%c'", character);
        } else {
            switch (character) {
            case 'm': hostsSendConsumer(HID_CONSUMER_MUTE); break;
            case 'p': hostsSendConsumer(HID_CONSUMER_VOLUME_UP); break;
            case 'o': hostsSendConsumer(HID_CONSUMER_VOLUME_DOWN); break;
    #if CONFIG_MODULE_USEJOYSTICK
            case '1': joy[8] = 0x01; hostsSendJoystick(joy); break;     //button 1
            case '2': memset(joy, 0, sizeof(joy)); hostsSendJoystick(joy); break;
            case '3': joy[0] = 127; hostsSendJoystick(joy); break;      //axis 1
            case '4': joy[0] = 0xFF; hostsSendJoystick(joy); break;
    #endif
            case 'a': hostsSendMouse(0, -MOUSE_SPEED, 0, 0); break;
            case 's': hostsSendMouse(0, 0, MOUSE_SPEED, 0); break;
            case 'd': hostsSendMouse(0, MOUSE_SPEED, 0, 0); break;
            case 'w': hostsSendMouse(0, 0, -MOUSE_SPEED, 0); break;
            case 'l': hostsSendMouse(1 << 0, 0, 0, 0); hostsSendMouse(0, 0, 0, 0); break;
            case 'r': hostsSendMouse(1 << 1, 0, 0, 0); hostsSendMouse(0, 0, 0, 0); break;
            case 'q': hostsSendKeyboard(0, key); hostsSendKeyboard(0, noKey); break;    //y (z for QWERTZ)
            default:
                ESP_LOGI(CONSOLE_UART_TAG,"received: %d, no HID action",character);
                break;
            }
        }
    }
}
#endif

void app_main(void)
{
    esp_err_t ret;
    
    //set external UART number according to setup
    //and setup anything pin related.
    #if CONFIG_USE_AS_FLIPMOUSE_FABI
      #if CONFIG_MODULE_NANO
        //if we have this firmware on the Arduino,
        //we should disable logging on startup.
        esp_log_level_set("*",ESP_LOG_ERROR);
        ext_uart_num = UART_NUM_0;
        //GPIO26 is blue; 25 is green and 27 red
        indicator_led = GPIO_NUM_26;
      #endif
      #if CONFIG_MODULE_MINIBT
        ext_uart_num = UART_NUM_2;
        ext_uart_rx = GPIO_NUM_17;
        ext_uart_tx = GPIO_NUM_16;
        indicator_led = GPIO_NUM_5;
      #endif
    #else
      ext_uart_num = CONFIG_MODULE_UART_NR;
      ext_uart_rx = CONFIG_MODULE_RX_PIN;
      ext_uart_tx = CONFIG_MODULE_TX_PIN;
      indicator_led = CONFIG_MODULE_LED_PIN;
    #endif

    // Initialize NVS.
    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK( ret );

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(HID_DEMO_TAG, "%s initialize controller failed\n", __func__);
        return;
    }

    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret) {
        ESP_LOGE(HID_DEMO_TAG, "%s enable controller failed\n", __func__);
        return;
    }

    ret = esp_bluedroid_init();
    if (ret) {
        ESP_LOGE(HID_DEMO_TAG, "%s init bluedroid failed\n", __func__);
        return;
    }

    ret = esp_bluedroid_enable();
    if (ret) {
        ESP_LOGE(HID_DEMO_TAG, "%s init bluedroid failed\n", __func__);
        return;
    }

    if((ret = esp_hidd_profile_init()) != ESP_OK) {
        ESP_LOGE(HID_DEMO_TAG, "%s init bluedroid failed\n", __func__);
    }
    
    hostsInit();

    //open NVS handle for key/value storage via UART
    ESP_LOGI("MAIN","opening NVS handle for key/value storage");
    ret = nvs_open("kvstorage", NVS_READWRITE, &nvs_storage_h);
    if(ret != ESP_OK) ESP_LOGE("MAIN","error opening NVS for key/value storage");
    
    //read the appearance value for advertising
    uint8_t advapp;
    ret = nvs_get_u8(nvs_storage_h,"BLEAPPEAR",&advapp);
    if(ret == ESP_OK)
    {
      ESP_LOGI("MAIN","Setting appearance to 0x03C%d",advapp);
      hidd_adv_data.appearance = 0x03C0 + advapp;
    }
    
    // Read config
    nvs_handle my_handle;
    ESP_LOGI("MAIN","loading configuration from NVS");
    ret = nvs_open("config_c", NVS_READWRITE, &my_handle);
    if(ret != ESP_OK) ESP_LOGE("MAIN","error opening NVS");
    size_t available_size = MAX_BT_DEVICENAME_LENGTH;
    strcpy(config.bt_device_name, GATTS_TAG);
    nvs_get_str (my_handle, "btname", config.bt_device_name, &available_size);
    if(ret != ESP_OK)
    {
        ESP_LOGI("MAIN","error reading NVS - bt name, setting to default");
        strcpy(config.bt_device_name, GATTS_TAG);
    } else ESP_LOGI("MAIN","bt device name is: %s",config.bt_device_name);

    //get from NVS if the joystick should be registered
    #if CONFIG_MODULE_USEJOYSTICK
    config.joystick_active = 0;
    nvs_get_u8(my_handle, "joyactive", &config.joystick_active);
    ESP_LOGI("MAIN","Joystick: %d",config.joystick_active);
    #endif
    
    //get locale
    ret = nvs_get_u8(my_handle, "locale", &config.locale);
    //if(ret != ESP_OK || config.locale >= LAYOUT_MAX)
    ///@todo implement keyboard layouts.
    if(ret != ESP_OK)
    {
        ESP_LOGI("MAIN","error reading NVS - locale, setting to US_INTERNATIONAL");
        //config.locale = LAYOUT_US_INTERNATIONAL;
    } else ESP_LOGI("MAIN","locale code is : %d",config.locale);
    nvs_close(my_handle);
    ///@todo How to handle the locale here? We have the memory for full lookups on the ESP32, but how to communicate this with the Teensy?
    
    ///register the callback function to the gap module
    esp_ble_gap_register_callback(hostsGapEvent);
    esp_hidd_register_callbacks(hidd_event_callback,config.joystick_active);
    hostsStartClient();

    /* set the security iocap & auth_req & key size & init key response key parameters to the stack*/
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_BOND;     //bonding with peer device after authentication
    esp_ble_io_cap_t iocap = ESP_IO_CAP_NONE;           //set the IO capability to No output No input
    uint8_t key_size = 16;      //the key size should be 7~16 bytes
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t rsp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(uint8_t));
    /* If your BLE device act as a Slave, the init_key means you hope which types of key of the master should distribute to you,
    and the response key means which key you can distribute to the Master;
    If your BLE device act as a master, the response key means you hope which types of key of the slave should distribute to you,
    and the init key means which key you can distribute to the slave. */
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(uint8_t));
    
#if CONFIG_MODULE_WIFI
    accessPointInit(config.bt_device_name);
#endif

    //tasks which process commands: only after everything else is initialised
    //a console for HID debugging (sending simple mouse/kbd commands) is not available on Arduino RP2040 Connect.
    #if CONFIG_MODULE_MINIBT
      xTaskCreate(&uart_console_task,  "console", 4096, NULL, configMAX_PRIORITIES-1, NULL);
    #endif
    xTaskCreate(&uart_external_task, "external", 4096, NULL, configMAX_PRIORITIES-1, NULL);
    ///@todo maybe reduce stack size for blink task? 4k words for blinky :-)?
    xTaskCreate(&blink_task, "blink", 4096, NULL, configMAX_PRIORITIES-1, NULL);
    
    xTaskCreate(&manager_task, "manager", 4096, NULL, 5, NULL);
}
