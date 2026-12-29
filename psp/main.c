/*
 * PSP WhatsApp - cliente homebrew para el puente HTTP en 10.42.0.1:8080
 *
 * Controles:
 *   Lista de chats : Arriba/Abajo mover, L/R pagina, X abrir, TRIANGULO recargar
 *   Chat           : Arriba/Abajo desplazar, X escribir, TRIANGULO recargar, O volver
 *   START          : salir
 */
#include <pspkernel.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <psputility.h>
#include <pspnet.h>
#include <pspnet_inet.h>
#include <pspnet_apctl.h>
#include <pspwlan.h>
#include <psprtc.h>
#include <pspaudio.h>
#include <pspiofilemgr.h>
#include <strings.h>
#include <malloc.h>
#include <psppower.h>
#include <pspusb.h>
#include <pspusbacc.h>
#include <pspusbcam.h>
#include <psputility_usbmodules.h>
#include <turbojpeg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

PSP_MODULE_INFO("PSPWhatsApp", PSP_MODULE_USER, 1, 5);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-4096);   /* deja sitio para cargar los modulos de la camara USB */

/* ---------------- Configuracion ---------------- */
/* El servidor es el portatil que da el hotspot, es decir, la puerta de enlace de la PSP:
 * 10.42.0.1 con hotspot.sh en Linux, 192.168.137.1 con la zona movil de Windows.
 * Se detecta solo al conectar. Para forzar una IP: make SERVER_IP=192.168.1.50 */
#ifndef SERVER_IP
#define SERVER_IP       "10.42.0.1"
#define SERVER_IP_AUTO  1
#endif
#define SERVER_PORT     8080
#define WIFI_SSID       "PSP24"
#ifndef PSP_KEY
#error "Falta PSP_KEY: compila con el Makefile (lee ../secret.key)"
#endif
#define MSGS_TO_FETCH   25
#define CHAT_REFRESH_US (30 * 1000 * 1000)  /* recarga de seguridad; lo normal es /ver */
#define LIST_REFRESH_US (60 * 1000 * 1000)
#define SOCK_TIMEOUT_US (60 * 1000 * 1000)   /* pasar a texto puede tardar */

/* ---------------- Pantalla (texto 7x8 px, 68x34 celdas) ---------------- */
#define SCR_W 480
#define SCR_H 272
#define BUF_W 512
#define CW 7
#define CH 8
#define COLS 68
#define ROWS 34

/* Colores 0xAABBGGRR (tema oscuro) */
#define COL_BG       0xFF1A140B
#define COL_BAR      0xFF332C20
#define COL_SEL      0xFF42392A
#define COL_ACCENT   0xFF84A800
#define COL_TEXT     0xFFEFEDE9
#define COL_DIM      0xFFA09686
#define COL_OUT      0xFF4B5C00
#define COL_IN       0xFF332C20
#define COL_RED      0xFF5050F0
#define COL_YELLOW   0xFF40D0F0
#define COL_LINE     0xFF2A2420
#define COL_OUT_SEL  0xFF627A00
#define COL_IN_SEL   0xFF4E443A
#define COL_PINK     0xFFB46EE6
#define COL_BLUE     0xFFF0B040
#define COL_UNREAD   0xFF262C14   /* fondo verdoso: chat con mensajes nuevos */

static volatile int g_running = 1;

/* ---------------- Callbacks de salida (HOME) ---------------- */
static int exit_cb(int a1, int a2, void *c) { g_running = 0; sceKernelExitGame(); return 0; }
static int cb_thread(SceSize args, void *argp)
{
    int cbid = sceKernelCreateCallback("ExitCB", exit_cb, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}
static void setup_callbacks(void)
{
    int th = sceKernelCreateThread("cb_thread", cb_thread, 0x11, 0xFA0, 0, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
}

/* ---------------- Graficos: doble buffer sobre pspDebugScreen ---------------- */
static u32 *g_fb[2] = { (u32 *)0x44000000, (u32 *)(0x44000000 + BUF_W * SCR_H * 4) };
static int g_cur = 0;     /* buffer visible */
static u32 *g_back;       /* buffer en el que se dibuja */

static void gfx_init(void)
{
    pspDebugScreenInitEx((void *)g_fb[0], PSP_DISPLAY_PIXEL_FORMAT_8888, 1);
    pspDebugScreenEnableBackColor(1);
    g_cur = 0;
    g_back = g_fb[1];
}

static void frame_begin(void)
{
    g_back = g_fb[g_cur ^ 1];
    pspDebugScreenSetBase(g_back);
}

static void frame_end(void)
{
    sceKernelDcacheWritebackAll();
    sceDisplayWaitVblankStart();
    sceDisplaySetFrameBuf(g_back, BUF_W, PSP_DISPLAY_PIXEL_FORMAT_8888, PSP_DISPLAY_SETBUF_NEXTFRAME);
    g_cur ^= 1;
}

static void fill(int x, int y, int w, int h, u32 c)
{
    int i, j;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCR_W) w = SCR_W - x;
    if (y + h > SCR_H) h = SCR_H - y;
    for (j = 0; j < h; j++) {
        u32 *p = g_back + (y + j) * BUF_W + x;
        for (i = 0; i < w; i++) p[i] = c;
    }
}

static void disc(int cx, int cy, int r, u32 c)
{
    int x, y;
    for (y = -r; y <= r; y++)
        for (x = -r; x <= r; x++)
            if (x * x + y * y <= r * r + r) {
                int px = cx + x, py = cy + y;
                if (px >= 0 && px < SCR_W && py >= 0 && py < SCR_H)
                    g_back[py * BUF_W + px] = c;
            }
}

/* Texto en celda (cx,cy) con color de letra y fondo */
static void text(int cx, int cy, u32 fg, u32 bg, const char *s)
{
    char tmp[COLS + 1];
    int max = COLS - cx;
    if (cy < 0 || cy >= ROWS || max <= 0) return;
    snprintf(tmp, sizeof(tmp), "%.*s", max, s);
    pspDebugScreenSetXY(cx, cy);
    pspDebugScreenSetTextColor(fg);
    pspDebugScreenSetBackColor(bg);
    pspDebugScreenPuts(tmp);
}

static void textf(int cx, int cy, u32 fg, u32 bg, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
static void textf(int cx, int cy, u32 fg, u32 bg, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    text(cx, cy, fg, bg, buf);
}

static u32 avatar_color(const char *s)
{
    static const u32 pal[] = { 0xFF8E5BD8, 0xFF5BA0E8, 0xFFB08A2E, 0xFF4FB86E,
                               0xFF6464E0, 0xFFC0A050, 0xFF9F6FD0, 0xFF3FA0C8 };
    unsigned h = 5381;
    while (*s) h = h * 33 + (unsigned char)*s++;
    return pal[h % 8];
}

static char initial(const char *s)
{
    while (*s && !((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9'))) s++;
    if (!*s) return '#';
    return (*s >= 'a' && *s <= 'z') ? *s - 32 : *s;
}

static void clock_str(char *out)
{
    ScePspDateTime t;
    if (sceRtcGetCurrentClockLocalTime(&t) == 0) snprintf(out, 6, "%02u:%02u", t.hour % 24u, t.minute % 60u);
    else strcpy(out, "--:--");
}

/* Icono del boton CUADRADO de la PSP (rosa) en la celda (cx,cy) */
/* ---- Iconos de los botones de la PSP, dibujados pixel a pixel (7x7 en una celda) ---- */
#define COL_BTN_X   0xFFE69678   /* azul  */
#define COL_BTN_O   0xFF5A5AE6   /* rojo  */
#define COL_BTN_TRI 0xFF96C83C   /* verde */

static void px(int x, int y, u32 c)
{
    if (x >= 0 && x < SCR_W && y >= 0 && y < SCR_H) g_back[y * BUF_W + x] = c;
}

enum { ICON_NONE, ICON_X, ICON_O, ICON_TRI, ICON_SQ };

static int icon_of(const char *k)
{
    if (!strcmp(k, "X")) return ICON_X;
    if (!strcmp(k, "O")) return ICON_O;
    if (!strcmp(k, "/\\")) return ICON_TRI;
    if (!strcmp(k, "[]")) return ICON_SQ;
    return ICON_NONE;
}

static void btn_icon(int icon, int cx, int cy)
{
    int x0 = cx * CW, y0 = cy * CH, i, x, y;
    switch (icon) {
    case ICON_X:
        for (i = 0; i < 7; i++) {
            px(x0 + i, y0 + i, COL_BTN_X); px(x0 + 6 - i, y0 + i, COL_BTN_X);
            if (i < 6) { px(x0 + i + 1, y0 + i, COL_BTN_X); px(x0 + 5 - i, y0 + i, COL_BTN_X); }
        }
        break;
    case ICON_O:
        for (y = -3; y <= 3; y++)
            for (x = -3; x <= 3; x++) {
                int d = x * x + y * y;
                if (d >= 5 && d <= 12) px(x0 + 3 + x, y0 + 3 + y, COL_BTN_O);
            }
        break;
    case ICON_TRI:
        for (y = 0; y < 7; y++) {
            int hw = y / 2;
            px(x0 + 3 - hw, y0 + y, COL_BTN_TRI);
            px(x0 + 3 + hw, y0 + y, COL_BTN_TRI);
            if (y == 6) for (x = 0; x < 7; x++) px(x0 + x, y0 + y, COL_BTN_TRI);
        }
        break;
    case ICON_SQ:
        for (i = 0; i < 7; i++) {
            px(x0 + i, y0, COL_PINK); px(x0 + i, y0 + 6, COL_PINK);
            px(x0, y0 + i, COL_PINK); px(x0 + 6, y0 + i, COL_PINK);
        }
        break;
    }
}

static void btn_square(int cx, int cy) { btn_icon(ICON_SQ, cx, cy); }

/* Nombre de boton: icono si es X/O/TRI/CUADRADO, si no el texto. Devuelve celdas usadas. */
static int draw_key(int cx, int cy, const char *k, u32 bg)
{
    int ic = icon_of(k);
    if (ic) { btn_icon(ic, cx, cy); return 1; }
    text(cx, cy, COL_ACCENT, bg, k);
    return strlen(k);
}

static int key_len(const char *k) { return icon_of(k) ? 1 : strlen(k); }

/* Barra superior y barra inferior de controles */
static void draw_header(const char *title, const char *sub)
{
    char clk[8];
    fill(0, 0, SCR_W, CH * 3, COL_BAR);
    fill(0, CH * 3, SCR_W, 1, COL_ACCENT);
    text(1, 1, COL_TEXT, COL_BAR, title);
    if (sub && *sub) text(1 + strlen(title) + 2, 1, COL_DIM, COL_BAR, sub);
    clock_str(clk);
    text(COLS - 6, 1, COL_ACCENT, COL_BAR, clk);
    {
        int pct = scePowerGetBatteryLifePercent();
        if (pct >= 0 && pct <= 100) {
            int chg = scePowerIsBatteryCharging() == 1;
            u32 c = chg ? COL_ACCENT : pct <= 15 ? COL_RED : pct <= 30 ? COL_YELLOW : COL_DIM;
            textf(COLS - 12, 1, c, COL_BAR, "%c%3d%%", chg ? '+' : ' ', pct);
        }
    }
}

/* hints: pares "boton","accion" terminados en NULL */
static void draw_footer(const char **hints)
{
    int x = 1, i, total = 1, row;
    fill(0, (ROWS - 2) * CH - 3, SCR_W, 1, COL_LINE);
    fill(0, (ROWS - 2) * CH - 2, SCR_W, CH * 2 + 2, COL_BAR);
    for (i = 0; hints[i] && hints[i + 1]; i += 2) total += key_len(hints[i]) + strlen(hints[i + 1]) + 3;
    row = total <= COLS ? ROWS - 1 : ROWS - 2;
    for (i = 0; hints[i] && hints[i + 1]; i += 2) {
        int w = key_len(hints[i]) + strlen(hints[i + 1]) + 1;
        if (x + w > COLS - 1 && row < ROWS - 1) { row++; x = 1; }
        x += draw_key(x, row, hints[i], COL_BAR) + 1;
        text(x, row, COL_DIM, COL_BAR, hints[i + 1]);
        x += strlen(hints[i + 1]) + 2;
    }
}

/* Aviso flotante (cargando / error) encima de la barra inferior */
static void draw_toast(const char *msg, u32 color)
{
    int len, x;
    if (!msg || !*msg) return;
    len = strlen(msg);
    if (len > COLS - 4) len = COLS - 4;
    x = (COLS - len) / 2;
    fill(x * CW - 6, (ROWS - 4) * CH - 3, len * CW + 12, CH + 6, color);
    textf(x, ROWS - 4, 0xFF000000 | 0x101010, color, "%.*s", len, msg);
}

/* ---------------- Red ---------------- */
static int g_profile = 1;
static char g_ip[16] = "";
static char g_server_ip[16] = SERVER_IP;

static int find_profile(void)
{
    int i;
    netData d;
    for (i = 1; i <= 10; i++) {
        if (sceUtilityCheckNetParam(i) != 0) continue;
        memset(&d, 0, sizeof(d));
        if (sceUtilityGetNetParam(i, PSP_NETPARAM_SSID, &d) == 0 && strcmp(d.asString, WIFI_SSID) == 0)
            return i;
    }
    return 1;
}

static int net_init(void)
{
    int r;
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON)) < 0) return r;
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_INET)) < 0) return r;
    if ((r = sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024)) < 0) return r;
    if ((r = sceNetInetInit()) < 0) return r;
    if ((r = sceNetApctlInit(0x8000, 48)) < 0) return r;
    return 0;
}

static void net_term(void)
{
    sceNetApctlDisconnect();
    sceNetApctlTerm();
    sceNetInetTerm();
    sceNetTerm();
    sceUtilityUnloadNetModule(PSP_NET_MODULE_INET);
    sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
}

static int net_is_up(void)
{
    int st = 0;
    return sceNetApctlGetState(&st) >= 0 && st == PSP_NET_APCTL_STATE_GOT_IP;
}

/* ---------------- Pantalla de conexion ---------------- */
static const char *g_conn_msg = "";
static const char *g_conn_sub = "";
static int g_spin = 0;

static void draw_connect_screen(void)
{
    static const char spin[] = "|/-\\";
    int cx = SCR_W / 2, cy = 96;
    frame_begin();
    fill(0, 0, SCR_W, SCR_H, COL_BG);
    disc(cx, cy, 30, COL_ACCENT);
    /* burbuja de chat simple */
    fill(cx - 14, cy - 9, 28, 16, COL_BG);
    fill(cx - 12, cy - 7, 24, 12, COL_ACCENT);
    fill(cx - 8, cy + 5, 4, 4, COL_BG);
    text((COLS - 12) / 2, 18, COL_TEXT, COL_BG, "PSP WhatsApp");
    textf((COLS - (int)strlen(g_conn_msg) - 2) / 2, 21, COL_DIM, COL_BG, "%c %s", spin[g_spin & 3], g_conn_msg);
    if (*g_conn_sub) text((COLS - strlen(g_conn_sub)) / 2, 23, COL_YELLOW, COL_BG, g_conn_sub);
    text((COLS - 22) / 2, ROWS - 2, COL_DIM, COL_BG, "START salir   v1.5");
    frame_end();
    g_spin++;
}

static int start_pressed(void)
{
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);
    return pad.Buttons & PSP_CTRL_START;
}

