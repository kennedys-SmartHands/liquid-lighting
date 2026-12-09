// Liquid Lighting hub — Node version (Raspberry Pi / any always-on box)
// Same HTTP API as the ESP32 firmware: serves the UI, relays Govee (LAN-first,
// cloud fallback), outputs E1.31/sACN DMX, speaks MQTT, stores shared app config.
// Deps: express, mqtt  (npm install)

const express = require("express");
const dgram = require("dgram");
const fs = require("fs");
const path = require("path");
const os = require("os");
const crypto = require("crypto");

const PORT = process.env.PORT || 80;
const VERSION = "1.0.0";
const DATA = path.join(__dirname, "data");
const UI = path.join(__dirname, "liquid-lighting.html");
fs.mkdirSync(DATA, { recursive: true });

const readJson = f => { try { return JSON.parse(fs.readFileSync(path.join(DATA, f))); } catch { return null; } };
const writeJson = (f, o) => fs.writeFileSync(path.join(DATA, f), JSON.stringify(o, null, 2));

let cfg = Object.assign({ goveeKey: "", mqtt: { host: "", port: 1883, user: "", pass: "", topic: "liquid" } }, readJson("config.json") || {});

/* ---------------- E1.31 / sACN ---------------- */
const sacnSock = dgram.createSocket("udp4");
const CID = crypto.randomBytes(16);
const universes = new Map(); // num -> {data:Buffer(512), seq}

function sacnPacket(u) {
  const slots = 512, total = 126 + slots;
  const p = Buffer.alloc(total);
  p.writeUInt16BE(0x0010, 0);                       // preamble
  Buffer.from("ASC-E1.17\0\0\0").copy(p, 4);
  p.writeUInt16BE(0x7000 | (total - 16), 16);       // root flags+len
  p.writeUInt32BE(0x00000004, 18);                  // root vector
  CID.copy(p, 22);
  p.writeUInt16BE(0x7000 | (total - 38), 38);       // framing flags+len
  p.writeUInt32BE(0x00000002, 40);                  // framing vector
  p.write("Liquid Lighting Hub", 44);               // source name (64B field)
  p[108] = 100;                                     // priority
  p[111] = u.seq = (u.seq + 1) & 0xff;              // sequence
  p.writeUInt16BE(u.num, 113);                      // universe
  p.writeUInt16BE(0x7000 | (total - 115), 115);     // DMP flags+len
  p[117] = 0x02; p[118] = 0xa1;                     // DMP vector, addr type
  p.writeUInt16BE(0x0001, 121);                     // addr increment
  p.writeUInt16BE(slots + 1, 123);                  // property count (+start code)
  p[125] = 0x00;                                    // DMX start code
  u.data.copy(p, 126);
  return p;
}
function sacnSend(u) {
  const ip = `239.255.${u.num >> 8}.${u.num & 0xff}`;
  sacnSock.send(sacnPacket(u), 5568, ip);
}
function uniFor(n) {
  if (!universes.has(n)) universes.set(n, { num: n, data: Buffer.alloc(512), seq: 0 });
  return universes.get(n);
}
function dmxSet(universe, start, data) {
  const u = uniFor(universe);
  let i = start - 1;
  for (const v of data) { if (i >= 512) break; u.data[i++] = Math.max(0, Math.min(255, v | 0)); }
  sacnSend(u);
}
setInterval(() => { for (const u of universes.values()) sacnSend(u); }, 800); // keep receivers alive

/* ---------------- Govee LAN ---------------- */
const goveeSock = dgram.createSocket({ type: "udp4", reuseAddr: true });
const goveeLan = new Map(); // mac -> {ip, seen}
goveeSock.on("message", msg => {
  try {
    const d = JSON.parse(msg.toString());
    if (d.msg && d.msg.cmd === "scan" && d.msg.data && d.msg.data.device)
      goveeLan.set(d.msg.data.device.toUpperCase(), { ip: d.msg.data.ip, sku: d.msg.data.sku || "", seen: Date.now() });
  } catch {}
});
goveeSock.bind(4002, () => goveeSock.setBroadcast(true));
function goveeLanScan() {
  const m = Buffer.from(JSON.stringify({ msg: { cmd: "scan", data: { account_topic: "reserve" } } }));
  goveeSock.send(m, 4001, "239.255.255.250");
}
goveeLanScan();
setInterval(goveeLanScan, 300000);

