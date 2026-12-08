// CJ's E-Reader: an ESP32 that hosts a tiny website over its own Wi-Fi network.
// Upload a .txt file from any browser and it is paginated and drawn on the
// 4.2" Waveshare e-paper display (portrait, 37 columns x 49 rows + footer).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "font8x8_basic.h"

static const char *TAG = "ereader";

// ---------- Wi-Fi access point settings ----------
#define AP_SSID "CJsEReader"
#define AP_PASS "ereader123"          // WPA2 needs at least 8 characters
#define AP_IP   "192.168.4.1"

// ---------- e-paper wiring (SPI) ----------
#define PIN_MOSI 23
#define PIN_CLK  18
#define PIN_CS    5
#define PIN_DC   19
#define PIN_RST  21
#define PIN_BUSY  4
#define PIN_BTN   0          // BOOT button

#define TEST_PATTERN 0      // 1 = first screen after boot is a black/white/stripes test card

#define W 400
#define H 300

// ---------- text layout ----------
#define COLS 37               // 37 * 8 px = 296 px (panel width)
#define ROWS 49               // 49 * 8 px = 392 px, last 8 px row is the footer
#define MAX_TEXT  (100 * 1024)
#define MAX_PAGES 2100

extern const char index_html_start[] asm("_binary_index_html_start");

static uint8_t fb[W * H / 8];
static spi_device_handle_t spi;

static SemaphoreHandle_t lock;       // protects everything below
static char    *text = NULL;         // current document (ASCII, '\n' line breaks)
static size_t   text_len = 0;
static uint32_t page_start[MAX_PAGES];
static int      num_pages = 1;
static int      cur_page = 0;
static TaskHandle_t display_task_handle;
static volatile bool first_draw_done = false;

// =====================================================================
//  E-paper driver
// =====================================================================
// Waits until the panel's BUSY pin goes low. Returns false on timeout.
static bool wait_busy(const char *where, int timeout_ms) {
    int ms = 0;
    while (gpio_get_level(PIN_BUSY)) {
        vTaskDelay(pdMS_TO_TICKS(10));
        ms += 10;
        if (ms > timeout_ms) { ESP_LOGW(TAG, "BUSY still high after %d ms at: %s", ms, where); return false; }
    }
    ESP_LOGI(TAG, "%s took %d ms", where, ms);
    return true;
}

static void tx(const void *d, size_t n, int dc) {
    gpio_set_level(PIN_DC, dc);
    spi_transaction_t t = { .length = n * 8, .tx_buffer = d };
    spi_device_polling_transmit(spi, &t);
}
static void cmd(uint8_t c) { tx(&c, 1, 0); }
static void dat(uint8_t b) { tx(&b, 1, 1); }

// Full-refresh init (Waveshare 4.2" V2 / SSD1683).
static void epd_init(void) {
    gpio_set_level(PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_RST, 0); vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(100));
    wait_busy("after reset", 5000);

    cmd(0x12); wait_busy("software reset", 5000);
    cmd(0x18); dat(0x80);                    // internal temperature sensor
    cmd(0x21); dat(0x40); dat(0x00);
    cmd(0x3C); dat(0x05);
    cmd(0x11); dat(0x03);
    cmd(0x44); dat(0x00); dat(0x31);
    cmd(0x45); dat(0x00); dat(0x00); dat(0x2B); dat(0x01);
    cmd(0x4E); dat(0x00);
    cmd(0x4F); dat(0x00); dat(0x00);
    wait_busy("end of init", 5000);
}

// BUSY stays high on this panel even after it has finished flashing, so do not trust it for long.
// The update is run twice: with a weak drive voltage the second pass deepens the contrast.
#define REFRESH_PASSES 2
static void epd_show(void) {
    cmd(0x24); tx(fb, sizeof fb, 1);
    cmd(0x26); tx(fb, sizeof fb, 1);
    for (int i = 0; i < REFRESH_PASSES; i++) {
        cmd(0x22); dat(0xF7);
        cmd(0x20);
        wait_busy("refresh", 5000);
    }
}