/* Conecta (o reconecta) al punto de acceso. Devuelve 1 si OK, 0 si el usuario sale. */
static int net_connect_loop(void)
{
    int state = 0, waited;
    union SceNetApctlInfo info;

    for (;;) {
        if (!g_running || start_pressed()) return 0;

        g_conn_sub = "";
        while (sceWlanGetSwitchState() == 0) {
            g_conn_msg = "Activa el interruptor WLAN";
            draw_connect_screen();
            if (!g_running || start_pressed()) return 0;
            sceKernelDelayThread(150 * 1000);
        }

        sceNetApctlDisconnect();
        g_conn_msg = "Conectando a " WIFI_SSID "...";
        if (sceNetApctlConnect(g_profile) >= 0) {
            for (waited = 0; waited < 20000; waited += 100) {
                if (sceNetApctlGetState(&state) < 0) break;
                if (state == PSP_NET_APCTL_STATE_GOT_IP) {
                    memset(&info, 0, sizeof(info));
                    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &info) == 0)
                        snprintf(g_ip, sizeof(g_ip), "%s", info.ip);
#ifdef SERVER_IP_AUTO
                    memset(&info, 0, sizeof(info));
                    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_GATEWAY, &info) == 0 &&
                        info.gateway[0] >= '1' && info.gateway[0] <= '9' && strcmp(info.gateway, "0.0.0.0") != 0)
                        snprintf(g_server_ip, sizeof(g_server_ip), "%s", info.gateway);
#endif
                    return 1;
                }
                draw_connect_screen();
                if (!g_running || start_pressed()) return 0;
                sceKernelDelayThread(100 * 1000);
            }
        }
        /* fallo: espera y reintenta */
        g_conn_msg = "Sin red. Reintentando...";
        g_conn_sub = "Esta encendido el hotspot del portatil?";
        for (waited = 0; waited < 3000; waited += 100) {
            draw_connect_screen();
            if (!g_running || start_pressed()) return 0;
            sceKernelDelayThread(100 * 1000);
        }
    }
}

/* ---------------- HTTP ---------------- */
static u32 parse_ipv4(const char *s)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d);
    return htonl((a << 24) | (b << 16) | (c << 8) | d);
}

static int g_http_len = 0;                                   /* bytes del cuerpo recibido */
static void (*g_http_progress)(int done, int total, int up) = NULL;

typedef void (*progress_fn)(int done, int total, int up);

static int send_all(int s, const char *buf, int len, progress_fn prog)
{
    int total = len, sent = 0;
    SceInt64 last = 0;
    while (len > 0) {
        int n = send(s, buf, len > 16384 ? 16384 : len, 0);
        if (n <= 0) return -1;
        buf += n; len -= n; sent += n;
        if (prog && total > 65536) {
            SceInt64 now = sceKernelGetSystemTimeWide();
            if (now - last > 150000) { prog(sent, total, 1); last = now; }
        }
    }
    return 0;
}

/* Devuelve el codigo HTTP (>0) o <0 si falla. En out queda solo el cuerpo. */
static int http_request_ex(const char *method, const char *path, const char *body, int bodylen,
                           char *out, int outsize, int *outlen, progress_fn prog)
{
    struct sockaddr_in addr;
    char hdr[512];
    int s, hl, total = 0, status = 0, tmo = SOCK_TIMEOUT_US;
    char *p;

    out[0] = 0;
    if (!net_is_up()) return -10;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tmo, sizeof(tmo));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    addr.sin_addr.s_addr = parse_ipv4(g_server_ip);

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(s); return -2; }

    hl = snprintf(hdr, sizeof(hdr),
                  "%s %s HTTP/1.0\r\nHost: %s:%d\r\nUser-Agent: PSPWhatsApp/1.1\r\n"
                  "Content-Type: text/plain; charset=utf-8\r\nContent-Length: %d\r\n"
                  "X-PSP-Key: %s\r\nConnection: close\r\n\r\n",
                  method, path, g_server_ip, SERVER_PORT, bodylen, PSP_KEY);
    if (send_all(s, hdr, hl, NULL) < 0 || (bodylen > 0 && send_all(s, body, bodylen, prog) < 0)) {
        close(s); return -3;
    }
    {
        int hdr_end = -1, clen = -1;
        SceInt64 last = 0;
        for (;;) {
            int n = recv(s, out + total, outsize - 1 - total, 0);
            if (n <= 0) break;
            total += n;
            if (hdr_end < 0) {
                out[total] = 0;
                p = strstr(out, "\r\n\r\n");
                if (p) {
                    char *cl = strstr(out, "Content-Length:");
                    hdr_end = p - out + 4;
                    if (cl && cl < p) clen = atoi(cl + 15);
                }
            }
            if (prog && hdr_end >= 0 && clen > 65536) {
                SceInt64 now = sceKernelGetSystemTimeWide();
                if (now - last > 150000) { prog(total - hdr_end, clen, 0); last = now; }
            }
            if (hdr_end >= 0 && clen >= 0 && total - hdr_end >= clen) break;
            if (total >= outsize - 1) break;
        }
        close(s);
        out[total] = 0;
        if (sscanf(out, "HTTP/%*d.%*d %d", &status) != 1) return -4;
        if (hdr_end < 0) return -5;
        total -= hdr_end;
        memmove(out, out + hdr_end, total);
        out[total] = 0;
        if (outlen) *outlen = total;
    }
    return status;
}

/* Version para el hilo principal (usa g_http_len / g_http_progress) */
static int http_request(const char *method, const char *path,
                        const char *body, int bodylen, char *out, int outsize)
{
    return http_request_ex(method, path, body, bodylen, out, outsize, &g_http_len, g_http_progress);
}

/* ---------------- Datos ---------------- */
#define MAX_CHATS  40
#define MAX_BUB    40
#define MAX_BLINES 600
#define BUB_W      44   /* ancho maximo de texto en una burbuja (celdas) */

typedef struct { int unread, fav; char name[48]; char time[6]; char preview[64]; } Chat;
typedef struct { int out, kind, ack; char who[24]; char time[6]; char id[112]; int first, n, width; } Bubble;
enum { MEDIA_NONE, MEDIA_IMG, MEDIA_AUD, MEDIA_VID };
#define META_W(b) ((b)->out ? 10 : 7)   /* hueco para hora (+ checks) */
typedef struct { char t[BUB_W + 1]; } BLine;

static char   g_buf[64 * 1024];
static Chat   g_chats[MAX_CHATS];
static int    g_nchats = 0;
static Bubble g_bub[MAX_BUB];
static int    g_nbub = 0;
static BLine  g_bl[MAX_BLINES];
static int    g_nbl = 0;
static char   g_chatname[48];
static char   g_err[COLS];

static char *next_line(char *s)
{
    char *nl = strchr(s, '\n');
    if (!nl) return NULL;
    *nl = 0;
    return nl + 1;
}

/* Divide una linea por '|' en hasta max campos */
static int split(char *s, char **f, int max)
{
    int n = 0;
    f[n++] = s;
    while (n < max && (s = strchr(s, '|'))) { *s++ = 0; f[n++] = s; }
    return n;
}

static void copy(char *dst, const char *src, int size)
{
    snprintf(dst, size, "%s", src);
}

static int check_ok(int status, char **first, char **rest)
{
    char *b = g_buf;
    if (status < 0) {
        if (status == -10) copy(g_err, "Sin Wi-Fi", sizeof(g_err));
        else copy(g_err, "Servidor no disponible (portatil apagado?)", sizeof(g_err));
        return 0;
    }
    *rest = next_line(b);
    if (strncmp(b, "OK", 2) != 0) {
        snprintf(g_err, sizeof(g_err), "%.55s", b);
        return 0;
    }
    *first = b[2] == ' ' ? b + 3 : b + 2;
    return 1;
}

static void to_ascii(const char *in, char *out, int max);
static char g_search[96] = "";
static int g_kb_search = 0;         /* el teclado se usa para buscar */      /* texto de busqueda (UTF-8), vacio = todos */

/* Construye prefijo + texto codificado para URL */
static void url_path(char *out, int max, const char *prefix, const char *t)
{
    static const char hex[] = "0123456789ABCDEF";
    int o = snprintf(out, max, "%s", prefix);
    for (; *t && o < max - 4; t++) {
        unsigned char c = *t;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_')
            out[o++] = c;
        else { out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15]; }
    }
    out[o] = 0;
}

static int load_chats(void)
{
    char *first, *rest, *line, *f[6];
    char path[200];
    int st;
    url_path(path, sizeof(path), "/chats?n=40&q=", g_search);
    st = http_request("GET", path, NULL, 0, g_buf, sizeof(g_buf));
    if (!check_ok(st, &first, &rest)) return 0;

    g_nchats = 0;
    for (line = rest; line && *line && g_nchats < MAX_CHATS; ) {
        char *nxt = next_line(line);
        int n = split(line, f, 6);
        if (n >= 3) {
            Chat *c = &g_chats[g_nchats++];
            c->unread = atoi(f[1]);
            copy(c->name, f[2], sizeof(c->name));
            copy(c->time, n > 3 ? f[3] : "", sizeof(c->time));
            copy(c->preview, n > 4 ? f[4] : "", sizeof(c->preview));
            c->fav = n > 5 && f[5][0] == '1';
        }
        line = nxt;
    }
    g_err[0] = 0;
    return 1;
}

/* Parte el texto en lineas de como mucho BUB_W columnas */
static int wrap_into(const char *text, int *maxw)
{
    int len = strlen(text), pos = 0, count = 0;
    while (pos < len && g_nbl < MAX_BLINES) {
        int n = len - pos;
        if (n > BUB_W) {
            int cut = BUB_W;
            while (cut > 8 && text[pos + cut] != ' ') cut--;
            if (cut <= 8) cut = BUB_W;
            n = cut;
        }
        snprintf(g_bl[g_nbl].t, BUB_W + 1, "%.*s", n, text + pos);
        if (n > *maxw) *maxw = n;
        g_nbl++; count++;
        pos += n;
        while (text[pos] == ' ') pos++;
    }
    if (count == 0 && g_nbl < MAX_BLINES) { g_bl[g_nbl++].t[0] = 0; count = 1; }
    return count;
}

static int load_msgs(int idx)
{
    char path[64], *first, *rest, *line, *f[7];
    int st, nf;

    snprintf(path, sizeof(path), "/msgs?c=%d&n=%d", idx, MSGS_TO_FETCH);
    st = http_request("GET", path, NULL, 0, g_buf, sizeof(g_buf));
    if (!check_ok(st, &first, &rest)) return 0;

    copy(g_chatname, first, sizeof(g_chatname));
    g_nbub = 0; g_nbl = 0;
    for (line = rest; line && *line && g_nbub < MAX_BUB; ) {
        char *nxt = next_line(line);
        if ((nf = split(line, f, 7)) >= 3) {
            Bubble *b = &g_bub[g_nbub++];
            b->out = strcmp(f[1], "Yo") == 0;
            b->kind = nf < 5 ? MEDIA_NONE : strcmp(f[3], "img") == 0 ? MEDIA_IMG : strcmp(f[3], "aud") == 0 ? MEDIA_AUD :
                      strcmp(f[3], "vid") == 0 ? MEDIA_VID : MEDIA_NONE;
            copy(b->id, nf >= 5 ? f[4] : "", sizeof(b->id));
            b->ack = (nf >= 6 && f[5][0]) ? atoi(f[5]) : -1;
            /* nombre del autor solo en grupos (en privado coincide con el chat) */
            copy(b->who, (!b->out && strcmp(f[1], g_chatname) != 0) ? f[1] : "", sizeof(b->who));
            copy(b->time, f[0], sizeof(b->time));
            b->first = g_nbl;
            b->width = strlen(b->who);
            b->n = wrap_into(f[2], &b->width);
            if (nf >= 7 && f[6][0]) {                       /* reacciones, p.ej. "<3 2  +1" */
                char rl[48];
                snprintf(rl, sizeof(rl), "[ %s ]", f[6]);
                b->n += wrap_into(rl, &b->width);
            }
            if (b->kind != MEDIA_NONE && g_nbl < MAX_BLINES) {   /* fila para el boton */
                g_bl[g_nbl++].t[0] = 0;
                b->n++;
                if (b->width < META_W(b) + 11) b->width = META_W(b) + 11;
            }
            /* la hora va en la ultima linea si cabe */
            {
                int last = strlen(g_bl[b->first + b->n - 1].t);
                if (last + META_W(b) > b->width) { if (last + META_W(b) <= BUB_W) b->width = last + META_W(b); }
                if (b->width < META_W(b)) b->width = META_W(b);
            }
        }
        line = nxt;
    }
    g_err[0] = 0;
    return 1;
}

/* filas que ocupa una burbuja (texto + autor + hora extra + separacion) */
static int bubble_rows(const Bubble *b)
{
    int last = strlen(g_bl[b->first + b->n - 1].t);
    int extra_time = (last + META_W(b) > b->width) ? 1 : 0;
    return b->n + (b->who[0] ? 1 : 0) + extra_time + 1;
}

static int total_rows(void)
{
    int i, t = 0;
    for (i = 0; i < g_nbub; i++) t += bubble_rows(&g_bub[i]);
    return t;
}

/* ---------------- Vistas ---------------- */
#define LIST_TOP   4            /* primera fila de contenido */
#define LIST_ROWS  (ROWS - 2 - LIST_TOP - 1)
#define ITEM_H     3            /* filas por chat */
#define ITEMS_PAGE (LIST_ROWS / ITEM_H)

static void draw_chats(int sel, int top, const char *toast)
{
    static const char *hints[] = { "X", "Abrir", "/\\", "Buscar", "[]", "Ayuda", "SELECT", "Favorito", "START", "Salir", NULL };
    static const char *hints_s[] = { "X", "Abrir", "/\\", "Buscar otro", "O", "Ver todos", "START", "Salir", NULL };
    char sub[40];
    int i, nunread = 0;

    frame_begin();
    fill(0, 0, SCR_W, SCR_H, COL_BG);
    for (i = 0; i < g_nchats; i++) if (g_chats[i].unread > 0) nunread++;
    if (g_search[0]) { char a[40]; to_ascii(g_search, a, sizeof(a)); snprintf(sub, sizeof(sub), "Buscando: %s", a); }
    else if (nunread) snprintf(sub, sizeof(sub), "%d sin leer", nunread);
    else sub[0] = 0;
    draw_header("WhatsApp", sub);

    if (g_nchats == 0) text(3, LIST_TOP + 2, COL_DIM, COL_BG, g_search[0] ? "Ningun chat coincide con la busqueda" : "(sin chats)");

    for (i = 0; i < ITEMS_PAGE && top + i < g_nchats; i++) {
        Chat *c = &g_chats[top + i];
        int row = LIST_TOP + i * ITEM_H;
        int y = row * CH;
        int nuevo = c->unread > 0;
        u32 bg = (top + i == sel) ? COL_SEL : nuevo ? COL_UNREAD : COL_BG;
        char ini[2] = { initial(c->name), 0 };

        fill(0, y - 3, SCR_W, ITEM_H * CH, bg);
        if (top + i == sel) fill(0, y - 3, 3, ITEM_H * CH, COL_ACCENT);
        if (nuevo) {                                  /* anillo verde alrededor del avatar */
            disc(17, y + 4, 11, COL_ACCENT);
            disc(17, y + 4, 10, bg);
        }
        disc(17, y + 4, 9, avatar_color(c->name));
        text(2, row, COL_TEXT, avatar_color(c->name), ini);

        if (c->fav) { text(5, row, COL_YELLOW, bg, "*"); textf(7, row, nuevo ? COL_ACCENT : COL_TEXT, bg, "%-.46s", c->name); }
        else textf(5, row, nuevo ? COL_ACCENT : COL_TEXT, bg, "%-.48s", c->name);
        if (c->time[0]) text(COLS - 7, row, c->unread ? COL_ACCENT : COL_DIM, bg, c->time);
        textf(5, row + 1, nuevo ? COL_TEXT : COL_DIM, bg, "%-.52s", c->preview[0] ? c->preview : " ");
        if (c->unread > 0) {
            char num[8];
            int w;
            snprintf(num, sizeof(num), "%d", c->unread > 99 ? 99 : c->unread);
            w = strlen(num);
            fill((COLS - 3 - w) * CW - 3, (row + 1) * CH - 1, w * CW + 6, CH + 2, COL_ACCENT);
            text(COLS - 3 - w, row + 1, 0xFF101010, COL_ACCENT, num);
        }
        fill(5 * CW, y + ITEM_H * CH - 4, SCR_W - 5 * CW, 1, COL_LINE);
    }

    /* barra de desplazamiento */
    if (g_nchats > ITEMS_PAGE) {
        int h = LIST_ROWS * CH, bar = h * ITEMS_PAGE / g_nchats;
        int y0 = LIST_TOP * CH - 3 + (h - bar) * top / (g_nchats - ITEMS_PAGE);
        fill(SCR_W - 3, y0, 2, bar, COL_DIM);
    }

    draw_footer(g_search[0] ? hints_s : hints);
    if (toast) draw_toast(toast, COL_YELLOW);
    else if (g_err[0]) draw_toast(g_err, COL_RED);
    frame_end();
}

