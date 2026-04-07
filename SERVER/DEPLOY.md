# MaTouch Security Monitor — Phase B: Server Deployment

## 1. Prerequisites on Ubuntu (10.0.0.22)

```bash
# Node.js 20 LTS (if not already installed)
curl -fsSL https://deb.nodesource.com/setup_20.x | sudo -E bash -
sudo apt install -y nodejs

# FFmpeg (for RTSP burst capture)
sudo apt install -y ffmpeg

# Verify
node --version   # should be v20.x
ffmpeg -version  # should be 5.x or 6.x
```

## 2. Install the server

```bash
# Copy the server directory to your home
cp -r matouch-security-server ~/matouch-security-server
cd ~/matouch-security-server
npm install      # installs express and sharp
```

## 3. Camera name resolution (/etc/hosts)

Add these lines to /etc/hosts (already on fixed IPs so this is optional,
but makes logs more readable and lets the RTSP URLs use hostnames):

```
10.0.0.132  backyard2
10.0.0.122  frontporch
10.0.0.249  backyard
10.0.0.138  CourtyardV2
10.0.0.181  Driveway2
```

```bash
sudo nano /etc/hosts
# paste the above, save
```

## 4. Quick smoke test (before installing as a service)

```bash
cd ~/matouch-security-server
node server.js &
SERVER_PID=$!

# In another terminal (or after a moment):
node test.js --health
node test.js                     # all cameras event endpoint
node test.js --burst Driveway2   # single burst frame

# Check the test-output/ directory for the saved JPEGs
eog test-output/  # or xdg-open, feh, etc.

kill $SERVER_PID
```

## 5. Install as a systemd service

```bash
# Edit the service file if your username isn't 'dave'
nano matouch-security.service   # check User= and WorkingDirectory=

sudo cp matouch-security.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable matouch-security
sudo systemctl start matouch-security

# Check it's running
sudo systemctl status matouch-security
journalctl -u matouch-security -f   # live log
```

## 6. Firewall (UFW)

```bash
# Allow MaTouches on the LAN to reach port 3000
sudo ufw allow from 10.0.0.0/24 to any port 3000
sudo ufw status
```

## 7. Test from another machine on the LAN

```bash
# From your laptop or any LAN host:
curl -v http://10.0.0.22:3000/health
curl -o /tmp/test.jpg http://10.0.0.22:3000/event?cam=Driveway2
```

## 8. Verify the FTP camera push is working

```bash
# Check that today's directory is being populated:
ls -la /h/dave/Documents/recordings/$(date +%Y/%m/%d)/

# Expected format example:
# Driveway2_00_20260407143022.jpg
# frontporch_00_20260407142011.jpg
```

## 9. Notes on RTSP stream paths

Reolink cameras typically expose:
  rtsp://viewer:tarzan@<ip>/h264Preview_01_sub   ← "fluent" (lower res, ~640x360)
  rtsp://viewer:tarzan@<ip>/h264Preview_01_main  ← main stream (full res)

The server tries `sub` first (faster, lower load on camera), falls back to `main`.
You can test manually:
```bash
ffmpeg -rtsp_transport tcp -stimeout 4000000 \
  -i rtsp://viewer:tarzan@10.0.0.181/h264Preview_01_sub \
  -vframes 1 /tmp/driveway_test.jpg
```
If `sub` doesn't work on a particular camera model, note it here and we can
hard-code that camera to use `main` only.

## 10. Disk space alarm

The server returns these headers on every response:
  X-Disk-Used-Pct: 63
  X-Disk-Free-GB:  1301.6
  X-Disk-Alarm:    0    (becomes 1 at 95%)

The MaTouch will read X-Disk-Used-Pct and X-Disk-Alarm and display
a warning overlay when alarm is set.
