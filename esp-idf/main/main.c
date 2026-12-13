/*
 * Tally – Wemos/LOLIN C3 Mini (ESP32-C3), čisté ESP-IDF v5.4, bez Arduina
 *
 * - Wi-Fi STA: predvolene tallywifi/tallywifi, správa WIFI uloží iné do NVS;
 *   WPA2 aj WPA2/WPA3 mixed (PMF capable, SAE H2E aj hunting-and-pecking)
 * - WebSocket klient na bridge (port 9240), protokol ako starý WsTally:
 *     JOIN <hostname>            (tally -> server po pripojení)
 *     TALLY-PGM <id>, TALLY-PVW <id>, TALLY-TRS, TALLY-LOCK 0|1, SET-LUMINANCE <50-255>
 *     WIFI <ssid> <heslo>        nové: uloží Wi-Fi do NVS a prepojí sa
 *     WIFI                       nové: vráti predvolenú Wi-Fi
 * - ID 1-8 vstavaným tlačidlom (GPIO9): každé stlačenie posunie ID o 1
 *   a ukáže ho na 7-LED shielde (1-7 = počet bodiek, 8 = každá druhá LED)
 * - 7x WS2812 shield na D4 (GPIO6)
 *
 * Log a USB konzola iba v servisnej zostave (sdkconfig.servis); produkčná zostava je bez USB komunikácie.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "led_strip.h"
#include "esp_transport.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
/* Servisná zostava (sdkconfig.servis) má konzolu na USB Serial/JTAG: log a správy cez USB (WIFI pri nahrávaní).
   Produkčná zostava nemá konzolu ani USB rozhranie: PC dosku po štarte nevidí a nemôže ju resetovať. */
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#define TALLY_USB 1
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#else
#define TALLY_USB 0
#include "hal/usb_serial_jtag_ll.h"
#include "esp_private/periph_ctrl.h"
#endif

static const char *TAG = "tally";

#define ID_MAX 8
static volatile int tally_id = 1;
static char hostname[32];

/* ---------- stav tally ---------- */
static int pgm = 0, pvw = 0, trs = 0;
static bool tally_locked = false;
static volatile int luminance = 255;
static volatile bool lum_dirty = false;     /* jas sa zmenil, uloží ho úloha tlačidla 3 s po poslednej zmene */
static volatile uint32_t lum_changed = 0;   /* ms poslednej zmeny jasu */

#define LED_N CONFIG_TALLY_LED_COUNT
typedef struct { uint8_t r, g, b; } rgb_t;
static const rgb_t C_BLACK  = {0, 0, 0};
static const rgb_t C_GRAY   = {100, 80, 60};
static const rgb_t C_RED    = {255, 0, 0};
static const rgb_t C_GREEN  = {0, 255, 0};
static const rgb_t C_BLUE   = {0, 0, 255};
static const rgb_t C_ORANGE = {255, 100, 0};
static const rgb_t C_WHITE  = {255, 255, 255};
static const rgb_t C_YELLOW = {255, 200, 0};
static const rgb_t C_HB     = {138, 54, 0};  /* heartbeat: oranžová, o 20 % slabšia ako sivá (súčet 192 oproti 240) */
enum { T_GRAY, T_RED, T_GREEN, T_YELLOW };
static volatile uint8_t tally_state = T_GRAY; /* jeden bajt: úlohy WS a LED ho čítajú bez polovičných hodnôt */

static EventGroupHandle_t ev;
#define GOT_IP_BIT    BIT0
#define WS_UP_BIT     BIT1
#define WS_REJOIN_BIT BIT2

/* ---------- NVS ---------- */
static void nvs_put_i32(const char *key, int32_t v)
{
    nvs_handle_t h;
    if (nvs_open("tally", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, key, v);
        nvs_commit(h);
        nvs_close(h);
    }
}

static int32_t nvs_get_i32_def(const char *key, int32_t def)
{
    nvs_handle_t h;
    int32_t v = def;
    if (nvs_open("tally", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, key, &v);
        nvs_close(h);
    }
    return v;
}

/* ---------- LED shield ---------- */
static led_strip_handle_t strip;
static SemaphoreHandle_t led_mx;

/* LOLIN C3 Mini v2.1.0 má na doske RGB LED WS2812B na GPIO7. Firmvér ju nepoužíva,
   ale s nevedeným vstupom si pri štarte môže zachytiť náhodnú farbu a svietiť.
   Pošle sa jej jeden zhasnutý rámec a pin potom drží v nule (bez nových dát). */