static void draw_chat_header(const char *sub)
{
    char ini[2];
    draw_header("", "");
    ini[0] = initial(g_chatname); ini[1] = 0;
    disc(10, 12, 9, avatar_color(g_chatname));
    text(1, 1, COL_TEXT, avatar_color(g_chatname), ini);
    textf(4, 1, COL_TEXT, COL_BAR, "%-.32s", g_chatname);
    if (sub && *sub) textf(4 + (strlen(g_chatname) > 32 ? 32 : strlen(g_chatname)) + 2, 1, COL_ACCENT, COL_BAR, "%.18s", sub);
}

static void draw_messages(int area_top, int area_rows, int scroll, int selb)
{
    int total = total_rows(), start, row = 0, i, j;

    start = total - area_rows - scroll;
    if (start < 0) start = 0;

    if (g_nbub == 0) text(3, area_top + 2, COL_DIM, COL_BG, "(sin mensajes)");

    for (i = 0; i < g_nbub; i++) {
        Bubble *b = &g_bub[i];
        int rows = bubble_rows(b);
        int w = b->width + 2;                 /* celdas con margen */
        int x = b->out ? COLS - 2 - w : 1;
        u32 bg = i == selb ? (b->out ? COL_OUT_SEL : COL_IN_SEL) : (b->out ? COL_OUT : COL_IN);
        int r = 0, last = strlen(g_bl[b->first + b->n - 1].t);

        if (row + rows <= start) { row += rows; continue; }
        if (row - start >= area_rows) break;

        /* marca discreta: barrita verde al lado de la burbuja seleccionada */
        if (i == selb)
            for (j = 0; j < rows - 1; j++) {
                int vr = row + j - start;
                if (vr >= 0 && vr < area_rows)
                    fill(b->out ? (x + w) * CW + 5 : x * CW - 7, (area_top + vr) * CH, 2, CH, COL_ACCENT);
            }
        /* fondo de la burbuja (filas visibles) */
        for (j = 0; j < rows - 1; j++) {
            int vr = row + j - start;
            if (vr >= 0 && vr < area_rows)
                fill(x * CW - 2, (area_top + vr) * CH - (j == 0 ? 2 : 0), w * CW + 4,
                     CH + (j == 0 ? 2 : 0) + (j == rows - 2 ? 2 : 0), bg);
        }
        if (b->who[0]) {
            int vr = row - start;
            if (vr >= 0 && vr < area_rows) text(x + 1, area_top + vr, avatar_color(b->who), bg, b->who);
            r++;
        }
        for (j = 0; j < b->n; j++, r++) {
            int vr = row + r - start;
            if (vr >= 0 && vr < area_rows) text(x + 1, area_top + vr, COL_TEXT, bg, g_bl[b->first + j].t);
        }
        {
            int tr = (last + META_W(b) > b->width) ? r : r - 1;
            int vr = row + tr - start;
            if (vr >= 0 && vr < area_rows) {
                text(x + w - 6 - (b->out ? 3 : 0), area_top + vr, COL_DIM, bg, b->time);
                if (b->out && b->ack >= 0)
                    text(x + w - 3, area_top + vr, b->ack >= 3 ? COL_BLUE : COL_DIM, bg,
                         b->ack == 0 ? "o" : b->ack == 1 ? "v" : "vv");
                if (b->kind != MEDIA_NONE) {
                    btn_square(x + 1, area_top + vr);
                    text(x + 3, area_top + vr, COL_ACCENT, bg,
                         b->kind == MEDIA_IMG ? "ver foto" : b->kind == MEDIA_VID ? "ver video" : "escuchar");
                }
            }
        }
        row += rows;
    }

    if (scroll > 0) text(COLS - 12, area_top + area_rows - 1, COL_YELLOW, COL_BG, "v mas abajo");
}

static int bubble_top(int idx)
{
    int i, t = 0;
    for (i = 0; i < idx && i < g_nbub; i++) t += bubble_rows(&g_bub[i]);
    return t;
}

/* Ajusta el desplazamiento para que la burbuja seleccionada se vea entera */
static int scroll_for(int selb, int area_rows, int scroll)
{
    int total = total_rows(), start, top, bot;
    if (selb < 0 || selb >= g_nbub) return 0;
    start = total - area_rows - scroll;
    if (start < 0) start = 0;
    top = bubble_top(selb);
    bot = top + bubble_rows(&g_bub[selb]);
    if (top < start) start = top;
    if (bot > start + area_rows) start = bot - area_rows;
    scroll = total - area_rows - start;
    return scroll < 0 ? 0 : scroll;
}

static int g_selb = -1;
#define CHAT_ROWS (ROWS - 1 - LIST_TOP)   /* el chat ocupa hasta abajo */

static void draw_chat(int scroll, const char *toast)
{
    frame_begin();
    fill(0, 0, SCR_W, SCR_H, COL_BG);
    draw_chat_header(NULL);
    draw_messages(LIST_TOP, CHAT_ROWS, scroll, g_selb);
    if (toast) draw_toast(toast, COL_YELLOW);
    else if (g_err[0]) draw_toast(g_err, COL_RED);
    frame_end();
}

/* ---------------- Teclado en pantalla (OSK) ---------------- */
static unsigned int __attribute__((aligned(16))) gu_list[262144 / 4];

static void gu_init(void)
{
    sceGuInit();
    sceGuStart(GU_DIRECT, gu_list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUF_W);
    sceGuDispBuffer(SCR_W, SCR_H, (void *)0x88000, BUF_W);
    sceGuDepthBuffer((void *)0x110000, BUF_W);
    sceGuOffset(2048 - 240, 2048 - 136);
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}

static void ascii_to_utf16(const char *in, unsigned short *out, int max)
{
    int i = 0;
    while (in[i] && i < max - 1) { out[i] = (unsigned char)in[i]; i++; }
    out[i] = 0;
}

static void utf16_to_utf8(const unsigned short *in, char *out, int max)
{
    int o = 0;
    for (; *in; in++) {
        unsigned c = *in;
        if (c < 0x80) {
            if (o + 1 >= max) break;
            out[o++] = (char)c;
        } else if (c < 0x800) {
            if (o + 2 >= max) break;
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            if (o + 3 >= max) break;
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
}

static int osk_input(const char *title, char *out, int outsize)
{
    static unsigned short desc[64], intext[2], outtext[256];
    SceUtilityOskData data;
    SceUtilityOskParams params;
    int started = 0, done = 0;

    ascii_to_utf16(title, desc, 64);
    memset(intext, 0, sizeof(intext));
    memset(outtext, 0, sizeof(outtext));

    memset(&data, 0, sizeof(data));
    data.language = PSP_UTILITY_OSK_LANGUAGE_DEFAULT;
    data.lines = 1;
    data.unk_24 = 1;
    data.inputtype = PSP_UTILITY_OSK_INPUTTYPE_ALL;
    data.desc = desc;
    data.intext = intext;
    data.outtextlength = 256;
    data.outtextlimit = 255;
    data.outtext = outtext;

    memset(&params, 0, sizeof(params));
    params.base.size = sizeof(params);
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &params.base.language);
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_UNKNOWN, &params.base.buttonSwap);
    params.base.graphicsThread = 17;
    params.base.accessThread = 19;
    params.base.fontThread = 18;
    params.base.soundThread = 16;
    params.datacount = 1;
    params.data = &data;

    gu_init();
    if (sceUtilityOskInitStart(&params) < 0) {
        sceGuTerm();
        gfx_init();
        return -1;
    }
    while (!done && g_running) {
        sceGuStart(GU_DIRECT, gu_list);
        sceGuClearColor(COL_BG);
        sceGuClear(GU_COLOR_BUFFER_BIT);
        sceGuFinish();
        sceGuSync(0, 0);
        switch (sceUtilityOskGetStatus()) {
        case PSP_UTILITY_DIALOG_INIT:    started = 1; break;
        case PSP_UTILITY_DIALOG_VISIBLE: started = 1; sceUtilityOskUpdate(1); break;
        case PSP_UTILITY_DIALOG_QUIT:    started = 1; sceUtilityOskShutdownStart(); break;
        case PSP_UTILITY_DIALOG_NONE:    if (started) done = 1; break;
        default: break;
        }
        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }
    sceGuTerm();
    gfx_init();

    if (params.base.result != 0 || data.result != PSP_UTILITY_OSK_RESULT_CHANGED) return 0;
    utf16_to_utf8(outtext, out, outsize);
    return strlen(out);
}

/* ---------------- Mando con auto-repeticion ---------------- */
#define REPEAT_MASK (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT | PSP_CTRL_SQUARE)

static unsigned read_pad(unsigned *old)
{
    static SceInt64 hold_t = 0, rep_t = 0;
    SceCtrlData pad;
    unsigned btn, pressed;
    SceInt64 now;

    sceCtrlReadBufferPositive(&pad, 1);
    btn = pad.Buttons;
    pressed = btn & ~*old;
    now = sceKernelGetSystemTimeWide();
    if ((btn & REPEAT_MASK) != (*old & REPEAT_MASK)) hold_t = now;
    else if ((btn & REPEAT_MASK) && now - hold_t > 350000 && now - rep_t > 70000) {
        pressed |= btn & REPEAT_MASK;
        rep_t = now;
    }
    *old = btn;
    return pressed;
}

static unsigned current_buttons(void)
{
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);
    return pad.Buttons;
}

/* ---------------- Hilo de red en segundo plano ----------------
 * - Envia avisos ("escribiendo", "grabando") sin bloquear la pantalla.
 * - Pregunta /ver cada 1,5 s para saber si hay mensajes nuevos.            */
#define QLEN 8
static char q_path[QLEN][96];
static volatile int q_head = 0, q_tail = 0;
static SceUID g_wsema = -1, g_wthread = -1;
static volatile int g_poll_chat = -2;                 /* -2 nada, -1 lista, >=0 chat */
static volatile int g_ver_chat = -1, g_ver_all = -1, g_call_seq = 0;
static int g_seen_call = 0;
static int g_seen_chat = -1, g_seen_all = -1;

static void async_post(const char *path)
{
    int next = (q_head + 1) % QLEN;
    if (next == q_tail) return;                        /* cola llena: se descarta */
    copy(q_path[q_head], path, sizeof(q_path[0]));
    q_head = next;
    if (g_wsema >= 0) sceKernelSignalSema(g_wsema, 1);
}

static int worker_thread(SceSize args, void *argp)
{
    static char buf[512];
    int len;
    while (g_running) {
        SceUInt tmo = 1500 * 1000;
        sceKernelWaitSema(g_wsema, 1, &tmo);
        if (!g_running) break;
        while (q_tail != q_head) {
            http_request_ex("POST", q_path[q_tail], NULL, 0, buf, sizeof(buf), &len, NULL);
            q_tail = (q_tail + 1) % QLEN;
        }
        if (g_poll_chat >= -1 && net_is_up()) {
            char path[32];
            int c = g_poll_chat, v1 = -1, v2 = -1, v3 = 0;
            if (c >= 0) snprintf(path, sizeof(path), "/ver?c=%d", c);
            else copy(path, "/ver", sizeof(path));
            if (http_request_ex("GET", path, NULL, 0, buf, sizeof(buf), &len, NULL) == 200 &&
                sscanf(buf, "OK %d %d %d", &v1, &v2, &v3) >= 2 && c == g_poll_chat) {
                g_ver_chat = v1;
                g_ver_all = v2;
                g_call_seq = v3;
            }
        }
    }
    return 0;
}

static void worker_start(void)
{
    g_wsema = sceKernelCreateSema("wsema", 0, 0, QLEN, NULL);
    g_wthread = sceKernelCreateThread("net_worker", worker_thread, 0x28, 0x8000, PSP_THREAD_ATTR_USER, NULL);
    if (g_wthread >= 0) sceKernelStartThread(g_wthread, 0, NULL);
}

static void worker_stop(void)
{
    SceUInt tmo = 3 * 1000 * 1000;
    if (g_wthread < 0) return;
    g_running = 0;
    sceKernelSignalSema(g_wsema, 1);
    sceKernelWaitThreadEnd(g_wthread, &tmo);
}

/* ---------------- Llamada entrante ---------------- */
static int call_pending(void) { return g_call_seq > 0 && g_call_seq != g_seen_call; }

static void call_screen(void)
{
    static const char *hints[] = { "Arr/Abj", "Elegir", "X", "Confirmar", NULL };
    static const char *opts[] = { "Rechazar y avisar: \"Ahora no puedo, escribeme\"",
                                  "Rechazar", "Ignorar (sigue sonando en el movil)" };
    char name[40] = "?", title[48], *q;
    int seq = 0, secs = 0, video = 0, st, i, done = 0, opt = 0;
    unsigned old;
    SceInt64 t0 = sceKernelGetSystemTimeWide();
    const char *toast = NULL;

    g_seen_call = g_call_seq;
    st = http_request("GET", "/call", NULL, 0, g_buf, sizeof(g_buf));
    if (st != 200 || sscanf(g_buf, "OK %d %d %d", &seq, &secs, &video) < 1 || seq == 0) return;
    for (q = g_buf, i = 0; i < 4 && q; i++) { q = strchr(q, ' '); if (q) q++; }
    if (q) { copy(name, q, sizeof(name)); if ((q = strchr(name, '\n'))) *q = 0; }
    snprintf(title, sizeof(title), "%s entrante", video ? "Videollamada" : "Llamada de voz");

    old = current_buttons();
    while (g_running && !done) {
        SceInt64 now = sceKernelGetSystemTimeWide();
        int el = secs + (int)((now - t0) / 1000000), pulse = (g_spin++ % 40);
        char ini[2] = { initial(name), 0 }, t[16];
        unsigned p;

        frame_begin();
        fill(0, 0, SCR_W, SCR_H, COL_BG);
        draw_header("WhatsApp", "llamada");
        disc(234, 76, 30 + pulse / 2, pulse < 20 ? COL_SEL : COL_BG);
        disc(234, 76, 28, avatar_color(name));
        text(33, 9, COL_TEXT, avatar_color(name), ini);
        text((COLS - strlen(name)) / 2, 15, COL_TEXT, COL_BG, name);
        snprintf(t, sizeof(t), "%d:%02d", el / 60, el % 60);
        textf((COLS - strlen(title) - 8) / 2, 17, COL_ACCENT, COL_BG, "%s  %s", title, t);
        for (i = 0; i < 3; i++) {                     /* menu de opciones */
            int row = 21 + i * 3, on = i == opt;
            u32 bg = on ? COL_SEL : COL_BAR;
            fill(6 * CW, row * CH - 5, (COLS - 12) * CW, CH + 10, on ? COL_ACCENT : COL_BG);
            fill(6 * CW + 2, row * CH - 3, (COLS - 12) * CW - 4, CH + 6, bg);
            textf(8, row, on ? COL_TEXT : COL_DIM, bg, "%c %s", on ? '>' : ' ', opts[i]);
        }
        draw_footer(hints);
        if (toast) draw_toast(toast, COL_YELLOW);
        frame_end();

        p = read_pad(&old);
        if ((p & PSP_CTRL_UP) && opt > 0) opt--;
        if ((p & PSP_CTRL_DOWN) && opt < 2) opt++;
        if ((p & PSP_CTRL_CROSS) && opt == 2) { done = 1; continue; }
        if (p & PSP_CTRL_CROSS) {
            const char *path = opt == 0 ? "/call/reject?msg=1" : "/call/reject";
            toast = "Rechazando...";
            draw_toast(toast, COL_YELLOW);
            st = http_request("POST", path, NULL, 0, g_buf, sizeof(g_buf));
            if (st != 200) snprintf(g_err, sizeof(g_err), "%.55s", st < 0 ? "Sin conexion" : g_buf);
            else copy(g_err, opt == 0 ? "Llamada rechazada y aviso enviado" : "Llamada rechazada", sizeof(g_err));
            done = 1;
        }
        if (p & PSP_CTRL_CIRCLE) done = 1;
        if (el > 45) done = 1;                        /* ya habra colgado */
    }
}

