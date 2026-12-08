# CJ's E-Reader

A tiny ESP32 web server that shows any uploaded `.txt` file on a 4.2" e-ink display.

1. The ESP32 creates its own Wi-Fi network (`CJsEReader`).
2. You join it from a phone or laptop and open `http://192.168.4.1`.
3. You pick a `.txt` file and press **Upload**.
4. The ESP32 cleans up the text, word-wraps it, splits it into pages, and draws page 1 on the e-ink screen.
5. Use **Previous / Next** on the web page (or the BOOT button on the board) to change pages.

Final project for CSCI-4345 Computer Networks. See [REPORT.md](REPORT.md) for the write-up.

## Hardware

| Part | Notes |
|---|---|
| ESP32 dev board | classic ESP32 (Xtensa), 2 MB flash config |
| Waveshare 4.2" e-Paper module (400x300, black/white) | SPI |

Wiring (ESP32 GPIO to display pin):

| Display | ESP32 |
|---|---|
| DIN (MOSI) | GPIO23 |
| CLK | GPIO18 |
| CS | GPIO5 |
| DC | GPIO19 |
| RST | GPIO21 |
| BUSY | GPIO4 |
| VCC / GND | 3V3 / GND |

## Build and flash (ESP-IDF 6.x)

```sh
git clone https://github.com/celinegiang/CJsEReader.git
cd CJsEReader
. ~/esp/esp-idf/export.sh        # path to your ESP-IDF install
idf.py set-target esp32          # first time only
idf.py build flash monitor       # add -p /dev/cu.usbserial-XXXX if needed
```

## Use it

1. After flashing, the display shows a welcome page with these same steps.
2. Join Wi-Fi **CJsEReader** (password **ereader123**).
3. Open **http://192.168.4.1** in a browser (turn off mobile data if your phone refuses to stay on a network without internet).
4. Choose [`samples/sample.txt`](samples/sample.txt) (or any plain-text file) and press **Upload**. The screen refreshes in a few seconds.

Display note: on the panel I used the text is readable but gray (the module cannot reach full black), so the firmware refreshes twice and draws bold text. `TEST_PATTERN` in `main.c` draws a black/white/stripes test card on boot if you want to check your own panel.

Limits: files up to 100 KB are kept in RAM (about 25 pages of text). Longer files are cut off at 100 KB. Text is converted to ASCII (curly quotes and dashes are mapped, other symbols become `?`). The text is lost when the board resets.

## HTTP API

| Method | Path | What it does |
|---|---|---|
| GET | `/` | the upload web page (`main/index.html`) |
| POST | `/upload` | body = raw text, replaces the current document, shows page 1 |
| POST | `/nav?d=1` or `d=-1` | next / previous page |
| GET | `/status` | JSON: `{"page":0,"pages":2,"bytes":2040,"max":102400}` |
| GET | `/preview` | plain text of the page currently on the display |

Quick test without a browser:

```sh
curl --data-binary @samples/sample.txt -H 'Content-Type: text/plain' http://192.168.4.1/upload
curl http://192.168.4.1/status
```

## Files

```
main/main.c        Wi-Fi AP, HTTP server, text wrapping/pagination, e-paper driver
main/index.html    the website (embedded into the firmware at build time)
main/font8x8_basic.h   8x8 bitmap font
samples/sample.txt     text file to try (2 pages)
samples/sample-lorem-4kb.txt   4 KB file used in the demo (4 pages)
docs/                  screenshots and photos for the report
REPORT.md              course project report
```