static void set_black(int x, int y) {
    if (x < 0 || x >= 296 || y < 0 || y >= 400) return;
    // Rotate portrait coordinates onto the 400 x 300 panel.
    int px = y;
    int py = 299 - x;
    fb[py * (W / 8) + px / 8] |= (0x80 >> (px % 8));
}

static void draw_char(int x, int y, unsigned char c) {
    const uint8_t *g = (const uint8_t *)font8x8_basic[c & 0x7F];
    for (int row = 0; row < 8; row++)
        for (int col = 0; col < 8; col++)
            if (g[row] & (1 << col)) {
                set_black(x + col, y + row);
                set_black(x + col + 1, y + row);      // faux bold: easier to read on a weak panel
            }
}

static void draw_string(int row, const char *s) {
    for (int i = 0; s[i] && i < COLS; i++)
        if (s[i] != ' ') draw_char(i * 8, row * 8, (unsigned char)s[i]);
}

// =====================================================================
//  Text handling: clean-up, word wrap, pagination
// =====================================================================

// Converts raw bytes to plain ASCII, in place. Returns the new length.
// Output is never longer than the input, so no second buffer is needed.
static size_t sanitize(uint8_t *b, size_t n) {
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        if (c == '\r') continue;
        if (c == '\n') b[o++] = '\n';
        else if (c == '\t') b[o++] = ' ';
        else if (c >= 32 && c < 127) b[o++] = c;
        else if (c == 0xE2 && i + 2 < n && b[i + 1] == 0x80) {   // common UTF-8 punctuation
            uint8_t d = b[i + 2];
            i += 2;
            if (d == 0x98 || d == 0x99) b[o++] = '\'';
            else if (d == 0x9C || d == 0x9D) b[o++] = '"';
            else if (d == 0x93 || d == 0x94) b[o++] = '-';
            else if (d == 0xA6) { b[o++] = '.'; b[o++] = '.'; b[o++] = '.'; }
            else b[o++] = '?';
        }
        else if (c >= 0xC0) b[o++] = '?';       // start of some other multi-byte character
        // 0x80-0xBF (continuation bytes) are dropped
    }
    b[o] = 0;
    return o;
}

// Lays out one page starting at byte offset `pos`. Fills rows[][] when given.
// Returns the offset where the next page starts.
static size_t layout(size_t pos, char rows[ROWS][COLS + 1], int *nrows) {
    int r = 0;
    while (r < ROWS && pos < text_len) {
        size_t i = pos;
        int n = 0;
        while (i < text_len && text[i] != '\n' && n < COLS) { n++; i++; }
        if (i < text_len && text[i] != '\n' && text[i] != ' ') {
            // line is full and we are in the middle of a word: back up to the last space
            int k = n - 1;
            while (k > 0 && text[pos + k] != ' ') k--;
            if (k > 0) { n = k; i = pos + k; }
        }
        if (rows) { memcpy(rows[r], text + pos, n); rows[r][n] = 0; }
        r++;
        pos = i;
        if (pos < text_len && text[pos] == '\n') pos++;
        else while (pos < text_len && text[pos] == ' ') pos++;
    }
    if (nrows) *nrows = r;
    return pos;
}

// Caller must hold `lock`.
static void paginate(void) {
    size_t pos = 0;
    int np = 0;
    while (pos < text_len && np < MAX_PAGES) {
        page_start[np++] = pos;
        pos = layout(pos, NULL, NULL);
    }
    if (np == 0) { page_start[0] = 0; np = 1; }
    num_pages = np;
    cur_page = 0;
}