/* ---------------- Teclado propio ---------------- */
typedef struct { const char *label, *out; } Key;
#define K(s) { s, s }
#define KB_COLS 10
#define KB_ROWS 4
#define KB_TOP  16      /* fila de pantalla de la primera tecla */
#define KB_MSG_ROWS 9   /* mensajes visibles encima del teclado */

static const Key KB[3][KB_ROWS][KB_COLS] = {
    {   { K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
        { K("q"), K("w"), K("e"), K("r"), K("t"), K("y"), K("u"), K("i"), K("o"), K("p") },
        { K("a"), K("s"), K("d"), K("f"), K("g"), K("h"), K("j"), K("k"), K("l"), { "n~", "\xc3\xb1" } },
        { K("z"), K("x"), K("c"), K("v"), K("b"), K("n"), K("m"), K(","), K("."), K("?") } },
    {   { K("1"), K("2"), K("3"), K("4"), K("5"), K("6"), K("7"), K("8"), K("9"), K("0") },
        { K("Q"), K("W"), K("E"), K("R"), K("T"), K("Y"), K("U"), K("I"), K("O"), K("P") },
        { K("A"), K("S"), K("D"), K("F"), K("G"), K("H"), K("J"), K("K"), K("L"), { "N~", "\xc3\x91" } },
        { K("Z"), K("X"), K("C"), K("V"), K("B"), K("N"), K("M"), K(","), K("."), K("!") } },
    {   { K("!"), K("?"), K("@"), K("#"), K("&"), K("("), K(")"), K("-"), K("_"), K("/") },
        { { "a'", "\xc3\xa1" }, { "e'", "\xc3\xa9" }, { "i'", "\xc3\xad" }, { "o'", "\xc3\xb3" },
          { "u'", "\xc3\xba" }, { "u:", "\xc3\xbc" }, { "?^", "\xc2\xbf" }, { "!^", "\xc2\xa1" }, K(":"), K(";") },
        { K("'"), K("\""), K("+"), K("="), K("*"), K("%"), K("$"), { "EUR", "\xe2\x82\xac" }, K("<"), K(">") },
        { K(":)"), K(":("), K(":D"), K(";)"), K(":P"), K("xD"), K("<3"), K("jaja"), K("ok"), K("^^") } },
};
static const char *KB_LAYER_NAME[3] = { "abc", "ABC", "123" };

static char g_draft[600];
static int  g_draft_len = 0;

static void draft_clear(void) { g_draft[0] = 0; g_draft_len = 0; }

static void draft_append(const char *s)
{
    int n = strlen(s);
    if (g_draft_len + n >= (int)sizeof(g_draft) - 1) return;
    memcpy(g_draft + g_draft_len, s, n + 1);
    g_draft_len += n;
}

static void draft_backspace(void)
{
    if (!g_draft_len) return;
    do { g_draft_len--; } while (g_draft_len > 0 && (g_draft[g_draft_len] & 0xC0) == 0x80);
    g_draft[g_draft_len] = 0;
}

static char latin_base(unsigned c)
{
    if (c >= 0xC0 && c <= 0xC5) return 'A';
    if (c >= 0xE0 && c <= 0xE5) return 'a';
    if (c >= 0xC8 && c <= 0xCB) return 'E';
    if (c >= 0xE8 && c <= 0xEB) return 'e';
    if (c >= 0xCC && c <= 0xCF) return 'I';
    if (c >= 0xEC && c <= 0xEF) return 'i';
    if (c >= 0xD2 && c <= 0xD6) return 'O';
    if (c >= 0xF2 && c <= 0xF6) return 'o';
    if (c >= 0xD9 && c <= 0xDC) return 'U';
    if (c >= 0xF9 && c <= 0xFC) return 'u';
    if (c == 0xD1) return 'N';
    if (c == 0xF1) return 'n';
    if (c == 0xC7) return 'C';
    if (c == 0xE7) return 'c';
    if (c == 0xBF) return '?';
    if (c == 0xA1) return '!';
    return '?';
}

/* UTF-8 -> ASCII aproximado para pintarlo con la fuente de la PSP */
static void to_ascii(const char *in, char *out, int max)
{
    const unsigned char *p = (const unsigned char *)in;
    int o = 0;
    while (*p && o < max - 1) {
        if (*p < 0x80) out[o++] = *p++;
        else if ((*p & 0xE0) == 0xC0 && p[1]) { out[o++] = latin_base(((p[0] & 0x1F) << 6) | (p[1] & 0x3F)); p += 2; }
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            unsigned c = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            out[o++] = c == 0x20AC ? 'E' : '?';
            p += 3;
        } else { p++; while ((*p & 0xC0) == 0x80) p++; out[o++] = '?'; }
    }
    out[o] = 0;
}

static void send_typing(int chat, int on)
{
    char path[40];
    snprintf(path, sizeof(path), "/typing?c=%d&on=%d", chat, on);
    async_post(path);
}

static void draw_keyboard(int layer, int kr, int kc, const char *toast)
{
    static const char *hints[] = { "X", "Tecla", "[]", "Borrar", "/\\", "Espacio", "L", "abc/ABC/123",
                                   "R", "Stickers", "SELECT", "Teclado PSP", "START", "Enviar", "O", "Salir", NULL };
    char shown[600];
    int r, c, len, start;

    frame_begin();
    fill(0, 0, SCR_W, SCR_H, COL_BG);
    if (g_kb_search) {
        draw_header("Buscar chat", "escribe parte del nombre y pulsa START");
    } else {
        draw_chat_header("escribiendo...");
        draw_messages(LIST_TOP, KB_MSG_ROWS, 0, -1);
    }

    /* caja de texto */
    fill(4, 14 * CH - 5, SCR_W - 8, CH + 10, COL_BAR);
    fill(4, 14 * CH + CH + 4, SCR_W - 8, 1, COL_ACCENT);
    to_ascii(g_draft, shown, sizeof(shown));
    len = strlen(shown);
    if (len == 0) text(2, 14, COL_DIM, COL_BAR, "Escribe un mensaje...");
    else {
        start = len > COLS - 6 ? len - (COLS - 6) : 0;
        text(2, 14, COL_TEXT, COL_BAR, shown + start);
    }
    if ((g_spin++ / 20) & 1) text(2 + (len > COLS - 6 ? COLS - 6 : len), 14, COL_ACCENT, COL_BAR, "_");

    /* teclas */
    for (r = 0; r < KB_ROWS; r++)
        for (c = 0; c < KB_COLS; c++) {
            const Key *k = &KB[layer][r][c];
            int on = (r == kr && c == kc);
            u32 bg = on ? COL_ACCENT : COL_BAR;
            int cx = 4 + c * 6, cy = KB_TOP + r * 3;
            fill(cx * CW + 1, cy * CH - 2, 6 * CW - 3, CH * 2 + 4, bg);
            text(cx + (6 - (int)strlen(k->label)) / 2, cy + 1, on ? 0xFF101010 : COL_TEXT, bg, k->label);
        }

    /* indicador de modo */
    for (r = 0; r < 3; r++)
        text(4 + r * 5, KB_TOP + 12 + 1, r == layer ? COL_ACCENT : COL_DIM, COL_BG, KB_LAYER_NAME[r]);
    textf(COLS - 16, KB_TOP + 13, COL_DIM, COL_BG, "%4d caracteres", g_draft_len);

    draw_footer(hints);

    if (toast) draw_toast(toast, COL_YELLOW);
    else if (g_err[0]) draw_toast(g_err, COL_RED);
    frame_end();
}

static int sticker_picker(int chat);

/* Devuelve 1 si hay que enviar g_draft, 2 si se envio un sticker, 0 si se cancela */
static int keyboard_run(int chat, int stickers)
{
    static int layer = 0, kr = 1, kc = 0;
    unsigned old = current_buttons(), pressed;
    int result = -1;
    SceInt64 typing_t, refresh_t;

    g_err[0] = 0;
    g_kb_search = chat < 0;
    if (chat >= 0) send_typing(chat, 1);
    typing_t = refresh_t = sceKernelGetSystemTimeWide();

    while (g_running && result < 0) {
        SceInt64 now;
        pressed = read_pad(&old);
        now = sceKernelGetSystemTimeWide();

        if (pressed & PSP_CTRL_UP)    kr = (kr + KB_ROWS - 1) % KB_ROWS;
        if (pressed & PSP_CTRL_DOWN)  kr = (kr + 1) % KB_ROWS;
        if (pressed & PSP_CTRL_LEFT)  kc = (kc + KB_COLS - 1) % KB_COLS;
        if (pressed & PSP_CTRL_RIGHT) kc = (kc + 1) % KB_COLS;
        if (pressed & PSP_CTRL_CROSS) {
            draft_append(KB[layer][kr][kc].out);
            if (layer == 1 && kr > 0) layer = 0;           /* mayuscula de un solo uso */
        }
        if (pressed & PSP_CTRL_SQUARE)   draft_backspace();
        if (pressed & PSP_CTRL_TRIANGLE) draft_append(" ");
        if (pressed & PSP_CTRL_LTRIGGER) layer = (layer + 1) % 3;
        if ((pressed & PSP_CTRL_RTRIGGER) && stickers) {
            if (sticker_picker(chat)) result = 2;
            old = current_buttons();
        }
        if (pressed & PSP_CTRL_SELECT) {
            char tmp[512];
            if (osk_input("Mensaje", tmp, sizeof(tmp)) > 0) draft_append(tmp);
            old = current_buttons();
        }
        if ((pressed & PSP_CTRL_START) && g_draft_len > 0) result = 1;
        if (pressed & PSP_CTRL_CIRCLE) result = 0;
        if (call_pending()) { call_screen(); old = current_buttons(); }

        /* mantiene el "escribiendo..." y refresca la conversacion */
        if (chat >= 0 && now - typing_t > 20 * 1000 * 1000) { send_typing(chat, 1); typing_t = now; }
        if (chat >= 0 && ((g_ver_chat >= 0 && g_ver_chat != g_seen_chat) || now - refresh_t > CHAT_REFRESH_US)) {
            g_seen_chat = g_ver_chat;
            load_msgs(chat);
            refresh_t = now;
        }

        draw_keyboard(layer, kr, kc, NULL);
    }
    if (chat >= 0) send_typing(chat, 0);
    g_kb_search = 0;
    return result > 0 ? result : 0;
}

/* ================= Multimedia ================= */
#define BIG_SIZE (6 * 1024 * 1024)
static char *g_big = NULL;          /* buffer para fotos, audio y subidas */

/* Barra de progreso pintada sobre la pantalla visible mientras dura una transferencia */
static void http_progress(int done, int total, int up)
{
    char m[48];
    u32 *save = g_back;
    int pct = total > 0 ? (int)((long long)done * 100 / total) : 0;
    snprintf(m, sizeof(m), "%s %d%%  (%d KB)", up ? "Subiendo" : "Descargando", pct, total / 1024);
    g_back = g_fb[g_cur];
    pspDebugScreenSetBase(g_back);
    draw_toast(m, COL_YELLOW);
    g_back = save;
    pspDebugScreenSetBase(g_back);
}

static u32 *g_img = NULL;            /* imagen decodificada (como mucho 480x272) */

/* Decodifica un JPEG con turbojpeg a g_img (formato RGBX = el del framebuffer) */
static int decode_jpeg(const unsigned char *jpg, int len, int *w, int *h)
{
    int ss, cs, ok;
    tjhandle t = tjInitDecompress();
    if (!t) return 0;
    if (tjDecompressHeader3(t, jpg, len, w, h, &ss, &cs) < 0 || *w <= 0 || *h <= 0 || *w > SCR_W || *h > SCR_H) {
        tjDestroy(t);
        return 0;
    }
    if (!g_img) g_img = memalign(64, SCR_W * SCR_H * 4);
    ok = g_img && tjDecompress2(t, jpg, len, (unsigned char *)g_img, *w, *w * 4, *h, TJPF_RGBX, 0) == 0;
    tjDestroy(t);
    return ok;
}

/* Pinta g_img centrada */
static void blit_img(int w, int h)
{
    int y, ox = (SCR_W - w) / 2, oy = (SCR_H - h) / 2;
    if (!g_img || w > SCR_W || h > SCR_H || w <= 0 || h <= 0) return;
    for (y = 0; y < h; y++) memcpy(g_back + (oy + y) * BUF_W + ox, g_img + y * w, w * 4);
}

/* Muestra una imagen y espera X, TRIANGULO u O. Devuelve el boton pulsado. */
static unsigned image_screen(int w, int h, const char **hints, const char *note)
{
    unsigned old = current_buttons(), p;
    int i;
    for (i = 0; i < 2; i++) {               /* los dos buffers, para no parpadear */
        frame_begin();
        fill(0, 0, SCR_W, SCR_H, 0xFF000000);
        blit_img(w, h);
        if (hints) draw_footer(hints);
        if (note && *note) draw_toast(note, COL_ACCENT);
        frame_end();
    }
    for (;;) {
        p = read_pad(&old);
        if (!g_running) return PSP_CTRL_CIRCLE;
        if (p & (PSP_CTRL_CROSS | PSP_CTRL_TRIANGLE | PSP_CTRL_CIRCLE | PSP_CTRL_SQUARE)) return p;
    }
}

/* Comprueba la cabecera "OK ..." de una respuesta binaria; devuelve puntero a los datos */
static unsigned char *bin_ok(int st)
{
    char *nl;
    if (st < 0) { copy(g_err, "Servidor no disponible", sizeof(g_err)); return NULL; }
    if (strncmp(g_big, "OK ", 3) != 0) {
        nl = strchr(g_big, '\n');
        if (nl) *nl = 0;
        snprintf(g_err, sizeof(g_err), "%.55s", g_big);
        return NULL;
    }
    nl = memchr(g_big, '\n', g_http_len < 128 ? g_http_len : 128);
    return nl ? (unsigned char *)nl + 1 : NULL;
}

static void view_photo(const Bubble *b)
{
    static const char *hints[] = { "O", "Volver", NULL };
    char path[160];
    int w = 0, h = 0, bytes = 0, st;
    unsigned char *jpg;

    snprintf(path, sizeof(path), "/img?id=%s", b->id);
    g_http_progress = http_progress;
    st = http_request("GET", path, NULL, 0, g_big, BIG_SIZE);
    g_http_progress = NULL;
    if (!(jpg = bin_ok(st))) return;
    sscanf(g_big, "OK %d %d %d", &w, &h, &bytes);
    if (bytes <= 0 || (int)(jpg - (unsigned char *)g_big) + bytes > g_http_len) { copy(g_err, "Foto incompleta", sizeof(g_err)); return; }
    if (!decode_jpeg(jpg, bytes, &w, &h)) { copy(g_err, "No se pudo abrir la foto", sizeof(g_err)); return; }
    image_screen(w, h, hints, NULL);
}

/* ---------- Panel de stickers (R en el teclado) ---------- */
#define STK_CELL 88
#define STK_COLS 5
#define STK_PER  10

static void blit_img_at(int ox, int oy, int w, int h)
{
    int y;
    if (!g_img) return;
    for (y = 0; y < h && oy + y < SCR_H; y++) memcpy(g_back + (oy + y) * BUF_W + ox, g_img + y * w, w * 4);
}

