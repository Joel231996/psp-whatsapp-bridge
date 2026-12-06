'use strict';
/*
 * Puente PSP <-> WhatsApp
 * HTTP plano en 0.0.0.0:8080. Respuestas en text/plain ASCII puro.
 *
 * Protocolo (la primera línea siempre es "OK ..." o "ERR ..."):
 *   GET  /status              -> "OK READY" | "ERR QR" | "ERR STARTING" | ...
 *   GET  /chats?n=30          -> "OK <n>"   + líneas "idx|noLeidos|nombre|hh:mm|vistaPrevia|favorito"
 *   GET  /msgs?c=<idx>&n=20   -> "OK <nombreChat>" + líneas "hh:mm|autor|texto|tipo|idMensaje|ack"
 *                                (tipo: "img" foto/sticker, "aud" audio/nota de voz, "" resto;
 *                                 ack: 0 pendiente, 1 enviado, 2 entregado, 3 leido, 4 escuchado)
 *   GET  /ver?c=<idx>         -> "OK <versionChat> <versionGlobal> <llamadaSeq>" (cambian al llegar algo)
 *   GET  /call                -> "OK <seq> <segundos> <video 0|1> <nombre>" | "OK 0" si no hay llamada
 *   POST /call/reject?msg=1   -> rechaza la llamada (msg=1: y responde por chat que no puedes hablar)
 *   GET  /img?id=<idMensaje>  -> binario: "OK <w> <h> <bytes>\n" + JPEG de como mucho 480x272
 *   GET  /audio?id=<idMensaje>-> binario: "OK <hz> <bytes> ulaw\n" + audio mu-law mono 8 bits
 *   POST /voice?c=<idx>&rate=11025 -> cuerpo PCM s16le mono -> se envía como nota de voz
 *   POST /upload?name=x.jpg   -> cuerpo = imagen o vídeo (.mp4/.avi/...) -> "OK <token> <w> <h> <bytes>\n" + vista previa JPEG
 *   POST /sendimg?c=<idx>&t=<token> -> envía la imagen subida (cuerpo opcional = pie de foto)
 *   POST /transcribe?rate=11025 -> cuerpo PCM s16le mono -> "OK\n" + texto UTF-8 (Whisper local)
 *   GET  /transcribe?id=<idMensaje> -> transcribe una nota de voz recibida
 *   GET  /stickers/sheet?page=p -> "OK <total> <enPagina> <w> <h> <bytes>\n" + JPEG con 10 miniaturas (5x2)
 *   POST /stickers/send?c=<idx>&i=<n> -> envía el sticker n (orden de la última hoja pedida)
 *   POST /send?c=<idx>        -> cuerpo = texto UTF-8 del mensaje -> "OK" | "ERR ..."
 *   POST /typing?c=<idx>&on=1 -> "escribiendo..." (on=2 "grabando audio...", on=0 lo quita)
 *   POST /fav?c=<idx>         -> marca/desmarca favorito -> "OK 1" | "OK 0"
 *
 *   GET  /chats?q=texto       -> igual que /chats pero solo los que contienen "texto" en el nombre
 *   POST /react?id=<idMensaje>&e=<0..6> -> reacciona (0 +1, 1 corazon, 2 risa, 3 sorpresa, 4 triste, 5 gracias, 6 quitar)
 *   GET  /video?id=<idMensaje> -> "OK <fps> <w> <h> <frames> <bytesAudio>\n" + audio mu-law + frames (u32 LE tam + JPEG)
 *
 * Seguridad: solo se aceptan conexiones del hotspot (10.42.0.x en Linux, 192.168.137.x en Windows)
 * o del propio portátil, y todas
 * las peticiones deben llevar la cabecera "X-PSP-Key" con la clave de ../secret.key (va dentro del EBOOT).
 *
 * <idx> es la posición en la última lista devuelta por /chats.
 */

const http = require('http');
const { Client, LocalAuth } = require('whatsapp-web.js');
const qrcode = require('qrcode-terminal');

const HOST = '0.0.0.0';
const PORT = 8080;
const MAX_CHATS = 40;
const MAX_MSGS = 40;
const MAX_BODY = 4096;
const MAX_UPLOAD = 20 * 1024 * 1024;
const os = require('os');
const SECRET_FILE = require('path').join(__dirname, '..', 'secret.key');
if (!require('fs').existsSync(SECRET_FILE)) {
  // Primera vez: se genera una clave aleatoria. El Makefile la mete dentro del EBOOT al compilar.
  require('fs').writeFileSync(SECRET_FILE, require('crypto').randomBytes(16).toString('hex'), { mode: 0o600 });
  console.log('[seguridad] creada secret.key: recompila el EBOOT para que la PSP la tenga');
}
const SECRET = require('fs').readFileSync(SECRET_FILE, 'utf8').trim();
function allowedAddr(a) {
  a = String(a || '').replace(/^::ffff:/, '');
  // 10.42.0.x: hotspot.sh (Linux) · 192.168.137.x: zona con cobertura móvil de Windows
  // Se pueden añadir más redes con la variable PSP_REDES="192.168.1.,172.20.10."
  const extra = (process.env.PSP_REDES || '').split(',').map((x) => x.trim()).filter(Boolean);
  return a === '127.0.0.1' || a === '::1' || a.startsWith('10.42.0.') || a.startsWith('192.168.137.') ||
    extra.some((p) => a.startsWith(p));
}
const PSP_W = 480, PSP_H = 272;

