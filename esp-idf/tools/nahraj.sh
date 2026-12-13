#!/bin/bash
# Nahratie jedného tally bez mazania flash (ID, jas a uložené siete ostanú).
#
#   tools/nahraj.sh                 produkčná zostava (bez USB komunikácie)
#   tools/nahraj.sh siete.txt       najprv servisná zostava, cez USB pošle "WIFI <riadok>" za každý riadok
#                                   súboru (formát "ssid heslo"), potom produkčná zostava
#   tools/nahraj.sh --servis        iba servisná zostava (log a správy cez USB)
#
# Produkčná zostava po štarte vypne USB: PC dosku nevidí. Na ďalšie nahratie prepni dosku do režimu
# nahrávania: drž tlačidlo „9“ (GPIO9 = BOOT), krátko stlač „RST“, pusti „9“.
# Port: premenná PORT, inak prvý /dev/cu.usbmodem* alebo /dev/ttyACM*.
set -u
cd "$(dirname "$0")/.."
PROD=(-B build-prod -D SDKCONFIG=build-prod/sdkconfig)
SERVIS=(-B build-servis -D SDKCONFIG=build-servis/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.servis.defaults")

port() { ls /dev/cu.usbmodem* /dev/ttyACM* 2>/dev/null | head -1; }
wait_port() { # čaká na port najviac $1 s
  for _ in $(seq 1 "$1"); do P=$(port); [ -n "$P" ] && { echo "$P"; return 0; }; sleep 1; done; return 1
}
PORT=${PORT:-$(port)}
[ -n "$PORT" ] || { echo "CHYBA: doska nie je pripojená (produkčnú zapoj s podržaným tlačidlom)"; exit 1; }

if [ "${1:-}" = "--servis" ] || [ -n "${1:-}" ]; then
  idf.py "${SERVIS[@]}" -p "$PORT" flash >/dev/null || { echo "CHYBA: nahratie servisnej zostavy zlyhalo"; exit 1; }
  echo "servisná zostava nahratá"
  [ "${1:-}" = "--servis" ] && exit 0
  sleep 2
  PORT=$(wait_port 15) || { echo "CHYBA: servisná zostava sa na USB neohlásila"; exit 1; }
  ARGS=()
  while read -r L; do [ -n "$L" ] && ARGS+=("WIFI $L"); done < "$1"
  LOG=$(python tools/tally_serial.py "$PORT" $((8 + 2 * ${#ARGS[@]})) "${ARGS[@]}" 2>&1)
  N=$(grep -cE "pridaná|heslo zmenené" <<<"$LOG")
  [ "$N" -ge "${#ARGS[@]}" ] || { echo "CHYBA: siete sa neuložili ($N z ${#ARGS[@]})"; exit 1; }
  echo "siete uložené: $N"
fi

# zostav a nahraj; reset po nahratí cez watchdog: reset cez RTS nechá dosku bez USB stáť v resete
idf.py "${PROD[@]}" build >/dev/null || { echo "CHYBA: zostavenie produkčnej zostavy zlyhalo"; exit 1; }
(cd build-prod && python -m esptool --chip esp32c3 -p "$PORT" -b 460800 --before default_reset \
  --after watchdog_reset write_flash "@flash_args" >/dev/null) || { echo "CHYBA: nahratie produkčnej zostavy zlyhalo"; exit 1; }
sleep 4
if [ -n "$(port)" ]; then
  echo "CHYBA: doska je po nahratí stále viditeľná na USB (stlač RST alebo ju odpoj a zapoj)"; exit 1
fi
echo "OK: produkčná zostava nahratá, doska sa z USB odpojila"