static void draw_stickers(int page, int total, int n, int w, int h, int sel, const char *toast)
{
    static const char *hints[] = { "Cruceta", "Elegir", "X", "Enviar", "L/R", "Pagina", "O", "Cerrar", NULL };
    int ox = (SCR_W - STK_COLS * STK_CELL) / 2, oy = 40, pages = (total + STK_PER - 1) / STK_PER;
    char info[48];

    frame_begin();
    fill(0, 0, SCR_W, SCR_H, COL_BG);
    draw_chat_header("stickers");
    fill(ox - 6, oy - 6, STK_COLS * STK_CELL + 12, 2 * STK_CELL + 12, COL_BAR);
    if (n > 0) {
        int cx = ox + (sel % STK_COLS) * STK_CELL, cy = oy + (sel / STK_COLS) * STK_CELL;
        blit_img_at(ox, oy, w, h);
        fill(cx, cy, STK_CELL, 3, COL_ACCENT);                 /* marco del elegido */
        fill(cx, cy + STK_CELL - 3, STK_CELL, 3, COL_ACCENT);
        fill(cx, cy, 3, STK_CELL, COL_ACCENT);
        fill(cx + STK_CELL - 3, cy, 3, STK_CELL, COL_ACCENT);
        snprintf(info, sizeof(info), "Pagina %d/%d   %d stickers (los mas usados primero)", page + 1, pages, total);
        text((COLS - strlen(info)) / 2, 29, COL_DIM, COL_BG, info);
    } else {
        text(10, 12, COL_TEXT, COL_BAR, "Aun no hay stickers guardados.");
        text(10, 14, COL_DIM, COL_BAR, "Se guardan solos los que te envien o envies");
        text(10, 15, COL_DIM, COL_BAR, "desde el movil. Tambien puedes meter imagenes");
        text(10, 16, COL_DIM, COL_BAR, "en la carpeta server/stickers del portatil.");
    }
    draw_footer(hints);
    if (toast) draw_toast(toast, COL_YELLOW);
    else if (g_err[0]) draw_toast(g_err, COL_RED);
    frame_end();
}

/* Devuelve 1 si se envio un sticker */
static int sticker_picker(int chat)
{
    int page = 0, loaded = -1, sel = 0, total = 0, n = 0, w = 0, h = 0, bytes = 0, st;
    unsigned old = current_buttons(), p;
    char path[64];

    g_err[0] = 0;
    for (;;) {
        if (loaded != page) {
            unsigned char *jpg;
            draw_stickers(page, total, 0, 0, 0, 0, "Cargando stickers...");
            snprintf(path, sizeof(path), "/stickers/sheet?page=%d", page);
            st = http_request("GET", path, NULL, 0, g_big, BIG_SIZE);
            if (!(jpg = bin_ok(st))) return 0;
            sscanf(g_big, "OK %d %d %d %d %d", &total, &n, &w, &h, &bytes);
            if (n > 0 && !decode_jpeg(jpg, bytes, &w, &h)) { copy(g_err, "No se pudieron cargar", sizeof(g_err)); return 0; }
            loaded = page;
            if (sel >= n) sel = n > 0 ? n - 1 : 0;
        }
        draw_stickers(page, total, n, w, h, sel, NULL);
        p = read_pad(&old);
        if (!g_running) return 0;
        if (p & PSP_CTRL_RIGHT) {
            if (sel < n - 1) sel++;
            else if ((page + 1) * STK_PER < total) { page++; sel = 0; }
        }
        if (p & PSP_CTRL_LEFT) {
            if (sel > 0) sel--;
            else if (page > 0) { page--; sel = STK_PER - 1; }
        }
        if ((p & PSP_CTRL_DOWN) && sel + STK_COLS < n) sel += STK_COLS;
        if ((p & PSP_CTRL_UP) && sel >= STK_COLS) sel -= STK_COLS;
        if ((p & PSP_CTRL_RTRIGGER) && (page + 1) * STK_PER < total) { page++; sel = 0; }
        if ((p & PSP_CTRL_LTRIGGER) && page > 0) { page--; sel = 0; }
        if (p & PSP_CTRL_CIRCLE) return 0;
        if ((p & PSP_CTRL_CROSS) && n > 0) {
            draw_stickers(page, total, n, w, h, sel, "Enviando sticker...");
            snprintf(path, sizeof(path), "/stickers/send?c=%d&i=%d", chat, page * STK_PER + sel);
            st = http_request("POST", path, NULL, 0, g_buf, sizeof(g_buf));
            if (st == 200) return 1;
            snprintf(g_err, sizeof(g_err), "Sticker no enviado: %.40s", st < 0 ? "sin conexion" : g_buf);
        }
    }
}

/* ---------- Reproductor (hilo de audio) ---------- */
static volatile int a_stop, a_pause, a_done, a_pos;
static short *a_pcm;
static int a_len, a_hz;

static int audio_thread(SceSize args, void *argp)
{
    static short out[1024 * 2] __attribute__((aligned(64)));
    int ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, 1024, PSP_AUDIO_FORMAT_STEREO), i, tries;
    unsigned long long fpos = 0, step = ((unsigned long long)a_hz << 16) / 44100;

    if (ch < 0) { a_done = 1; return 0; }
    while (!a_stop) {
        if (a_pause) memset(out, 0, sizeof(out));
        else {
            for (i = 0; i < 1024; i++) {
                int idx = (int)(fpos >> 16), fr = (int)(fpos & 0xFFFF);
                int s0 = idx < a_len ? a_pcm[idx] : 0, s1 = idx + 1 < a_len ? a_pcm[idx + 1] : 0;
                short v = (short)(s0 + (((s1 - s0) * fr) >> 16));
                out[2 * i] = out[2 * i + 1] = v;
                fpos += step;
            }
            a_pos = (int)(fpos >> 16);
        }
        sceAudioOutputPannedBlocking(ch, PSP_AUDIO_VOLUME_MAX, PSP_AUDIO_VOLUME_MAX, out);
        if (a_pos >= a_len) break;
    }
    for (tries = 0; tries < 100 && sceAudioChRelease(ch) < 0; tries++) sceKernelDelayThread(10000);
    a_done = 1;
    return 0;
}

static void fmt_time(char *o, int secs) { sprintf(o, "%d:%02d", secs / 60, secs % 60); }

static void draw_player(const char *title, int rec, int secs, int total_secs, int level, int paused)
{
    static const char *play_hints[] = { "X", "Pausa", "/\\", "Pasar a texto", "O", "Parar", NULL };
    static const char *rec_hints[] = { "Suelta R", "Enviar", "O", "Cancelar", NULL };
    char t1[16], t2[16], line[64];
    int cx = SCR_W / 2, cy = 100, bw = 360, bx = (SCR_W - bw) / 2, by = 170;

    frame_begin();
    fill(0, 0, SCR_W, SCR_H, COL_BG);
    draw_chat_header(rec ? "grabando audio..." : NULL);
    disc(cx, cy, 34, rec ? COL_RED : COL_ACCENT);
    if (rec) {
        if ((g_spin++ / 15) & 1) disc(cx, cy, 12, 0xFFFFFFFF);
    } else if (paused) {
        fill(cx - 10, cy - 12, 7, 24, COL_TEXT);
        fill(cx + 3, cy - 12, 7, 24, COL_TEXT);
    } else {
        int y;
        for (y = -13; y <= 13; y++) fill(cx - 8, cy + y, 22 - (y < 0 ? -y : y) * 22 / 13, 1, COL_TEXT);
    }
    text((COLS - strlen(title)) / 2, 18, COL_TEXT, COL_BG, title);

    fill(bx, by, bw, 6, COL_BAR);
    if (rec) fill(bx, by, bw * (level > 100 ? 100 : level) / 100, 6, level > 85 ? COL_RED : COL_ACCENT);
    else if (total_secs > 0) fill(bx, by, bw * (secs > total_secs ? total_secs : secs) / total_secs, 6, COL_ACCENT);

    fmt_time(t1, secs);
    if (rec) snprintf(line, sizeof(line), "%s   (max 2:00)", t1);
    else { fmt_time(t2, total_secs); snprintf(line, sizeof(line), "%s / %s", t1, t2); }
    text((COLS - strlen(line)) / 2, 24, COL_DIM, COL_BG, line);

    draw_footer(rec ? rec_hints : play_hints);
    frame_end();
}

/* Menu con cursor. Devuelve la opcion elegida o -1 si se pulsa O */
static int menu_screen(const char *title, const char *sub, const char **opts, int n)
{
    static const char *hints[] = { "Arr/Abj", "Elegir", "X", "Confirmar", "O", "Cancelar", NULL };
    unsigned old = current_buttons(), p;
    int sel = 0, i;
    for (;;) {
        frame_begin();
        fill(0, 0, SCR_W, SCR_H, COL_BG);
        draw_chat_header(NULL);
        text((COLS - strlen(title)) / 2, 8, COL_TEXT, COL_BG, title);
        if (sub) text((COLS - strlen(sub)) / 2, 10, COL_DIM, COL_BG, sub);
        for (i = 0; i < n; i++) {
            int row = 14 + i * 3, on = i == sel;
            u32 bg = on ? COL_SEL : COL_BAR;
            fill(6 * CW, row * CH - 5, (COLS - 12) * CW, CH + 10, on ? COL_ACCENT : COL_BG);
            fill(6 * CW + 2, row * CH - 3, (COLS - 12) * CW - 4, CH + 6, bg);
            textf(8, row, on ? COL_TEXT : COL_DIM, bg, "%c %s", on ? '>' : ' ', opts[i]);
        }
        draw_footer(hints);
        frame_end();
        p = read_pad(&old);
        if (!g_running || (p & PSP_CTRL_CIRCLE)) return -1;
        if ((p & PSP_CTRL_UP) && sel > 0) sel--;
        if ((p & PSP_CTRL_DOWN) && sel < n - 1) sel++;
        if (p & PSP_CTRL_CROSS) return sel;
    }
}

/* Muestra un texto largo (UTF-8) en un recuadro hasta pulsar O */
static void text_screen(const char *title, const char *utf8)
{
    static const char *hints[] = { "O", "Volver", NULL };
    static char ascii[2048];
    unsigned old = current_buttons();
    int len, pos = 0, row = 7, k, width = COLS - 10;

    to_ascii(utf8, ascii, sizeof(ascii));
    len = strlen(ascii);
    for (k = 0; k < 2; k++) {
        frame_begin();
        fill(0, 0, SCR_W, SCR_H, COL_BG);
        draw_chat_header(NULL);
        fill(4 * CW - 3, 4 * CH - 4, (COLS - 8) * CW + 6, 25 * CH + 6, COL_LINE);
        fill(4 * CW - 2, 4 * CH - 3, (COLS - 8) * CW + 4, 25 * CH + 4, COL_BAR);
        text(5, 5, COL_ACCENT, COL_BAR, title);
        for (pos = 0, row = 7; pos < len && row < 28; row++) {
            int n = len - pos;
            if (n > width) {
                int cut = width;
                while (cut > 10 && ascii[pos + cut] != ' ') cut--;
                if (cut <= 10) cut = width;
                n = cut;
            }
            textf(5, row, COL_TEXT, COL_BAR, "%.*s", n, ascii + pos);
            pos += n;
            while (ascii[pos] == ' ') pos++;
        }
        draw_footer(hints);
        frame_end();
    }
    while (g_running && !(read_pad(&old) & (PSP_CTRL_CIRCLE | PSP_CTRL_CROSS | PSP_CTRL_TRIANGLE))) ;
}

/* Anade texto al borrador sin pasarse de tamano (corta respetando UTF-8) */
static void draft_append_cut(const char *t)
{
    int room = (int)sizeof(g_draft) - 1 - g_draft_len, n = strlen(t);
    if (n > room) {
        n = room;
        while (n > 0 && (t[n] & 0xC0) == 0x80) n--;
    }
    memcpy(g_draft + g_draft_len, t, n);
    g_draft_len += n;
    g_draft[g_draft_len] = 0;
}

static short ulaw_dec(unsigned char u)
{
    int t;
    u = ~u;
    t = ((u & 0x0F) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (short)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

static void play_voice(const Bubble *b)
{
    char path[160];
    int st, hz = 0, bytes = 0, th;
    unsigned char *data;
    unsigned old;

    snprintf(path, sizeof(path), "/audio?id=%s", b->id);
    g_http_progress = http_progress;
    st = http_request("GET", path, NULL, 0, g_big, BIG_SIZE);
    g_http_progress = NULL;
    if (!(data = bin_ok(st))) return;
    sscanf(g_big, "OK %d %d", &hz, &bytes);
    if (hz <= 0 || bytes <= 0 || (int)(data - (unsigned char *)g_big) + bytes > g_http_len) {
        copy(g_err, "Audio incompleto", sizeof(g_err));
        return;
    }
    {
        int i;
        short *pcm = memalign(64, bytes * 2 + 64);
        if (!pcm) { copy(g_err, "Audio demasiado largo", sizeof(g_err)); return; }
        for (i = 0; i < bytes; i++) pcm[i] = ulaw_dec(data[i]);
        a_pcm = pcm; a_len = bytes; a_hz = hz;
    }
    a_stop = a_pause = a_done = a_pos = 0;

    th = sceKernelCreateThread("audio_play", audio_thread, 0x12, 0x8000, PSP_THREAD_ATTR_USER, NULL);
    if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) {
        copy(g_err, "No se pudo reproducir", sizeof(g_err));
        free(a_pcm);
        return;
    }

    old = current_buttons();
    while (!a_done && g_running) {
        unsigned p = read_pad(&old);
        if (p & PSP_CTRL_CROSS) a_pause = !a_pause;
        if (p & PSP_CTRL_CIRCLE) a_stop = 1;
        if (p & PSP_CTRL_TRIANGLE) {
            char tpath[160];
            int ts;
            draw_toast("Pasando a texto... (unos segundos)", COL_YELLOW);   /* sobre la pantalla visible */
            snprintf(tpath, sizeof(tpath), "/transcribe?id=%s", b->id);
            ts = http_request("GET", tpath, NULL, 0, g_buf, sizeof(g_buf));
            if (ts == 200 && !strncmp(g_buf, "OK\n", 3)) text_screen("Lo que dice la nota de voz:", g_buf + 3);
            else text_screen("No se pudo pasar a texto", ts < 0 ? "Sin conexion con el portatil" : g_buf);
            old = current_buttons();
        }
        draw_player(b->kind == MEDIA_AUD && !b->out ? "Nota de voz" : "Tu nota de voz", 0, a_pos / hz, a_len / hz, 0, a_pause);
    }
    a_stop = 1;
    sceKernelWaitThreadEnd(th, NULL);
    sceKernelDeleteThread(th);
    free(a_pcm);
    a_pcm = NULL;
}

/* Pinta g_img ampliada x2 (vecino mas cercano) y centrada */
static void blit_img_2x(int w, int h)
{
    int x, y, ox = (SCR_W - w * 2) / 2, oy = (SCR_H - h * 2) / 2;
    if (!g_img || w * 2 > SCR_W || h * 2 > SCR_H) { blit_img(w, h); return; }
    for (y = 0; y < h; y++) {
        u32 *d = g_back + (oy + y * 2) * BUF_W + ox;
        const u32 *s2 = g_img + y * w;
        for (x = 0; x < w; x++) d[2 * x] = d[2 * x + 1] = s2[x];
        memcpy(d + BUF_W, d, w * 2 * 4);
    }
}

static void play_video(const Bubble *b)
{
    char path[160];
    int st, fps = 0, w = 0, h = 0, nf = 0, abytes = 0, i, th, last = -1, pos, total;
    unsigned char *data, *fr;
    int *off = NULL, *len = NULL;
    short *pcm = NULL;
    unsigned old;

    snprintf(path, sizeof(path), "/video?id=%s", b->id);
    g_http_progress = http_progress;
    st = http_request("GET", path, NULL, 0, g_big, BIG_SIZE);
    g_http_progress = NULL;
    if (!(data = bin_ok(st))) return;
    if (sscanf(g_big, "OK %d %d %d %d %d", &fps, &w, &h, &nf, &abytes) != 5 || fps <= 0 || nf <= 0) {
        copy(g_err, "Video no valido", sizeof(g_err));
        return;
    }
    total = g_http_len - (int)(data - (unsigned char *)g_big);
    if (abytes > total) { copy(g_err, "Video incompleto", sizeof(g_err)); return; }

    /* indice de fotogramas: [u32 LE tamano][JPEG]... */
    off = malloc(nf * sizeof(int));
    len = malloc(nf * sizeof(int));
    pcm = memalign(64, abytes * 2 + 64);
    if (!off || !len || !pcm) { copy(g_err, "Sin memoria para el video", sizeof(g_err)); goto fin; }
    fr = data + abytes;
    for (i = 0, pos = 0; i < nf; i++) {
        int l;
        if (abytes + pos + 4 > total) break;
        l = fr[pos] | (fr[pos + 1] << 8) | (fr[pos + 2] << 16) | (fr[pos + 3] << 24);
        if (l <= 0 || abytes + pos + 4 + l > total) break;
        off[i] = pos + 4; len[i] = l;
        pos += 4 + l;
    }
    nf = i;
    if (!nf) { copy(g_err, "Video incompleto", sizeof(g_err)); goto fin; }
    for (i = 0; i < abytes; i++) pcm[i] = ulaw_dec(data[i]);

    a_pcm = pcm; a_len = abytes; a_hz = 11025;
    a_stop = a_pause = a_done = a_pos = 0;
    th = sceKernelCreateThread("video_audio", audio_thread, 0x12, 0x8000, PSP_THREAD_ATTR_USER, NULL);
    if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) { copy(g_err, "No se pudo reproducir", sizeof(g_err)); goto fin; }

    old = current_buttons();
    while (!a_done && g_running) {
        unsigned p;
        int f = (int)((long long)a_pos * fps / a_hz);
        if (f >= nf) f = nf - 1;
        if (f != last) {
            int dw, dh;
            if (decode_jpeg(fr + off[f], len[f], &dw, &dh)) {
                frame_begin();
                fill(0, 0, SCR_W, SCR_H, 0xFF000000);
                blit_img_2x(dw, dh);
                fill(0, SCR_H - 3, SCR_W * (f + 1) / nf, 3, COL_ACCENT);    /* barra de progreso */
                if (a_pause) draw_toast("Pausa   X seguir   O salir", COL_YELLOW);
                frame_end();
            }
            last = f;
        }
        p = read_pad(&old);
        if (p & PSP_CTRL_CROSS) { a_pause = !a_pause; last = -1; }
        if (p & PSP_CTRL_CIRCLE) a_stop = 1;
    }
    a_stop = 1;
    sceKernelWaitThreadEnd(th, NULL);
    sceKernelDeleteThread(th);
fin:
    free(off); free(len); free(pcm);
    a_pcm = NULL;
}