let waState = 'STARTING';
let chatCache = []; // [{ id, name }]
const contactNames = new Map();

/* ---------- Favoritos y frases rápidas (ficheros junto a index.js) ---------- */
const fs = require('fs');
const path = require('path');
const FAV_FILE = path.join(__dirname, 'favorites.json');

let favorites = new Set();
try { favorites = new Set(JSON.parse(fs.readFileSync(FAV_FILE, 'utf8'))); } catch (_) {}
function saveFavorites() { fs.writeFileSync(FAV_FILE, JSON.stringify([...favorites], null, 2)); }

/* ---------- Multimedia: imágenes (sharp) y audio (ffmpeg) ---------- */
const sharp = require('sharp');
const FFMPEG = require('ffmpeg-static');
const { spawn } = require('child_process');
const crypto = require('crypto');
const { MessageMedia } = require('whatsapp-web.js');

function ffmpeg(args, input) {
  return new Promise((resolve, reject) => {
    const p = spawn(FFMPEG, ['-hide_banner', '-loglevel', 'error', ...args]);
    const out = [];
    let err = '';
    p.stdout.on('data', (d) => out.push(d));
    p.stderr.on('data', (d) => { err += d; });
    p.on('error', reject);
    p.on('close', (code) => (code === 0 ? resolve(Buffer.concat(out))
      : reject(new Error('ffmpeg: ' + err.trim().split('\n').pop()))));
    p.stdin.on('error', () => {});
    p.stdin.end(input);
  });
}

// Redimensiona para la pantalla de la PSP: JPEG pequeño (la PSP lo decodifica con turbojpeg)
async function toPspJpeg(buf) {
  const { data, info } = await sharp(buf, { animated: false })
    .rotate()
    .resize(PSP_W, PSP_H, { fit: 'inside', withoutEnlargement: false })
    .flatten({ background: '#0b141a' })
    .jpeg({ quality: 78, chromaSubsampling: '4:2:0', mozjpeg: false })
    .toBuffer({ resolveWithObject: true });
  return { w: info.width, h: info.height, jpg: data };
}

function pspImageReply(prefix, img) {
  return Buffer.concat([Buffer.from(`${prefix} ${img.w} ${img.h} ${img.jpg.length}\n`, 'ascii'), img.jpg]);
}

/* Versiones: la PSP pregunta /ver y solo recarga si algo ha cambiado */
const chatVer = new Map();
let globalVer = 1;
function chatIdOf(m) {
  const r = m.id && m.id.remote;
  return typeof r === 'string' ? r : (r && r._serialized) || (m.fromMe ? m.to : m.from);
}
function bump(m) {
  const id = chatIdOf(m);
  if (id) chatVer.set(id, (chatVer.get(id) || 0) + 1);
  globalVer++;
}

/* Conversiones ya hechas (fotos y audios listos para la PSP) */
const ready = new Map(); // "img:<id>" | "aud:<id>" -> Buffer respuesta
function remember(key, buf) {
  ready.set(key, buf);
  while (ready.size > 40) ready.delete(ready.keys().next().value);
}
async function imgFor(id) {
  const key = 'img:' + id;
  if (!ready.has(key)) remember(key, pspImageReply('OK', await toPspJpeg((await downloadMedia(id)).buf)));
  return ready.get(key);
}
async function audFor(id) {
  const key = 'aud:' + id;
  if (!ready.has(key)) {
    const { buf } = await downloadMedia(id);
    const ulaw = await ffmpeg(['-i', 'pipe:0', '-t', '180', '-f', 'mulaw', '-ac', '1', '-ar', '11025', 'pipe:1'], buf);
    remember(key, Buffer.concat([Buffer.from(`OK 11025 ${ulaw.length} ulaw\n`, 'ascii'), ulaw]));
  }
  return ready.get(key);
}
// Precarga en segundo plano (de una en una) la multimedia reciente de un chat
let prefetchChain = Promise.resolve();
function prefetch(items) {
  for (const { kind, id } of items) {
    prefetchChain = prefetchChain
      .then(() => (kind === 'img' ? imgFor(id) : audFor(id)))
      .catch((e) => console.error('[prefetch]', e.message));
  }
}

