'use strict';

// MaTouch Security Monitor - Image Server
// Runs on Ubuntu server 10.0.0.22, port 3000
//
// GET /event?cam=Driveway2   - latest motion event JPEG, scaled to 480x320
// GET /burst?cam=Driveway2   - single live frame via RTSP, scaled to 480x320
// GET /health                - JSON status + disk info

const express  = require('express');
const sharp    = require('sharp');
const fs       = require('fs');
const path     = require('path');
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
  'backyard':     { prefix: 'backyard_00_',     ip: '10.0.0.249' },
  'backyard2':    { prefix: 'backyard2_01_',    ip: '10.0.0.132' },
  'Driveway2':    { prefix: 'Driveway2_00_',   ip: '10.0.0.181' },
  'CourtyardV2':  { prefix: 'CourtyardV2_00_', ip: '10.0.0.138' },
};

const RTSP_USER = 'viewer';
const RTSP_PASS = 'tarzan';

// ── Disk utilities ───────────────────────────────────────────────────────────

// Returns { used_pc, free_gb, alarm } or null on error
function getDiskInfo(cb) {
  // df -k gives 1K blocks; we parse the line for our mount
  execFile('df', ['-k', RECORDINGS], (err, stdout) => {
    if (err) return cb(null);
    // Sample line:
    // /dev/sda  3844551496 2286372332 1362811852  63% /h
    const lines = stdout.trim().split('\n');
    for (const line of lines.slice(1)) {
      const parts = line.trim().split(/\s+/);
      if (parts.length >= 5) {
        const pct = parseInt(parts[4], 10);   // "63%"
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

// Walk backwards through up to MAX_DAYS days to find the most recent day
// that has recordings for this camera.  Returns full path to the newest
// matching file, or null.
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
      continue; // directory doesn't exist yet today - try yesterday
    }

    // Filter to files matching this camera prefix
    const matches = entries
      .filter(f => f.startsWith(prefix) && f.endsWith('.jpg'))
      .sort()   // lexicographic sort on yyyymmddhhmmss suffix = chronological
      .reverse();

    if (matches.length === 0) continue;

    // Walk newest-first; return the first one that is "complete"
    for (const fname of matches) {
      const fullPath = path.join(dir, fname);
      if (await isFileComplete(fullPath)) {
        return fullPath;
      }
    }
  }
  return null; // no recordings found within MAX_DAYS
}

// Race-condition guard: stat the file twice, COMPLETE_MS apart.
// Only accept it if size is stable and above the minimum threshold.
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

// Resize input buffer (or path) to TARGET_W × TARGET_H, letterboxed with
// black bars so we never distort the image.  Returns JPEG buffer.
async function toMaTouchJpeg(input) {
  return sharp(input)
    .resize(TARGET_W, TARGET_H, {
      fit: 'contain',     // letterbox
      background: { r: 0, g: 0, b: 0 },
    })
    .jpeg({ quality: 82 })
    .toBuffer();
}

// ── Black frame ──────────────────────────────────────────────────────────────

// Sent when no recording exists for a camera.  Generated once and cached.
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
  // Case-insensitive lookup
  const key = Object.keys(CAMERAS).find(k => k.toLowerCase() === (name || '').toLowerCase());
  return key ? CAMERAS[key] : null;
}

// ── Routes ───────────────────────────────────────────────────────────────────

// /event?cam=Driveway2
// Returns: JPEG image (480×320) + disk headers
app.get('/event', async (req, res) => {
  const cam = resolveCam(req.query.cam);
  if (!cam) {
    return res.status(400).json({ error: 'Unknown camera. Valid: ' + Object.keys(CAMERAS).join(', ') });
  }

  getDiskInfo(async (disk) => {
    attachDiskHeaders(res, disk);
    res.set('Content-Type', 'image/jpeg');
    res.set('Cache-Control', 'no-store');

    // Disk alarm: still serve image but flag it
    if (disk && disk.alarm) {
      res.set('X-Disk-Alarm', '1');
    }

    try {
      const filePath = await findLatestEventFile(cam.prefix);
      if (!filePath) {
        console.log(`[event] No recordings found for ${req.query.cam} - sending black frame`);
        const buf = await getBlackFrame();
        return res.send(buf);
      }

      console.log(`[event] Serving: ${filePath}`);
      const buf = await toMaTouchJpeg(filePath);
      res.send(buf);
    } catch (err) {
      console.error(`[event] Error:`, err.message);
      const buf = await getBlackFrame();
      res.send(buf);
    }
  });
});

// /burst?cam=Driveway2
// Pulls a single frame via RTSP using ffmpeg, returns JPEG (480×320)
// MaTouch calls this repeatedly (~1s interval) in burst mode.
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

    // Try "fluent" substream first (ch1), fall back to main (ch0)
    // Reolink RTSP URLs:
    //   Main:   rtsp://user:pass@ip/h264Preview_01_main
    //   Fluent: rtsp://user:pass@ip/h264Preview_01_sub
    // We try sub first; if ffmpeg fails we retry with main
    captureRtspFrame(cam.ip, 'sub')
      .then(rawBuf => toMaTouchJpeg(rawBuf))
      .catch(() => {
        console.log(`[burst] sub stream failed for ${camName}, trying main`);
        return captureRtspFrame(cam.ip, 'main').then(rawBuf => toMaTouchJpeg(rawBuf));
      })
      .then(jpegBuf => {
        console.log(`[burst] Frame served for ${camName} (${jpegBuf.length} bytes)`);
        res.send(jpegBuf);
      })
      .catch(async (err) => {
        console.error(`[burst] Both streams failed for ${camName}:`, err.message);
        const buf = await getBlackFrame();
        res.send(buf);
      });
  });
});