static void open_media(const Bubble *b)
{
    if (!b || !b->id[0]) return;
    draw_chat(0, b->kind == MEDIA_IMG ? "Descargando foto..." : b->kind == MEDIA_VID ? "Preparando video..." : "Descargando audio...");
    if (b->kind == MEDIA_IMG) view_photo(b);
    else if (b->kind == MEDIA_AUD) play_voice(b);
    else if (b->kind == MEDIA_VID) play_video(b);
}

/* ---------- Grabadora (microfono de la PSP 3000) ---------- */
#define REC_HZ     11025
#define REC_CHUNK  1024
#define REC_MAX    (REC_HZ * 120)
static short *g_rec = NULL;
static volatile int r_stop, r_done, r_len, r_peak, r_err;

static int rec_thread(SceSize args, void *argp)
{
    while (!r_stop && r_len + REC_CHUNK <= REC_MAX) {
        int i, peak = 0, res = sceAudioInputBlocking(REC_CHUNK, REC_HZ, g_rec + r_len);
        if (res < 0) { r_err = res; break; }
        for (i = 0; i < REC_CHUNK; i++) {
            int v = g_rec[r_len + i];
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        r_peak = peak;
        r_len += REC_CHUNK;
    }
    r_done = 1;
    return 0;
}

/* Devuelve 1 si se envio la nota de voz, 2 si se paso a texto (queda en el borrador), 0 si no */
static int record_voice(int chat)
{
    unsigned old, held;
    int th, cancel = 0, st;
    char path[48];

    if (!g_rec) { copy(g_err, "Sin memoria para grabar", sizeof(g_err)); return 0; }

    r_stop = r_done = r_len = r_peak = r_err = 0;
    th = sceKernelCreateThread("audio_rec", rec_thread, 0x12, 0x8000, PSP_THREAD_ATTR_USER, NULL);
    if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) { copy(g_err, "No se pudo grabar", sizeof(g_err)); return 0; }
    send_typing(chat, 2);

    old = current_buttons();
    for (;;) {
        unsigned p = read_pad(&old);
        held = old;
        if (p & PSP_CTRL_CIRCLE) { cancel = 1; break; }
        if (!(held & PSP_CTRL_RTRIGGER) || r_done || !g_running) break;
        draw_player("Grabando nota de voz", 1, r_len / REC_HZ, 0, r_peak * 100 / 20000, 0);
    }
    r_stop = 1;
    sceKernelWaitThreadEnd(th, NULL);
    sceKernelDeleteThread(th);
    send_typing(chat, 0);

    if (r_err < 0 && r_len == 0) { snprintf(g_err, sizeof(g_err), "Microfono no disponible (0x%08X)", r_err); return 0; }
    if (cancel) { copy(g_err, "Nota de voz cancelada", sizeof(g_err)); return 0; }
    if (r_len < REC_HZ) { copy(g_err, "Manten R pulsado mientras hablas", sizeof(g_err)); return 0; }

    {
        static const char *opts[] = { "Enviar nota de voz", "Pasar a texto (lo revisas y lo envias)", "Descartar" };
        char sub[40];
        int secs = r_len / REC_HZ, o;
        snprintf(sub, sizeof(sub), "Duracion %d:%02d", secs / 60, secs % 60);
        o = menu_screen("Nota de voz grabada", sub, opts, 3);
        if (o < 0 || o == 2) { copy(g_err, "Nota de voz descartada", sizeof(g_err)); return 0; }
        if (o == 1) {
            draw_chat(0, "Pasando a texto... (unos segundos)");
            snprintf(path, sizeof(path), "/transcribe?rate=%d", REC_HZ);
            g_http_progress = http_progress;
            st = http_request("POST", path, (const char *)g_rec, r_len * 2, g_buf, sizeof(g_buf));
            g_http_progress = NULL;
            if (st != 200 || strncmp(g_buf, "OK\n", 3) != 0) {
                snprintf(g_err, sizeof(g_err), "No se pudo pasar a texto: %.30s", st < 0 ? "sin conexion" : g_buf);
                return 0;
            }
            if (g_draft_len && g_draft[g_draft_len - 1] != ' ') draft_append(" ");
            draft_append_cut(g_buf + 3);
            return 2;
        }
    }

    draw_player("Enviando nota de voz...", 1, r_len / REC_HZ, 0, 0, 0);
    snprintf(path, sizeof(path), "/voice?c=%d&rate=%d", chat, REC_HZ);
    g_http_progress = http_progress;
    st = http_request("POST", path, (const char *)g_rec, r_len * 2, g_buf, sizeof(g_buf));
    g_http_progress = NULL;
    if (st != 200) { snprintf(g_err, sizeof(g_err), "Nota no enviada: %.40s", st < 0 ? "sin conexion" : g_buf); return 0; }
    return 1;
}

/* ---------- Galeria de la Memory Stick ---------- */
#define MAX_PICS 300
typedef struct { char path[160]; int size; } Pic;
static Pic *g_pics = NULL;
static int g_npics = 0;

static int has_img_ext(const char *n)
{
    const char *e = strrchr(n, '.');
    if (!e) return 0;
    return !strcasecmp(e, ".jpg") || !strcasecmp(e, ".jpeg") || !strcasecmp(e, ".png") ||
           !strcasecmp(e, ".bmp") || !strcasecmp(e, ".gif") || !strcasecmp(e, ".mp4") ||
           !strcasecmp(e, ".avi") || !strcasecmp(e, ".mov") || !strcasecmp(e, ".3gp") || !strcasecmp(e, ".m4v");
}

static int is_video(const char *n)
{
    const char *e = strrchr(n, '.');
    return e && (!strcasecmp(e, ".mp4") || !strcasecmp(e, ".avi") || !strcasecmp(e, ".mov") ||
                 !strcasecmp(e, ".3gp") || !strcasecmp(e, ".m4v"));
}

static void scan_dir(const char *dir, int depth)
{
    SceIoDirent e;
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;
    memset(&e, 0, sizeof(e));
    while (sceIoDread(d, &e) > 0 && g_npics < MAX_PICS) {
        if (e.d_name[0] != '.' && strlen(dir) + strlen(e.d_name) + 2 <= sizeof(g_pics[0].path)) {
            char full[sizeof(g_pics[0].path) + 256];
            snprintf(full, sizeof(full), "%s/%s", dir, e.d_name);
            if (FIO_S_ISDIR(e.d_stat.st_mode)) { if (depth > 0) scan_dir(full, depth - 1); }
            else if (has_img_ext(e.d_name)) {
                copy(g_pics[g_npics].path, full, sizeof(g_pics[0].path));
                g_pics[g_npics].size = (int)e.d_stat.st_size;
                g_npics++;
            }
        }
        memset(&e, 0, sizeof(e));
    }
    sceIoDclose(d);
}

static void scan_pictures(void)
{
    int i;
    if (!g_pics) g_pics = malloc(sizeof(Pic) * MAX_PICS);
    if (!g_pics) return;
    g_npics = 0;
    scan_dir("ms0:/DCIM", 2);
    scan_dir("ms0:/PICTURE", 3);
    scan_dir("ms0:/PSP/PHOTO", 2);
    scan_dir("ms0:/VIDEO", 2);
    scan_dir("ms0:/MP_ROOT", 2);
    for (i = 0; i < g_npics / 2; i++) {          /* las mas nuevas primero */
        Pic t = g_pics[i];
        g_pics[i] = g_pics[g_npics - 1 - i];
        g_pics[g_npics - 1 - i] = t;
    }
}

static void draw_gallery(int sel, int top, const char *toast)
{
    static const char *hints[] = { "Arr/Abj", "Moverse", "X", "Ver y enviar", "[]", "Camara", "L/R", "Pagina", "O", "Volver", NULL };
    int i, rows = (ROWS - 3 - LIST_TOP) / 2;
    char sub[48];

    frame_begin();
    fill(0, 0, SCR_W, SCR_H, COL_BG);
    if (g_npics > 0) snprintf(sub, sizeof(sub), "%d de %d   (fotos y videos)", sel + 1, g_npics);
    else copy(sub, "fotos y videos", sizeof(sub));
    draw_header("Galeria", sub);
    if (g_npics == 0) {
        text(3, LIST_TOP + 2, COL_DIM, COL_BG, "No hay fotos ni videos en la Memory Stick.");
        text(3, LIST_TOP + 4, COL_DIM, COL_BG, "Busco en DCIM, PICTURE, PSP/PHOTO, VIDEO y MP_ROOT");
        text(3, LIST_TOP + 7, COL_ACCENT, COL_BG, "Pulsa [] para hacer una foto con la camara Go!Cam");
    }
    for (i = 0; i < rows && top + i < g_npics; i++) {
        Pic *pc = &g_pics[top + i];
        int row = LIST_TOP + i * 2, on = top + i == sel;
        u32 bg = on ? COL_SEL : COL_BG;
        const char *name = strrchr(pc->path, '/');
        char dir[64];
        int dl = name ? (int)(name - pc->path) : 0;
        snprintf(dir, sizeof(dir), "%.*s", dl > 60 ? 60 : dl, pc->path);
        fill(0, row * CH - 2, SCR_W, CH * 2, bg);
        if (on) fill(0, row * CH - 2, 3, CH * 2, COL_ACCENT);
        if (is_video(pc->path)) { text(2, row, COL_PINK, bg, "[video]"); textf(10, row, COL_TEXT, bg, "%-.40s", name ? name + 1 : pc->path); }
        else textf(2, row, COL_TEXT, bg, "%-.40s", name ? name + 1 : pc->path);
        textf(COLS - 12, row, COL_DIM, bg, "%7d KB", pc->size / 1024);
        text(2, row + 1, COL_DIM, bg, dir);
    }
    draw_footer(hints);
    if (toast) draw_toast(toast, COL_YELLOW);
    else if (g_err[0]) draw_toast(g_err, COL_RED);
    frame_end();
}

static void safe_name(const char *path, char *out, int max)
{
    const char *n = strrchr(path, '/');
    int o = 0;
    for (n = n ? n + 1 : path; *n && o < max - 1; n++)
        out[o++] = ((*n >= 'a' && *n <= 'z') || (*n >= 'A' && *n <= 'Z') || (*n >= '0' && *n <= '9') ||
                    *n == '.' || *n == '-' || *n == '_') ? *n : '_';
    out[o] = 0;
}

/* Sube la imagen, muestra la vista previa y la envia. Devuelve 1 si se envio. */
static int send_picture(int chat, const Pic *pc)
{
    static const char *hints[] = { "X", "Enviar", "/\\", "Pie de foto", "O", "Elegir otra", NULL };
    char path[128], name[64], token[32], caption[600] = "", note[80] = "";
    char *file;
    int st, w = 0, h = 0, bytes = 0, size, sent = 0;
    unsigned char *jpg;
    FILE *f;

    if (pc->size <= 0 || pc->size > 16 * 1024 * 1024) { copy(g_err, "Archivo demasiado grande (max 16 MB)", sizeof(g_err)); return 0; }
    f = fopen(pc->path, "rb");
    if (!f) { copy(g_err, "No se pudo abrir la imagen", sizeof(g_err)); return 0; }
    file = malloc(pc->size);
    if (!file) { fclose(f); copy(g_err, "Sin memoria", sizeof(g_err)); return 0; }
    size = fread(file, 1, pc->size, f);
    fclose(f);

    safe_name(pc->path, name, sizeof(name));
    snprintf(path, sizeof(path), "/upload?name=%s", name);
    g_http_progress = http_progress;
    st = http_request("POST", path, file, size, g_big, BIG_SIZE);
    g_http_progress = NULL;
    free(file);
    if (!(jpg = bin_ok(st))) return 0;
    if (sscanf(g_big, "OK %31s %d %d %d", token, &w, &h, &bytes) != 4 ||
        (int)(jpg - (unsigned char *)g_big) + bytes > g_http_len || !decode_jpeg(jpg, bytes, &w, &h)) {
        copy(g_err, "No se pudo preparar la imagen", sizeof(g_err));
        return 0;
    }

    for (;;) {
        unsigned p = image_screen(w, h, hints, note);
        if (p & PSP_CTRL_CIRCLE) break;
        if (p & PSP_CTRL_TRIANGLE) {
            /* reutiliza el teclado propio para el pie de foto */
            char saved[600];
            int saved_len = g_draft_len;
            memcpy(saved, g_draft, sizeof(saved));
            draft_clear();
            draft_append(caption);
            if (keyboard_run(chat, 0) == 1) copy(caption, g_draft, sizeof(caption));
            memcpy(g_draft, saved, sizeof(saved));
            g_draft_len = saved_len;
            to_ascii(caption, note, sizeof(note));
            /* la vista previa sigue en g_img: el teclado no la toca */
            continue;
        }
        if (p & PSP_CTRL_CROSS) {
            snprintf(path, sizeof(path), "/sendimg?c=%d&t=%s", chat, token);
            draw_chat(0, is_video(pc->path) ? "Enviando video..." : "Enviando foto...");
            st = http_request("POST", path, caption, strlen(caption), g_buf, sizeof(g_buf));
            if (st != 200) snprintf(g_err, sizeof(g_err), "Foto no enviada: %.40s", st < 0 ? "sin conexion" : g_buf);
            else sent = 1;
            break;
        }
    }
    return sent;
}

/* ---------- Camara Go!Cam (USB) ----------
 * Visor a 480x272 en modo video y foto en modo still a 1280x960.
 * Todo se lee sin bloquear: si la camara se mueve o se desconecta, se avisa y se
 * espera a que vuelva, en vez de salir. */
#define CAM_FRAME_MAX  (64 * 1024)
#define CAM_STILL_MAX  (768 * 1024)
#define CAM_WORK_SIZE  (68 * 1024)
#define CAM_DIR        "ms0:/DCIM/PSPWA"

static u8 *g_cam_frame = NULL, *g_cam_keep = NULL, *g_cam_work = NULL, *g_cam_still = NULL;
static int g_cam_keep_len = 0;
static int g_cam_acc = 0, g_cam_cam = 0;   /* modulos USB cargados */
static int g_cam_frames = 0, g_cam_bad = 0, g_cam_code = 0;

