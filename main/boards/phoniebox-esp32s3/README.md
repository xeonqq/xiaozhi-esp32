# Phoniebox ESP32-S3

ESP32-S3 port of the Phoniebox board. It keeps the XiaoZhi voice assistant and
adds a Phoniebox-style RFID music player: present an RFID tag and the matching
folder or file on the SD card is played. A small web interface manages tag
assignments and playback.

The Phoniebox logic is shared with `phoniebox-esp32`; only the pin map and the
target differ. The classic ESP32 pin numbers must not be reused on an ESP32-S3
because GPIO26-32 are the SPI flash pins, GPIO33-37 are the octal PSRAM data
lines, GPIO19/20 are USB, and GPIO43/44 are UART0.

## Hardware

| Function | Signal | GPIO |
| --- | --- | --- |
| Shared SPI | SCK | 12 |
| Shared SPI | MOSI | 11 |
| Shared SPI | MISO | 13 |
| SD card | CS | 21 |
| MFRC522 / RC522 | CS | 18 |
| MFRC522 / RC522 | RST | 17 |
| MFRC522 / RC522 | IRQ (optional) | 8 |
| MAX98357A | BCLK | 15 |
| MAX98357A | LRC / WS | 16 |
| MAX98357A | DIN | 7 |
| INMP441 | SCK | 5 |
| INMP441 | WS | 4 |
| INMP441 | SD | 6 |
| OLED | SDA | 41 |
| OLED | SCL | 42 |
| Next button | to GND | 40 |
| Previous button | to GND | 39 |
| Play / pause button | to GND | 38 |
| Chat / Wi-Fi config | BOOT | 0 |

Notes:

- The audio and OLED pins match `bread-compact-wifi`, so this board can be
  used on a generic ESP32-S3-WROOM-1 N16R8 dev board.
- GPIO11/12/13 are the ESP32-S3 SPI2 IOMUX pins (MOSI/SCK/MISO). Do not use
  GPIO9/10/14 for chip selects: they are the SPI2 IOMUX CS/HD/WP pins and
  conflict with the bus.
- Use a 3.3 V supply for the SD card and the RC522. The MAX98357A may be
  powered from 5 V; share ground with the ESP32.
- Both 4-byte UID tags (MIFARE Classic) and 7-byte UID tags (NTAG,
  MIFARE Ultralight, DESFire and similar) are supported. A 7-byte UID
  produces a 14-character UID string in the web interface.
- The OLED is optional. If it does not respond the firmware continues
  without a display. Both SSD1306 and SH1106 128x64 panels are supported
  through separate build variants; they use the same I2C wiring.
- The RC522 receiver gain defaults to 4 (33 dB, the chip reset value and the
  value used by the common Linux/Phoniebox driver) and is controlled by
  `CONFIG_PHONIEBOX_RC522_RX_GAIN` (0-7). Higher values increase read range but
  can saturate the receiver when a tag is held directly against the antenna, so
  try 3-6 if detection is unreliable rather than jumping to 7.

## SD card layout

The card must be FAT32 and is mounted at `/sdcard`. Any folder can be assigned
to a tag. Supported files: MP3, WAV, FLAC, M4A, AAC and OGG.

```
/sdcard
  /music
    /bedtime
      01 - Goodnight.mp3
      02 - Sleep Tight.mp3
    /animals
      cat.mp3
  single-song.mp3
```

## First use

1. Flash the firmware. The device starts the normal XiaoZhi Wi-Fi setup; use
   the BOOT button as usual to enter Wi-Fi configuration mode.
2. Join the same network and open `http://<device-ip>:8080/` in a browser.
   Port 8080 is used so the Phoniebox web UI does not conflict with the
   XiaoZhi Wi-Fi configuration portal on port 80.
3. Present an unassigned tag. Its UID appears as "last scanned card".
4. Choose a folder or file and a friendly name, then save.
5. Present the tag again to play.

Tag assignments are stored in NVS, so they survive reboots and firmware
updates.

## Web API

| Method | Path | Purpose |
| --- | --- | --- |
| GET | `/` | Web interface |
| GET | `/api/status` | Player, storage, RFID and tag status |
| GET | `/api/tags` | List tag assignments |
| POST | `/api/tags` | `{"uid":"...","path":"/sdcard/...","name":"..."}` |
| DELETE | `/api/tags?uid=...` | Remove an assignment |
| GET | `/api/fs?path=/sdcard` | Browse folders and files |
| POST | `/api/play` | `{"path":"/sdcard/..."}` |
| POST | `/api/control` | `{"action":"pause"\|"resume"\|"toggle"\|"next"\|"previous"\|"stop"\|"volume","volume":0..100}` |

## Build

```sh
source $IDF_PATH/export.sh
python scripts/build.py phoniebox-esp32s3 --name phoniebox-esp32s3
python scripts/build.py phoniebox-esp32s3 --name phoniebox-esp32s3-ssd1306
```

Use `phoniebox-esp32s3` for a 1.3" SH1106 OLED and
`phoniebox-esp32s3-ssd1306` for an SSD1306 128x64 OLED. Both use the 16 MB
partition table.