// Takes ownership of buf (malloc'd, already sanitized).
static void set_text(char *buf, size_t len) {
    xSemaphoreTake(lock, portMAX_DELAY);
    free(text);
    text = buf;
    text_len = len;
    paginate();
    xSemaphoreGive(lock);
    xTaskNotifyGive(display_task_handle);
}

static void change_page(int d) {
    xSemaphoreTake(lock, portMAX_DELAY);
    cur_page = ((cur_page + d) % num_pages + num_pages) % num_pages;
    xSemaphoreGive(lock);
    xTaskNotifyGive(display_task_handle);
}

// =====================================================================
//  Tasks: display refresh and BOOT button
// =====================================================================
static void display_task(void *arg) {
    static char rows[ROWS][COLS + 1];
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   // wait for "something changed"

        int n = 0, page, pages;
        xSemaphoreTake(lock, portMAX_DELAY);
        page = cur_page;
        pages = num_pages;
        layout(page_start[page], rows, &n);
        xSemaphoreGive(lock);

        memset(fb, 0x00, sizeof fb);
        for (int r = 0; r < n; r++) draw_string(r, rows[r]);
        char foot[COLS + 1];
        snprintf(foot, sizeof foot, "Page %d / %d", page + 1, pages);
        draw_string(ROWS, foot);

#if TEST_PATTERN
        // Hardware test: only on the very first draw after boot.
        if (!first_draw_done) {
            for (int y = 0; y < H; y++)
                memset(&fb[y * (W / 8)], y < 75 ? 0x00 : y < 150 ? 0xFF : y < 225 ? 0xAA : 0xF0, W / 8);
        }
#endif

        ESP_LOGI(TAG, "drawing page %d of %d", page + 1, pages);
        epd_init();
        epd_show();
        ESP_LOGI(TAG, "refresh done");
        first_draw_done = true;
    }
}

static void button_task(void *arg) {
    for (;;) {
        while (gpio_get_level(PIN_BTN)) vTaskDelay(pdMS_TO_TICKS(20));
        int held = 0;
        while (!gpio_get_level(PIN_BTN)) { vTaskDelay(pdMS_TO_TICKS(20)); held += 20; }
        if (held < 40) continue;                      // bounce
        change_page(held > 1000 ? -1 : 1);            // hold = previous, tap = next
    }
}

// =====================================================================
//  Web server
// =====================================================================
static esp_err_t fail(httpd_req_t *req, const char *status, const char *msg) {
    httpd_resp_set_status(req, status);
    httpd_resp_sendstr(req, msg);
    return ESP_OK;
}

static esp_err_t root_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, index_html_start);
}