function goveeLanControl(mac, cmd, value) {
  const entry = goveeLan.get(String(mac).toUpperCase());
  if (!entry) return false;
  let msg;
  if (cmd === "power")           msg = { cmd: "turn", data: { value: value ? 1 : 0 } };
  else if (cmd === "brightness") msg = { cmd: "brightness", data: { value: Math.max(1, Math.min(100, value | 0)) } };
  else if (cmd === "color")      msg = { cmd: "colorwc", data: { color: { r: value.r | 0, g: value.g | 0, b: value.b | 0 }, colorTemInKelvin: 0 } };
  else if (cmd === "ct")         msg = { cmd: "colorwc", data: { color: { r: 0, g: 0, b: 0 }, colorTemInKelvin: Math.max(2000, Math.min(9000, value | 0)) } };
  else return false;
  goveeSock.send(Buffer.from(JSON.stringify({ msg })), 4003, entry.ip);
  return true;
}

/* ---------------- Govee cloud ---------------- */
async function goveeCloudControl(sku, device, cmd, value) {
  if (!cfg.goveeKey) return { ok: false, code: 400, error: "no Govee API key on hub" };
  let capability;
  if (cmd === "power")           capability = { type: "devices.capabilities.on_off", instance: "powerSwitch", value: value ? 1 : 0 };
  else if (cmd === "brightness") capability = { type: "devices.capabilities.range", instance: "brightness", value: Math.max(1, Math.min(100, value | 0)) };
  else if (cmd === "color")      capability = { type: "devices.capabilities.color_setting", instance: "colorRgb", value: ((value.r & 255) << 16) | ((value.g & 255) << 8) | (value.b & 255) };
  else if (cmd === "ct")         capability = { type: "devices.capabilities.color_setting", instance: "colorTemperatureK", value: Math.max(2000, Math.min(9000, value | 0)) };
  else return { ok: false, code: 400, error: "bad cmd" };
  const r = await fetch("https://openapi.api.govee.com/router/api/v1/device/control", {
    method: "POST",
    headers: { "Content-Type": "application/json", "Govee-API-Key": cfg.goveeKey },
    body: JSON.stringify({ requestId: crypto.randomUUID(), payload: { sku, device, capability } })
  });
  return { ok: r.ok, code: r.status };
}


/* ---------------- Home Assistant + Philips Hue ---------------- */
const https = require("https");
const hueAgent = new https.Agent({ rejectUnauthorized: false }); // Hue bridges present a self-signed certificate

