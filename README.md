# ESP32 Mouse/Keyboard for BLE HID
ESP32 implementation for HID over GATT Keyboard and Mouse (Bluetooth Low Energy). Including serial API for external modules (compatible to Adafruit EZKey HID).

## Compatibility

Due to the wide variety of hardware & software combinations, it is hard to guarantee compatibility.
Nevertheless, we try to test this project with as much devices as possible.

Tested devices by the AsTeRICS team:

|    Device    | Mouse | Keyboard |
|--------------|-------|----------|
|PC with CSR 4.0 BT dongle, Debian Bullseye | yes | yes |
|Lenovo T440s, Debian Buster | yes | yes |
|MacBook Pro (Mid 2012) - macOS Mojave 10.14 | yes | yes |
|PC with CSR 4.0 BT dongle, Win10 Build 2004 | yes | yes |
|Lenovo T440s, Win10 Build 2004 in VirtualBox | no | no |
|Xiaomi Mi A1 - LineageOS 16.0 (Android 9) | yes | yes |
|Asus Nexus 7 (2013) - Android 6.0.1 | yes | yes | 
|iPad Air 2 (MGL12FD/A9 - iOS 13.3.1 | yes (Assistive Touch) | yes (Text input & accessible switch interface) |
|iPad Air 2 (MGL12FD/A9 - iOS 13.5.1 | yes (Assistive Touch) | yes (Text input & accessible switch interface) |
|iPad Pro 10.5" (MPHG2TY/A) - iOS 13.5.1 | yes (Assistive Touch) | yes (Text input & accessible switch interface) |
|iPad 6th Gen (MR7J2FD/A) - iOS 13.5.1 | yes (Assistive Touch) | yes (Text input & accessible switch interface) |


_Note:_ On some iPad devices, there might show up a notification in the Bluetooth menu, that this device may affect WiFi or Bluetooth performance.
You could ignore this error, according to [StackOverflow](https://apple.stackexchange.com/questions/386589/what-does-using-mx-anywhere-2s-may-affect-wi-fi-and-bluetooth-connectivity-mea) there is no clear
reason for this message, maybe it is related to the additional WiFi interface of the ESP32 (other user report this error if a normal mouse has an additional USB-dongle).

_Note:_ If you can report the compatibility status for a device, we would be happy to add a list of community tested devices, just open an issue with the label __device-testreport__.

## Building the ESP32 firmware

Please follow the step-by-step instructions of Espressif's ESP-IDF manual to setup the build infrastructure:
[Setup Toolchain](https://esp-idf.readthedocs.io/en/latest/get-started/index.html#setup-toolchain)

With `idf.py build` or `make` you can build this project.

With `idf.py -p (PORT) flash` or `make flash` you can upload this build to an ESP32

With `idf.py -p (PORT) monitor` or `make monitor` you can see the debug output (please use this output if you open an issue) or trigger basic test commands (mouse movement or a keyboard key press) on
a connected target.

__Note: Currently tested IDF version: release/v5.0 (other ones won't be supported!)__

### esp32miniBT vs. Arduino Nano Connect

This firmware is used on 2 different devices in context of our assistive devices:
* __esp32miniBT module__: This board is located in this repository and is used as addon for v2 FLipMouse, FABI and FLipPad PCBs which use either a TeensyLC or a ProMicro controller.
* __Arduino Nano RP2040 Connect__: Version 3 of FLipMouse and FLipPad (maybe FABI as well) use this Arduino board, where we have a RP2040 controller AND the ESP32 on the same board (more RAM, more flash, cheaper than 2 boards).

__Note:__ The default is the Arduino Nano RP2040 Connect (FLipMouse v3). For the esp32miniBT module, please select the type of board in `idf.py menuconfig`!
If you have built an older version in the same folder, delete the files `sdkconfig` and `sdkconfig.old` first, otherwise the new default settings are not used.

### Flashing the FLipMouse v3

This firmware is developed for ESP-IDF v6.1. There are two ways to install it:

* __With the updater of the FLipMouse__ (via its USB port, no other connection is necessary): build with `idf.py build`, then send `AT UG` to the FLipMouse and transfer
`build/esp32_mouse_keyboard.bin` with the script `update.py` of [esp32_addon_bootloader](https://github.com/asterics/esp32_addon_bootloader).
* __With ESP-IDF__: the Arduino needs the sketch `esp32_addon_bootloader.ino` (serial connection to the ESP32) and D2 has to be connected with GND.
    * `idf.py -b 115200 -p (PORT) app-flash` only writes the program: the updater and all pairings are kept. The updater must be installed already.
    * `idf.py -b 115200 -p (PORT) flash` also writes the partition table: works with every module, but the updater can't be used afterwards (until it is flashed again).

### Web GUI

`main/webgui.html.gz` is the web GUI of the [FabiWare](https://github.com/asterics/FabiWare) firmware. If it was changed there, use `python3 update_webgui.py (FabiWare folder)`.

__Note:__ If you want to use this firmware on a custom board, you can select the external UART interface settings in menuconfig; for our boards the pinning, baudrate and UART config is pre-defined.

# Usage via Console or second UART

## Control via stdin (make monitor)

For basic mouse and keyboard testing, some Bluetooth HID reports can be triggered via the 
keyboard when the make monitor console is running (see Espressif IDF docs: https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/tools/idf-monitor.html ).


|Key|Function   |Description|
|---|-----------|-----------|
|a  |Mouse left |Move mouse left by 30px (`MOUSE_SPEED` define) |
|s  |Mouse down |Move mouse down by 30px (`MOUSE_SPEED` define) |
|d  |Mouse right|Move mouse right by 30px (`MOUSE_SPEED` define) |
|w  |Mouse up   |Move mouse up by 30px (`MOUSE_SPEED` define) |
|l  |Click left |Mouse click right |
|r  |Click right|Mouse click left  |
|q  |Type 'y' (US layout)   |just for testing keyboard reports|



## Control via 2nd UART

This interface is primarily used to control mouse / keyboard activities via an external microcontroller.


### Commands

Each command is started with a '$' character, followed by a command name (uppercase letters) and a variable number of parameters.
A command must be terminated by a '\n' character (LF, ASCII value 10)!

_Note:_ We do not test these on a regular basis!

|Command|Function|Parameters|Description|
|-------|--------|----------|-----------|
|$ID|Get ID|--|Prints out the ID of this module (firmware version number)|
|$GP|Get BLE pairings|--|Prints out all paired devices' MAC adress and name, followed by `END`. The order is used for DP as well, starting with 0|
|$BP|Paired devices|see below|List, remove, prefer or block paired devices, log for troubleshooting|
|$WF|Wi-Fi|see below|Wi-Fi access point with web GUI (only Arduino Nano RP2040 Connect)|
|$LG|Log output|'0' - '2'|0: errors only (default), 1: all Bluetooth and Wi-Fi events and information of ESP-IDF, 2: also debug messages if they were compiled in (`idf.py menuconfig`, maximum log verbosity)|
|$GC|Get active BLE connections|--|Prints out connected paired devices' MAC adress. Ordered by connection occurance (first connected device is listed first)|
|$SW|Switch between devices|BT addr (001122334455)|Switch between connected devices, the given BT addr will receive the HID packets until it disconnects. Without address: automatic selection, see `$BP prefer`|
|$DP|Delete one pairing (or all) |number of pairing, given as ASCII-characer '0'-'9'|Deletes one pairing. The pairing number is determined by the command GP. If no parameter is given, all pairings are removed! The module is not restarted any more|
|$NAME|Set BLE device name|name as ASCII string|Set the device name to the given name. Restart required.|
|$UG|Initiating firmware update|--|Boot partition is set to 'factory', if available. Device is restarted and expects firmware (.bin) via UART2|
|$SV|Set a key/value pair |key value| Set a value to ESP32 NVS storage, e.g. "$SV testkey This is a testvalue". Note: no spaces in the key! Returns "OK xx/yy used/free" on success, NVS:"error code" otherwise.|
|$GV|Get a key/value pair |key| Get a value from ESP32 NVS storage, e.g. "$GV testkey". Note: no spaces in the key!|
|$CV|Clear all key/value pairs |--| Delete all stored key/value pairs from $SV.|

### Paired devices: $BP

Up to 3 devices (computers, phones) can be connected at the same time. HID reports are sent to the device selected by `$SW`, otherwise to the preferred
device if it is connected, otherwise to all connected devices.

|Command|Description|
|-------|-----------|
|`$BP list`|All paired devices as JSON: `{"devices":[{"address":"0-A1B2C3D4E5F6","name":"My phone","rule":"allow","connected":true,"stored":true,"active":true}],"max":15,"pairing":false,"oldKey":""}`. `active`: receives the HID reports. `oldKey`: address of a device which tried to connect with a pairing that does not exist any more; it has to be removed in the Bluetooth settings of this device|
|`$BP pair`, `$BP pair stop`|Pairing mode for 2 minutes. New devices can always connect as long as there is a free connection; the pairing mode closes the oldest one if there is none|
|`$BP remove <address>`|Deletes the pairing. The device is refused as long as it keeps trying to connect|
|`$BP prefer <address>`|Only this device receives the reports while it is connected|
|`$BP block <address>`|The device is disconnected and can't connect any more|
|`$BP allow <address>`|Resets `prefer` and `block`|
|`$BP log`|The last 48 Bluetooth events with their time in milliseconds, followed by `OK`|

Answers: `OK`, `E: <reason>`, or `?` for an unknown parameter.

### Web GUI via Wi-Fi: $WF

The module creates a Wi-Fi network without password (name: Bluetooth name and 4 digits) for one phone or computer. The web GUI opens automatically after connecting,
or manually at http://10.1.1.1.

|Command|Description|
|-------|-----------|
|`$WF on`|Switches Wi-Fi on. It is switched off automatically if no web GUI is connected for 10 minutes. Bluetooth remains active, but is slower|
|`$WF on nobt`|The same, but Bluetooth is paused. Only for troubleshooting: shows if a problem is caused by using both at the same time|
|`$WF off`|Switches Wi-Fi off|
|`$WF state`|`{"wifi":true,"name":"FM3-A1B2","address":"http://10.1.1.1","connected":false,"timeout":600}`|
|`$WF log`|The last 48 Wi-Fi events (including free memory), followed by `OK`|

The FLipMouse receives these messages: `WIFI:on`, `WIFI:off`, `WIFI:connected`, `WIFI:disconnected` (web GUI), and `WEB:<command>` for every AT command of the web GUI.
Its answers and reports have to be sent as `$WT <line>`.

### Troubleshooting Bluetooth and Wi-Fi with the FLipMouse

`AT BC <text>` of the FLipMouse sends a command to this module, its answers are shown in the same terminal.
The FLipMouse firmware FabiWare v4 also supports `$BP` and `$WF` directly as `AT BP` and `AT WF`. Example:

1. `AT BC $ID` must return the version of this firmware
2. `AT BC $LG1` shows all events immediately
3. Reproduce the problem
4. `AT BC $BP log` or `AT BC $WF log` prints the last events again, also if `$LG1` was not used. The logs are lost when the module is switched off
5. `AT BC $LG0`

Example for a new phone:
```
4821 0: connected 1-5A0102030405, not paired, address type 1, 1 of 3 connections
5210 0: host starts pairing: accepted
5633 0: key exchanged, type 0x02
5702 0: paired
5702 0: real address 0-A0B1C2D3E4F5
9105 name of the host: My phone (status 0x00)
```

### HID input

We use a format which is compatible to the Adafruit EZKey module, and added a few backwards compatible features.

__Mouse:__

|Byte 0|Byte 1|Byte 2|Byte 3|Byte 4|Byte 5|Byte 6|Byte 7|Byte 8|
|------|------|------|------|------|------|------|------|------|
| 0xFD | don't care | 0x03 | button mask | X-axis | Y-axis | wheel | don't care | don't care |


__Keyboard:__

_Note:_ currently we only support the US keyboard layout.

|Byte 0|Byte 1|Byte 2|Byte 3|Byte 4|Byte 5|Byte 6|Byte 7|Byte 8|
|------|------|------|------|------|------|------|------|------|
| 0xFD | modifier mask | 0x00   | keycode 1 | keycode 2 | keycode 3 | keycode 4 | keycode 5 | keycode 6 |

__Joystick:__


|Byte 0|Byte 1|Byte 2|Byte 3-8|Byte 9|Byte 10|Byte 11|Byte 12|Byte 13|
|------|------|------|------|------|------|------|------|------|
| 0xFD | don't care | 0x01  | X,Y,Z,Rz,Rx,Ry axis (each _int8_t_) | hat switch (0 is rest position; 1-8 are directions) | buttons 0-7 | buttons 8-15 | buttons 16-23 | buttons 24-31 |


## RAW HID input from sourcecode

If you want to change anything within the sourcecode, it is possible to send an HID report directly via:

```
hid_dev_send_report(hidd_le_env.gatt_if, hid_conn_id,
                  HID_RPT_ID_MOUSE_IN, HID_REPORT_TYPE_INPUT, HID_MOUSE_IN_RPT_LEN, mouse_report);
```

Use according `HID_RPT_ID_*`/`HID_*_IN_RPT_LEN`, depending on input type (mouse, keyboard).
The HID report data is located in array, passed as last parameter of `hid_dev_send_report`.

## Mouse & Keyboard input from sourcecode

Please use the functions provided by `esp_hidd_prf_api.c`.


## Credits and many thanks to:
- Paul Stoffregen for the implementation of the keyboard layouts for his Teensyduino project: www.pjrc.com
- Neil Kolban for his great contributions to the ESP32 SW (in particular the Bluetooth support): https://github.com/nkolban
- Chegewara for help and support

and to Espressif for providing the HID implementation within the esp-idf.