// Pequeña caché de descargas (descargar de WhatsApp es lento)
const mediaCache = new Map();
async function downloadMedia(id) {
  if (mediaCache.has(id)) return mediaCache.get(id);
  const msg = await client.getMessageById(id);
  if (!msg || !msg.hasMedia) throw new Error('mensaje sin multimedia');
  const media = await msg.downloadMedia();
  if (!media || !media.data) throw new Error('no se pudo descargar');
  const entry = { mime: media.mimetype, buf: Buffer.from(media.data, 'base64') };
  mediaCache.set(id, entry);
  if (mediaCache.size > 20) mediaCache.delete(mediaCache.keys().next().value);
  return entry;
}

/* ---------- Stickers: se guardan solos en server/stickers/ ---------- */
const STK_DIR = path.join(__dirname, 'stickers');
const STK_USE_FILE = path.join(STK_DIR, 'uso.json');
const STK_CELL = 88, STK_COLS = 5, STK_ROWS = 2, STK_PER = STK_COLS * STK_ROWS;
fs.mkdirSync(STK_DIR, { recursive: true });
let stkUse = {};
try { stkUse = JSON.parse(fs.readFileSync(STK_USE_FILE, 'utf8')); } catch (_) {}
let stkOrder = null;

function stickerList() {
  return fs.readdirSync(STK_DIR)
    .filter((f) => /\.(webp|png|jpe?g|gif)$/i.test(f))
    .map((f) => ({ f, use: stkUse[f] || 0, t: fs.statSync(path.join(STK_DIR, f)).mtimeMs }))
    .sort((a, b) => b.use - a.use || b.t - a.t)   // favoritos (más usados) primero
    .map((x) => x.f);
}

async function saveSticker(m) {
  try {
    const media = await m.downloadMedia();
    if (!media || !media.data) return;
    const buf = Buffer.from(media.data, 'base64');
    const name = crypto.createHash('sha1').update(buf).digest('hex').slice(0, 16) + '.webp';
    const file = path.join(STK_DIR, name);
    if (!fs.existsSync(file)) { fs.writeFileSync(file, buf); console.log('[stk] guardado', name); }
  } catch (e) { console.error('[stk]', e.message); }
}

// Al arrancar, recoge los stickers de los chats recientes (una sola vez por arranque)
async function backfillStickers() {
  try {
    const chats = (await client.getChats()).slice(0, 12);
    for (const c of chats) {
      const msgs = await c.fetchMessages({ limit: 80 });
      for (const m of msgs) if (m.type === 'sticker' && m.hasMedia) await saveSticker(m);
    }
  } catch (e) { console.error('[stk] backfill:', e.message); }
}

async function stickerSheet(page) {
  if (page === 0 || !stkOrder) stkOrder = stickerList();
  const total = stkOrder.length;
  const items = stkOrder.slice(page * STK_PER, (page + 1) * STK_PER);
  if (!items.length) return `OK ${total} 0 0 0 0\n`;
  const comps = [];
  for (let i = 0; i < items.length; i++) {
    try {
      const input = await sharp(path.join(STK_DIR, items[i]), { animated: false })
        .resize(STK_CELL - 10, STK_CELL - 10, { fit: 'contain', background: { r: 32, g: 44, b: 51, alpha: 1 } })
        .flatten({ background: '#202c33' }).png().toBuffer();
      comps.push({ input, left: (i % STK_COLS) * STK_CELL + 5, top: Math.floor(i / STK_COLS) * STK_CELL + 5 });
    } catch (_) { /* imagen rota: hueco vacío */ }
  }
  const W = STK_COLS * STK_CELL, H = STK_ROWS * STK_CELL;
  const jpg = await sharp({ create: { width: W, height: H, channels: 3, background: '#202c33' } })
    .composite(comps).jpeg({ quality: 85 }).toBuffer();
  return Buffer.concat([Buffer.from(`OK ${total} ${items.length} ${W} ${H} ${jpg.length}\n`, 'ascii'), jpg]);
}

async function handleStickerSend(q) {
  const f = stkOrder && stkOrder[parseInt(q.get('i'), 10)];
  if (!f) throw new Error('sticker no encontrado');
  const chat = await getCachedChat(q.get('c'));
  const ext = path.extname(f).toLowerCase();
  const mime = ext === '.webp' ? 'image/webp' : ext === '.png' ? 'image/png' : ext === '.gif' ? 'image/gif' : 'image/jpeg';
  const media = new MessageMedia(mime, fs.readFileSync(path.join(STK_DIR, f)).toString('base64'), f);
  await chat.sendMessage(media, { sendMediaAsSticker: true, stickerAuthor: 'PSP', stickerName: 'PSP WhatsApp' });
  stkUse[f] = (stkUse[f] || 0) + 1;
  fs.writeFileSync(STK_USE_FILE, JSON.stringify(stkUse, null, 1));
  return 'OK\n';
}

