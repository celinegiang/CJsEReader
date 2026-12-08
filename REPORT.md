# CJ's E-Reader: a Wi-Fi web server on an ESP32 that prints text on e-ink

CSCI-4345 Computer Networks, Final Course Project
Celine Giang | Repository: https://github.com/celinegiang/CJsEReader

## 1. Explanation of the project

**What it is.** CJ's E-Reader is a very small website that runs *on* an ESP32 microcontroller. You join the ESP32's Wi-Fi network, open its web page, upload a plain-text (`.txt`) file, and the text appears on a 4.2" e-ink display attached to the board. Pages can be turned from the web page or with the board's BOOT button.

**Relevance to computer networks.** The whole project is a small, complete network stack that I can see end to end:

- **Link layer:** the ESP32 acts as a Wi-Fi access point (802.11, WPA2-PSK).
- **Network layer:** it runs a DHCP server and gives the client an address in `192.168.4.0/24`; the ESP32 itself is `192.168.4.1`.
- **Transport layer:** the browser opens a TCP connection to port 80.
- **Application layer:** HTTP. The upload is an HTTP `POST` with a `Content-Length` header and the file as the body; page turns are `POST /nav`; the page itself and the preview are `GET` requests.
- **Client-server model:** the phone or laptop is the client, and the ESP32 is the server with a few routes (an API).

**Why build it.** E-ink screens only use power when the picture changes, so a tiny battery-powered reader can run for a long time, but they have no keyboard, no file system and no easy way to get content on them. A built-in web server solves that without installing anything: any device with a browser can send it a book chapter, a recipe, a poem, or class notes. The same pattern (a small device that serves a configuration or upload page over its own Wi-Fi) is how many real products work: smart plugs, 3D printers, cameras, and IoT sensors during setup. It was also a good way to learn what actually happens between pressing "Upload" and pixels changing.

## 2. Breakdown of the implementation

### Network topology

```
 +-----------------+      Wi-Fi (WPA2, SSID "CJsEReader")      +---------------------------+
 |  Phone / laptop | <---------------------------------------> |           ESP32           |
 |  (HTTP client)  |   192.168.4.2 (DHCP)        192.168.4.1   |  AP + DHCP + HTTP server  |
 +-----------------+                                           +-------------+-------------+
                                                                             | SPI
                                                                             v
                                                                 +---------------------------+
                                                                 | Waveshare 4.2" e-paper    |
                                                                 | 400 x 300, black / white  |
                                                                 +---------------------------+
```

Two devices on one small network: one client and one server. There is no router and no internet; the ESP32 is the router.

### Configuration

| Item | Value |
|---|---|
| Wi-Fi mode | access point, channel 1, WPA2-PSK, max 4 clients |
| SSID / password | `CJsEReader` / `ereader123` |
| ESP32 IP address | `192.168.4.1` (default AP address) |
| Client addresses | `192.168.4.x` from the built-in DHCP server |
| HTTP server | ESP-IDF `esp_http_server`, port 80 |
| Display wiring | MOSI GPIO23, CLK GPIO18, CS GPIO5, DC GPIO19, RST GPIO21, BUSY GPIO4 |
| Upload limit | 100 KB (kept in RAM) |

### Communication flow

1. The client joins `CJsEReader`; the ESP32's DHCP server assigns it an address.
2. The browser sends `GET /` and receives the page (`main/index.html`, embedded in the firmware).
3. The page's JavaScript calls `GET /status` and `GET /preview` to show the current page number and text.
4. When the user presses Upload, the file is sent as `POST /upload` (`Content-Type: text/plain`, body = file). The server reads exactly `Content-Length` bytes from the TCP stream.
5. The ESP32 converts the text to ASCII, word-wraps it to 37 columns, splits it into pages of 49 lines, and wakes the display task.
6. The display task draws the page into a 15,000-byte frame buffer using an 8x8 font, rotates it to portrait, and sends it to the panel over SPI. A refresh takes a few seconds.
7. `POST /nav?d=1` or `d=-1` (or a BOOT button press) moves to the next or previous page and repeats step 6 and updates the preview.

### Tools and technologies

- ESP32 (Xtensa), ESP-IDF 6.x, FreeRTOS (tasks for display, button, and HTTP server)
- `esp_wifi` (SoftAP), `esp_netif` (DHCP), `esp_http_server`
- SPI driver for the Waveshare e-paper panel
- HTML/CSS/JavaScript (`fetch`) for the web page
- Git and GitHub for the code

## 3. Demonstration

Repository (code, README with setup steps, sample data): https://github.com/celinegiang/CJsEReader

Sample data: [`samples/sample.txt`](samples/sample.txt), a short text that fills two pages.

Screenshots and photos are in the [`docs/`](docs/) folder.

### What was tested

| Step | Result | Evidence |
|---|---|---|
| Build and flash with ESP-IDF | succeeded | terminal output |
| ESP32 boots, starts access point `CJsEReader`, DHCP server, and HTTP server | worked (log: `Wi-Fi AP "CJsEReader" up`, `DHCP server started ... 192.168.4.1`) | `docs/serial-log-ap-up.jpg` |
| Phone joins the Wi-Fi network and receives an IP address from the ESP32 | worked (log: `DHCP server assigned IP to a client, IP is: 192.168.4.2`) | `docs/serial-log-upload.jpg` |
| Open `http://192.168.4.1` on the phone | the upload page loads | `docs/web-upload-page.png` |
| Upload a 4 KB text file (`samples/sample-lorem-4kb.txt`) | worked: log shows `upload: 4096 bytes received, 4096 after clean-up`; page shows "Done!" and "Page 1 of 4 (4096 bytes)" with a preview of the wrapped text | `docs/web-upload-page.png`, `docs/serial-log-upload.jpg` |
| Text drawn on the e-ink display | worked, but with low contrast (see below) | `docs/display-first-attempt.jpg`, `docs/display-welcome-screen.jpg` |
| Page turning | after a page turn the firmware redrew the display with the next page (log: `drawing page 2 of 4`) | `docs/serial-log-upload.jpg` |

### Display notes (honest limitations)

- With the stock full-refresh sequence the text was very faint. A test card (solid and striped bands) showed the panel could not reach true black, so the weak contrast comes from the e-paper module's drive, not from the software or the network path.
- The panel's BUSY pin stays high after a refresh even though the image has finished flashing, so the firmware only waits a few seconds for it and never relies on it for correctness.
- To improve legibility the firmware runs the refresh twice and draws slightly bolder text. `docs/display-welcome-screen.jpg` is the result: readable, but still gray rather than black.
- Uploaded text is limited to 100 KB, converted to ASCII, and lost when the board resets.

### Ideas for future work

Store the document in flash so it survives a reboot; join an existing home Wi-Fi instead of creating a network; add a captive-portal page so phones open the site automatically; serve bigger books from flash one page at a time; try a different panel or supply to get true black.
