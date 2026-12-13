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
- vstavané tlačidlo **GPIO9**: krátke stlačenie = jas, podržanie = ID
- vstavaná RGB LED dosky v2.1.0 (WS2812B, **GPIO7**) sa pri štarte zhasne a ostáva vypnutá

## Protokol (WebSocket, textové správy)

Tally sa pripája na `ws://tally.lan:9240/`. Po pripojení pošle `JOIN ESP-Tally-<ID>`.

| Správa | Účinok |
|---|---|
| `TALLY-PGM <id>` | vstup v programe; vlastné ID = **červená** na všetkých LED |
| `TALLY-PVW <id>` | vstup v náhľade; vlastné ID = **zelená** bez stredovej LED |
| `TALLY-TRS` | prechod: červená, ak je tally v PGM, PVW alebo bolo v PGM pred prechodom |
| `TALLY-LOCK 1` / `0` | zámok: **žltá** na všetkých LED (prebije PGM aj PVW) / koniec zámku |
| `SET-LUMINANCE <50-255>` | jas všetkých tally naraz (jednotlivo sa doladí tlačidlom); uloží sa |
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
| štart, režim ID | 3 s **ID**: 1-7 = počet bielych bodiek, 8 = každá druhá LED |
| správa PGM/PVW z bridge (aj opakovaná každých 10 s) | **heartbeat**: stredová LED blikne na 40 ms oranžovo, o 20 % slabšie ako pokojová sivá, ostatné LED sa nemenia |
| zmena jasu tlačidlom | 1,5 s **žltá** na všetkých LED v novom jase, potom aktuálny stav |
| podržanie tlačidla | LED sa postupne napĺňajú 1 → 7, plné = režim ID |

Keď od bridge 35 s nepríde nič (bridge v pokoji opakuje stav každých 10 s), tally spojenie zatvorí a pripája
sa znova (oranžové blikanie ako pri štarte); zachytí aj bridge, ktorý zmizol bez zatvorenia spojenia.

Jas platí pre všetky stavy a farby. Sivá v pokoji nejde pod 48 (pri najnižšom stupni 16 svieti iba jedna LED).

## Wi-Fi

- Predvolená sieť `tallywifi` / heslo `tallywifi` je v pamäti vždy.
- Správa `WIFI` pridáva siete do zoznamu (najviac 5, najnovšia prvá; pri plnom zozname vypadne najstaršia).
- Výber siete prebieha **iba po štarte**: zo známych viditeľných sietí vyberie tú s najmenej zlyhaniami,
  pri zhode najsilnejšiu; keď sieť zlyhá, skúsi ďalšiu. Po prvom pripojení ostáva na tejto sieti až do
  reštartu a pri výpadku sa pripája znova iba na ňu.
- Funguje WPA2 aj WPA2/WPA3 mixed (PMF, SAE).

## Tlačidlo

| Akcia | Účinok |
|---|---|
| **krátke stlačenie** | jas o stupeň nižšie: 255 → 128 → 48 → 16 → 255 (reaguje po pustení); 1,5 s ukáže nový jas žltou na všetkých LED |
| **podržanie 1 s** | animácia 1 → 7 LED, potom **režim ID**: ukáže ID, každé krátke stlačenie ho posunie (… 7 → 8 → 1); po 3 s bez stlačenia sa režim sám vypne |

- **Jas** je jedna hodnota pre tlačidlo aj `SET-LUMINANCE`, platí posledná zmena. Tlačidlo ide z aktuálneho
  jasu na najbližší nižší stupeň. Jas sa uloží do pamäte (NVS) 3 s po poslednej zmene a platí aj po reštarte.
- **ID** (1-8) sa uloží hneď po zmene a platí aj po reštarte. Po štarte ho doska 3 s ukáže.

## Zostavenie a nahratie

Potrebné: [ESP-IDF v5.4](https://docs.espressif.com/projects/esp-idf/en/v5.4.2/esp32c3/get-started/) (cmake, ninja).

Dve zostavy:

| Zostava | Konfigurácia | USB |
|---|---|---|
| **produkčná** (`build-prod`) | `sdkconfig.defaults` | žiadna konzola ani log; firmvér po štarte vypne USB, PC dosku nevidí a nemôže ju resetovať |
| **servisná** (`build-servis`) | `sdkconfig.defaults` + `sdkconfig.servis.defaults` | log a správy cez USB (nahratie Wi-Fi, ladenie) |

```sh
. ~/esp/esp-idf/export.sh
cd esp-idf
tools/nahraj.sh                  # produkčná zostava, bez mazania flash (ID, jas a siete ostanú)
tools/nahraj.sh siete.txt        # servisná -> "WIFI ssid heslo" za každý riadok súboru -> produkčná
tools/nahraj.sh --servis         # iba servisná zostava
```

**Doska s produkčnou zostavou sa v PC neukáže.** Na ďalšie nahratie ju prepni do režimu nahrávania:
drž tlačidlo **„9“** (GPIO9 = BOOT), krátko stlač **„RST“**, pusti „9“. Potom ju `tools/nahraj.sh` nájde.
Po nahratí ju skript reštartuje cez watchdog (reset cez RTS by ju nechal stáť v resete).
Úplné zmazanie (aj ID a sietí): `idf.py -B build-prod -D SDKCONFIG=build-prod/sdkconfig -p <port> erase-flash flash`.

Nastavenia (predvolená Wi-Fi, server, piny, počet LED) sú v `idf.py menuconfig` → *Tally*
(`main/Kconfig.projbuild`).

### Sieť a test cez USB (servisná zostava)

USB sériová linka servisnej zostavy prijíma rovnaké správy ako bridge, takže sieť sa dá uložiť bez servera:

```sh
python tools/tally_serial.py /dev/cu.usbmodem2101 30 "WIFI mojaSiet mojeHeslo"
python tools/tally_serial.py /dev/cu.usbmodem2101 10 "TALLY-PGM 1"
```

Skript potrebuje `pyserial` (je v prostredí ESP-IDF). Heslo z `WIFI` sa v logu nevypisuje.
Keď je pri štarte servisnej zostavy pripojený počítač, firmvér počká 2 s, aby sa po resete nestratili prvé riadky logu;
pri napájaní z nabíjačky štartuje hneď.

## Nice to have

- **OTA (aktualizácia cez Wi-Fi):** nový firmvér bez kábla a bez tlačidiel 9 + RST, napríklad na správu z bridge;
  dnes treba produkčnú dosku na nahratie prepnúť rukou.
