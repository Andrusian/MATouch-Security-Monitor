'use strict';

// MaTouch Security Monitor - Image Server
// Runs on Ubuntu server 10.0.0.22, port 3000
//
// GET /event?cam=Driveway2   - latest motion event JPEG, scaled to 480x320
// GET /burst?cam=Driveway2   - single live frame via ONVIF snapshot, scaled to 480x320
// GET /health                - JSON status + disk info

const express  = require('express');
const sharp    = require('sharp');
const fs       = require('fs');
const path     = require('path');
const http     = require('http');
const https = require('https'); 
const crypto   = require('crypto');
const { execFile, spawn } = require('child_process');

const app = express();

// ── Configuration ────────────────────────────────────────────────────────────

const PORT          = 3000;
const RECORDINGS    = '/h/dave/Documents/recordings';
const TARGET_W      = 480;
const TARGET_H      = 320;
const DISK_ALARM_PC = 95;          // warn above this %
const COMPLETE_MS   = 300;         // ms gap between two stat() calls to verify file is done writing
const COMPLETE_STABLE_BYTES = 100; // minimum file size to even consider (avoids 0-byte ghost files)

// Camera table: display name → { prefix, ip }
// prefix: the exact string before the timestamp in the FTP filename
const CAMERAS = {
  'frontporch':   { prefix: 'frontporch_00_',   ip: '10.0.0.122' },
  'backyard':     { prefix: 'backyard_00_',      ip: '10.0.0.252' },
  'backyard2':    { prefix: 'backyard2_01_',     ip: '10.0.0.132' },
  'Driveway2':    { prefix: 'Driveway2_00_',     ip: '10.0.0.184' },
  'CourtyardV2':  { prefix: 'CourtyardV2_00_',  ip: '10.0.0.141' },
  'Cats':         { prefix: 'catcamera_01_',     ip: '10.0.0.108' },
};

const RTSP_USER = 'viewer';
const RTSP_PASS = 'tarzan';

// ONVIF snapshot path — works on all Reolink cameras, no ffmpeg required.
// Digest auth required; camera always returns full-res JPEG (~290KB).
// Sharp resize on the server brings it to 480x320 before sending to MaTouch.
const ONVIF_SNAP_PATH = '/cgi-bin/api.cgi?cmd=onvifSnapPic&channel=0';

// ── Disk utilities ───────────────────────────────────────────────────────────

// Returns { used_pc, free_gb, alarm } or null on error
function getDiskInfo(cb) {
  execFile('df', ['-k', RECORDINGS], (err, stdout) => {
    if (err) return cb(null);
    const lines = stdout.trim().split('\n');
    for (const line of lines.slice(1)) {
      const parts = line.trim().split(/\s+/);
      if (parts.length >= 5) {
        const pct = parseInt(parts[4], 10);
        const freeK = parseInt(parts[3], 10);
        return cb({
          used_pc: pct,
          free_gb: (freeK / 1024 / 1024).toFixed(1),
          alarm:   pct >= DISK_ALARM_PC,
        });
      }
    }
    cb(null);
  });
}

// ── Date/path helpers ────────────────────────────────────────────────────────

function todayDir() {
  const now = new Date();
  const yyyy = now.getFullYear();
  const mm   = String(now.getMonth() + 1).padStart(2, '0');
  const dd   = String(now.getDate()).padStart(2, '0');
  return path.join(RECORDINGS, String(yyyy), mm, dd);
}

const MAX_DAYS = 7;

async function findLatestEventFile(prefix) {
  const now = new Date();
  for (let d = 0; d < MAX_DAYS; d++) {
    const date = new Date(now - d * 86400000);
    const yyyy = date.getFullYear();
    const mm   = String(date.getMonth() + 1).padStart(2, '0');
    const dd   = String(date.getDate()).padStart(2, '0');
    const dir  = path.join(RECORDINGS, String(yyyy), mm, dd);

    let entries;
    try {
      entries = await fs.promises.readdir(dir);
    } catch {
      continue;
    }

    const matches = entries
      .filter(f => f.startsWith(prefix) && f.endsWith('.jpg'))
      .sort()
      .reverse();

    if (matches.length === 0) continue;

    for (const fname of matches) {
      const fullPath = path.join(dir, fname);
      if (await isFileComplete(fullPath)) {
        return fullPath;
      }
    }
  }
  return null;
}

async function isFileComplete(filePath) {
  try {
    const s1 = await fs.promises.stat(filePath);
    if (s1.size < COMPLETE_STABLE_BYTES) return false;
    await sleep(COMPLETE_MS);
    const s2 = await fs.promises.stat(filePath);
    return s2.size === s1.size && s2.size > 0;
  } catch {
    return false;
  }
}