#define BOARD_LED_GPIO 7
static void board_led_off(void)
{
    led_strip_handle_t s = NULL;
    led_strip_config_t sc = {
        .strip_gpio_num = BOARD_LED_GPIO,
        .max_leds = 1,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model = LED_MODEL_WS2812,
    };
    led_strip_rmt_config_t rc = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
    };
    if (led_strip_new_rmt_device(&sc, &rc, &s) == ESP_OK) {
        led_strip_clear(s);
        led_strip_del(s);
        ESP_LOGI(TAG, "LED: vstavaná RGB (GPIO%d) zhasnutá", BOARD_LED_GPIO);
    } else {
        ESP_LOGW(TAG, "LED: vstavanú RGB (GPIO%d) sa nepodarilo zhasnúť", BOARD_LED_GPIO);
    }
    gpio_reset_pin(BOARD_LED_GPIO);
    gpio_set_pull_mode(BOARD_LED_GPIO, GPIO_FLOATING);
    gpio_set_direction(BOARD_LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(BOARD_LED_GPIO, 0);
}

static void led_init(void)
{
    board_led_off();
    led_strip_config_t sc = {
        .strip_gpio_num = CONFIG_TALLY_LED_GPIO,
        .max_leds = LED_N,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model = LED_MODEL_WS2812,
    };
    /* celý rámec (7 LED x 24 bitov = 168 symbolov) naraz v pamäti RMT: bez dopĺňania
       prerušením, ktoré pri záťaži Wi-Fi/USB mešká a LED potom bliknú náhodnými dátami */
    static const size_t mem[] = {192, 144, 96, 0};
    esp_err_t e = ESP_FAIL;
    for (int i = 0; i < 4 && e != ESP_OK; i++) {
        led_strip_rmt_config_t rc = {
            .clk_src = RMT_CLK_SRC_DEFAULT,
            .resolution_hz = 10 * 1000 * 1000,
            .mem_block_symbols = mem[i],
        };
        e = led_strip_new_rmt_device(&sc, &rc, &strip);
        if (e == ESP_OK) {
            ESP_LOGI(TAG, "LED: RMT pamäť %d symbolov", (int)mem[i]);
        }
    }
    ESP_ERROR_CHECK(e);
}

/* mask: bit i = LED i svieti farbou c */
/* hb: stredová LED (LED 1) svieti farbou hb_c namiesto obrazu (heartbeat), ostatné LED sa nemenia */
static void led_frame(rgb_t c, uint32_t mask, int lum, bool hb, rgb_t hb_c)
{
    static rgb_t last_c;
    static uint32_t last_mask = 0xffffffff;
    static int last_lum = -1;
    static bool last_hb;
    lum = lum < 0 ? 0 : (lum > 255 ? 255 : lum);
    if (mask == last_mask && lum == last_lum && hb == last_hb && memcmp(&c, &last_c, sizeof c) == 0) {
        return; /* rovnaký obraz: neposielaj znova */
    }
    last_c = c;
    last_mask = mask;
    last_lum = lum;
    last_hb = hb;
    xSemaphoreTake(led_mx, portMAX_DELAY);
    for (int i = 0; i < LED_N; i++) {
        bool on = mask & (1u << i);
        rgb_t k = c;
        if (i == 0 && hb) {
            on = true;
            k = hb_c;
        }
        led_strip_set_pixel(strip, i, on ? k.r * lum / 255 : 0, on ? k.g * lum / 255 : 0,
                            on ? k.b * lum / 255 : 0);
    }
    led_strip_refresh(strip);
    xSemaphoreGive(led_mx);
}

static void led_mask(rgb_t c, uint32_t mask, int lum)
{
    led_frame(c, mask, lum, false, c);
}

/* ako doSignal(color, from, to) vo WsTally.ino */
static void led_range(rgb_t c, int from, int to, int lum)
{
    uint32_t m = 0;
    for (int i = from; i < to && i < LED_N; i++) m |= 1u << i;
    led_mask(c, m, lum);
}

static uint32_t id_mask(int id)
{
    if (id >= ID_MAX) {
        return 0x55; /* 8: každá druhá LED (0, 2, 4, 6) */
    }
    return (1u << id) - 1; /* 1-7: počet bodiek */
}

/* ---------- Wi-Fi: zoznam sietí ----------
 * NVS "nets": najviac NETS_MAX sietí (najnovšia prvá) + predvolená tallywifi (vždy).
 * Pripojenie po štarte: sken, zo známych viditeľných sietí vyber tú s najmenej zlyhaniami, pri zhode
 * najsilnejšiu. Po prvom úspešnom pripojení doska ostáva na tejto sieti až do reštartu.
 */
#define NETS_MAX 5
typedef struct { char ssid[33]; char pass[65]; } net_t;
static net_t nets[NETS_MAX + 1]; /* posledná položka = predvolená */
static int nets_n = 0;           /* počet uložených (bez predvolenej) */
static uint8_t net_fails[NETS_MAX + 1];
#define NEED_CONNECT_BIT BIT3

