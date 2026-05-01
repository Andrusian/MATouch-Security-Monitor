#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include "LovyanGFX_config.h"
#include "JpegFetcher.h"

// ── Configuration ─────────────────────────────────────────────────────────────

#define SERVER_HOST             "10.0.0.22"
#define SERVER_PORT             3000

#define BURST_INTERVAL_1        60000UL    // ms between FRAMES in UPDATE1
#define BURST_INTERVAL_2_MIN    100UL      // ms floor between polls in UPDATE2 (HTTP is the real throttle)
#define UPDATE2_TIMEOUT         60000UL    // ms before UPDATE2 reverts to UPDATE1
#define EVENT_CHECK_INTERVAL    30000UL    // ms between /event polls (all modes)
#define EVENT_HOLD_DURATION     1800000UL  // 30 min event image hold

#define PREFS_NS                "secmon"
#define PREFS_CAM_KEY           "camIdx"

// Display dimensions (landscape)
#define DISP_W  480
#define DISP_H  320

// Event image overlay geometry
#define EVENT_BORDER_PX         10
#define EVENT_TS_X              (EVENT_BORDER_PX + 4)
#define EVENT_TS_Y              (EVENT_BORDER_PX + 4)

// Overlay colours (RGB565)
#define COL_ORANGE  0xFD20
#define COL_RED     0xF800
#define COL_WHITE   0xFFFF
#define COL_BLACK   0x0000
#define COL_YELLOW  0xFFE0
#define COL_GREEN  0x07e0

// ── Camera table ──────────────────────────────────────────────────────────────

struct Camera {
    const char* name;
    const char* param;   // URL ?cam= value — must match server cam key
};

static const Camera CAMERAS[] = {
    { "frontporch",  "frontporch"  },
    { "backyard",    "backyard"    },
    { "backyard2",   "backyard2"   },
    { "Driveway2",   "Driveway2"   },   // index 3 = default
    { "CourtyardV2", "CourtyardV2" },
    { "cats",        "cats"        },   // adjust param if server key differs
};
static const int NUM_CAMERAS = 6;
static const int DEFAULT_CAM = 3;   // Driveway2

// ── Mode ──────────────────────────────────────────────────────────────────────

enum class MonitorMode {
    UPDATE1,   // Default (permanent): live burst every 60 s
    UPDATE2,   // Fast burst, no throttle; auto-reverts to UPDATE1 after 60 s
    EVENT,      // Event image held on-screen; auto-reverts to UPDATE1 after 30 min
    MENU       // menu is displayed
};

// ── SecurityMonitor ───────────────────────────────────────────────────────────

class SecurityMonitor {
public:
    SecurityMonitor(LGFX* display, JpegFetcher* fetcher)
        : _display(display), _fetcher(fetcher) {}

    // ── Public API ────────────────────────────────────────────────────────────

    // Call once from setup() after WiFi is up.
    void begin() {
        _prefs.begin(PREFS_NS, false);
        _camIdx = _prefs.getInt(PREFS_CAM_KEY, DEFAULT_CAM);
        if (_camIdx < 0 || _camIdx >= NUM_CAMERAS) _camIdx = DEFAULT_CAM;
        Serial.printf("[SecMon] Starting. Camera: %s\n", CAMERAS[_camIdx].name);

        // Force immediate polls on first loop iteration
        _lastBurstPoll  = millis() - BURST_INTERVAL_1;
        _lastEventCheck = millis() - EVENT_CHECK_INTERVAL;
    }