function sleep(ms) {
  return new Promise(r => setTimeout(r, ms));
}

// ── Sharp resize helper ──────────────────────────────────────────────────────

async function toMaTouchJpeg(input) {
  return sharp(input)
    .resize(TARGET_W, TARGET_H, {
      fit: 'contain',
      background: { r: 0, g: 0, b: 0 },
    })
    .jpeg({ quality: 82 })
    .toBuffer();
}

// ── Black frame ──────────────────────────────────────────────────────────────

let _blackFrame = null;
async function getBlackFrame() {
  if (!_blackFrame) {
    _blackFrame = await sharp({
      create: { width: TARGET_W, height: TARGET_H, channels: 3, background: { r: 0, g: 0, b: 0 } }
    }).jpeg({ quality: 60 }).toBuffer();
  }
  return _blackFrame;
}

// ── Disk header helper ───────────────────────────────────────────────────────

function attachDiskHeaders(res, disk) {
  if (disk) {
    res.set('X-Disk-Used-Pct', String(disk.used_pc));
    res.set('X-Disk-Free-GB',  String(disk.free_gb));
    res.set('X-Disk-Alarm',    disk.alarm ? '1' : '0');
  }
}

// ── Validate camera name ─────────────────────────────────────────────────────

function resolveCam(name) {
  const key = Object.keys(CAMERAS).find(k => k.toLowerCase() === (name || '').toLowerCase());
  return key ? CAMERAS[key] : null;
}

// ── ONVIF HTTP digest snapshot ───────────────────────────────────────────────

function md5(s) {
  return crypto.createHash('md5').update(s).digest('hex');
}

function parseDigestHeader(header) {
  const params = {};
  header.replace(/(\w+)="([^"]+)"/g, (_, k, v) => { params[k] = v; });
  return params;
}

function buildDigestAuth(method, path, user, pass, params) {
  const ha1      = md5(`${user}:${params.realm}:${pass}`);
  const ha2      = md5(`${method}:${path}`);
  const nc       = '00000001';
  const cnonce   = crypto.randomBytes(8).toString('hex');
  const response = params.qop
    ? md5(`${ha1}:${params.nonce}:${nc}:${cnonce}:${params.qop}:${ha2}`)
    : md5(`${ha1}:${params.nonce}:${ha2}`);

  let header = `Digest username="${user}", realm="${params.realm}", ` +
    `nonce="${params.nonce}", uri="${path}", response="${response}"`;
  if (params.qop)    header += `, qop=${params.qop}, nc=${nc}, cnonce="${cnonce}"`;
  if (params.opaque) header += `, opaque="${params.opaque}"`;
  return header;
}


function fetchOnvifSnapshot(ip, snapPath, user, pass) {
  return new Promise((resolve, reject) => {

    // Pick the right module and port based on protocol
    function doRequest(protocol, host, port, path, extraHeaders) {
      const mod = protocol === 'https' ? https : http;
      const options = {
        host, port, path, method: 'GET',
        rejectUnauthorized: false,  // cameras use self-signed certs
        headers: extraHeaders || {},
      };
      return new Promise((res, rej) => {
        const req = mod.request(options, response => res(response));
        req.on('error', rej);
        req.end();
      });
    }

    async function run() {
      // Step 1: initial request — may get 302, 401, or 200
      let proto = 'http';
      let port  = 80;
      let res1  = await doRequest(proto, ip, port, snapPath);
      console.log(`[burst] step1 status: ${res1.statusCode}`);

      // Follow a single 302 redirect (http → https)
      if (res1.statusCode === 302 || res1.statusCode === 301) {
        const location = res1.headers['location'];
        console.log(`[burst] redirect to: ${location}`);
        res1.resume(); // drain
        if (location && location.startsWith('https')) {
          proto = 'https';
          port  = 443;
        }
        res1 = await doRequest(proto, ip, port, snapPath);
        console.log(`[burst] step2 status after redirect: ${res1.statusCode}`);
      }

      // Now expect 401 with digest challenge
      if (res1.statusCode !== 401) {
        const chunks = [];
        res1.on('data', c => chunks.push(c));
        await new Promise(r => res1.on('end', r));
        return reject(new Error(`Expected 401, got ${res1.statusCode}`));
      }
      res1.resume();

      const wwwAuth = res1.headers['www-authenticate'];
      if (!wwwAuth) return reject(new Error('No WWW-Authenticate header'));

      const params     = parseDigestHeader(wwwAuth);
      const authHeader = buildDigestAuth('GET', snapPath, user, pass, params);

      // Final request with digest auth
      const res2 = await doRequest(proto, ip, port, snapPath, { Authorization: authHeader });
      console.log(`[burst] authenticated status: ${res2.statusCode}`);

      if (res2.statusCode !== 200)
        return reject(new Error(`Snapshot returned HTTP ${res2.statusCode}`));

      const chunks = [];
      res2.on('data', c => chunks.push(c));
      await new Promise(r => res2.on('end', r));
      const buf = Buffer.concat(chunks);
      console.log(`[burst] snapshot length: ${buf.length}`);
      if (buf.length < 500)
        return reject(new Error(`Snapshot too small (${buf.length} bytes)`));
      resolve(buf);
    }

    run().catch(reject);
  });
}


