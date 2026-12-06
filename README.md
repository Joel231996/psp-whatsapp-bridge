# PSP WhatsApp Bridge

WhatsApp en una **PSP** con custom firmware: chats, fotos, vídeos, notas de voz, stickers y más, desde una consola de 2008.

La PSP no soporta el cifrado TLS moderno, así que no puede hablar con WhatsApp directamente. La solución es un **puente**: un servidor en Node.js en el portátil se conecta a WhatsApp Web y le sirve a la PSP todo en HTTP sencillo por una red local. La PSP ejecuta un homebrew en C que dibuja la interfaz y habla con ese servidor.

> [!WARNING]
> **Proyecto no oficial.** Usa [whatsapp-web.js](https://github.com/pedroslopez/whatsapp-web.js), una librería **no oficial** que automatiza WhatsApp Web. No está afiliado, respaldado ni relacionado con WhatsApp ni con Meta. WhatsApp no permite clientes no oficiales y **podría bloquear la cuenta** que lo use. Además, si WhatsApp cambia su web, puede dejar de funcionar hasta que se actualice la librería. Úsalo bajo tu propia responsabilidad.

---

## Funciones

| | |
|---|---|
| **Chats** | Lista de chats con vista previa, hora, contador de no leídos y chats nuevos resaltados. Los mensajes llegan en 1-2 s |
| **Teclado propio** | QWERTY con cruceta, mayúsculas, números, tildes, ñ y emoticonos. Guarda el borrador |
| **Fotos** | Ver las que te envían a pantalla completa y enviar las de la Memory Stick con pie de foto |
| **Vídeos** | Reproducción con sonido en baja calidad y envío desde la Memory Stick (se convierten a MP4) |
| **Notas de voz** | Grabar con el micrófono de la PSP 3000 y escuchar las recibidas |
| **Voz a texto** | Transcribe tus notas antes de enviarlas y las que recibes, con Whisper **en local** |
| **Stickers** | Se guardan solos los que recibes; panel para enviarlos, los más usados primero |
| **Llamadas** | Aviso de llamada entrante: rechazar o rechazar enviando un mensaje automático |
| **Reacciones** | Ver las reacciones de cada mensaje y reaccionar |
| **Búsqueda** | Buscar en todos tus chats por nombre |
| **Favoritos** | Fijar chats arriba del todo |
| **Estado de mensajes** | Enviado / entregado / leído en tus mensajes |
| **Extras** | Hora y batería en la cabecera, reconexión automática, ayuda integrada y carátula en el XMB |

## Cómo funciona

```
 ┌──────────────┐   Wi-Fi local (HTTP)   ┌──────────────────────┐   Internet (TLS)   ┌──────────┐
 │  PSP + EBOOT │ ─────────────────────▶ │  Portátil con Linux  │ ─────────────────▶ │ WhatsApp │
 │   (C, PSPSDK)│ ◀───────────────────── │  Node.js + puente    │ ◀───────────────── │   Web    │
 └──────────────┘   10.42.0.1:8080       └──────────────────────┘                    └──────────┘
```

- **`server/`**: servidor Node.js. Se conecta a WhatsApp Web (whatsapp-web.js + Chromium), convierte fotos a JPEG pequeño (sharp), audio y vídeo a formatos ligeros (ffmpeg) y transcribe la voz (Whisper con transformers.js, en local).
- **`psp/`**: homebrew en C para PSPSDK. Interfaz con doble búfer, decodificación JPEG con turbojpeg, audio en hilos propios y un hilo de red en segundo plano.
- **`hotspot.sh`**: crea la red Wi-Fi para la PSP con `hostapd`, **sin desconectar** el portátil de tu Wi-Fi (si la tarjeta lo permite).

## Requisitos

- **PSP** con custom firmware (probado en PSP 3000 con ARK-4). Grabar notas de voz necesita el micrófono de la PSP 3000.
- **Portátil con Linux** (probado en Ubuntu 24.04) **o Windows**, con **Node.js 18 o superior** y Wi-Fi (en Linux, además, `hostapd`).
  - También funciona en **Windows 10/11**: mira [Instalación en Windows](#instalación-en-windows) (sin probar a fondo).
- **Docker**, para compilar el homebrew con la imagen [`pspdev/pspdev`](https://hub.docker.com/r/pspdev/pspdev).
- Una cuenta de WhatsApp en el móvil, para vincular el portátil como dispositivo.

## Instalación en Linux

### 1. Servidor

```bash
cd server
npm install --onnxruntime-node-install-cuda=skip
npm start
```

La primera vez:
- Sale un **código QR** en la terminal: escanéalo en el móvil desde **WhatsApp → Dispositivos vinculados**.
- Se crea `secret.key` en la raíz del proyecto (la clave que usará la PSP).
- Se descarga el modelo de Whisper (unos 240 MB) en `server/.modelos/`.

Cuando veas `[wa] listo`, el servidor está funcionando.

### 2. Compilar el EBOOT

Desde la **raíz** del proyecto (el Makefile lee `secret.key` y la mete dentro del EBOOT):

```bash
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD":/src -w /src/psp pspdev/pspdev:latest make
```

> El `EBOOT.PBP` lleva tu clave dentro: **no lo compartas**. Cada persona compila el suyo.

### 3. Red Wi-Fi para la PSP

La PSP solo entiende **802.11b en 2.4 GHz**, y muchos routers modernos ya no lo ofrecen. Por eso el portátil crea su propia red, `PSP24`:

```bash
sudo apt install hostapd
sudo ./hotspot.sh
```

Para que el portátil siga conectado a tu Wi-Fi a la vez, las dos redes deben ir en el **mismo canal**. Conecta el portátil a la banda de **2.4 GHz** de tu router y fija ese canal (por defecto el 11). Se puede configurar:

```bash
sudo PHY_IF=wlan0 CHANNEL=6 COUNTRY=ES PSK='tu-contraseña' ./hotspot.sh
```

Si tu tarjeta no permite las dos cosas a la vez, puedes usar un adaptador Wi-Fi USB solo para el hotspot.

### 4. En la PSP

1. Crea una conexión en **Ajustes → Ajustes de red → Modo infraestructura** a la red `PSP24`.
2. Copia `psp/EBOOT.PBP` a `ms0:/PSP/GAME/PSPWhatsApp/EBOOT.PBP`.
3. Abre **PSP WhatsApp** desde **Juego → Memory Stick**.

### Opcional: sin terminales abiertas

```bash
sudo ./install-services.sh
sudo systemctl start psp-hotspot psp-whatsapp
sudo systemctl enable psp-hotspot psp-whatsapp   # arrancar al encender
```

## Instalación en Windows

> El servidor y la PSP están preparados para Windows, pero esta parte está menos probada que la de Linux.

**1. Servidor.** Instala [Node.js](https://nodejs.org/) (18 o superior) y, en PowerShell, dentro de la carpeta del proyecto:

```powershell
cd server
npm install --onnxruntime-node-install-cuda=skip
npm start
```

Escanea el QR igual que en Linux. Si Windows pregunta por el **Firewall**, permite el acceso en **redes privadas**: si no, la PSP no podrá conectarse.

**2. Red para la PSP.** Ve a **Configuración → Red e Internet → Zona con cobertura inalámbrica móvil**:
- Comparte tu conexión **por Wi-Fi**.
- En **Editar**, pon de nombre `PSP24`, una contraseña y la banda **2,4 GHz**.
- Actívala.

Windows le da al portátil la IP `192.168.137.1`. No hace falta configurar nada más: la PSP detecta sola la IP del portátil y el servidor ya acepta esa red.

> La PSP solo habla 802.11b. Algunas tarjetas Wi-Fi no lo permiten en la zona con cobertura de Windows. Si la PSP no ve la red, la solución es un adaptador Wi-Fi USB sencillo.

**3. Compilar el EBOOT** con [Docker Desktop](https://www.docker.com/products/docker-desktop/), en PowerShell desde la raíz del proyecto:

```powershell
docker run --rm -v "${PWD}:/src" -w /src/psp pspdev/pspdev:latest make
```

**4. En la PSP**, igual que en Linux: crea la conexión a `PSP24`, copia `psp\EBOOT.PBP` a `ms0:/PSP/GAME/PSPWhatsApp/` y ábrelo.

`hotspot.sh` e `install-services.sh` son solo para Linux. En Windows basta con dejar abierta la ventana de `npm start`.

### Otras redes

Por defecto la PSP se conecta a su **puerta de enlace** (el aparato que le da la Wi-Fi), y el servidor solo acepta las redes `10.42.0.x` y `192.168.137.x`. Si tu montaje es distinto:
- Para fijar la IP del servidor en el EBOOT: `make SERVER_IP=192.168.1.50`
- Para permitir otra red en el servidor: `PSP_REDES="192.168.1." npm start`

## Controles

| Pantalla | Controles |
|---|---|
| **Lista de chats** | ↑/↓ moverse · ✕ abrir · △ buscar · SELECT favorito · □ ayuda · START salir |
| **Chat** | ↑/↓ elegir mensaje · ✕ escribir · □ ver foto / vídeo / audio · SELECT reaccionar · R (mantener) nota de voz · L enviar foto o vídeo · ○ volver |
| **Teclado** | Cruceta moverse · ✕ tecla · □ borrar · △ espacio · L abc/ABC/123 · R stickers · START enviar · ○ salir |

Dentro de la app, **□ en la lista de chats** abre la ayuda completa.

## Seguridad y privacidad

- El servidor **solo acepta conexiones del hotspot** (10.42.0.x en Linux, 192.168.137.x en Windows) y del propio portátil.
- Cada petición debe llevar la **clave secreta** de `secret.key`, que va compilada dentro del EBOOT.
- La transcripción de voz se hace **en el portátil**: ningún audio se envía a servicios externos.
- La conexión entre la PSP y el portátil va en HTTP sin cifrar (la PSP no soporta TLS moderno), así que está pensada **solo para una red local tuya**.
- Nunca subas `secret.key`, `server/.wwebjs_auth/` (tu sesión de WhatsApp), `server/favorites.json` ni `server/stickers/`. Ya están en `.gitignore`.

## Limitaciones

- Necesita el portátil encendido con el servidor y el hotspot.
- La fuente de la PSP no tiene tildes ni emojis: se ven sin tilde, aunque se envían bien.
- No se pueden contestar llamadas ni ver fotos de "ver una vez" (WhatsApp Web no lo permite).
- Los stickers animados se envían como imagen fija. Los vídeos se reproducen hasta 60 s.

## Licencia

[MIT](LICENSE)