static const char *authmode_str(wifi_auth_mode_t m)
{
    switch (m) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA_PSK";
    case WIFI_AUTH_WPA2_PSK: return "WPA2_PSK";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA_WPA2_PSK";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2_ENTERPRISE";
    case WIFI_AUTH_WPA3_PSK: return "WPA3_PSK";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2_WPA3_PSK";
    case WIFI_AUTH_OWE: return "OWE";
    default: return "?";
    }
}

static const char *reason_str(uint8_t r)
{
    switch (r) {
    case WIFI_REASON_AUTH_EXPIRE: return "AUTH_EXPIRE";
    case WIFI_REASON_AUTH_LEAVE: return "AUTH_LEAVE";
    case WIFI_REASON_ASSOC_LEAVE: return "ASSOC_LEAVE";
    case WIFI_REASON_IE_INVALID: return "IE_INVALID";
    case WIFI_REASON_MIC_FAILURE: return "MIC_FAILURE";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4WAY_HANDSHAKE_TIMEOUT (zlé heslo?)";
    case WIFI_REASON_INVALID_PMKID: return "INVALID_PMKID";
    case WIFI_REASON_BEACON_TIMEOUT: return "BEACON_TIMEOUT";
    case WIFI_REASON_NO_AP_FOUND: return "NO_AP_FOUND";
    case WIFI_REASON_AUTH_FAIL: return "AUTH_FAIL";
    case WIFI_REASON_ASSOC_FAIL: return "ASSOC_FAIL";
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "HANDSHAKE_TIMEOUT";
    case WIFI_REASON_CONNECTION_FAIL: return "CONNECTION_FAIL";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: return "NO_AP_FOUND_W_COMPATIBLE_SECURITY";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: return "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD";
    default: return "";
    }
}

static void nets_load(void)
{
    nvs_handle_t h;
    size_t len = sizeof(net_t) * NETS_MAX;
    nets_n = 0;
    if (nvs_open("tally", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "nets", nets, &len) == ESP_OK) {
            nets_n = len / sizeof(net_t);
        }
        nvs_close(h);
    }
    strlcpy(nets[nets_n].ssid, CONFIG_TALLY_WIFI_SSID, sizeof nets[0].ssid);
    strlcpy(nets[nets_n].pass, CONFIG_TALLY_WIFI_PASSWORD, sizeof nets[0].pass);
    memset(net_fails, 0, sizeof net_fails);
    for (int i = 0; i <= nets_n; i++) {
        ESP_LOGI(TAG, "WIFI: známa sieť %d: '%s'%s", i + 1, nets[i].ssid, i == nets_n ? " (predvolená)" : "");
    }
}

static void nets_save(void)
{
    nvs_handle_t h;
    if (nvs_open("tally", NVS_READWRITE, &h) == ESP_OK) {
        if (nets_n > 0) {
            nvs_set_blob(h, "nets", nets, sizeof(net_t) * nets_n);
        } else {
            nvs_erase_key(h, "nets");
        }
        nvs_commit(h);
        nvs_close(h);
    }
}

static void wifi_apply(const net_t *n)
{
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, n->ssid, sizeof wc.sta.ssid);
    strlcpy((char *)wc.sta.password, n->pass, sizeof wc.sta.password);
    wc.sta.threshold.authmode = n->pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN; /* WPA2 aj WPA3 mixed */
    wc.sta.pmf_cfg.required = false; /* PMF capable je v IDF 5 vždy zapnuté */
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
}

/* sken; vráti index známej siete na pripojenie alebo -1 */
static int wifi_pick(bool log_all)
{
    static wifi_ap_record_t r[20];
    wifi_scan_config_t sc = {.show_hidden = false};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        return -2; /* sken práve beží alebo prebieha pripájanie */
    }
    uint16_t n = 20;
    esp_wifi_scan_get_ap_records(&n, r);
    if (log_all) {
        ESP_LOGI(TAG, "SCAN: %d sietí", n);
        for (int i = 0; i < n; i++) {
            ESP_LOGI(TAG, "SCAN: '%s' ch %d rssi %d auth %s", r[i].ssid, r[i].primary, r[i].rssi,
                     authmode_str(r[i].authmode));
        }
    }
    int best = -1, best_rssi = -1000;
    for (int k = 0; k <= nets_n; k++) {
        int rssi = -1000;
        for (int i = 0; i < n; i++) {
            if (strcmp((char *)r[i].ssid, nets[k].ssid) == 0 && r[i].rssi > rssi) {
                rssi = r[i].rssi;
            }
        }
        if (rssi == -1000) {
            continue;
        }
        if (best < 0 || net_fails[k] < net_fails[best] ||
            (net_fails[k] == net_fails[best] && rssi > best_rssi)) {
            best = k;
            best_rssi = rssi;
        }
    }
    if (best >= 0 && !log_all) {
        ESP_LOGI(TAG, "WIFI: vybraná '%s' (rssi %d, zlyhaní %d)", nets[best].ssid, best_rssi, net_fails[best]);
    }
    return best;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *e = data;
        ESP_LOGI(TAG, "WIFI: asociované, kanál %d, auth %s", e->channel, authmode_str(e->authmode));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = data;
        ESP_LOGW(TAG, "WIFI: odpojené, reason %d %s, rssi %d", e->reason, reason_str(e->reason), e->rssi);
        xEventGroupClearBits(ev, GOT_IP_BIT);
        xEventGroupSetBits(ev, NEED_CONNECT_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "WIFI: OK, IP " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(ev, GOT_IP_BIT);
    }
}