// Only LAN hosts: private IPv4, *.local, or a bare hostname. Keeps the hub from being aimed at arbitrary servers.
function lanHost(h) {
  h = String(h || "").trim().toLowerCase();
  if (!/^[a-z0-9.-]{1,253}$/.test(h)) return false;
  const m = h.match(/^(\d+)\.(\d+)\.(\d+)\.(\d+)$/);
  if (m) { const [a, b] = [+m[1], +m[2]]; return a === 10 || (a === 192 && b === 168) || (a === 172 && b >= 16 && b <= 31); }
  return h.endsWith(".local") || !h.includes(".");
}
function cleanHaUrl(u) {
  try {
    const x = new URL(String(u || "").trim());
    if (!/^https?:$/.test(x.protocol) || !lanHost(x.hostname)) return "";
    return x.origin;
  } catch { return ""; }
}
const HA_ENTITY = /^(switch|light|input_boolean)\.[a-z0-9_]{1,100}$/;
async function haFetch(pathname, opt = {}) {
  if (!cfg.ha || !cfg.ha.url || !cfg.ha.token) throw new Error("Home Assistant is not set up on the hub");
  const r = await fetch(cfg.ha.url + pathname, Object.assign({
    headers: { Authorization: "Bearer " + cfg.ha.token, "Content-Type": "application/json" },
    signal: AbortSignal.timeout(6000)
  }, opt));
  if (r.status === 401) throw new Error("Home Assistant rejected the token");
  if (!r.ok) throw new Error("Home Assistant HTTP " + r.status);
  return r;
}
async function haControl(entity, cmd, value) {
  if (!HA_ENTITY.test(String(entity))) throw new Error("bad entity");
  const domain = entity.split(".")[0];
  const call = (service, data) => haFetch(`/api/services/${domain}/${service}`, { method: "POST", body: JSON.stringify(Object.assign({ entity_id: entity }, data || {})) });
  if (cmd === "on") return call(value ? "turn_on" : "turn_off");
  if (domain !== "light") return;                        // plugs and switches have no other controls
  if (cmd === "bri")    return call("turn_on", { brightness_pct: Math.max(1, Math.min(100, value | 0)) });
  if (cmd === "rgb" && Array.isArray(value) && value.length === 3) return call("turn_on", { rgb_color: value.map(v => Math.max(0, Math.min(255, v | 0))) });
  if (cmd === "kelvin") return call("turn_on", { color_temp_kelvin: Math.max(1500, Math.min(9000, value | 0)) });
  throw new Error("bad cmd");
}

function hueReq(method, pathname, body) {
  return new Promise((resolve, reject) => {
    const bridge = cfg.hue && cfg.hue.bridge;
    if (!bridge || !lanHost(bridge)) return reject(new Error("set the Hue bridge address first"));
    const data = body ? JSON.stringify(body) : null;
    const req = https.request({ host: bridge, port: 443, path: pathname, method, agent: hueAgent, timeout: 4000,
      headers: data ? { "Content-Type": "application/json", "Content-Length": Buffer.byteLength(data) } : {} }, res => {
      let buf = ""; res.on("data", c => { buf += c; if (buf.length > 1e6) req.destroy(); });
      res.on("end", () => { try { resolve(JSON.parse(buf)); } catch { reject(new Error("bad reply from Hue bridge")); } });
    });
    req.on("timeout", () => req.destroy(new Error("Hue bridge did not answer")));
    req.on("error", reject);
    if (data) req.write(data);
    req.end();
  });
}
function rgbToHueSat([r, g, b]) {
  r /= 255; g /= 255; b /= 255;
  const max = Math.max(r, g, b), min = Math.min(r, g, b), d = max - min;
  let h = 0;
  if (d) h = max === r ? ((g - b) / d) % 6 : max === g ? (b - r) / d + 2 : (r - g) / d + 4;
  h = (h * 60 + 360) % 360;
  return { hue: Math.round(h / 360 * 65535), sat: Math.round((max ? d / max : 0) * 254) };
}
async function hueControl(id, cmd, value) {
  if (!/^\d{1,4}$/.test(String(id))) throw new Error("bad light id");
  if (!cfg.hue || !cfg.hue.key) throw new Error("pair the Hue bridge first");
  let st;
  if (cmd === "on") st = { on: !!value };
  else if (cmd === "bri") st = { on: true, bri: Math.max(1, Math.min(254, Math.round((value | 0) / 100 * 254))) };
  else if (cmd === "rgb" && Array.isArray(value) && value.length === 3) st = Object.assign({ on: true }, rgbToHueSat(value.map(v => Math.max(0, Math.min(255, v | 0)))));
  else if (cmd === "kelvin") st = { on: true, ct: Math.max(153, Math.min(500, Math.round(1e6 / Math.max(1500, value | 0)))) };
  else throw new Error("bad cmd");
  const out = await hueReq("PUT", `/api/${encodeURIComponent(cfg.hue.key)}/lights/${id}/state`, st);
  const err = Array.isArray(out) && out.find(x => x.error);
  if (err) throw new Error("Hue: " + err.error.description);
}