static int usb_ok(int r) { return r >= 0 || (unsigned)r == PSP_USB_ERROR_ALREADY_DONE; }

static void cam_stop(void)
{
    if (g_cam_cam) sceUsbCamStopVideo();    /* sin el modulo cargado, llamarla cuelga la PSP */
    sceUsbDeactivate(PSP_USBCAM_PID);
    sceUsbStop(PSP_USBCAMMIC_DRIVERNAME, 0, 0);
    sceUsbStop(PSP_USBCAM_DRIVERNAME, 0, 0);
    sceUsbStop(PSP_USBACC_DRIVERNAME, 0, 0);
    sceUsbStop(PSP_USBBUS_DRIVERNAME, 0, 0);
}

static int cam_start(void)
{
    int r;
    if (!g_cam_frame) g_cam_frame = memalign(64, CAM_FRAME_MAX);
    if (!g_cam_keep) g_cam_keep = memalign(64, CAM_FRAME_MAX);
    if (!g_cam_work) g_cam_work = memalign(64, CAM_WORK_SIZE);
    if (!g_cam_frame || !g_cam_keep || !g_cam_work) { copy(g_err, "Sin memoria para la camara", sizeof(g_err)); return 0; }
    if (!g_cam_acc) {
        r = sceUtilityLoadUsbModule(PSP_USB_MODULE_ACC);
        if (r < 0) { snprintf(g_err, sizeof(g_err), "No carga el modulo USB (%08X)", (unsigned)r); return 0; }
        g_cam_acc = 1;
    }
    if (!g_cam_cam) {
        r = sceUtilityLoadUsbModule(PSP_USB_MODULE_CAM);
        if (r < 0) { snprintf(g_err, sizeof(g_err), "No carga el modulo de camara (%08X)", (unsigned)r); return 0; }
        g_cam_cam = 1;
    }
    if (!usb_ok(r = sceUsbStart(PSP_USBBUS_DRIVERNAME, 0, 0)) ||
        !usb_ok(r = sceUsbStart(PSP_USBACC_DRIVERNAME, 0, 0)) ||
        !usb_ok(r = sceUsbStart(PSP_USBCAM_DRIVERNAME, 0, 0)) ||
        !usb_ok(r = sceUsbStart(PSP_USBCAMMIC_DRIVERNAME, 0, 0)) ||
        !usb_ok(r = sceUsbActivate(PSP_USBCAM_PID))) {
        snprintf(g_err, sizeof(g_err), "No se pudo iniciar la camara (%08X)", (unsigned)r);
        cam_stop();
        return 0;
    }
    return 1;
}

static int cam_connected(void) { return (sceUsbGetState() & PSP_USB_CONNECTION_ESTABLISHED) != 0; }

/* Tamano de fotograma aceptado por la camara (el primero que funcione) */
static int g_cam_fsize = 32 * 1024;

/* Registro de intentos, para verlo en pantalla si nada funciona */
#define CAM_TRIES 8
static char g_cam_log[CAM_TRIES][64];
static int g_cam_nlog = 0;

static int cam_video_try(int ex, int fsize, int fps, int res)
{
    int r, rs = 0;
    if (!ex) {
        PspUsbCamSetupVideoParam v;
        memset(&v, 0, sizeof(v));
        v.size = sizeof(v);
        v.resolution = res;
        v.framerate = fps;
        v.wb = PSP_USBCAM_WB_AUTO;
        v.saturation = 125;
        v.brightness = 100;
        v.contrast = 64;
        v.sharpness = 0;
        v.effectmode = PSP_USBCAM_EFFECTMODE_NORMAL;
        v.framesize = fsize;
        v.evlevel = PSP_USBCAM_EVLEVEL_0_0;
        r = sceUsbCamSetupVideo(&v, g_cam_work, CAM_WORK_SIZE);
    } else {
        PspUsbCamSetupVideoExParam v;
        memset(&v, 0, sizeof(v));
        v.size = sizeof(v);
        v.unk = 9;
        v.resolution = res;
        v.framerate = fps;
        v.unk2 = 2;
        v.unk3 = 3;
        v.wb = PSP_USBCAM_WB_AUTO;
        v.saturation = 125;
        v.brightness = 100;
        v.contrast = 64;
        v.sharpness = 0;
        v.unk5 = 1;
        v.effectmode = PSP_USBCAM_EFFECTMODE_NORMAL;
        v.unk7 = 1;
        v.unk8 = 10;
        v.unk9 = 2;
        v.unk10 = 500;
        v.unk11 = 1000;
        v.framesize = fsize;
        v.evlevel = PSP_USBCAM_EVLEVEL_0_0;
        r = sceUsbCamSetupVideoEx(&v, g_cam_work, CAM_WORK_SIZE);
    }
    if (r >= 0) {
        sceUsbCamAutoImageReverseSW(1);
        rs = sceUsbCamStartVideo();
    }
    if (g_cam_nlog < CAM_TRIES)
        snprintf(g_cam_log[g_cam_nlog++], 64, "%s res %d fps %d %2dKB: setup %08X start %08X",
                 ex ? "Ex " : "Std", res, fps, fsize / 1024, (unsigned)r, (unsigned)rs);
    if (r < 0) { g_cam_code = r; return 0; }
    if (rs < 0) { g_cam_code = rs; sceUsbCamStopVideo(); return 0; }
    g_cam_fsize = fsize;
    return 1;
}

/* Prueba varias configuraciones: no todas las camaras/firmwares aceptan las mismas */
static int cam_video_start(void)
{
    static const struct { char ex, fps, res; int kb; } t[CAM_TRIES] = {
        { 0, PSP_USBCAM_FRAMERATE_30_FPS, PSP_USBCAM_RESOLUTION_480_272, 32 },
        { 0, PSP_USBCAM_FRAMERATE_15_FPS, PSP_USBCAM_RESOLUTION_480_272, 32 },
        { 0, PSP_USBCAM_FRAMERATE_15_FPS, PSP_USBCAM_RESOLUTION_320_240, 32 },
        { 0, PSP_USBCAM_FRAMERATE_15_FPS, PSP_USBCAM_RESOLUTION_160_120, 20 },
        { 1, PSP_USBCAM_FRAMERATE_30_FPS, PSP_USBCAM_RESOLUTION_EX_480_272, 32 },
        { 1, PSP_USBCAM_FRAMERATE_15_FPS, PSP_USBCAM_RESOLUTION_EX_480_272, 32 },
        { 1, PSP_USBCAM_FRAMERATE_15_FPS, PSP_USBCAM_RESOLUTION_EX_320_240, 32 },
        { 0, PSP_USBCAM_FRAMERATE_15_FPS, PSP_USBCAM_RESOLUTION_480_272, 64 } };
    int i;
    g_cam_nlog = 0;
    for (i = 0; i < CAM_TRIES; i++) if (cam_video_try(t[i].ex, t[i].kb * 1024, t[i].fps, t[i].res)) return 1;
    return 0;
}

/* Foto a 1280x960. Si el modo foto falla, se queda el ultimo fotograma del visor. */
static int cam_snap(const u8 **jpg, int *len)
{
    PspUsbCamSetupStillParam s;
    SceInt64 t0;
    int n = -1, rf = 0;

    sceUsbCamGetReverseMode(&rf);          /* la misma orientacion que el visor */
    sceUsbCamStopVideo();
    if (!g_cam_still) g_cam_still = memalign(64, CAM_STILL_MAX);
    if (g_cam_still) {
        memset(&s, 0, sizeof(s));
        s.size = sizeof(s);
        s.resolution = PSP_USBCAM_RESOLUTION_1280_960;
        s.jpegsize = CAM_STILL_MAX;
        s.reverseflags = rf;
        s.delay = PSP_USBCAM_NODELAY;
        s.complevel = 10;
        if (sceUsbCamSetupStill(&s) >= 0 && sceUsbCamStillInput(g_cam_still, CAM_STILL_MAX) >= 0) {
            t0 = sceKernelGetSystemTimeWide();
            while ((n = sceUsbCamStillPollInputEnd()) == 0 && sceKernelGetSystemTimeWide() - t0 < 8000000)
                sceKernelDelayThread(20000);
            if (n <= 0) sceUsbCamStillCancelInput();
        }
    }
    if (n > 0) { *jpg = g_cam_still; *len = n; return 1; }
    if (g_cam_keep_len > 0) { *jpg = g_cam_keep; *len = g_cam_keep_len; return 1; }
    return 0;
}

static int cam_save(const u8 *jpg, int len, char *path, int max)
{
    ScePspDateTime t;
    SceUID fd;
    int w;
    memset(&t, 0, sizeof(t));
    sceRtcGetCurrentClockLocalTime(&t);
    sceIoMkdir("ms0:/DCIM", 0777);
    sceIoMkdir(CAM_DIR, 0777);
    snprintf(path, max, CAM_DIR "/FOTO_%04u%02u%02u_%02u%02u%02u.JPG",
             t.year % 10000u, t.month % 100u, t.day % 100u, t.hour % 100u, t.minute % 100u, t.second % 100u);
    fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return 0;
    w = sceIoWrite(fd, jpg, len);
    sceIoClose(fd);
    return w == len;
}

static void draw_camera(int have, int w, int h, const char *msg, u32 col)
{
    static const char *hints[] = { "X", "Hacer foto", "O", "Volver", NULL };
    frame_begin();
    fill(0, 0, SCR_W, SCR_H, 0xFF000000);
    if (have) blit_img(w, h);
    else {
        text((COLS - 20) / 2, 3, COL_DIM, 0xFF000000, "Esperando imagen...");
        int i;
        textf(2, 6, COL_DIM, 0xFF000000, "usb %04X  fotogramas %d  sin abrir %d  codigo %08X",
              sceUsbGetState(), g_cam_frames, g_cam_bad, (unsigned)g_cam_code);
        for (i = 0; i < g_cam_nlog; i++) text(2, 9 + i * 2, COL_TEXT, 0xFF000000, g_cam_log[i]);
    }
    draw_footer(hints);
    if (msg) draw_toast(msg, col);
    frame_end();
}

/* Hilo lector: la lectura bloqueante es la que funciona con la Go!Cam (la asincrona falla) */
static volatile int g_cam_live = 0, g_cam_reading = 0, g_cam_new = 0, g_cam_quit = 0;
static volatile int g_cam_new_len = 0;
static volatile SceInt64 g_cam_last_ok = 0;
static SceUID g_cam_th = -1;

static int cam_thread(SceSize args, void *argp)
{
    while (!g_cam_quit) {
        int n;
        if (!g_cam_live) { sceKernelDelayThread(10000); continue; }
        g_cam_reading = 1;
        n = sceUsbCamReadVideoFrameBlocking(g_cam_frame, g_cam_fsize);
        g_cam_reading = 0;
        if (n > 0 && n <= CAM_FRAME_MAX) {
            g_cam_frames++;
            g_cam_last_ok = sceKernelGetSystemTimeWide();
            if (!g_cam_new) { memcpy(g_cam_keep, g_cam_frame, n); g_cam_new_len = n; g_cam_new = 1; }
        } else {
            if (n < 0) g_cam_code = n;
            sceKernelDelayThread(20000);
        }
    }
    return 0;
}

/* Para el video y espera a que el hilo suelte la lectura */
static void cam_pause(void)
{
    int i;
    g_cam_live = 0;
    sceUsbCamStopVideo();
    for (i = 0; i < 100 && g_cam_reading; i++) sceKernelDelayThread(10000);
}

/* Devuelve 1 si se ha enviado una foto */
static int camera_run(int chat)
{
    unsigned old, p;
    int have = 0, w = 0, h = 0, live = 0, sent = 0;
    SceInt64 now, t_state = 0, t_msg = 0, t_live = 0;
    const char *msg = NULL;
    u32 msg_col = COL_YELLOW;

    g_err[0] = 0;
    g_cam_keep_len = 0;
    g_cam_frames = g_cam_bad = g_cam_code = 0;
    draw_camera(0, 0, 0, "Encendiendo la camara...", COL_YELLOW);
    if (!cam_start()) {
        /* el error se queda en pantalla hasta pulsar O, para poder leerlo */
        char e[sizeof(g_err)];
        copy(e, g_err, sizeof(e));
        g_err[0] = 0;
        old = current_buttons();
        while (g_running && !(read_pad(&old) & PSP_CTRL_CIRCLE)) draw_camera(0, 0, 0, e, COL_RED);
        return 0;
    }
    g_cam_quit = 0; g_cam_live = 0; g_cam_new = 0;
    g_cam_th = sceKernelCreateThread("cam_reader", cam_thread, 0x12, 0x4000, THREAD_ATTR_USER, 0);
    if (g_cam_th >= 0) sceKernelStartThread(g_cam_th, 0, 0);
    old = current_buttons();

    while (g_running) {
        now = sceKernelGetSystemTimeWide();
        p = read_pad(&old);
        if (p & PSP_CTRL_CIRCLE) break;

        /* conexion: si se suelta el conector, se espera a que vuelva */
        if (now - t_state > 300000) {
            t_state = now;
            if (!cam_connected()) {
                if (live) { cam_pause(); live = 0; }
                msg = "Conecta la camara (o ajustala bien)"; msg_col = COL_YELLOW; t_msg = 0;
            } else if (!live) {
                if (cam_video_start()) { live = 1; t_live = now; g_cam_last_ok = now; g_cam_live = 1; if (!t_msg) msg = NULL; }
                else { msg = "La camara no responde, reintentando..."; msg_col = COL_RED; t_msg = 0; }
            }
        }

        if (g_cam_new) {
            if (!decode_jpeg(g_cam_keep, g_cam_new_len, &w, &h)) g_cam_bad++;
            else { have = 1; g_cam_keep_len = g_cam_new_len; }
            if (!have) g_cam_keep_len = 0;
            g_cam_new = 0;
        }
        /* 4 s sin fotogramas: se reinicia el video sin salir */
        if (live && now - g_cam_last_ok > 4000000 && now - t_live > 4000000) { cam_pause(); live = 0; t_state = 0; }

        if ((p & PSP_CTRL_CROSS) && live) {
            const u8 *jpg = NULL;
            int len = 0;
            char path[sizeof(g_pics[0].path)];
            Pic pc;
            draw_camera(have, w, h, "Haciendo la foto...", COL_ACCENT);
            cam_pause();
            live = 0;
            if (!cam_snap(&jpg, &len)) { msg = "No se pudo hacer la foto"; msg_col = COL_RED; t_msg = now; }
            else if (!cam_save(jpg, len, path, sizeof(path))) { msg = "No se pudo guardar en la Memory Stick"; msg_col = COL_RED; t_msg = now; }
            else {
                copy(pc.path, path, sizeof(pc.path));
                pc.size = len;
                draw_camera(have, w, h, "Preparando foto...", COL_ACCENT);
                if (send_picture(chat, &pc)) { sent = 1; break; }
                msg = g_err[0] ? g_err : "Foto guardada en la galeria";
                msg_col = g_err[0] ? COL_RED : COL_ACCENT;
                t_msg = sceKernelGetSystemTimeWide();
                have = 0;
            }
            g_cam_keep_len = 0;
            old = current_buttons();
            t_state = 0;                          /* vuelve a poner el visor */
        }

        if (t_msg && now - t_msg > 3000000) { if (msg == g_err) g_err[0] = 0; msg = NULL; t_msg = 0; }
        draw_camera(have, w, h, msg, msg_col);
    }
    cam_pause();
    g_cam_quit = 1;
    if (g_cam_th >= 0) {
        SceUInt tmo = 1000000;
        if (sceKernelWaitThreadEnd(g_cam_th, &tmo) < 0) sceKernelTerminateThread(g_cam_th);
        sceKernelDeleteThread(g_cam_th);
        g_cam_th = -1;
    }
    cam_stop();
    return sent;
}

