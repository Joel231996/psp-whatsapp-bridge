#!/usr/bin/env bash
# Instala el hotspot y el servidor como servicios de systemd (sin terminales abiertas).
# Uso: sudo ./install-services.sh
set -euo pipefail
[ "$(id -u)" -eq 0 ] || { echo "Ejecuta con: sudo $0"; exit 1; }

DIR="$(cd "$(dirname "$0")" && pwd)"
USER_NAME="${SUDO_USER:-$(logname 2>/dev/null || id -un)}"
NODE="$(command -v node)"

cat > /etc/systemd/system/psp-hotspot.service <<EOF
[Unit]
Description=Hotspot PSP24 para la PSP
After=NetworkManager.service network-online.target
Wants=network-online.target

[Service]
ExecStart=$DIR/hotspot.sh
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

cat > /etc/systemd/system/psp-whatsapp.service <<EOF
[Unit]
Description=Puente WhatsApp para la PSP
After=network-online.target psp-hotspot.service
Wants=network-online.target

[Service]
User=$USER_NAME
WorkingDirectory=$DIR/server
ExecStart=$NODE index.js
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

systemctl daemon-reload
echo "Servicios instalados."
echo "  Arrancar:  sudo systemctl start psp-hotspot psp-whatsapp"
echo "  Parar:     sudo systemctl stop psp-whatsapp psp-hotspot"
echo "  Al encender el portatil:  sudo systemctl enable psp-hotspot psp-whatsapp"
echo "  Ver logs:  journalctl -fu psp-whatsapp   /   journalctl -fu psp-hotspot"