/* ---------- Voz a texto: Whisper en local (transformers.js), sin enviar nada fuera ---------- */
let asrPromise = null;
function getAsr() {
  if (!asrPromise) {
    asrPromise = import('@huggingface/transformers').then(async ({ pipeline, env }) => {
      env.cacheDir = path.join(__dirname, '.modelos');
      const asr = await pipeline('automatic-speech-recognition', 'Xenova/whisper-small', { dtype: 'q8' });
      console.log('[voz] Whisper listo');
      return asr;
    });
    asrPromise.catch((e) => { console.error('[voz] no se pudo cargar Whisper:', e.message); asrPromise = null; });
  }
  return asrPromise;
}

async function transcribe(input, rawRate) {
  const args = rawRate ? ['-f', 's16le', '-ar', String(rawRate), '-ac', '1', '-i', 'pipe:0'] : ['-i', 'pipe:0'];
  const f32 = await ffmpeg([...args, '-af', 'highpass=f=80', '-f', 'f32le', '-ac', '1', '-ar', '16000', 'pipe:1'], input);
  const audio = new Float32Array(f32.length / 4);
  for (let i = 0; i < audio.length; i++) audio[i] = f32.readFloatLE(i * 4);
  const asr = await getAsr();
  const out = await asr(audio, { language: 'spanish', task: 'transcribe', chunk_length_s: 30, stride_length_s: 5 });
  return String(out.text || '').replace(/\s+/g, ' ').trim();
}

async function handleTranscribe(req, q) {
  let text;
  if (req.method === 'POST') text = await transcribe(await readRaw(req, MAX_UPLOAD), parseInt(q.get('rate'), 10) || 11025);
  else text = await transcribe((await downloadMedia(q.get('id'))).buf, 0);
  if (!text) text = '(no se entendio nada)';
  console.log('[voz] ->', text.slice(0, 80));
  return Buffer.from('OK\n' + text, 'utf8');
}

/* ---------- Reacciones ---------- */
const REACTIONS = ['👍', '❤️', '😂', '😮', '😢', '🙏', ''];
const REACT_ASCII = { '👍': '+1', '❤': '<3', '😂': 'xD', '😮': ':O', '😢': ":'(", '🙏': 'gracias',
  '🔥': 'fuego', '👏': 'bravo', '😍': '*_*', '🥲': ':,)', '😡': '>:(' };

async function handleReact(q) {
  const e = parseInt(q.get('e'), 10);
  if (!(e >= 0 && e < REACTIONS.length)) throw new Error('reaccion invalida');
  const msg = await client.getMessageById(q.get('id'));
  if (!msg) throw new Error('mensaje no encontrado');
  await msg.react(REACTIONS[e]);
  bump(msg);
  return 'OK\n';
}

/* ---------- Vídeo para la PSP: JPEGs pequeños a 10 fps + audio mu-law ---------- */
const VID_FPS = 10;
function splitJpegs(buf) {
  const frames = [];
  let start = -1;
  for (let i = 0; i < buf.length - 1; i++) {
    if (buf[i] === 0xFF && buf[i + 1] === 0xD8 && start < 0) start = i;
    else if (buf[i] === 0xFF && buf[i + 1] === 0xD9 && start >= 0) { frames.push(buf.subarray(start, i + 2)); start = -1; i++; }
  }
  return frames;
}
async function vidFor(id) {
  const key = 'vid:' + id;
  if (ready.has(key)) return ready.get(key);
  const { buf } = await downloadMedia(id);
  const tmp = path.join(os.tmpdir(), `pspvid-${process.pid}-${Date.now()}.mp4`);
  fs.writeFileSync(tmp, buf);
  try {
    const mj = await ffmpeg(['-i', tmp, '-t', '60', '-an', '-vf',
      `fps=${VID_FPS},scale=240:136:force_original_aspect_ratio=decrease,scale=trunc(iw/2)*2:trunc(ih/2)*2`,
      '-q:v', '7', '-f', 'image2pipe', '-c:v', 'mjpeg', 'pipe:1'], Buffer.alloc(0));
    const frames = splitJpegs(mj);
    if (!frames.length) throw new Error('video sin imagen');
    let au = Buffer.alloc(0);
    try { au = await ffmpeg(['-i', tmp, '-t', '60', '-vn', '-f', 'mulaw', '-ac', '1', '-ar', '11025', 'pipe:1'], Buffer.alloc(0)); } catch (_) {}
    if (!au.length) au = Buffer.alloc(Math.ceil(frames.length / VID_FPS * 11025), 0xFF); // silencio
    const meta = await sharp(frames[0]).metadata();
    const parts = [Buffer.from(`OK ${VID_FPS} ${meta.width} ${meta.height} ${frames.length} ${au.length}\n`, 'ascii'), au];
    for (const f of frames) { const l = Buffer.alloc(4); l.writeUInt32LE(f.length); parts.push(l, f); }
    const out = Buffer.concat(parts);
    if (out.length > 5.5 * 1024 * 1024) throw new Error('video demasiado pesado para la PSP');
    remember(key, out);
    return out;
  } finally { fs.unlink(tmp, () => {}); }
}