static volatile bool scan_requested = false;

/* jediná úloha, ktorá skenuje a pripája (udalosti iba nastavia bit) */
static void wifi_task(void *p)
{
    int cur = -1;
    static net_t locked;     /* sieť prvého úspešného pripojenia po štarte */
    bool have_locked = false; /* po prvom pripojení sa už nevyberá, iba sa vracia na ňu */
    for (;;) {
        EventBits_t b = xEventGroupWaitBits(ev, NEED_CONNECT_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(5000));
        if (scan_requested) {
            scan_requested = false;
            esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(200));
            xEventGroupClearBits(ev, NEED_CONNECT_BIT);
            wifi_pick(true);
            b |= NEED_CONNECT_BIT;
        }
        if (xEventGroupGetBits(ev) & GOT_IP_BIT) {
            continue;
        }
        if (have_locked) {
            /* výpadok: iba tá istá sieť; heslo vezmi zo zoznamu, ak ho správa WIFI zmenila */
            for (int k = 0; k < nets_n; k++) {
                if (strcmp(nets[k].ssid, locked.ssid) == 0) {
                    strlcpy(locked.pass, nets[k].pass, sizeof locked.pass);
                }
            }
            ESP_LOGI(TAG, "WIFI: znova '%s'", locked.ssid);
            wifi_apply(&locked);
            esp_wifi_connect();
            EventBits_t r = xEventGroupWaitBits(ev, GOT_IP_BIT | NEED_CONNECT_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(20000));
            if (!(r & (GOT_IP_BIT | NEED_CONNECT_BIT))) {
                esp_wifi_disconnect();
            } else if (r & NEED_CONNECT_BIT) {
                vTaskDelay(pdMS_TO_TICKS(2000)); /* nepripájaj sa v slučke bez pauzy */
            }
            continue;
        }
        /* výber siete: iba od štartu po prvé úspešné pripojenie */
        if (cur >= 0 && net_fails[cur] < 255) {
            net_fails[cur]++;
        }
        cur = wifi_pick(false);
        if (cur == -2) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            xEventGroupSetBits(ev, NEED_CONNECT_BIT);
            continue;
        }
        if (cur < 0) {
            ESP_LOGW(TAG, "WIFI: žiadna známa sieť nie je viditeľná, znova o 5 s");
            vTaskDelay(pdMS_TO_TICKS(5000));
            xEventGroupSetBits(ev, NEED_CONNECT_BIT);
            continue;
        }
        wifi_apply(&nets[cur]);
        esp_wifi_connect();
        /* počkaj na IP alebo odpojenie (najviac 20 s) */
        EventBits_t r = xEventGroupWaitBits(ev, GOT_IP_BIT | NEED_CONNECT_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(20000));
        if (r & GOT_IP_BIT) {
            locked = nets[cur];
            have_locked = true;
            ESP_LOGI(TAG, "WIFI: ostávam na '%s' až do reštartu", locked.ssid);
        } else if (!(r & NEED_CONNECT_BIT)) {
            ESP_LOGW(TAG, "WIFI: '%s' bez odozvy 20 s", nets[cur].ssid);
            esp_wifi_disconnect();
        }
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta, hostname);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    nets_load();
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); /* tally má reagovať hneď */
    ESP_ERROR_CHECK(esp_wifi_start());
#if CONFIG_TALLY_WIFI_TX_POWER_LIMIT > 0
    esp_wifi_set_max_tx_power(CONFIG_TALLY_WIFI_TX_POWER_LIMIT);
#endif
    xTaskCreate(wifi_task, "wifi", 4096, NULL, 5, NULL);
    xEventGroupSetBits(ev, NEED_CONNECT_BIT);
}

/* správa WIFI:
 *   "WIFI <ssid> <heslo>"  pridá sieť; rovnaké SSID = zmena hesla (ssid bez medzier, heslo = zvyšok riadku)
 *   "WIFI"                 zmaže všetky uložené siete, ostane predvolená
 */