    // Call every loop() iteration.
    void update() {
        uint32_t now = millis();

        // Event check runs in all modes
        if (now - _lastEventCheck >= EVENT_CHECK_INTERVAL) {
            _lastEventCheck = now;
            doEventCheck();
        }

        switch (_mode) {

        case MonitorMode::UPDATE1:
            if (now - _lastBurstPoll >= BURST_INTERVAL_1) {
                _lastBurstPoll = now;
                doBurstPoll();
            }
            break;

        case MonitorMode::UPDATE2:
            if (now - _update2Start >= UPDATE2_TIMEOUT) {
                Serial.println("[SecMon] UPDATE2 timeout → UPDATE1");
                _mode = MonitorMode::UPDATE1;
                _lastBurstPoll = millis() - BURST_INTERVAL_1;   // burst immediately
                break;
            }
            // HTTP round-trip (~200-500 ms) is the natural throttle.
            // BURST_INTERVAL_2_MIN just guards against rapid-fire on error.
            if (now - _lastBurstPoll >= BURST_INTERVAL_2_MIN) {
                _lastBurstPoll = now;
                doBurstPoll();
            }
            break;

        case MonitorMode::EVENT:
            // Use millis() not the stale `now` captured before doEventCheck() ran.
            // doEventCheck() sets _eventDisplayStart mid-update via an HTTP fetch,
            // so `now - _eventDisplayStart` would underflow and fire instantly.
            if (millis() - _eventDisplayStart >= EVENT_HOLD_DURATION) {
                Serial.println("[SecMon] Event hold expired → UPDATE1");
                exitEvent();
            }
            break;
        }
    }

    // Short tap — reserved for future use (e.g. camera cycle).
    void onTap(int /*x*/, int /*y*/) { }

    // Long-press anywhere except the dim corner (caller has already filtered that out).
    void clearEvent(int /*x*/, int /*y*/) {
        switch (_mode) {
        case MonitorMode::UPDATE1:
            Serial.println("[SecMon] Long-press → UPDATE2");
            enterUpdate2();

            break;
        case MonitorMode::UPDATE2:
            Serial.println("[SecMon] Long-press → UPDATE1");
            _mode = MonitorMode::UPDATE1;

            _lastBurstPoll = millis() - BURST_INTERVAL_1;
            break;
        case MonitorMode::EVENT:
            Serial.println("[SecMon] Long-press → exit event");
            exitEvent();
            break;
        }
    }

    MonitorMode mode()   const { return _mode;  }
    int         camIdx() const { return _camIdx; }

    // ── Polling ───────────────────────────────────────────────────────────────

    // Fetch a live burst frame, draw it, apply overlays.
    void doBurstPoll() {
        char url[192];
        snprintf(url, sizeof(url), "http://%s:%d/burst?cam=%s",
                 SERVER_HOST, SERVER_PORT, CAMERAS[_camIdx].param);

        FetchResult result;
        if (!_fetcher->fetchAndDrawEx(url, result)) {
            Serial.println("[SecMon] /burst fetch failed");
            return;
        }

        drawModeLabel();

        _diskAlarm   = result.diskAlarm;
        _diskUsedPct = result.diskUsedPct;

        // Disk alarm text is overlaid on top of the freshly-drawn burst frame.
        if (_diskAlarm) drawDiskAlarm();
    }

static String msToHHMMSS(const String& msStr) {
    uint32_t secs = (uint32_t)(msStr.toFloat() / 1000.0);
    uint32_t h = (secs % 86400) / 3600;
    uint32_t m = (secs % 3600)  / 60;
    uint32_t s =  secs % 60;
    char buf[9];
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u", h, m, s);
    return String(buf);
}

    // Event check — runs every 30 s in all modes.
    //
    // We pass _lastSnapshotTime as the ?last= param so the server can return
    // 204 No Content when nothing has changed (avoids sending the full JPEG).
    //
    // Server contract expected:
    //   GET /event?cam=X&last=TIMESTAMP
    //     204 No Content : no new event  → fetchAndDrawEx returns false → we do nothing
    //     200 + JPEG     : new event     → fetchAndDrawEx draws it, returns true
    //
    // If the server is not yet returning 204 (still always 200), it will redraw
    // the same JPEG every 30 s. We detect this via snapshotTime equality and
    // re-apply overlays so the yellow border is not lost.
    void doEventCheck() {
        char url[256];
        snprintf(url, sizeof(url), "http://%s:%d/event?cam=%s&last=%s",
                 SERVER_HOST, SERVER_PORT,
                 CAMERAS[_camIdx].param,
                 _lastSnapshotTime.c_str());

        FetchResult result;
        bool ok = _fetcher->fetchAndDrawEx(url, result);

        if (!ok) {
            // Expected path for 204 — no new event, screen unchanged.
            return;
        }

        _diskAlarm   = result.diskAlarm;
        _diskUsedPct = result.diskUsedPct;

        bool isNew = (!result.snapshotTime.isEmpty() &&
                       result.snapshotTime != _lastSnapshotTime);

        if (isNew) {
            // New event: image was just drawn by fetchAndDrawEx.
            Serial.printf("[SecMon] New event: %s\n", result.snapshotTime.c_str());
            _lastSnapshotTime = result.snapshotTime;
            enterEvent(msToHHMMSS(result.snapshotTime));
        } else if (_mode == MonitorMode::EVENT) {
            // Same event image was redrawn (server pre-204 fallback).
            // Re-apply overlays so the border and timestamp are not lost.
            drawEventOverlays(msToHHMMSS(result.snapshotTime));
        }
    }