// /health
// Returns JSON with disk info and camera list. Useful for monitoring.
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

// ── RTSP frame capture ───────────────────────────────────────────────────────

// Returns a promise resolving to a raw JPEG buffer from the camera.
// stream: 'sub' (fluent/low-res) or 'main' (full resolution)
function captureRtspFrame(ip, stream = 'sub') {
  return new Promise((resolve, reject) => {
    const url = `rtsp://${RTSP_USER}:${RTSP_PASS}@${ip}/h264Preview_01_${stream}`;

    // ffmpeg args:
    //  -loglevel warning         show warnings/errors but not verbose info
    //  -rtsp_transport tcp       use TCP (reliable on LAN, no UDP fragmentation)
    //  -timeout 4000000          AVOption: socket I/O timeout in microseconds (4s)
    //                            Must come BEFORE -i as an input AVOption.
    //                            (-stimeout was the old name; current ffmpeg uses -timeout)
    //  -i <url>                  input
    //  -vframes 1                capture exactly one frame
    //  -q:v 3                    JPEG quality (1=best, 31=worst; 3 is high quality)
    //  -f image2                 force image muxer
    //  pipe:1                    output to stdout
    const args = [
      '-loglevel', 'warning',
      '-rtsp_transport', 'tcp',
      '-timeout', '4000000',
      '-i', url,
      '-vframes', '1',
      '-q:v', '3',
      '-f', 'image2',
      'pipe:1',
    ];

    const chunks = [];
    const proc = spawn('ffmpeg', args, { stdio: ['ignore', 'pipe', 'pipe'] });

    proc.stdout.on('data', d => chunks.push(d));
    proc.stderr.on('data', d => {
      // Print all stderr at warning loglevel - helps diagnose stream issues
      process.stderr.write(`[ffmpeg/${stream}] ${d.toString()}`);
    });

    // Hard timeout — if camera hangs, don't block the request forever
    const timeout = setTimeout(() => {
      proc.kill('SIGKILL');
      reject(new Error(`ffmpeg timeout on ${ip}/${stream}`));
    }, 8000);

    proc.on('close', (code) => {
      clearTimeout(timeout);
      if (code !== 0 || chunks.length === 0) {
        return reject(new Error(`ffmpeg exited ${code} with no data`));
      }
      const buf = Buffer.concat(chunks);
      if (buf.length < 500) {
        return reject(new Error(`Output too small (${buf.length} bytes), likely not a valid JPEG`));
      }
      resolve(buf);
    });
  });
}

// ── Start ────────────────────────────────────────────────────────────────────

app.listen(PORT, '0.0.0.0', () => {
  console.log(`MaTouch Security Server listening on port ${PORT}`);
  console.log(`Recordings base: ${RECORDINGS}`);
  console.log(`Cameras: ${Object.keys(CAMERAS).join(', ')}`);
  console.log(`Target resolution: ${TARGET_W}x${TARGET_H}`);
});