const uploads = new Map(); // token -> { buf, mime, name, t }
function cleanUploads() {
  const now = Date.now();
  for (const [k, v] of uploads) if (now - v.t > 10 * 60 * 1000) uploads.delete(k);
}

/* ---------- Limpieza de texto para la fuente de la PSP ---------- */

const CHAR_MAP = {
  'ñ': 'n', 'Ñ': 'N', 'ß': 'ss', 'æ': 'ae', 'Æ': 'AE', 'ø': 'o', 'Ø': 'O',
  'œ': 'oe', 'Œ': 'OE', '€': 'EUR', '£': 'GBP', '“': '"', '”': '"', '«': '"',
  '»': '"', '‘': "'", '’': "'", '´': "'", '–': '-', '—': '-', '…': '...',
  '¿': '', '¡': '', 'º': 'o', 'ª': 'a', '·': '.', ' ': ' ',
};
const CHAR_RE = new RegExp('[' + Object.keys(CHAR_MAP).join('') + ']', 'g');

function clean(input, max = 300) {
  if (input === undefined || input === null) return '';
  let s = String(input);
  s = s.replace(CHAR_RE, (c) => CHAR_MAP[c]);
  s = s.normalize('NFD').replace(/[̀-ͯ]/g, ''); // quita tildes
  s = s.replace(/[\r\n\t|]+/g, ' ');                     // | es separador
  s = s.replace(/[^\x20-\x7E]/g, '');                     // emojis y resto
  s = s.replace(/ {2,}/g, ' ').trim();
  if (s.length > max) s = s.slice(0, max - 3) + '...';
  return s;
}

function hhmm(unixSeconds) {
  const d = new Date(unixSeconds * 1000);
  return String(d.getHours()).padStart(2, '0') + ':' + String(d.getMinutes()).padStart(2, '0');
}

const MEDIA_LABEL = {
  image: '[foto]', video: '[video]', audio: '[audio]', ptt: '[nota de voz]',
  document: '[documento]', sticker: '[sticker]', location: '[ubicacion]',
  vcard: '[contacto]', multi_vcard: '[contactos]', call_log: '[llamada perdida]',
  revoked: '[mensaje eliminado]',
};

function messageText(msg) {
  if (msg.type === 'call_log') return msg.fromMe ? '[llamada saliente]' : '[llamada perdida]';
  const label = MEDIA_LABEL[msg.type] || (msg.hasMedia ? '[adjunto]' : '');
  const body = clean(msg.body);
  if (msg.type === 'chat') return body || (msg.body ? '[emoji]' : '');
  return [label, body].filter(Boolean).join(' ');
}

async function authorName(msg, chat) {
  if (msg.fromMe) return 'Yo';
  if (!chat.isGroup) return clean(chat.name, 20) || 'Ellos';
  const id = msg.author || msg.from;
  if (contactNames.has(id)) return contactNames.get(id);
  let name = id.split('@')[0];
  try {
    const c = await msg.getContact();
    name = clean(c.name || c.pushname || c.number, 20) || name;
  } catch (_) { /* nos quedamos con el número */ }
  contactNames.set(id, name);
  return name;
}

/* ---------- Cliente de WhatsApp ---------- */

const client = new Client({
  authStrategy: new LocalAuth({ clientId: 'psp' }),
  ffmpegPath: FFMPEG,
  puppeteer: {
    headless: true,
    args: ['--no-sandbox', '--disable-setuid-sandbox', '--disable-dev-shm-usage'],
  },
});

client.on('qr', (qr) => {
  waState = 'QR';
  console.log('\nEscanea este QR con WhatsApp > Dispositivos vinculados:\n');
  qrcode.generate(qr, { small: true });
});
client.on('authenticated', () => { waState = 'AUTH'; console.log('[wa] autenticado'); });
client.on('auth_failure', (m) => { waState = 'AUTH_FAILURE'; console.error('[wa] fallo de auth:', m); });
let backfilled = false;
client.on('ready', () => {
  waState = 'READY';
  console.log('[wa] listo');
  if (!backfilled) { backfilled = true; setTimeout(backfillStickers, 5000); setTimeout(getAsr, 2000); }
});
client.on('message_create', (m) => { if (m.type === 'sticker' && m.hasMedia) saveSticker(m); });
client.on('message_create', bump);
client.on('message_ack', bump);
client.on('message_revoke_everyone', bump);

/* Llamadas entrantes: no se pueden coger, pero la PSP avisa y puede rechazarlas */
const CALL_REPLY = 'Ahora no puedo, escríbeme por aquí 🙂';
let callSeq = 0;
let currentCall = null; // { seq, call, name, t }
client.on('call', async (call) => {
  if (call.fromMe) return;
  let name = call.from.split('@')[0];
  try {
    const c = await client.getContactById(call.from);
    name = c.name || c.pushname || c.number || name;
  } catch (_) {}
  callSeq++;
  currentCall = { seq: callSeq, call, name: clean(name, 30) || 'Desconocido', t: Date.now() };
  globalVer++;
  console.log(`[wa] llamada ${call.isVideo ? 'de video' : 'de voz'} de ${currentCall.name}`);
});
function activeCall() {
  // WhatsApp no avisa cuando cuelgan: damos la llamada por terminada a los 45 s
  if (currentCall && Date.now() - currentCall.t > 45000) currentCall = null;
  return currentCall;
}
client.on('disconnected', (reason) => {
  console.error('[wa] desconectado:', reason);
  restartClient();
});