static void wifi_from_message(char *arg)
{
    if (!arg || !*arg) {
        nets_n = 0;
        ESP_LOGI(TAG, "WIFI: uložené siete zmazané, ostáva predvolená");
    } else {
        char *pass = strchr(arg, ' ');
        if (pass) {
            *pass++ = 0;
        } else {
            pass = "";
        }
        if (strlen(arg) > 32 || strlen(pass) > 64) {
            ESP_LOGW(TAG, "WIFI: príliš dlhé ssid alebo heslo, ignorujem");
            return;
        }
        int found = -1;
        for (int i = 0; i < nets_n; i++) {
            if (strcmp(nets[i].ssid, arg) == 0) {
                found = i;
            }
        }
        /* posuň ostatné o jedno ďalej a novú/zmenenú daj na začiatok (najstaršia pri plnom zozname vypadne) */
        int last = found >= 0 ? found : (nets_n < NETS_MAX ? nets_n++ : NETS_MAX - 1);
        memmove(&nets[1], &nets[0], sizeof(net_t) * last);
        strlcpy(nets[0].ssid, arg, sizeof nets[0].ssid);
        strlcpy(nets[0].pass, pass, sizeof nets[0].pass);
        ESP_LOGI(TAG, "WIFI: '%s' %s (%d uložených)", arg, found >= 0 ? "heslo zmenené" : "pridaná", nets_n);
    }
    nets_save();
    nets_load();
    /* pripojenú sieť neprerušuj; ak tally nie je pripojené, skús hneď */
    if (!(xEventGroupGetBits(ev) & GOT_IP_BIT)) {
        xEventGroupSetBits(ev, NEED_CONNECT_BIT);
    }
}

/* ---------- správy z bridge (parseMessage z WsTally.ino + WIFI) ---------- */
/* heartbeat: bridge posiela každú správu všetkým tally; pri každej TALLY-PGM/PVW sivá v pokoji krátko blikne na oranžovo */
static volatile uint32_t hb_until = 0;
#define HB_MS 40

#ifndef WS_SILENT_MS
#define WS_SILENT_MS 35000 /* bridge v pokoji posiela stav každých 10 s; 35 s = 3 vynechané cykly */
#endif

static void parse_message(char *msg)
{
    while (*msg == ' ' || *msg == '\r' || *msg == '\n') msg++;
    char *end = msg + strlen(msg);
    while (end > msg && (end[-1] == ' ' || end[-1] == '\r' || end[-1] == '\n')) *--end = 0;

    char *arg = strchr(msg, ' ');
    if (arg) {
        *arg++ = 0;
        while (*arg == ' ') arg++;
    }
    int val = arg ? atoi(arg) : 0;

    if (strcmp(msg, "TALLY-LOCK") == 0) {
        tally_locked = (val == 1);
        tally_state = tally_locked ? T_YELLOW : T_GRAY;
    } else if (strcmp(msg, "TALLY-PGM") == 0 || strcmp(msg, "TALLY-PVW") == 0) {
        hb_until = (uint32_t)(esp_timer_get_time() / 1000) + HB_MS;
        if (msg[7] == 'G') {
            trs = pgm;
            pgm = val;
        } else {
            pvw = val;
        }
        tally_state = pgm == tally_id ? T_RED : (pvw == tally_id ? T_GREEN : T_GRAY);
    } else if (strcmp(msg, "TALLY-TRS") == 0) {
        if (pgm == tally_id || pvw == tally_id || trs == tally_id) {
            tally_state = T_RED;
        }
    } else if (strcmp(msg, "SET-LUMINANCE") == 0) {
        luminance = val < 50 ? 50 : (val > 255 ? 255 : val);
        lum_changed = (uint32_t)(esp_timer_get_time() / 1000);
        lum_dirty = true;
        ESP_LOGI(TAG, "jas %d", luminance);
    } else if (strcmp(msg, "WIFI") == 0) {
        wifi_from_message(arg);
    } else if (strcmp(msg, "SCAN") == 0) {
        scan_requested = true;
        xEventGroupSetBits(ev, NEED_CONNECT_BIT);
    }
    /* TALLY-PGM2/PVW2 a iné ignoruje ako WsTally.ino */
}

/* log správy bez hesla zo správy WIFI */
static void log_msg(const char *src, const char *m)
{
    if (strncmp(m, "WIFI ", 5) == 0) {
        const char *sp = strchr(m + 5, ' ');
        ESP_LOGI(TAG, "%s: WIFI %.*s ***", src, sp ? (int)(sp - m - 5) : (int)strlen(m + 5), m + 5);
    } else {
        ESP_LOGI(TAG, "%s: %s", src, m);
    }
}

/* ---------- WebSocket klient ---------- */
static int ws_send(esp_transport_handle_t ws, ws_transport_opcodes_t op, const char *s)
{
    char buf[64];
    int len = s ? (int)strlcpy(buf, s, sizeof buf) : 0; /* knižnica maskuje buffer na mieste */
    return esp_transport_ws_send_raw(ws, op | WS_TRANSPORT_OPCODES_FIN, len ? buf : NULL, len, 2000);
}