/* ---------------- app-config execution (MQTT / /api/scene) ---------------- */
async function applyToDevice(dev, patch) {
  const { on, bri, rgb } = patch;
  if (dev.kind === "wled") {
    const body = {};
    if (dev.seg !== undefined) {
      const sp = { id: dev.seg };
      if (on !== undefined) { sp.on = on; if (on) body.on = true; }
      if (bri !== undefined) sp.bri = bri;
      if (rgb) sp.col = [rgb];
      body.seg = [sp];
    } else {
      if (on !== undefined) body.on = on;
      if (bri !== undefined) body.bri = bri;
      if (rgb) body.seg = [{ col: [rgb] }];
    }
    await fetch(`http://${dev.host}/json/state`, {
      method: "POST", headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body), signal: AbortSignal.timeout(3000)
    }).catch(() => {});
  } else if (dev.kind === "govee") {
    if (on !== undefined && !goveeLanControl(dev.mac, "power", on)) await goveeCloudControl(dev.sku, dev.mac, "power", on);
    if (on !== false) {
      if (bri !== undefined && !goveeLanControl(dev.mac, "brightness", Math.round(bri / 255 * 100)))
        await goveeCloudControl(dev.sku, dev.mac, "brightness", Math.round(bri / 255 * 100));
      if (rgb && !goveeLanControl(dev.mac, "color", { r: rgb[0], g: rgb[1], b: rgb[2] }))
        await goveeCloudControl(dev.sku, dev.mac, "color", { r: rgb[0], g: rgb[1], b: rgb[2] });
    }
  } else if (dev.kind === "ha" || dev.kind === "hue") {
    const run = (cmd, v) => (dev.kind === "ha" ? haControl(dev.entity, cmd, v) : hueControl(dev.hueId, cmd, v)).catch(e => console.log(dev.name + ":", e.message));
    const c = dev.caps || {};
    if (on !== undefined) await run("on", on);
    if (on !== false) {
      if (bri !== undefined && c.bri !== false) await run("bri", Math.max(1, Math.round(bri / 255 * 100)));
      if (rgb && c.color !== false) await run("rgb", rgb);
    }
  } else if (dev.kind === "dmx") {
    const scale = bri !== undefined ? bri / 255 : 1;
    const px = (on === false) ? [0, 0, 0] : (rgb || [255, 255, 255]).map(v => Math.round(v * scale));
    const data = [];
    for (let i = 0; i < (dev.count || 1); i++) data.push(...px);
    dmxSet(dev.universe || 1, dev.start || 1, data);
  }
}

async function execCommand(cmd) {
  const app = readJson("app.json");
  if (!app || !app.devices) return;
  const patchFrom = c => ({ on: c.on, bri: c.bri, rgb: Array.isArray(c.rgb) && c.rgb.length === 3 ? c.rgb : undefined });

  if (cmd.scene) {
    const sc = (app.scenes || []).find(s => s.name.toLowerCase() === String(cmd.scene).toLowerCase());
    if (!sc) return;
    for (const dev of app.devices) {
      const st = sc.states[dev.id];
      if (!st) continue;
      await applyToDevice(dev, { on: st.on, bri: st.bri, rgb: st.rgb });
      await new Promise(r => setTimeout(r, 60));
    }
  } else if (cmd.all) {
    for (const dev of app.devices) { await applyToDevice(dev, { on: String(cmd.all).toLowerCase() === "on" }); await new Promise(r => setTimeout(r, 60)); }
  } else if (cmd.device) {
    for (const dev of app.devices)
      if (dev.name.toLowerCase() === String(cmd.device).toLowerCase() || dev.id === cmd.device)
        await applyToDevice(dev, patchFrom(cmd));
  } else if (cmd.room) {
    const room = (app.rooms || []).find(r => r.name.toLowerCase() === String(cmd.room).toLowerCase());
    if (!room) return;
    for (const dev of app.devices)
      if (room.members.includes(dev.id)) { await applyToDevice(dev, patchFrom(cmd)); await new Promise(r => setTimeout(r, 60)); }
  }
}