// Reinicia el navegador interno si WhatsApp Web se rompe (cambio de red, recarga, etc.)
let restarting = false;
async function restartClient() {
  if (restarting) return;
  restarting = true;
  waState = 'RESTARTING';
  console.error('[wa] reiniciando WhatsApp Web...');
  try { await client.destroy(); } catch (_) {}
  setTimeout(() => {
    client.initialize()
      .catch((e) => { waState = 'ERROR'; console.error('[wa] fallo al reiniciar:', e.message); })
      .finally(() => { restarting = false; });
  }, 3000);
}

client.initialize().catch((e) => {
  waState = 'ERROR';
  console.error('[wa] no se pudo iniciar:', e.message);
});

/* ---------- Handlers ---------- */

async function getCachedChat(idxParam) {
  const idx = parseInt(idxParam, 10);
  if (Number.isNaN(idx) || idx < 0) throw new Error('indice de chat invalido');
  if (!chatCache[idx]) {
    await refreshChats(MAX_CHATS);
    if (!chatCache[idx]) throw new Error('chat no encontrado');
  }
  return client.getChatById(chatCache[idx].id);
}

async function refreshChats(n) {
  const chats = await client.getChats();
  const visible = chats.filter((c) => !c.archived);
  const fav = visible.filter((c) => favorites.has(c.id._serialized));
  const rest = visible.filter((c) => !favorites.has(c.id._serialized));
  const list = fav.concat(rest).slice(0, n);
  chatCache = list.map((c) => ({ id: c.id._serialized, name: c.name }));
  return list;
}

const norm = (t) => clean(t, 200).toLowerCase();

async function handleChats(q) {
  const n = Math.min(Math.max(parseInt(q.get('n'), 10) || 30, 1), MAX_CHATS);
  const search = norm(q.get('q') || '');
  let list;
  if (search) {
    const all = (await client.getChats()).filter((c) => norm(c.name).includes(search));
    list = all.slice(0, n);
    chatCache = list.map((c) => ({ id: c.id._serialized, name: c.name }));
  } else {
    list = await refreshChats(n);
  }
  const lines = list.map((c, i) => {
    const lm = c.lastMessage;
    const time = lm && lm.timestamp ? hhmm(lm.timestamp) : '';
    let preview = lm ? messageText(lm) : '';
    if (lm && lm.fromMe && preview) preview = 'Tu: ' + preview;
    return `${i}|${c.unreadCount || 0}|${clean(c.name, 40) || '(sin nombre)'}|${time}|${clean(preview, 60)}|${favorites.has(c.id._serialized) ? 1 : 0}`;
  });
  return `OK ${lines.length}\n${lines.join('\n')}\n`;
}

async function handleMsgs(q) {
  const n = Math.min(Math.max(parseInt(q.get('n'), 10) || 20, 1), MAX_MSGS);
  const chat = await getCachedChat(q.get('c'));
  const msgs = await chat.fetchMessages({ limit: n });
  const lines = [];
  const media = [];
  for (const m of msgs) {
    if (m.type === 'e2e_notification' || m.type === 'notification_template') continue;
    const who = await authorName(m, chat);
    let kind = '';
    if (m.hasMedia && (m.type === 'image' || m.type === 'sticker')) kind = 'img';
    else if (m.hasMedia && m.type === 'video') kind = 'vid';
    else if (m.hasMedia && (m.type === 'ptt' || m.type === 'audio')) kind = 'aud';
    if (kind) media.push({ kind, id: m.id._serialized });
    const ack = m.fromMe ? Math.max(0, m.ack || 0) : '';
    let reac = '';
    if (m.hasReaction) {
      try {
        const rs = await m.getReactions();
        reac = rs.map((r) => {
          const n2 = r.senders ? r.senders.length : 1;
          return (REACT_ASCII[String(r.aggregateEmoji || r.id).replace(/\uFE0F/g, '')] || '*') + (n2 > 1 ? ' ' + n2 : '');
        }).join('  ');
      } catch (_) {}
    }
    const id = m.id._serialized; // siempre: sirve para reaccionar
    lines.push(`${hhmm(m.timestamp)}|${who}|${messageText(m)}|${kind}|${id}|${ack}|${reac}`);
  }
  chat.sendSeen().catch(() => {});
  prefetch(media.filter((x) => x.kind !== 'vid').slice(-4).reverse());
  return `OK ${clean(chat.name, 40)}\n${lines.join('\n')}\n`;
}