static esp_err_t status_get(httpd_req_t *req) {
    char buf[96];
    xSemaphoreTake(lock, portMAX_DELAY);
    snprintf(buf, sizeof buf, "{\"page\":%d,\"pages\":%d,\"bytes\":%u,\"max\":%d}",
             cur_page, num_pages, (unsigned)text_len, MAX_TEXT);
    xSemaphoreGive(lock);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t preview_get(httpd_req_t *req) {
    char (*rows)[COLS + 1] = malloc(ROWS * (COLS + 1));
    char *out = malloc(ROWS * (COLS + 2) + 1);
    if (!rows || !out) { free(rows); free(out); return fail(req, "500 Internal Server Error", "out of memory"); }
    int n = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    layout(page_start[cur_page], rows, &n);
    xSemaphoreGive(lock);
    size_t o = 0;
    for (int r = 0; r < n; r++) o += sprintf(out + o, "%s\n", rows[r]);
    out[o] = 0;
    httpd_resp_set_type(req, "text/plain");
    esp_err_t e = httpd_resp_sendstr(req, out);
    free(rows); free(out);
    return e;
}

static esp_err_t nav_post(httpd_req_t *req) {
    char q[32] = "", v[8] = "0";
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK)
        httpd_query_key_value(q, "d", v, sizeof v);
    int d = atoi(v);
    change_page(d > 0 ? 1 : (d < 0 ? -1 : 0));
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t upload_post(httpd_req_t *req) {
    size_t len = req->content_len;
    if (len == 0) return fail(req, "400 Bad Request", "The file is empty.");
    if (len > MAX_TEXT) return fail(req, "413 Payload Too Large", "File too large (max 100 KB).");

    uint8_t *buf = malloc(len + 1);
    if (!buf) return fail(req, "500 Internal Server Error", "Not enough memory on the ESP32.");

    size_t got = 0;
    int timeouts = 0;
    while (got < len) {
        int r = httpd_req_recv(req, (char *)buf + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) { if (++timeouts > 5) { free(buf); return ESP_FAIL; } continue; }
        if (r <= 0) { free(buf); return ESP_FAIL; }
        got += r;
    }
    size_t n = sanitize(buf, got);
    ESP_LOGI(TAG, "upload: %u bytes received, %u after clean-up", (unsigned)got, (unsigned)n);
    set_text((char *)buf, n);
    return httpd_resp_sendstr(req, "ok");
}

static void start_webserver(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    httpd_handle_t srv = NULL;
    ESP_ERROR_CHECK(httpd_start(&srv, &cfg));

    const httpd_uri_t uris[] = {
        { .uri = "/",        .method = HTTP_GET,  .handler = root_get },
        { .uri = "/status",  .method = HTTP_GET,  .handler = status_get },
        { .uri = "/preview", .method = HTTP_GET,  .handler = preview_get },
        { .uri = "/nav",     .method = HTTP_POST, .handler = nav_post },
        { .uri = "/upload",  .method = HTTP_POST, .handler = upload_post },
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++)
        ESP_ERROR_CHECK(httpd_register_uri_handler(srv, &uris[i]));
}

// =====================================================================
//  Wi-Fi: the ESP32 is its own access point (DHCP server on 192.168.4.1)
// =====================================================================
static void wifi_start_ap(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));

    wifi_config_t ap = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = strlen(AP_SSID),
            .password = AP_PASS,
            .channel = 1,
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Wi-Fi AP \"%s\" up, browse to http://%s", AP_SSID, AP_IP);
}

// =====================================================================
void app_main(void) {
    // e-paper pins
    gpio_set_direction(PIN_DC, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_RST, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_BUSY, GPIO_MODE_INPUT);
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_BTN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_CLK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = sizeof fb + 8,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 4 * 1000 * 1000, .mode = 0,
        .spics_io_num = PIN_CS, .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI3_HOST, &dev, &spi));

    lock = xSemaphoreCreateMutex();
    xTaskCreate(display_task, "display", 8192, NULL, 5, &display_task_handle);
    xTaskCreate(button_task, "button", 3072, NULL, 4, NULL);

    // Welcome page: shown until the first upload.
    const char *fmt =
        "Welcome to CJ's E-Reader!\n\n"
        "1. Join this Wi-Fi network:\n"
        "   %s\n"
        "   password: %s\n\n"
        "2. Open a web browser and go to:\n"
        "   http://%s\n\n"
        "3. Choose a .txt file and press Upload. The text will appear on this screen.\n\n"
        "BOOT button: tap = next page, hold 1 s = previous page.\n";
    size_t wl = strlen(fmt) + 64;
    char *welcome = malloc(wl);
    int wn = snprintf(welcome, wl, fmt, AP_SSID, AP_PASS, AP_IP);
    set_text(welcome, (size_t)wn);

    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        e = nvs_flash_init();
    }
    ESP_ERROR_CHECK(e);

    // Let the first screen finish before the radio starts (keeps supply noise off the panel).
    for (int i = 0; i < 700 && !first_draw_done; i++) vTaskDelay(pdMS_TO_TICKS(100));

    wifi_start_ap();
    esp_wifi_set_max_tx_power(40);           // 10 dBm is plenty for a phone on the same table
    start_webserver();
}