static void ws_task(void *p)
{
    esp_transport_handle_t tcp = esp_transport_tcp_init();
    esp_transport_handle_t ws = esp_transport_ws_init(tcp);
    esp_transport_ws_set_path(ws, "/");
    char buf[257];
    const char *host = CONFIG_TALLY_WS_HOST;

    for (;;) {
        xEventGroupWaitBits(ev, GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
        struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *ai = NULL;
        if (getaddrinfo(host, NULL, &hints, &ai) != 0 || !ai) {
            ESP_LOGW(TAG, "WS: DNS nepozná %s, znova o 5 s", host);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        char ip[16];
        inet_ntoa_r(((struct sockaddr_in *)ai->ai_addr)->sin_addr, ip, sizeof ip);
        freeaddrinfo(ai);
        ESP_LOGI(TAG, "WS: pripájam %s (%s):%d", host, ip, CONFIG_TALLY_WS_PORT);
        if (esp_transport_connect(ws, ip, CONFIG_TALLY_WS_PORT, 5000) < 0) {
            ESP_LOGW(TAG, "WS: %s:%d nedostupný, znova o 5 s", ip, CONFIG_TALLY_WS_PORT);
            esp_transport_close(ws);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        ESP_LOGI(TAG, "WS: pripojené na %s", host);
        xEventGroupClearBits(ev, WS_REJOIN_BIT);
        xEventGroupSetBits(ev, WS_UP_BIT);
        char join[48];
        snprintf(join, sizeof join, "JOIN %s", hostname);
        ws_send(ws, WS_TRANSPORT_OPCODES_TEXT, join);

        int idle_ms = 0;   /* od posledného prijatia alebo pingu: ping po 15 s */
        int silent_ms = 0; /* od posledného prijatia čohokoľvek (správa, pong) */
        for (;;) {
            int pr = esp_transport_poll_read(ws, 500);
            if (pr < 0) {
                break;
            }
            EventBits_t b = xEventGroupGetBits(ev);
            if (!(b & GOT_IP_BIT) || (b & WS_REJOIN_BIT)) {
                break;
            }
            if (pr == 0) {
                idle_ms += 500;
                silent_ms += 500;
                if (silent_ms >= WS_SILENT_MS) {
                    /* bridge posiela stav každých 10 s: ticho = mŕtve spojenie (bridge zmizol bez zatvorenia) */
                    ESP_LOGW(TAG, "WS: %d s bez správy od bridge, pripájam znova", WS_SILENT_MS / 1000);
                    break;
                }
                if (idle_ms >= 15000) { /* heartbeat ako enableHeartbeat(15000, …) */
                    if (ws_send(ws, WS_TRANSPORT_OPCODES_PING, NULL) < 0) {
                        break;
                    }
                    idle_ms = 0;
                }
                continue;
            }
            idle_ms = 0;
            silent_ms = 0;
            int r = esp_transport_read(ws, buf, sizeof buf - 1, 2000);
            if (r < 0) {
                break;
            }
            ws_transport_opcodes_t op = esp_transport_ws_get_read_opcode(ws);
            if (op == WS_TRANSPORT_OPCODES_CLOSE) {
                ESP_LOGW(TAG, "WS: server zatvoril spojenie");
                break;
            }
            if (op == WS_TRANSPORT_OPCODES_TEXT && r > 0) {
                buf[r] = 0;
                log_msg("WS", buf);
                parse_message(buf);
            }
        }
        xEventGroupClearBits(ev, WS_UP_BIT);
        esp_transport_close(ws);
        if (xEventGroupGetBits(ev) & WS_REJOIN_BIT) {
            ESP_LOGI(TAG, "WS: nové ID, znova JOIN");
            continue;
        }
        ESP_LOGW(TAG, "WS: odpojené, znova o 5 s");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

/* ---------- sériová linka (iba servisná zostava): rovnaké správy ako z bridge (test, WIFI bez servera) ---------- */
#if TALLY_USB
static void console_task(void *p)
{
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        vTaskDelete(NULL);
    }
    usb_serial_jtag_vfs_use_driver(); /* log ide cez ovládač; bez hostiteľa sa po 50 ms zahadzuje */
    char line[128];
    int n = 0;
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (n > 0) {
                line[n] = 0;
                log_msg("SERIAL", line);
                parse_message(line);
                n = 0;
            }
        } else if (n < (int)sizeof line - 1) {
            line[n++] = c;
        }
    }
}
#endif

/* ---------- tlačidlo ----------
 * Časy zdieľané medzi úlohami sú 32-bitové milisekundy: 64-bitový zápis je na ESP32-C3 dvojkrokový
 * a druhá úloha mohla prečítať polovičnú hodnotu (preblikli všetky LED, tlačidlo reagovalo zle).
 */
static volatile uint32_t id_show_until = 0;     /* zobrazenie ID (aj po štarte) */
static volatile uint32_t id_mode_until = 0;     /* režim zmeny ID po podržaní tlačidla */
static volatile uint32_t lum_show_until = 0;    /* náhľad jasu po krátkom stlačení: 7 LED žltá */
static volatile uint32_t hold_start = 0;        /* začiatok podržania, platí pri holding */
#define LUM_SHOW_MS 1500
static volatile bool holding = false;
#define HOLD_MS 1000      /* podržanie na režim ID */
#define HOLD_ANIM_MS 200  /* animácia až po 0,2 s, krátke stlačenie nebliká */
#define BTN_POLL_MS 10
#define GRAY_MIN_LUM 48 /* sivá v pokoji nejde pod tretí stupeň jasu */

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static inline bool before(uint32_t until, uint32_t now)
{
    return (int32_t)(until - now) > 0;
}

/* krátke stlačenie: ďalší stupeň jasu (255 -> 128 -> 48 -> 16 -> 255) */
static void brightness_step(void)
{
    int l = luminance;
    luminance = l > 128 ? 128 : (l > 48 ? 48 : (l > 16 ? 16 : 255));
    lum_changed = now_ms();
    lum_dirty = true;
    ESP_LOGI(TAG, "jas %d (tlačidlo)", luminance);
}

static void id_step(void)
{
    tally_id = tally_id % ID_MAX + 1;
    nvs_put_i32("id", tally_id);
    snprintf(hostname, sizeof hostname, "ESP-Tally-%d", tally_id);
    ESP_LOGI(TAG, "ID: %d", tally_id);
    tally_state = pgm == tally_id ? T_RED : (pvw == tally_id ? T_GREEN : T_GRAY);
    xEventGroupSetBits(ev, WS_REJOIN_BIT);
}

/* krátke stlačenie = jas; podržanie 1 s = režim ID (ukáže ID, krátke stlačenia ho posúvajú, koniec po 3 s) */
static void button_task(void *p)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_TALLY_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    int last = 1, stable = 0;
    bool down = false, long_done = false;
    uint32_t t_down = 0;
    for (;;) {
        int lv = gpio_get_level(CONFIG_TALLY_BUTTON_GPIO);
        stable = (lv == last) ? stable + 1 : 0;
        last = lv;
        uint32_t now = now_ms();
        if (stable == 2) { /* stav stabilný 30 ms */
            if (lv == 0 && !down) {
                down = true;
                long_done = false;
                t_down = now;
                hold_start = now;
                holding = true;
            } else if (lv == 1 && down) {
                down = false;
                holding = false;
                if (!long_done) {
                    if (before(id_mode_until, now)) {
                        id_step();
                        id_show_until = now + 3000;
                        id_mode_until = now + 3000;
                    } else {
                        brightness_step();
                        lum_show_until = now + LUM_SHOW_MS;
                    }
                }
            }
        }
        if (down && !long_done && now - t_down >= HOLD_MS) {
            long_done = true;
            holding = false;
            id_show_until = now + 3000;
            id_mode_until = now + 3000;
            ESP_LOGI(TAG, "ID režim, ID %d", tally_id);
        }
        if (lum_dirty && now - lum_changed >= 3000) { /* jas ulož až po 3 s pokoja, nie pri každom kliknutí */
            lum_dirty = false;
            nvs_put_i32("lum", luminance);
            ESP_LOGI(TAG, "jas %d uložený", luminance);
        }
        vTaskDelay(pdMS_TO_TICKS(BTN_POLL_MS));
    }
}

/* ---------- signalizácia (loop() z WsTally.ino) ---------- */
static void led_task(void *p)
{
    uint32_t blink_next = 0;
    bool blink = false;
    for (;;) {
        uint32_t now = now_ms();
        if (holding) {
            uint32_t held = now - hold_start;
            if (held >= HOLD_ANIM_MS) {
                /* podržanie: LED sa napĺňajú 1 -> 7, plné = režim ID */
                int n = 1 + (int)((held - HOLD_ANIM_MS) * LED_N / (HOLD_MS - HOLD_ANIM_MS));
                led_range(C_WHITE, 0, n > LED_N ? LED_N : n, luminance);
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
        }
        if (before(id_show_until, now)) {
            led_mask(C_WHITE, id_mask(tally_id), luminance);
        } else if (before(lum_show_until, now)) {
            /* ručná zmena jasu: pracovná (žltá) farba na všetkých LED v novom jase */
            led_range(C_YELLOW, 0, LED_N, luminance);
        } else {
            EventBits_t b = xEventGroupGetBits(ev);
            uint8_t st = tally_locked ? T_YELLOW : tally_state;
            if (!(b & GOT_IP_BIT) || !(b & WS_UP_BIT)) {
                /* modrá = bez Wi-Fi, oranžová = bez bridge; blikanie 900/100 ms na 1. LED */
                if (!before(blink_next, now)) {
                    blink = !blink;
                    blink_next = now + (blink ? 900 : 100);
                }
                rgb_t c = !(b & GOT_IP_BIT) ? C_BLUE : C_ORANGE;
                led_range(blink ? c : C_BLACK, 0, 1, luminance);
            } else {
                /* heartbeat: pri každej správe PGM/PVW blikne iba stredová LED na oranžovo, ostatné LED sa nemenia */
                bool hb = before(hb_until, now);
                if (st == T_GRAY) {
                    /* pokoj: iba 1. LED; najnižší stupeň (16) sivá nepreberá, ostáva na 48 (jedna LED by takmer nesvietila) */
                    led_frame(C_GRAY, 1, luminance < GRAY_MIN_LUM ? GRAY_MIN_LUM : luminance, hb, C_HB);
                } else if (st == T_GREEN) {
                    led_frame(C_GREEN, ((1u << LED_N) - 1) & ~1u, luminance, hb, C_HB); /* náhľad: bez 1. LED */
                } else {
                    led_frame(st == T_RED ? C_RED : C_YELLOW, (1u << LED_N) - 1, luminance, hb, C_HB);
                }
            }
        }
        /* led_mask posiela do LED iba zmenený obraz, časté volanie je lacné */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* ---------- štart ---------- */
void app_main(void)
{
    /* Po resete sa USB na počítači pripája znova a prvé riadky logu by sa stratili.
       Keď je pripojený počítač (prichádzajú SOF rámce), počkaj, kým port otvorí;
       pri napájaní z nabíjačky sa nečaká. */
#if !TALLY_USB
    /* Produkcia: USB Serial/JTAG úplne odpojiť, aby PC dosku nevidel a nemohol ju resetovať.
       ESP-IDF pri štarte vypne iba hodiny a pad, zariadenie však na PC ostane prihlásené.
       Postup: zapni hodiny (bez nich sa zápisy ignorujú), D+/D- bez pull-up s pull-down (SE0 = odpojenie),
       vypni pad, piny GPIO18/19 s pull-down, vypni hodiny. */
    PERIPH_RCC_ATOMIC() {
        usb_serial_jtag_ll_enable_bus_clock(true);
    }
    const usb_serial_jtag_pull_override_vals_t off = {.dp_pu = false, .dm_pu = false, .dp_pd = true, .dm_pd = true};
    usb_serial_jtag_ll_phy_enable_pull_override(&off);
    usb_serial_jtag_ll_phy_enable_pad(false);
    /* piny D-/D+ (GPIO18/19) ako vstupy s pull-down, aby D+ nikdy nebol hore */
    gpio_set_direction(GPIO_NUM_18, GPIO_MODE_INPUT);
    gpio_set_direction(GPIO_NUM_19, GPIO_MODE_INPUT);
    gpio_set_pull_mode(GPIO_NUM_18, GPIO_PULLDOWN_ONLY);
    gpio_set_pull_mode(GPIO_NUM_19, GPIO_PULLDOWN_ONLY);
    PERIPH_RCC_ATOMIC() {
        usb_serial_jtag_ll_enable_bus_clock(false);
    }
#else
    vTaskDelay(pdMS_TO_TICKS(20));
    if (usb_serial_jtag_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        ESP_LOGI(TAG, "USB: počítač pripojený, štart po 2 s");
    }
#endif
    led_mx = xSemaphoreCreateMutex();
    ev = xEventGroupCreate();
    led_init();
    led_range(C_WHITE, 0, 1, 255);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    luminance = nvs_get_i32_def("lum", 255);
    if (luminance < 16 || luminance > 255) {
        luminance = 255;
    }
    tally_id = nvs_get_i32_def("id", 1);
    if (tally_id < 1 || tally_id > ID_MAX) {
        tally_id = 1;
    }
    snprintf(hostname, sizeof hostname, "ESP-Tally-%d", tally_id);
    ESP_LOGI(TAG, "TALLY ID: %d, hostname %s, jas %d", tally_id, hostname, luminance);

    /* po štarte ukáž ID 3 s (ako blikanie ID vo WsTally.ino) */
    id_show_until = now_ms() + 3000;
    xTaskCreate(led_task, "led", 3072, NULL, 4, NULL);
    xTaskCreate(button_task, "btn", 2560, NULL, 4, NULL);

    wifi_start();
    xTaskCreate(ws_task, "ws", 6144, NULL, 5, NULL);
#if TALLY_USB
    xTaskCreate(console_task, "con", 4096, NULL, 3, NULL);
#endif
}
