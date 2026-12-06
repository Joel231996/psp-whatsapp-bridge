#!/usr/bin/env bash
# Hotspot PSP24 en ap0 (canal 11) sin NetworkManager, manteniendo wlo1 en la Wi-Fi de casa.
# Uso:  sudo ./hotspot.sh      (Ctrl+C para pararlo)
# Configurable con variables de entorno, por ejemplo:
#   sudo PHY_IF=wlan0 CHANNEL=6 COUNTRY=MX ./hotspot.sh
set -euo pipefail

PHY_IF="${PHY_IF:-wlo1}"        # tu tarjeta Wi-Fi (mira el nombre con: iw dev)
AP_IF="${AP_IF:-ap0}"           # interfaz virtual que se crea para el hotspot
SSID="${SSID:-PSP24}"           # nombre de la red que verá la PSP
CHANNEL="${CHANNEL:-11}"        # debe ser el mismo canal 2.4 GHz de tu Wi-Fi
COUNTRY="${COUNTRY:-ES}"
IP=10.42.0.1

[ "$(id -u)" -eq 0 ] || { echo "Ejecuta con: sudo $0"; exit 1; }
command -v hostapd >/dev/null || { echo "Falta hostapd: sudo apt install hostapd"; exit 1; }

# Contraseña: variable PSK, o la del perfil "Hotspot" de NetworkManager, o se pregunta
PSK="${PSK:-$(nmcli -s -g 802-11-wireless-security.psk con show Hotspot 2>/dev/null || true)}"
[ -n "$PSK" ] || { read -rsp "Contrasena de PSP24: " PSK; echo; }

nmcli con down Hotspot >/dev/null 2>&1 || true

CUR=$(iw dev "$PHY_IF" info | awk '/channel/{print $2}')
[ "$CUR" = "$CHANNEL" ] || echo "AVISO: $PHY_IF esta en canal $CUR, no $CHANNEL. Fija el 2.4 GHz del router en $CHANNEL."

iw dev "$AP_IF" info >/dev/null 2>&1 || iw dev "$PHY_IF" interface add "$AP_IF" type __ap
nmcli dev set "$AP_IF" managed no >/dev/null 2>&1 || true
ip link set "$AP_IF" down || true
iw dev "$AP_IF" set type __ap || true
ip addr flush dev "$AP_IF"
ip addr add "$IP/24" dev "$AP_IF"

TMP=$(mktemp -d)
cat > "$TMP/hostapd.conf" <<EOF
interface=$AP_IF
driver=nl80211
ssid=$SSID
hw_mode=g
channel=$CHANNEL
country_code=$COUNTRY
auth_algs=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=$PSK
EOF
chmod 600 "$TMP/hostapd.conf"

cleanup() {
  echo; echo "Parando hotspot..."
  [ -n "${DNSMASQ_PID:-}" ] && kill "$DNSMASQ_PID" 2>/dev/null || true
  ip addr flush dev "$AP_IF" 2>/dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT

dnsmasq --no-daemon --port=0 --interface="$AP_IF" --bind-interfaces \
  --dhcp-range=10.42.0.50,10.42.0.99,12h --dhcp-option=3 --dhcp-option=6 \
  --dhcp-leasefile="$TMP/leases" --pid-file="$TMP/dnsmasq.pid" &
DNSMASQ_PID=$!

echo "Hotspot $SSID en $AP_IF ($IP), canal $CHANNEL. Ctrl+C para parar."
hostapd "$TMP/hostapd.conf"