    // ── Mode transitions ──────────────────────────────────────────────────────

    void enterUpdate2() {
        _mode          = MonitorMode::UPDATE2;
        _update2Start  = millis();
        _lastBurstPoll = millis() - BURST_INTERVAL_2_MIN;  // immediate first poll
    }

    // New event image has just been drawn; apply overlays and enter EVENT mode.
    void enterEvent(const String& snapshotTime) {
        Serial.printf("[SecMon] Entering EVENT mode. Snapshot: %s\n", snapshotTime.c_str());
        _mode              = MonitorMode::EVENT;
        _eventDisplayStart = millis();
        drawEventOverlays(snapshotTime);
    }

    // Return to UPDATE1; the live frame will overwrite the event image immediately.
    void exitEvent() {
        _display->clear();
        _mode          = MonitorMode::UPDATE1;
        _lastBurstPoll = millis() - BURST_INTERVAL_1;   // force immediate burst
    }

    // ── Drawing ───────────────────────────────────────────────────────────────

    void drawEventOverlays(const String& snapshotTime) {
        drawYellowBorder();
        drawEventTimestamp(snapshotTime);
        if (_diskAlarm) drawDiskAlarm();
    }

    // 10-pixel yellow border inset around the full display.
    void drawYellowBorder() {
        for (int i = 0; i < EVENT_BORDER_PX; i++) {
            _display->drawRect(i, i, DISP_W - 2 * i, DISP_H - 2 * i, COL_YELLOW);
        }
    }

    // HH:MM:SS at upper-left (inside border), black text, no background fill.
    // Handles two timestamp formats:
    //   "YYYY-MM-DD HH:MM:SS"  (ISO, space-separated)
    //   "YYYYMMDD_HHMMSS"      (filename style, underscore-separated)
    void drawEventTimestamp(const String& ts) {
        String timeStr = ts;

        Serial.printf("%s %s","Timestamp:",ts.c_str());

        int spaceIdx = ts.lastIndexOf(' ');
        if (spaceIdx >= 0 && spaceIdx + 1 < (int)ts.length()) {
            // ISO format: take everything after the space
            timeStr = ts.substring(spaceIdx + 1);
        } else {
            int underIdx = ts.lastIndexOf('_');
            if (underIdx >= 0 && (int)ts.length() >= underIdx + 7) {
                // Filename format: extract and reformat HHMMSS
                String hms = ts.substring(underIdx + 1, underIdx + 7);
                timeStr = hms.substring(0, 2) + ":" +
                          hms.substring(2, 4) + ":" +
                          hms.substring(4, 6);
            }
        }

        _display->setFont(&fonts::Font0);   // reset from any proportional font
        _display->setTextSize(2);
        _display->setTextColor(COL_YELLOW);  // black text, no background arg → transparent
        _display->setCursor(EVENT_TS_X, EVENT_TS_Y);
        _display->printf("%s %s","Event: ",timeStr.c_str());
    }

    // "Server low disk space!" centred at top of display, size-2 red text, no background.
    void drawDiskAlarm() {
        const char* msg = "Server low disk space!";
        _display->setFont(&fonts::Font0);
        _display->setTextSize(2);
        _display->setTextColor(COL_RED);    // no background arg → transparent
        int tw = strlen(msg) * 12;          // Font0 is 6px × size-2 = 12px per char
        int tx = max(0, (DISP_W - tw) / 2);
        _display->setCursor(tx, 4);
        _display->printf(msg);
    }