async function handleTyping(q) {
  const chat = await getCachedChat(q.get('c'));
  if (q.get('on') === '0') await chat.clearState();
  else if (q.get('on') === '2') await chat.sendStateRecording(); // "grabando audio..."
  else await chat.sendStateTyping(); // WhatsApp lo quita solo a los ~25 s
  return 'OK\n';
}

async function handleFav(q) {
  const idx = parseInt(q.get('c'), 10);
  const entry = chatCache[idx];
  if (!entry) throw new Error('chat no encontrado');
  const on = !favorites.has(entry.id);
  if (on) favorites.add(entry.id); else favorites.delete(entry.id);
  saveFavorites();
  return `OK ${on ? 1 : 0}\n`;
}

function handleVer(q) {
  const idx = parseInt(q.get('c'), 10);
  const entry = Number.isNaN(idx) ? null : chatCache[idx];
  const call = activeCall();
  return `OK ${entry ? chatVer.get(entry.id) || 0 : 0} ${globalVer} ${call ? call.seq : 0}\n`;
}

function handleCall() {
  const c = activeCall();
  if (!c) return 'OK 0\n';
  return `OK ${c.seq} ${Math.round((Date.now() - c.t) / 1000)} ${c.call.isVideo ? 1 : 0} ${c.name}\n`;
}

async function handleCallReject(q) {
  const c = activeCall();
  if (!c) throw new Error('la llamada ya termino');
  currentCall = null;
  await c.call.reject();
  if (q.get('msg') === '1') await client.sendMessage(c.call.from, CALL_REPLY);
  return 'OK\n';
}

const handleImg = (q) => imgFor(q.get('id'));
const handleAudio = (q) => audFor(q.get('id'));

async function handleVoice(q, body) {
  if (body.length < 3200) throw new Error('nota demasiado corta');
  const rate = parseInt(q.get('rate'), 10) || 11025;
  const chat = await getCachedChat(q.get('c'));
  const ogg = await ffmpeg(['-f', 's16le', '-ar', String(rate), '-ac', '1', '-i', 'pipe:0',
    '-af', 'highpass=f=100,dynaudnorm', '-c:a', 'libopus', '-b:a', '32k', '-ar', '48000',
    '-application', 'voip', '-f', 'ogg', 'pipe:1'], body);
  const media = new MessageMedia('audio/ogg; codecs=opus', ogg.toString('base64'), 'nota.ogg');
  await chat.sendMessage(media, { sendAudioAsVoice: true });
  return 'OK\n';
}

async function handleUpload(q, body) {
  if (!body.length) throw new Error('archivo vacio');
  cleanUploads();
  const token = crypto.randomBytes(6).toString('hex');
  const name = path.basename(q.get('name') || 'psp.jpg');
  if (/\.(mp4|avi|mov|3gp|m4v|mkv|wmv)$/i.test(name)) {
    // Vídeo (p.ej. de la cámara de la PSP): se convierte a MP4 H.264 + AAC, que es lo que acepta WhatsApp
    const base = path.join(os.tmpdir(), `pspup-${process.pid}-${token}`);
    const src = base + path.extname(name), dst = base + '.mp4';
    fs.writeFileSync(src, body);
    try {
      const frame = await ffmpeg(['-i', src, '-frames:v', '1', '-f', 'image2', '-c:v', 'mjpeg', 'pipe:1'], Buffer.alloc(0));
      await ffmpeg(['-y', '-i', src, '-t', '180', '-c:v', 'libx264', '-preset', 'veryfast', '-crf', '27',
        '-vf', 'scale=trunc(iw/2)*2:trunc(ih/2)*2', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-b:a', '96k',
        '-movflags', '+faststart', dst], Buffer.alloc(0));
      uploads.set(token, { buf: fs.readFileSync(dst), mime: 'video/mp4',
        name: path.basename(name, path.extname(name)) + '.mp4', t: Date.now() });
      return pspImageReply(`OK ${token}`, await toPspJpeg(frame));
    } finally { fs.unlink(src, () => {}); fs.unlink(dst, () => {}); }
  }
  const meta = await sharp(body).metadata(); // falla si no es una imagen
  uploads.set(token, { buf: body, mime: `image/${meta.format === 'jpg' ? 'jpeg' : meta.format}`, name, t: Date.now() });
  return pspImageReply(`OK ${token}`, await toPspJpeg(body));
}

async function handleSendImg(q, body) {
  const up = uploads.get(q.get('t'));
  if (!up) throw new Error('imagen caducada, vuelve a elegirla');
  const chat = await getCachedChat(q.get('c'));
  const media = new MessageMedia(up.mime, up.buf.toString('base64'), up.name);
  const caption = body.toString('utf8').trim();
  await chat.sendMessage(media, caption ? { caption } : {});
  uploads.delete(q.get('t'));
  return 'OK\n';
}

