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
 * Log ide na UART0 aj USB Serial/JTAG.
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
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"

static const char *TAG = "tally";

#define ID_MAX 8
static volatile int tally_id = 1;
static char hostname[32];

/* ---------- stav tally ---------- */
static int pgm = 0, pvw = 0, trs = 0;
static bool tally_locked = false;
static volatile int luminance = 255;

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
static rgb_t tally_color = {100, 80, 60};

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

static void led_init(void)
{
    led_strip_config_t sc = {
        .strip_gpio_num = CONFIG_TALLY_LED_GPIO,
        .max_leds = LED_N,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model = LED_MODEL_WS2812,
    };
    led_strip_rmt_config_t rc = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&sc, &rc, &strip));
}

/* mask: bit i = LED i svieti farbou c */
static void led_mask(rgb_t c, uint32_t mask)
{
    int lum = luminance < 50 ? 50 : (luminance > 255 ? 255 : luminance);
    xSemaphoreTake(led_mx, portMAX_DELAY);
    for (int i = 0; i < LED_N; i++) {
        bool on = mask & (1u << i);
        led_strip_set_pixel(strip, i, on ? c.r * lum / 255 : 0, on ? c.g * lum / 255 : 0,
                            on ? c.b * lum / 255 : 0);
    }
    led_strip_refresh(strip);
    xSemaphoreGive(led_mx);
}

/* ako doSignal(color, from, to) vo WsTally.ino */
static void led_range(rgb_t c, int from, int to)
{
    uint32_t m = 0;
    for (int i = from; i < to && i < LED_N; i++) m |= 1u << i;
    led_mask(c, m);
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
        tally_color = tally_locked ? C_YELLOW : C_GRAY;
    } else if (strcmp(msg, "TALLY-PGM") == 0 || strcmp(msg, "TALLY-PVW") == 0) {
        if (msg[7] == 'G') {
            trs = pgm;
            pgm = val;
        } else {
            pvw = val;
        }
        tally_color = pgm == tally_id ? C_RED : (pvw == tally_id ? C_GREEN : C_GRAY);
    } else if (strcmp(msg, "TALLY-TRS") == 0) {
        if (pgm == tally_id || pvw == tally_id || trs == tally_id) {
            tally_color = C_RED;
        }
    } else if (strcmp(msg, "SET-LUMINANCE") == 0) {
        luminance = val < 50 ? 50 : (val > 255 ? 255 : val);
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

        int idle_ms = 0;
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
                if (idle_ms >= 15000) { /* heartbeat ako enableHeartbeat(15000, …) */
                    if (ws_send(ws, WS_TRANSPORT_OPCODES_PING, NULL) < 0) {
                        break;
                    }
                    idle_ms = 0;
                }
                continue;
            }
            idle_ms = 0;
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

/* ---------- sériová linka: rovnaké správy ako z bridge (test, WIFI bez servera) ---------- */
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

/* ---------- tlačidlo ID ---------- */
static volatile int64_t id_show_until = 0;

static void button_task(void *p)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_TALLY_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    int last = 1, stable = 0;
    for (;;) {
        int lv = gpio_get_level(CONFIG_TALLY_BUTTON_GPIO);
        stable = (lv == last) ? stable + 1 : 0;
        if (lv != last) {
            last = lv;
        } else if (stable == 2 && lv == 0) { /* stlačené 40 ms */
            bool showing = esp_timer_get_time() < id_show_until;
            if (showing) { /* prvé stlačenie iba ukáže ID, ďalšie ho posúvajú */
                tally_id = tally_id % ID_MAX + 1;
                nvs_put_i32("id", tally_id);
                snprintf(hostname, sizeof hostname, "ESP-Tally-%d", tally_id);
                ESP_LOGI(TAG, "ID: %d", tally_id);
                tally_color = pgm == tally_id ? C_RED : (pvw == tally_id ? C_GREEN : C_GRAY);
                xEventGroupSetBits(ev, WS_REJOIN_BIT);
            }
            id_show_until = esp_timer_get_time() + 3000000;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---------- signalizácia (loop() z WsTally.ino) ---------- */
static void led_task(void *p)
{
    bool blink = false;
    rgb_t shown = {1, 2, 3};
    int shown_lum = -1;
    for (;;) {
        if (esp_timer_get_time() < id_show_until) {
            led_mask(C_WHITE, id_mask(tally_id));
            shown = (rgb_t){1, 2, 3};
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        EventBits_t b = xEventGroupGetBits(ev);
        if (!(b & GOT_IP_BIT) || !(b & WS_UP_BIT)) {
            /* modrá = bez Wi-Fi, oranžová = bez bridge; blikanie na 1. LED */
            rgb_t c = !(b & GOT_IP_BIT) ? C_BLUE : C_ORANGE;
            blink = !blink;
            led_range(blink ? c : C_BLACK, 0, 1);
            shown = (rgb_t){1, 2, 3};
            vTaskDelay(pdMS_TO_TICKS(blink ? 900 : 100));
            continue;
        }
        rgb_t c = tally_locked ? C_YELLOW : tally_color;
        if (memcmp(&c, &shown, sizeof c) != 0 || shown_lum != luminance) {
            if (memcmp(&c, &C_GRAY, sizeof c) == 0) {
                led_range(c, 0, 1);      /* pokoj: iba 1. LED */
            } else if (memcmp(&c, &C_GREEN, sizeof c) == 0) {
                led_range(c, 1, LED_N);  /* náhľad: bez 1. LED */
            } else {
                led_range(c, 0, LED_N);
            }
            shown = c;
            shown_lum = luminance;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---------- štart ---------- */
void app_main(void)
{
    led_mx = xSemaphoreCreateMutex();
    ev = xEventGroupCreate();
    led_init();
    led_range(C_WHITE, 0, 1);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    tally_id = nvs_get_i32_def("id", 1);
    if (tally_id < 1 || tally_id > ID_MAX) {
        tally_id = 1;
    }
    snprintf(hostname, sizeof hostname, "ESP-Tally-%d", tally_id);
    ESP_LOGI(TAG, "TALLY ID: %d, hostname %s", tally_id, hostname);

    /* po štarte ukáž ID 3 s (ako blikanie ID vo WsTally.ino) */
    id_show_until = esp_timer_get_time() + 3000000;
    xTaskCreate(led_task, "led", 3072, NULL, 4, NULL);
    xTaskCreate(button_task, "btn", 2560, NULL, 4, NULL);

    wifi_start();
    xTaskCreate(ws_task, "ws", 6144, NULL, 5, NULL);
    xTaskCreate(console_task, "con", 4096, NULL, 3, NULL);
}