 void enterMenu() {
        Serial.println("[SecMon] Entering camera menu");
        _mode = MonitorMode::MENU;
        drawMenu();
    }

    // ── Camera menu ───────────────────────────────────────────────────────────

    void drawMenu() {
        _display->fillScreen(COL_BLACK);

        _display->setTextColor(COL_WHITE, COL_BLACK);
        _display->setTextSize(2);
        _display->setCursor(10, 8);
        _display->print("Select Camera");

        int rowH = 40;   // reduced from 52
        int startY = 40;
        for (int i = 0; i < NUM_CAMERAS; i++) {
            int y = startY + i * rowH;
            bool selected = (i == _camIdx);

            uint16_t bg = selected ? COL_ORANGE : 0x2104;  // dark grey for unselected
            _display->fillRect(10, y, DISP_W - 20, rowH - 4, bg);
            _display->setTextColor(COL_WHITE, bg);
            _display->setTextSize(2);
            _display->setCursor(20, y + 14);
            _display->printf("%d %s",i,CAMERAS[i].name);
             Serial.printf("[making menu] i=%d %d %s\n",i, y, CAMERAS[i].name);
        }
    }

void handleMenuTouch(int x, int y) {
    int mappedX = (x /479.)*319.;
    int rowH=40;

    Serial.printf("[handleMenuTouch] x=%d y=%d\n", x, y);

    for (int i = 0; i < NUM_CAMERAS; i++) {
        int x0 = (319-rowH) - i * rowH;
        int x1 = x0 - rowH;
        Serial.printf("[comparing to] i=%d x=%d ... x0=%d to x=%d %s\n",i, mappedX, x0, x1, CAMERAS[i].name);

        if (mappedX <= x0 && mappedX >= x1) {

            Serial.print("selected: ");
            Serial.println(i);
         
            selectCamera(i);
            drawMenu();    // provides touch feedback
            delay(500);
            _display->clear();

            _display->setFont(&fonts::Font0);   // reset from any proportional font
            _display->setTextSize(2);
            _display->setTextColor(COL_WHITE);  // black text, no background arg → transparent
            _display->setCursor(480/2-100, 320/2-20);
            _display->print("Switching Camera");
            return;
        }
    }
    Serial.println("nothing selected");

    // Tap outside rows → cancel, return to normal
    _mode = MonitorMode::UPDATE1;
}

    void selectCamera(int idx) {
        Serial.printf("[SecMon] Camera selected: %s\n", CAMERAS[idx].name);
        _camIdx = idx;
        _prefs.putInt(PREFS_CAM_KEY, _camIdx);
        _lastSnapshotTime = "";   // force redraw for new camera
        _mode             = MonitorMode::UPDATE1;
    }

    // ── Overlay rendering ─────────────────────────────────────────────────────

    void drawModeLabel() {
        _display->setFont(&fonts::Font0);   // reset from any proportional font
        _display->setTextSize(2);
        _display->setCursor(15, 15);
        if (_mode==MonitorMode::UPDATE1) {
            _display->setTextColor(COL_GREEN);  
            _display->printf("60s Update");
        }
        else if (_mode==MonitorMode::UPDATE2) { 
            _display->setTextColor(COL_ORANGE);  
            _display->print("Fast Update");
        }
    }


    void drawOverlays() {
        drawModeLabel();
        if (_diskAlarm) drawDiskAlarm();
    }




    // ── State ─────────────────────────────────────────────────────────────────

    LGFX*        _display;
    JpegFetcher* _fetcher;
    Preferences  _prefs;

    MonitorMode  _mode              = MonitorMode::UPDATE1;
    int          _camIdx            = DEFAULT_CAM;

    uint32_t     _lastBurstPoll     = 0;
    uint32_t     _lastEventCheck    = 0;
    uint32_t     _update2Start      = 0;
    uint32_t     _eventDisplayStart = 0;

    String       _lastSnapshotTime  = "";   // event dedup key and ?last= param

    bool         _diskAlarm         = false;
    int          _diskUsedPct       = -1;
};