async function handleSend(q, body) {
  const text = body.replace(/\r/g, '').trim();
  if (!text) throw new Error('mensaje vacio');
  const chat = await getCachedChat(q.get('c'));
  await chat.sendMessage(text); // se envía en UTF-8 tal cual (con tildes)
  return 'OK\n';
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    let data = '';
    req.setEncoding('utf8');
    req.on('data', (chunk) => {
      data += chunk;
      if (data.length > MAX_BODY) { reject(new Error('cuerpo demasiado grande')); req.destroy(); }
    });
    req.on('end', () => resolve(data));
    req.on('error', reject);
  });
}

function readRaw(req, limit) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    req.on('data', (c) => {
      size += c.length;
      if (size > limit) { reject(new Error('archivo demasiado grande')); req.destroy(); return; }
      chunks.push(c);
    });
    req.on('end', () => resolve(Buffer.concat(chunks)));
    req.on('error', reject);
  });
}

function reply(res, status, out) {
  const bin = Buffer.isBuffer(out);
  const buf = bin ? out : Buffer.from(out, 'ascii');
  res.writeHead(status, {
    'Content-Type': bin ? 'application/octet-stream' : 'text/plain; charset=us-ascii',
    'Content-Length': buf.length,
    'Connection': 'close',
  });
  res.end(buf);
}

const server = http.createServer(async (req, res) => {
  const url = new URL(req.url, 'http://localhost');
  const q = url.searchParams;
  const t0 = Date.now();
  let status = 200;
  let out;
  if (!allowedAddr(req.socket.remoteAddress) || req.headers['x-psp-key'] !== SECRET) {
    console.warn(`[seguridad] rechazado ${req.socket.remoteAddress} ${req.method} ${url.pathname}`);
    req.resume();
    reply(res, 403, 'ERR acceso denegado\n');
    return;
  }
  try {
    if (url.pathname === '/status') {
      out = waState === 'READY' ? 'OK READY\n' : `ERR ${waState}\n`;
    } else if (waState !== 'READY') {
      status = 503; out = `ERR WhatsApp no listo (${waState})\n`;
    } else if (req.method === 'GET' && url.pathname === '/chats') {
      out = await handleChats(q);
    } else if (req.method === 'GET' && url.pathname === '/msgs') {
      out = await handleMsgs(q);
    } else if (url.pathname === '/transcribe') {
      out = await handleTranscribe(req, q);
    } else if (req.method === 'GET' && url.pathname === '/stickers/sheet') {
      out = await stickerSheet(Math.max(0, parseInt(q.get('page'), 10) || 0));
    } else if (req.method === 'POST' && url.pathname === '/stickers/send') {
      out = await handleStickerSend(q);
    } else if (req.method === 'POST' && url.pathname === '/react') {
      out = await handleReact(q);
    } else if (req.method === 'GET' && url.pathname === '/video') {
      out = await vidFor(q.get('id'));
    } else if (req.method === 'GET' && url.pathname === '/call') {
      out = handleCall();
    } else if (req.method === 'POST' && url.pathname === '/call/reject') {
      out = await handleCallReject(q);
    } else if (req.method === 'GET' && url.pathname === '/ver') {
      out = handleVer(q);
    } else if (req.method === 'GET' && url.pathname === '/img') {
      out = await handleImg(q);
    } else if (req.method === 'GET' && url.pathname === '/audio') {
      out = await handleAudio(q);
    } else if (req.method === 'POST' && url.pathname === '/voice') {
      out = await handleVoice(q, await readRaw(req, MAX_UPLOAD));
    } else if (req.method === 'POST' && url.pathname === '/upload') {
      out = await handleUpload(q, await readRaw(req, MAX_UPLOAD));
    } else if (req.method === 'POST' && url.pathname === '/sendimg') {
      out = await handleSendImg(q, await readRaw(req, MAX_BODY));
    } else if (req.method === 'POST' && url.pathname === '/typing') {
      out = await handleTyping(q);
    } else if (req.method === 'POST' && url.pathname === '/fav') {
      out = await handleFav(q);
    } else if (req.method === 'POST' && url.pathname === '/send') {
      out = await handleSend(q, await readBody(req));
    } else {
      status = 404; out = 'ERR ruta desconocida\n';
    }
  } catch (e) {
    status = 500; out = `ERR ${clean(e.message, 120)}\n`;
    if (/detached Frame|Session closed|Target closed|Execution context was destroyed/i.test(e.message)) {
      restartClient();
    }
  }
  reply(res, status, out);
  if (url.pathname === '/ver' && status === 200) return;
  const logUrl = req.url.length > 90 ? req.url.slice(0, 90) + '...' : req.url;
  console.log(`[http] ${req.socket.remoteAddress} ${req.method} ${logUrl} -> ${status} (${Date.now() - t0} ms)`);
});

server.listen(PORT, HOST, () => console.log(`[http] escuchando en http://${HOST}:${PORT}`));

process.on('SIGINT', async () => {
  console.log('\nCerrando...');
  server.close();
  try { await client.destroy(); } catch (_) {}
  process.exit(0);
});