static int gallery_run(int chat)
{
    unsigned old, p;
    int sel = 0, top = 0, rows = (ROWS - 3 - LIST_TOP) / 2, sent = 0;

    SceInt64 opened;
    g_err[0] = 0;
    draw_chat(0, "Buscando fotos y videos...");
    scan_pictures();
    old = current_buttons();
    opened = sceKernelGetSystemTimeWide();
    while (g_running) {
        draw_gallery(sel, top, g_npics > 1 && sceKernelGetSystemTimeWide() - opened < 2500000 ?
                     "Usa Arriba/Abajo para elegir otra" : NULL);
        p = read_pad(&old);
        /* ignora el X de los primeros instantes para no elegir sin querer */
        if (sceKernelGetSystemTimeWide() - opened < 400000) p &= ~PSP_CTRL_CROSS;
        if ((p & PSP_CTRL_DOWN) && sel < g_npics - 1) sel++;
        if ((p & PSP_CTRL_UP) && sel > 0) sel--;
        if (p & PSP_CTRL_RTRIGGER) { sel += rows; if (sel > g_npics - 1) sel = g_npics - 1; if (sel < 0) sel = 0; }
        if (p & PSP_CTRL_LTRIGGER) { sel -= rows; if (sel < 0) sel = 0; }
        if (sel < top) top = sel;
        if (sel >= top + rows) top = sel - rows + 1;
        if (p & PSP_CTRL_CIRCLE) break;
        if (p & PSP_CTRL_SQUARE) {
            if (camera_run(chat)) { sent = 1; break; }
            draw_chat(0, "Buscando fotos y videos...");
            scan_pictures();                  /* la foto nueva sale la primera */
            sel = top = 0;
            old = current_buttons();
            opened = sceKernelGetSystemTimeWide();
        }
        if ((p & PSP_CTRL_CROSS) && g_npics > 0) {
            g_err[0] = 0;
            draw_gallery(sel, top, is_video(g_pics[sel].path) ? "Subiendo y convirtiendo video..." : "Preparando imagen...");
            if (send_picture(chat, &g_pics[sel])) { sent = 1; break; }
            old = current_buttons();          /* O en la vista previa vuelve aqui, a la lista */
        }
    }
    return sent;
}

/* ---------------- Manual ---------------- */
typedef struct { const char *key, *desc; } HelpLine;

static void help_card(int cx, int cy, int cw, int chh, const char *title, const HelpLine *l)
{
    int i;
    fill(cx * CW - 3, cy * CH - 4, cw * CW + 6, chh * CH + 6, COL_LINE);
    fill(cx * CW - 2, cy * CH - 3, cw * CW + 4, chh * CH + 4, COL_BAR);
    fill(cx * CW - 2, cy * CH - 3, 3, chh * CH + 4, COL_ACCENT);
    text(cx + 1, cy, COL_ACCENT, COL_BAR, title);
    fill((cx + 1) * CW, (cy + 1) * CH + 2, (cw - 2) * CW, 1, COL_LINE);
    for (i = 0; l[i].desc; i++) {
        int row = cy + 2 + i;
        if (l[i].key[0]) draw_key(cx + 1, row, l[i].key, COL_BAR);
        text(cx + 9, row, COL_TEXT, COL_BAR, l[i].desc);
    }
}

static void help_screen(void)
{
    static const HelpLine lista[] = {
        { "Arr/Abj", "Moverse" }, { "X", "Abrir chat" }, { "SELECT", "Favorito (arriba)" },
        { "/\\", "Buscar chat" }, { "O", "Quitar busqueda" }, { "L / R", "Pasar pagina" }, { "START", "Salir" }, { "", NULL } };
    static const HelpLine chat[] = {
        { "Arr/Abj", "Elegir mensaje" }, { "X", "Escribir" }, { "[]", "Foto / audio / video" }, { "SELECT", "Reaccionar" },
        { "R", "Mantener: nota de voz" }, { "L", "Foto, video o camara" }, { "/\\", "Recargar" },
        { "O", "Volver" }, { "", NULL } };
    static const HelpLine teclado[] = {
        { "Cruceta", "Moverse por teclas" }, { "X", "Escribir tecla" }, { "[]", "Borrar" },
        { "/\\", "Espacio" }, { "L", "abc / ABC / 123" }, { "SELECT", "Teclado de la PSP" },
        { "R", "Stickers" }, { "START", "Enviar" }, { "O", "Salir (guarda texto)" }, { "", NULL } };
    static const HelpLine otros[] = {
        { "[]", "Galeria: camara" }, { "X", "Enviar foto / pausa" }, { "/\\", "Pie de foto" }, { "O", "Cancelar / parar" },
        { "/\\", "Audio: pasar a texto" }, { "Arr/Abj", "Opcion en llamada" }, { "v", "Enviado" }, { "vv", "Entregado" },
        { "vv", "Leido (en azul)" }, { "", NULL } };
    static const char *hints[] = { "O", "Volver", NULL };
    unsigned old = current_buttons();
    int k;
    for (k = 0; k < 2; k++) {
        frame_begin();
        fill(0, 0, SCR_W, SCR_H, COL_BG);
        draw_header("Ayuda", "controles");
        help_card(1, 4, 32, 12, "LISTA DE CHATS", lista);
        help_card(35, 4, 32, 12, "DENTRO DE UN CHAT", chat);
        help_card(1, 18, 32, 12, "TECLADO", teclado);
        help_card(35, 18, 32, 12, "FOTOS, AUDIO Y MAS", otros);
        text(35 + 9, 18 + 2 + 8, COL_BLUE, COL_BAR, "Leido (en azul)");
        draw_footer(hints);
        frame_end();
    }
    while (g_running && !(read_pad(&old) & (PSP_CTRL_CIRCLE | PSP_CTRL_SQUARE | PSP_CTRL_CROSS))) ;
}

/* ---------------- Main ---------------- */
enum { VIEW_CHATS, VIEW_CHAT };

static int wait_server_ready(void)
{
    char *first, *rest;
    int i;
    while (g_running) {
        int st;
        if (!net_is_up() && !net_connect_loop()) return 0;
        g_conn_msg = "Contactando con el portatil...";
        g_conn_sub = "";
        draw_connect_screen();
        st = http_request("GET", "/status", NULL, 0, g_buf, sizeof(g_buf));
        if (check_ok(st, &first, &rest)) return 1;
        g_conn_msg = "Esperando al servidor...";
        g_conn_sub = (st > 0 && strstr(g_buf, "QR")) ? "Escanea el QR en el portatil" : g_err;
        for (i = 0; i < 30; i++) {
            draw_connect_screen();
            if (!g_running || start_pressed()) return 0;
            sceKernelDelayThread(100 * 1000);
        }
    }
    return 0;
}

int main(int argc, char *argv[])
{
    unsigned old = 0;
    int compose_now = 0;
    int view = VIEW_CHATS, sel = 0, top = 0, scroll = 0, cur_chat = 0, redraw = 1, r, fails = 0;
    SceInt64 last_refresh, last_clock = 0;

    setup_callbacks();
    gfx_init();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);

    g_conn_msg = "Cargando modulos de red...";
    draw_connect_screen();
    if ((r = net_init()) < 0) {
        char e[40];
        snprintf(e, sizeof(e), "Error de red 0x%08X", r);
        g_conn_msg = e;
        draw_connect_screen();
        sceKernelDelayThread(4 * 1000 * 1000);
        sceKernelExitGame();
        return 0;
    }
    g_profile = find_profile();
    g_big = memalign(64, BIG_SIZE + 64);
    g_rec = memalign(64, REC_MAX * sizeof(short) + 4096);   /* micro listo desde el inicio */
    sceAudioInputInit(0, 2048, 0);

    if (!net_connect_loop() || !wait_server_ready()) goto out;
    worker_start();
    draw_chats(sel, top, "Cargando chats...");
    load_chats();
    last_refresh = sceKernelGetSystemTimeWide();

    while (g_running) {
        unsigned pressed;
        SceInt64 now;
        int need_refresh = 0;

        pressed = read_pad(&old);
        now = sceKernelGetSystemTimeWide();

        if (pressed & PSP_CTRL_START) break;
        if (call_pending()) { call_screen(); old = current_buttons(); redraw = 1; }

        /* si se cae la Wi-Fi, reconecta sin salir */
        if (!net_is_up()) {
            if (!net_connect_loop()) break;
            need_refresh = 1;
            redraw = 1;
        }

        if (view == VIEW_CHATS) {
            g_poll_chat = -1;
            if ((pressed & PSP_CTRL_DOWN) && sel < g_nchats - 1) { sel++; redraw = 1; }
            if ((pressed & PSP_CTRL_UP) && sel > 0) { sel--; redraw = 1; }
            if (pressed & PSP_CTRL_RTRIGGER) { sel += ITEMS_PAGE; if (sel > g_nchats - 1) sel = g_nchats - 1; if (sel < 0) sel = 0; redraw = 1; }
            if (pressed & PSP_CTRL_LTRIGGER) { sel -= ITEMS_PAGE; if (sel < 0) sel = 0; redraw = 1; }
            if ((pressed & PSP_CTRL_TRIANGLE) || ((pressed & PSP_CTRL_CIRCLE) && g_search[0])) {
                if (pressed & PSP_CTRL_TRIANGLE) {
                    char saved[600];
                    int saved_len = g_draft_len;
                    memcpy(saved, g_draft, sizeof(saved));
                    draft_clear();
                    draft_append(g_search);
                    if (keyboard_run(-1, 0) == 1) copy(g_search, g_draft, sizeof(g_search));
                    memcpy(g_draft, saved, sizeof(saved));
                    g_draft_len = saved_len;
                    old = current_buttons();
                } else g_search[0] = 0;
                draw_chats(sel, top, g_search[0] ? "Buscando..." : "Cargando chats...");
                load_chats();
                sel = top = 0;
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            if (need_refresh || now - last_refresh > LIST_REFRESH_US ||
                (g_ver_all >= 0 && g_ver_all != g_seen_all)) {
                g_seen_all = g_ver_all;
                fails = load_chats() ? 0 : fails + 1;
                if (sel >= g_nchats) sel = g_nchats > 0 ? g_nchats - 1 : 0;
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            if (pressed & PSP_CTRL_SQUARE) { help_screen(); old = current_buttons(); redraw = 1; }
            if ((pressed & PSP_CTRL_SELECT) && g_nchats > 0) {
                char path[32], name[48], tmp[32];
                snprintf(path, sizeof(path), "/fav?c=%d", sel);
                copy(name, g_chats[sel].name, sizeof(name));
                draw_chats(sel, top, g_chats[sel].fav ? "Quitando de favoritos..." : "Anadiendo a favoritos...");
                http_request("POST", path, NULL, 0, tmp, sizeof(tmp));
                load_chats();
                for (r = 0; r < g_nchats; r++) if (strcmp(g_chats[r].name, name) == 0) { sel = r; break; }
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            if ((pressed & PSP_CTRL_CROSS) && g_nchats > 0) {
                if (cur_chat != sel || strcmp(g_chatname, g_chats[sel].name) != 0) draft_clear();
                cur_chat = sel;
                scroll = 0;
                copy(g_chatname, g_chats[sel].name, sizeof(g_chatname));
                g_nbub = 0;
                g_selb = -1;
                g_poll_chat = -2;
                g_ver_chat = g_seen_chat = -1;
                draw_chat(0, "Cargando mensajes...");
                if (load_msgs(cur_chat)) g_chats[sel].unread = 0;
                g_selb = g_nbub - 1;
                view = VIEW_CHAT;
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            if (sel < top) top = sel;
            if (sel >= top + ITEMS_PAGE) top = sel - ITEMS_PAGE + 1;
        } else {
            int area_rows = CHAT_ROWS;
            int following = g_selb >= g_nbub - 1;
            g_poll_chat = cur_chat;
            if ((pressed & PSP_CTRL_UP) && g_selb > 0) { g_selb--; redraw = 1; }
            if ((pressed & PSP_CTRL_DOWN) && g_selb < g_nbub - 1) { g_selb++; redraw = 1; }
            if (pressed & PSP_CTRL_CIRCLE) {
                view = VIEW_CHATS;
                g_err[0] = 0;
                draw_chats(sel, top, "Actualizando...");
                load_chats();
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
                continue;
            }
            if ((pressed & PSP_CTRL_CROSS) || compose_now) {
                int kres;
                compose_now = 0;
                kres = keyboard_run(cur_chat, 1);
                if (kres == 2) { sceKernelDelayThread(500 * 1000); load_msgs(cur_chat); g_selb = g_nbub - 1; }
                else if (kres == 1) {
                    char path[32];
                    snprintf(path, sizeof(path), "/send?c=%d", cur_chat);
                    draw_chat(0, "Enviando...");
                    r = http_request("POST", path, g_draft, g_draft_len, g_buf, sizeof(g_buf));
                    if (r != 200) snprintf(g_err, sizeof(g_err), "No enviado (borrador guardado): %.25s", r < 0 ? "sin conexion" : g_buf);
                    else { draft_clear(); sceKernelDelayThread(400 * 1000); load_msgs(cur_chat); g_selb = g_nbub - 1; }
                }
                old = current_buttons();
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            if ((pressed & PSP_CTRL_SELECT) && g_selb >= 0 && g_selb < g_nbub && g_bub[g_selb].id[0]) {
                static const char *opts[] = { "+1      (pulgar arriba)", "<3      (corazon)", "xD      (risa)",
                                              ":O      (sorpresa)", ":'(     (triste)", "gracias (manos juntas)", "Quitar mi reaccion" };
                int o = menu_screen("Reaccionar al mensaje", NULL, opts, 7);
                if (o >= 0) {
                    char path[160];
                    snprintf(path, sizeof(path), "/react?id=%s&e=%d", g_bub[g_selb].id, o);
                    draw_chat(scroll, "Enviando reaccion...");
                    r = http_request("POST", path, NULL, 0, g_buf, sizeof(g_buf));
                    if (r != 200) snprintf(g_err, sizeof(g_err), "Reaccion no enviada: %.35s", r < 0 ? "sin conexion" : g_buf);
                    else { sceKernelDelayThread(500 * 1000); load_msgs(cur_chat); if (g_selb >= g_nbub) g_selb = g_nbub - 1; }
                }
                old = current_buttons();
                redraw = 1;
            }
            if ((pressed & PSP_CTRL_SQUARE) && g_selb >= 0 && g_selb < g_nbub && g_bub[g_selb].kind != MEDIA_NONE) {
                g_err[0] = 0;
                open_media(&g_bub[g_selb]);
                old = current_buttons();
                redraw = 1;
            }
            if (pressed & PSP_CTRL_RTRIGGER) {
                g_err[0] = 0;
                r = record_voice(cur_chat);
                if (r == 1) { sceKernelDelayThread(600 * 1000); load_msgs(cur_chat); g_selb = g_nbub - 1; }
                if (r == 2) compose_now = 1;                  /* abre el teclado con el texto */
                old = current_buttons();
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            if (pressed & PSP_CTRL_LTRIGGER) {
                if (gallery_run(cur_chat)) { sceKernelDelayThread(600 * 1000); load_msgs(cur_chat); g_selb = g_nbub - 1; }
                old = current_buttons();
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            if ((pressed & PSP_CTRL_TRIANGLE) || need_refresh ||
                (following && (now - last_refresh > CHAT_REFRESH_US ||
                               (g_ver_chat >= 0 && g_ver_chat != g_seen_chat)))) {
                g_seen_chat = g_ver_chat;
                if (pressed & PSP_CTRL_TRIANGLE) draw_chat(scroll, "Recargando...");
                fails = load_msgs(cur_chat) ? 0 : fails + 1;
                if (following || g_selb >= g_nbub) g_selb = g_nbub - 1;
                last_refresh = sceKernelGetSystemTimeWide();
                redraw = 1;
            }
            scroll = scroll_for(g_selb, area_rows, scroll);
        }

        /* refresca el reloj de la cabecera cada 10 s */
        if (now - last_clock > 10 * 1000 * 1000) { last_clock = now; redraw = 1; }

        if (redraw) {
            if (view == VIEW_CHATS) draw_chats(sel, top, NULL);
            else draw_chat(scroll, NULL);
            redraw = 0;
        } else {
            sceDisplayWaitVblankStart();
        }
    }

out:
    worker_stop();
    g_conn_msg = "Saliendo...";
    g_conn_sub = "";
    draw_connect_screen();
    net_term();
    sceKernelExitGame();
    return 0;
}
