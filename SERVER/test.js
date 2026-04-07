#!/usr/bin/env node
'use strict';

// Phase A test script
// Run this on the server (or any machine that can reach 10.0.0.22:3000)
// to verify both endpoints before touching the MaTouch.
//
// Usage:
//   node test.js                          # test all cameras, event endpoint
//   node test.js --burst Driveway2        # test burst on one camera
//   node test.js --health                 # check health endpoint
//
// Output images are written to ./test-output/

const http = require('http');
const fs   = require('fs');
const path = require('path');

const HOST    = process.env.SERVER || '10.0.0.22';
const PORT    = process.env.PORT   || 3000;
const OUTDIR  = path.join(__dirname, 'test-output');

const CAMERAS = ['frontporch', 'backyard', 'backyard2', 'Driveway2', 'CourtyardV2'];

fs.mkdirSync(OUTDIR, { recursive: true });

function fetch(urlPath) {
  return new Promise((resolve, reject) => {
    const url = `http://${HOST}:${PORT}${urlPath}`;
    process.stdout.write(`  GET ${url} ... `);
    const req = http.get(url, (res) => {
      const chunks = [];
      res.on('data', d => chunks.push(d));
      res.on('end', () => {
        const body = Buffer.concat(chunks);
        console.log(`${res.statusCode} (${body.length} bytes)`);
        // Print custom headers
        ['x-disk-used-pct','x-disk-free-gb','x-disk-alarm'].forEach(h => {
          if (res.headers[h] !== undefined) {
            console.log(`    ${h}: ${res.headers[h]}`);
          }
        });
        resolve({ status: res.statusCode, body, headers: res.headers });
      });
    });
    req.on('error', reject);
    req.setTimeout(15000, () => { req.destroy(); reject(new Error('timeout')); });
  });
}

async function testHealth() {
  console.log('\n── Health ──');
  const r = await fetch('/health');
  try { console.log(JSON.parse(r.body.toString())); } catch {}
}

async function testEvent(cam) {
  const r = await fetch(`/event?cam=${cam}`);
  if (r.status === 200 && r.body.length > 100) {
    const outFile = path.join(OUTDIR, `event_${cam}.jpg`);
    fs.writeFileSync(outFile, r.body);
    console.log(`    → saved ${outFile}`);
  }
}

async function testBurst(cam) {
  const r = await fetch(`/burst?cam=${cam}`);
  if (r.status === 200 && r.body.length > 100) {
    const outFile = path.join(OUTDIR, `burst_${cam}.jpg`);
    fs.writeFileSync(outFile, r.body);
    console.log(`    → saved ${outFile}`);
  }
}

async function main() {
  const args = process.argv.slice(2);

  if (args.includes('--health')) {
    await testHealth();
    return;
  }

  if (args.includes('--burst')) {
    const cam = args[args.indexOf('--burst') + 1] || 'Driveway2';
    console.log(`\n── Burst: ${cam} ──`);
    await testBurst(cam);
    return;
  }

  await testHealth();

  console.log('\n── Event endpoint: all cameras ──');
  for (const cam of CAMERAS) {
    await testEvent(cam);
  }

  console.log('\n── Burst endpoint: Driveway2 (single frame) ──');
  await testBurst('Driveway2');

  console.log(`\nImages written to ${OUTDIR}/`);
  console.log('Open them in an image viewer to verify scaling and quality.');
}

main().catch(err => { console.error(err); process.exit(1); });
