# WsTally

Tally svetlá pre strih: doska ESP s LED shieldom sa cez Wi-Fi pripojí na WebSocket bridge
(`tally.lan:9240`) a podľa správ zo strižne svieti červeno (PGM), zeleno (PVW) alebo žlto (zámok).

| Priečinok | Čo obsahuje |
|---|---|
| [`esp-idf/`](esp-idf/) | **Aktuálny firmvér** pre Wemos/LOLIN C3 Mini (ESP32-C3), čisté ESP-IDF 5.4, bez Arduina |
| [`legacy/`](legacy/) | Starý kód: Arduino sketch `WsTally.ino` (ESP8266) a Node.js služba (`app.js`, `services/`) |

## Hardvér

- Wemos/LOLIN C3 Mini (ESP32-C3, 4 MB flash)
- 7× WS2812 shield na pine **D4 (GPIO6)**; LED 1 je stred okrúhleho shieldu
- vstavané tlačidlo **GPIO9** nastavuje ID

## Protokol (WebSocket, textové správy)

Tally sa pripája na `ws://tally.lan:9240/`. Po pripojení pošle `JOIN ESP-Tally-<ID>`.

| Správa | Účinok |
|---|---|
| `TALLY-PGM <id>` | vstup v programe; vlastné ID = **červená** na všetkých LED |
| `TALLY-PVW <id>` | vstup v náhľade; vlastné ID = **zelená** bez stredovej LED |
| `TALLY-TRS` | prechod: červená, ak je tally v PGM, PVW alebo bolo v PGM pred prechodom |
| `TALLY-LOCK 1` / `0` | zámok: **žltá** na všetkých LED (prebije PGM aj PVW) / koniec zámku |
| `SET-LUMINANCE <50-255>` | jas; po štarte vždy 255, neukladá sa |
| `WIFI <ssid> <heslo>` | **pridá** Wi-Fi sieť do pamäte; rovnaké SSID = zmena hesla |
| `WIFI` | zmaže uložené siete, ostane predvolená |
| `SCAN` | vypíše viditeľné siete do logu (diagnostika) |

`TALLY-PGM2` / `TALLY-PVW2` a iné správy tally ignoruje.
`WIFI`: SSID je prvé slovo (bez medzier, max 32 znakov), heslo je zvyšok riadku (max 64 znakov).
Bridge posiela správy všetkým tally naraz, takže `WIFI` zmení všetky pripojené dosky.

## Signalizácia

| Stav | LED |
|---|---|
| bez Wi-Fi | stred bliká **modro** |
| Wi-Fi OK, bez bridge | stred bliká **oranžovo** |
| pokoj | stred svieti **sivo** |
| PGM / PVW / zámok | červená / zelená bez stredu / žltá |
| štart, stlačenie tlačidla | 3 s **ID**: 1-7 = počet bielych bodiek, 8 = každá druhá LED |

## Wi-Fi

- Predvolená sieť `tallywifi` / heslo `tallywifi` je v pamäti vždy.
- Správa `WIFI` pridáva siete do zoznamu (najviac 5, najnovšia prvá; pri plnom zozname vypadne najstaršia).
- Výber siete prebieha **iba po štarte**: zo známych viditeľných sietí vyberie tú s najmenej zlyhaniami,
  pri zhode najsilnejšiu; keď sieť zlyhá, skúsi ďalšiu. Po prvom pripojení ostáva na tejto sieti až do
  reštartu a pri výpadku sa pripája znova iba na ňu.
- Funguje WPA2 aj WPA2/WPA3 mixed (PMF, SAE).

## ID tally (1-8)

Prvé stlačenie tlačidla ukáže ID na 3 s, každé ďalšie počas zobrazenia ho posunie (… 7 → 8 → 1)
a hneď uloží do pamäte (NVS). Platí aj po reštarte.

## Zostavenie a nahratie

Potrebné: [ESP-IDF v5.4](https://docs.espressif.com/projects/esp-idf/en/v5.4.2/esp32c3/get-started/) (cmake, ninja).

```sh
. ~/esp/esp-idf/export.sh
cd esp-idf
idf.py set-target esp32c3          # iba prvýkrát
idf.py build
idf.py -p /dev/cu.usbmodem* erase-flash flash   # erase-flash zmaže aj ID a siete
```

Nastavenia (predvolená Wi-Fi, server, piny, počet LED) sú v `idf.py menuconfig` → *Tally*
(`main/Kconfig.projbuild`).

### Sieť a test cez USB

USB sériová linka prijíma rovnaké správy ako bridge, takže sieť sa dá uložiť bez servera:

```sh
python tools/tally_serial.py /dev/cu.usbmodem2101 30 "WIFI mojaSiet mojeHeslo"
python tools/tally_serial.py /dev/cu.usbmodem2101 10 "TALLY-PGM 1"
```

Skript potrebuje `pyserial` (je v prostredí ESP-IDF). Heslo z `WIFI` sa v logu nevypisuje.