/* ---------------- night guides (motion via MQTT) ---------------- */
const slug = n => String(n).toLowerCase().replace(/[^a-z0-9]+/g, "-").replace(/^-+|-+$/g, "");
function inWindow(startS, endS) {
  const now = new Date(), t = now.getHours() * 60 + now.getMinutes();
  const p = s => { const [a, b] = String(s || "0:0").split(":"); return (+a) * 60 + (+b || 0); };
  const st = p(startS), en = p(endS);
  if (st === en) return true;
  return st < en ? (t >= st && t < en) : (t >= st || t < en);
}
const guideTimers = {};
async function fireGuide(sl) {
  const app = readJson("app.json");
  if (!app) return;
  const g = (app.guides || []).find(x => slug(x.name) === sl);
  if (!g || g.armed === false || !inWindow(g.start, g.end)) return;
  const room = (app.rooms || []).find(r => r.id === g.room);
  if (!room) return;
  for (const dev of app.devices)
    if (room.members.includes(dev.id)) {
      await applyToDevice(dev, { on: true, bri: g.bri || 45, rgb: g.rgb || [255, 170, 90] });
      await new Promise(r => setTimeout(r, 50));
    }
  clearTimeout(guideTimers[sl]);
  guideTimers[sl] = setTimeout(async () => {
    for (const dev of app.devices)
      if (room.members.includes(dev.id)) { await applyToDevice(dev, { on: false }); await new Promise(r => setTimeout(r, 50)); }
  }, (g.hold || 20) * 1000);
}

/* ---------------- MQTT ---------------- */
let mqttClient = null;
function mqttConnect() {
  if (mqttClient) { try { mqttClient.end(true); } catch {} mqttClient = null; }
  if (!cfg.mqtt.host) return;
  const mqtt = require("mqtt");
  const topic = cfg.mqtt.topic || "liquid";
  mqttClient = mqtt.connect(`mqtt://${cfg.mqtt.host}:${cfg.mqtt.port || 1883}`, {
    username: cfg.mqtt.user || undefined,
    password: cfg.mqtt.pass || undefined,
    will: { topic: `${topic}/status`, payload: "offline", retain: true }
  });
  mqttClient.on("connect", () => {
    mqttClient.publish(`${topic}/status`, "online", { retain: true });
    mqttClient.subscribe(`${topic}/set`);
    mqttClient.subscribe(`${topic}/motion/#`);
    console.log("MQTT connected:", cfg.mqtt.host);
  });
  mqttClient.on("message", (t, payload) => {
    const motionPrefix = `${topic}/motion/`;
    if (t.startsWith(motionPrefix)) { fireGuide(t.slice(motionPrefix.length)); return; }
    try { execCommand(JSON.parse(payload.toString())); } catch {}
  });
  mqttClient.on("error", e => console.log("MQTT:", e.message));
}
mqttConnect();
setInterval(() => {
  if (!mqttClient || !mqttClient.connected) return;
  const app = readJson("app.json") || {};
  const topic = cfg.mqtt.topic || "liquid";
  mqttClient.publish(`${topic}/state`, JSON.stringify({
    devices: (app.devices || []).length, rooms: (app.rooms || []).length,
    scenes: (app.scenes || []).length, goveeLan: goveeLan.size
  }), { retain: true });
}, 30000);