// ── Routes ───────────────────────────────────────────────────────────────────
// ── /event?cam=Driveway2[&last=TIMESTAMP] ────────────────────────────────────
//
// Returns the latest motion-event JPEG for the given camera, scaled to 480x320.
//
// If the caller passes ?last=TIMESTAMP (the X-Snapshot-Time value from their
// previous response), and the latest file on disk has the same mtime, the
// server replies 204 No Content so the client skips the redraw entirely.
//
// Replace the existing app.get('/event', ...) block in server.js with this.

app.get('/event', async (req, res) => {
  const cam = resolveCam(req.query.cam);
  if (!cam) {
    return res.status(400).json({
      error: 'Unknown camera. Valid: ' + Object.keys(CAMERAS).join(', ')
    });
  }

  // The client passes its last-seen X-Snapshot-Time value here so we can
  // skip sending the JPEG when nothing has changed.
  const lastSeen = req.query.last || '';

  getDiskInfo(async (disk) => {
    attachDiskHeaders(res, disk);
    res.set('Cache-Control', 'no-store');

    try {
      const filePath = await findLatestEventFile(cam.prefix);

      if (!filePath) {
        console.log(`[event] No recordings found for ${req.query.cam} - sending black frame`);
        res.set('Content-Type', 'image/jpeg');
        const buf = await getBlackFrame();
        return res.send(buf);
      }

      const fileStat    = await fs.promises.stat(filePath);
      const snapshotTime = fileStat.mtimeMs.toString();

      // ── Short-circuit: client already has this image ──────────────────
      if (lastSeen && snapshotTime === lastSeen) {
        console.log(`[event] No change for ${req.query.cam} (${snapshotTime}) → 204`);
        return res.status(204).end();
      }

      // ── New image: scale and send ─────────────────────────────────────
      console.log(`[event] Serving: ${filePath}`);
      const buf = await toMaTouchJpeg(filePath);
      res.set('Content-Type', 'image/jpeg');
      res.set('X-Snapshot-Time', snapshotTime);
      res.send(buf);

    } catch (err) {
      console.error(`[event] Error:`, err.message);
      res.set('Content-Type', 'image/jpeg');
      const buf = await getBlackFrame();
      res.send(buf);
    }
  });
});

// /burst?cam=Driveway2
// Fetches a live snapshot via ONVIF HTTP digest (no ffmpeg).
// ~250ms round trip on LAN. MaTouch calls this repeatedly in burst mode.
app.get('/burst', (req, res) => {
  const camName = req.query.cam;
  const cam = resolveCam(camName);
  if (!cam) {
    return res.status(400).json({ error: 'Unknown camera. Valid: ' + Object.keys(CAMERAS).join(', ') });
  }

  getDiskInfo((disk) => {
    attachDiskHeaders(res, disk);
    res.set('Content-Type', 'image/jpeg');
    res.set('Cache-Control', 'no-store');

    fetchOnvifSnapshot(cam.ip, ONVIF_SNAP_PATH, RTSP_USER, RTSP_PASS)
      .then(rawBuf => toMaTouchJpeg(rawBuf))
      .then(jpegBuf => {
        console.log(`[burst] Frame served for ${camName} (${jpegBuf.length} bytes)`);
        res.set('X-Snapshot-Time', Date.now().toString());
        res.send(jpegBuf);
      })
      .catch(async (err) => {
        console.error(`[burst] Snapshot failed for ${camName}:`, err.message);
        const buf = await getBlackFrame();
        res.send(buf);
      });
  });
});

// /health
app.get('/health', (req, res) => {
  getDiskInfo((disk) => {
    res.json({
      status: 'ok',
      disk:   disk || { error: 'unavailable' },
      cameras: Object.keys(CAMERAS),
      recordings_base: RECORDINGS,
      target_resolution: `${TARGET_W}x${TARGET_H}`,
    });
  });
});

// ── Start ────────────────────────────────────────────────────────────────────

app.listen(PORT, '0.0.0.0', () => {
  console.log(`MaTouch Security Server listening on port ${PORT}`);
  console.log(`Recordings base: ${RECORDINGS}`);
  console.log(`Cameras: ${Object.keys(CAMERAS).join(', ')}`);
  console.log(`Target resolution: ${TARGET_W}x${TARGET_H}`);
});