/* ---------------- sun + schedules ---------------- */
function sunTimes(lat, lng, d) {
  const rad = Math.PI / 180;
  const n = Math.floor((Date.UTC(d.getFullYear(), d.getMonth(), d.getDate()) - Date.UTC(d.getFullYear(), 0, 0)) / 864e5);
  const lngHour = lng / 15;
  const calc = rising => {
    const t = n + ((rising ? 6 : 18) - lngHour) / 24;
    const M = (0.9856 * t) - 3.289;
    let L = M + (1.916 * Math.sin(M * rad)) + (0.020 * Math.sin(2 * M * rad)) + 282.634; L = (L + 360) % 360;
    let RA = Math.atan(0.91764 * Math.tan(L * rad)) / rad; RA = (RA + 360) % 360;
    RA += (Math.floor(L / 90) * 90 - Math.floor(RA / 90) * 90); RA /= 15;
    const sinDec = 0.39782 * Math.sin(L * rad), cosDec = Math.cos(Math.asin(sinDec));
    const cosH = (Math.cos(90.833 * rad) - (sinDec * Math.sin(lat * rad))) / (cosDec * Math.cos(lat * rad));
    if (cosH > 1 || cosH < -1) return null;
    let H = rising ? 360 - Math.acos(cosH) / rad : Math.acos(cosH) / rad; H /= 15;
    const T = H + RA - (0.06571 * t) - 6.622;
    let UT = (T - lngHour) % 24; if (UT < 0) UT += 24;
    const res = new Date(Date.UTC(d.getFullYear(), d.getMonth(), d.getDate()));
    res.setUTCMinutes(Math.round(UT * 60));
    return res;
  };
  return { sunrise: calc(true), sunset: calc(false) };
}
const schedFired = {};
setInterval(() => {
  const app = readJson("app.json");
  if (!app || !Array.isArray(app.schedules) || !app.schedules.length) return;
  const lat = parseFloat(app.lat) || 28.8, lng = parseFloat(app.lng) || -82.6;
  const now = new Date(), t = now.getHours() * 60 + now.getMinutes(), day = now.getDay(), key = now.toDateString();
  for (const sc of app.schedules) {
    if (sc.enabled === false) continue;
    if (sc.days && sc.days.length && !sc.days.includes(day)) continue;
    let ft = null;
    if (sc.when.type === "time") { const [h, m] = String(sc.when.at || "18:00").split(":"); ft = (+h) * 60 + (+m || 0); }
    else {
      const st = sunTimes(lat, lng, now);
      const base = sc.when.type === "sunset" ? st.sunset : st.sunrise;
      if (base) ft = base.getHours() * 60 + base.getMinutes() + (sc.when.offset || 0);
    }
    if (ft == null) continue;
    const k = sc.id + key;
    if (t === ft && !schedFired[k]) { schedFired[k] = true; execCommand(sc.action || {}); console.log("schedule fired:", JSON.stringify(sc.action)); }
  }
}, 20000);

/* ---------------- HTTP API ---------------- */
const appSrv = express();
appSrv.use(express.json({ limit: "256kb" }));
/* CORS: only the app itself (file/null origin from the Android WebView), same-origin, or a private-LAN origin may call the API. */
const PRIVATE_ORIGIN = /^https?:\/\/(localhost|127\.0\.0\.1|[a-z0-9-]+\.local|10\.\d+\.\d+\.\d+|192\.168\.\d+\.\d+|172\.(1[6-9]|2\d|3[01])\.\d+\.\d+)(:\d+)?$/i;
appSrv.use((req, res, next) => {
  const o = req.headers.origin;
  if (o && (o === "null" || PRIVATE_ORIGIN.test(o))) {
    res.set("Access-Control-Allow-Origin", o);
    res.set("Vary", "Origin");
    res.set("Access-Control-Allow-Headers", "Content-Type, Authorization");
    res.set("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  } else if (o) {
    return res.status(403).json({ error: "origin not allowed" });
  }
  if (req.method === "OPTIONS") return res.sendStatus(204);
  next();
});

/* Optional shared-secret auth. Set LL_TOKEN (env) or "token" in config.json; when set, every /api route except /api/ping needs it. */
function authOk(req) {
  const want = process.env.LL_TOKEN || cfg.token || "";
  if (!want) return true;
  const got = (req.headers.authorization || "").replace(/^Bearer\s+/i, "");
  const a = Buffer.from(got), b = Buffer.from(want);
  return a.length === b.length && crypto.timingSafeEqual(a, b);
}
appSrv.use("/api", (req, res, next) => {
  if (req.path === "/ping" || authOk(req)) return next();
  res.status(401).json({ error: "unauthorized" });
});

appSrv.get("/", (_, res) => res.sendFile(UI));
function myIp() {
  const i = Object.values(os.networkInterfaces()).flat().find(x => x && x.family === "IPv4" && !x.internal);
  return i ? i.address : null;
}
appSrv.get("/api/ping", (_, res) => res.json({ ok: true, hub: "pi", version: VERSION, ip: myIp() }));

appSrv.get("/api/discover", async (_, res) => {
  goveeLanScan();
  const ip = myIp();
  const wled = [];
  if (ip) {
    const base = ip.split(".").slice(0, 3).join(".");
    const ips = []; for (let i = 1; i < 255; i++) ips.push(`${base}.${i}`);
    const worker = async () => {
      while (ips.length) {
        const t = ips.shift();
        try {
          const r = await fetch(`http://${t}/json/info`, { signal: AbortSignal.timeout(700) });
          if (r.ok) {
            const j = await r.json();
            if (j && j.ver !== undefined && j.leds) wled.push({ ip: t, name: j.name || "WLED", ver: j.ver, leds: j.leds.count });
          }
        } catch {}
      }
    };
    await Promise.all([...Array(64)].map(worker));
  }
  await new Promise(r => setTimeout(r, 700)); // let fresh Govee scan replies land
  const govee = [...goveeLan.entries()].map(([mac, v]) => ({ mac, ip: v.ip, sku: v.sku || "" }));
  res.json({ wled, govee });
});

appSrv.get("/api/config", (_, res) => res.json({
  goveeKey: cfg.goveeKey ? "(set)" : "",
  mqtt: { ...cfg.mqtt, pass: undefined },
  ha: { url: (cfg.ha && cfg.ha.url) || "", token: cfg.ha && cfg.ha.token ? "(set)" : "" },
  hue: { bridge: (cfg.hue && cfg.hue.bridge) || "", paired: !!(cfg.hue && cfg.hue.key) }
}));
appSrv.post("/api/config", (req, res) => {
  const b = req.body || {};
  if (b.goveeKey !== undefined && b.goveeKey !== "(set)") cfg.goveeKey = b.goveeKey;
  if (b.mqtt) { cfg.mqtt = Object.assign(cfg.mqtt, b.mqtt); mqttConnect(); }
  if (b.ha) {
    const url = cleanHaUrl(b.ha.url);
    if (!url) return res.status(400).json({ error: "Home Assistant URL must be http(s) on your local network" });
    cfg.ha = Object.assign({ token: "" }, cfg.ha, { url });
    if (b.ha.token && b.ha.token !== "(set)") cfg.ha.token = String(b.ha.token).trim();
  }
  writeJson("config.json", cfg);
  res.json({ ok: true });
});

appSrv.get("/api/ha/entities", async (_, res) => {
  try {
    const states = await (await haFetch("/api/states")).json();
    const entities = states.filter(s => /^(switch|light)\./.test(s.entity_id)).map(s => {
      const a = s.attributes || {}, modes = a.supported_color_modes || [], light = s.entity_id.startsWith("light.");
      const color = light && modes.some(m => ["hs", "xy", "rgb", "rgbw", "rgbww"].includes(m));
      return { entity_id: s.entity_id, name: a.friendly_name || s.entity_id, domain: s.entity_id.split(".")[0],
        bri: light && modes.some(m => m !== "onoff"), color, ct: light && (color || modes.includes("color_temp")) };
    }).sort((x, y) => x.name.localeCompare(y.name));
    res.json({ entities });
  } catch (e) { res.status(502).json({ error: e.message }); }
});
appSrv.post("/api/ha", async (req, res) => {
  const { entity, cmd, value } = req.body || {};
  try { await haControl(entity, cmd, value); res.json({ ok: true }); } catch (e) { res.status(502).json({ error: e.message }); }
});

appSrv.post("/api/hue/pair", async (req, res) => {
  const bridge = String((req.body || {}).bridge || "").trim();
  if (!lanHost(bridge)) return res.status(400).json({ error: "enter the bridge's local IP address" });
  cfg.hue = Object.assign({}, cfg.hue, { bridge });
  try {
    const out = await hueReq("POST", "/api", { devicetype: "liquid-lighting#hub" });
    const ok = Array.isArray(out) && out.find(x => x.success);
    if (!ok) return res.status(409).json({ error: "press the link button on the bridge, then pair again within 30 seconds" });
    cfg.hue.key = ok.success.username;
    writeJson("config.json", cfg);
    res.json({ ok: true });
  } catch (e) { res.status(502).json({ error: e.message }); }
});
appSrv.get("/api/hue/lights", async (_, res) => {
  try {
    if (!cfg.hue || !cfg.hue.key) throw new Error("pair the Hue bridge first");
    const out = await hueReq("GET", `/api/${encodeURIComponent(cfg.hue.key)}/lights`);
    if (Array.isArray(out)) throw new Error((out[0] && out[0].error && out[0].error.description) || "Hue error");
    const lights = Object.entries(out).map(([id, l]) => ({ id, name: l.name, bri: "bri" in (l.state || {}), color: "xy" in (l.state || {}) || "hue" in (l.state || {}), ct: "ct" in (l.state || {}) }));
    res.json({ lights });
  } catch (e) { res.status(502).json({ error: e.message }); }
});
appSrv.post("/api/hue", async (req, res) => {
  const { id, cmd, value } = req.body || {};
  try { await hueControl(id, cmd, value); res.json({ ok: true }); } catch (e) { res.status(502).json({ error: e.message }); }
});

appSrv.get("/api/appconfig", (_, res) => res.json(readJson("app.json") || {}));
appSrv.post("/api/appconfig", (req, res) => { writeJson("app.json", req.body && typeof req.body === "object" && !Array.isArray(req.body) ? req.body : {}); res.json({ ok: true }); });

appSrv.post("/api/govee", async (req, res) => {
  const { device, sku, cmd, value } = req.body || {};
  if (goveeLanControl(device, cmd, value)) return res.json({ ok: true, via: "lan" });
  const r = await goveeCloudControl(sku, device, cmd, value);
  if (r.ok) res.json({ ok: true, via: "cloud" });
  else res.status(502).json({ error: r.error || `cloud HTTP ${r.code}` });
});

appSrv.get("/api/govee/devices", async (_, res) => {
  goveeLanScan();
  if (!cfg.goveeKey) return res.status(400).json({ error: "set the Govee API key on the hub first" });
  try {
    const r = await fetch("https://openapi.api.govee.com/router/api/v1/user/devices", { headers: { "Govee-API-Key": cfg.goveeKey } });
    res.status(r.status).send(await r.text());
  } catch (e) { res.status(502).json({ error: e.message }); }
});

appSrv.post("/api/dmx", (req, res) => {
  const { universe, start, data } = req.body || {};
  if (!Array.isArray(data) || data.length > 512) return res.status(400).json({ error: "data must be an array of at most 512 values" });
  const u = Number(universe || 1), st = Number(start || 1);
  if (!Number.isInteger(u) || u < 1 || u > 63999 || !Number.isInteger(st) || st < 1 || st > 512) return res.status(400).json({ error: "bad universe/start" });
  dmxSet(u, st, data.map(v => Math.max(0, Math.min(255, Number(v) | 0))));
  res.json({ ok: true });
});

appSrv.post("/api/scene", async (req, res) => { await execCommand(req.body || {}); res.json({ ok: true }); });

appSrv.listen(PORT, () => {
  const ip = Object.values(os.networkInterfaces()).flat().find(i => i && i.family === "IPv4" && !i.internal);
  console.log(`Liquid Lighting hub v${VERSION} → http://${ip ? ip.address : "localhost"}${PORT == 80 ? "" : ":" + PORT}`);
});
