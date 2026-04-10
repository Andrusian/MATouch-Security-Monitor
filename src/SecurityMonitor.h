#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include "LovyanGFX_config.h"
#include "JpegFetcher.h"
#define IMAGE_ROTATION 270

// ── Configuration ─────────────────────────────────────────────────────────────

#define SERVER_HOST     "10.0.0.22"
#define SERVER_PORT     3000
#define EVENT_INTERVAL  10000   // ms between /event polls in normal mode
#define BURST_INTERVAL  1000    // ms between /burst polls
#define BURST_TIMEOUT   60000   // ms before burst mode auto-exits
#define PREFS_NS        "secmon"
#define PREFS_CAM_KEY   "camIdx"

// Display dimensions
#define DISP_W  480
#define DISP_H  320

// Touch zones (landscape, USB on top)
#define TOUCH_EDGE_W    60      // px from left edge → camera menu tap zone
#define TOUCH_CENTER_X1 120     // centre-tap zone x range
#define TOUCH_CENTER_X2 360
#define TOUCH_CENTER_Y1  80
#define TOUCH_CENTER_Y2 240

// Overlay colours
#define COL_ORANGE  0xFD20      // TFT 16-bit orange
#define COL_RED     0xF800
#define COL_WHITE   0xFFFF
#define COL_BLACK   0x0000
#define COL_YELLOW  0xFFE0

// ── Camera table ──────────────────────────────────────────────────────────────

struct Camera {
    const char* name;
    const char* param;   // URL query value (matches server cam key)
};

static const Camera CAMERAS[] = {
    { "frontporch",  "frontporch"  },
    { "backyard",    "backyard"    },
    { "backyard2",   "backyard2"   },
    { "Driveway2",   "Driveway2"   },   // index 3 = default
    { "CourtyardV2", "CourtyardV2" },
};
static const int NUM_CAMERAS = 5;
static const int DEFAULT_CAM = 3;   // Driveway2
bool _burstExitRequested = false;

// ── Mode enum ─────────────────────────────────────────────────────────────────

enum class MonitorMode { NORMAL, BURST, MENU };

// ── SecurityMonitor ───────────────────────────────────────────────────────────

class SecurityMonitor {
public:
    SecurityMonitor(LGFX* display, JpegFetcher* fetcher)
        : _display(display), _fetcher(fetcher) {}

    // Call once from setup() after WiFi is up.
    void begin() {
        _prefs.begin(PREFS_NS, false);
        _camIdx = _prefs.getInt(PREFS_CAM_KEY, DEFAULT_CAM);
        if (_camIdx < 0 || _camIdx >= NUM_CAMERAS) _camIdx = DEFAULT_CAM;
        Serial.printf("[SecMon] Starting. Camera: %s\n", CAMERAS[_camIdx].name);

        // Force immediate first fetch
        _lastEventPoll = millis() - EVENT_INTERVAL;
    }

    // Call from loop(). Drives polling and mode timeouts.
    void update() {
        uint32_t now = millis();

        switch (_mode) {

        case MonitorMode::NORMAL:
            if (now - _lastEventPoll >= EVENT_INTERVAL) {
                _lastEventPoll = now;
                pollEvent();
            }
            break;

        case MonitorMode::BURST:
            if (now - _burstStart >= BURST_TIMEOUT) {
                exitBurst();
                break;
            }
            // Check for exit touch is handled in onTouch() but since
            // we're blocking on HTTP, use a flag set by onTouch() instead
            if (_burstExitRequested) {
                _burstExitRequested = false;
                exitBurst();
                break;
            }
            if (now - _lastBurstPoll >= BURST_INTERVAL) {
                _lastBurstPoll = now;
                pollBurst();
            }
            break;


        case MonitorMode::MENU:
            // Menu is purely touch-driven; nothing to poll.
            break;
        }
    }

    // Call from your touch handler in loop().
    // x, y are raw display coordinates; tapped = true on finger-down.
    void onTouch(int x, int y) {
        if (_mode == MonitorMode::MENU) {
            // Menu handles its own touch — see handleMenuTouch()
            handleMenuTouch(x, y);
            return;
        }
        if (_mode == MonitorMode::BURST) {
           _burstExitRequested = true;
            return;
        }

        // Left-edge tap → camera selection menu
        if (y < TOUCH_EDGE_W) {
            enterMenu();
            return;
        }

        // Centre tap → toggle burst mode
        if (x >= TOUCH_CENTER_X1 && x <= TOUCH_CENTER_X2 &&
            y >= TOUCH_CENTER_Y1 && y <= TOUCH_CENTER_Y2) {
            if (_mode == MonitorMode::BURST) {
                exitBurst();
            } else {
                enterBurst();
            }
            return;
        }
    }

    MonitorMode mode() const { return _mode; }
    int camIdx()       const { return _camIdx; }

private:

    // ── Polling ───────────────────────────────────────────────────────────────

    void pollEvent() {
        char url[128];
        snprintf(url, sizeof(url), "http://%s:%d/event?cam=%s",
                 SERVER_HOST, SERVER_PORT, CAMERAS[_camIdx].param);

        FetchResult result;
        bool ok = _fetcher->fetchAndDrawEx(url, result);
        if (!ok) {
 //           Serial.println("[SecMon] /event fetch failed");
            return;
        }

        // Update disk alarm state
        _diskAlarm   = result.diskAlarm;
        _diskUsedPct = result.diskUsedPct;


        // Skip overlay redraw if image didn't change
        bool newImage = (result.snapshotTime != _lastSnapshotTime);
        if (newImage) {
            _lastSnapshotTime = result.snapshotTime;
            _isStale = false;   // fresh image clears stale flag
            Serial.printf("[SecMon] New image: %s\n", _lastSnapshotTime.c_str());
        } else {
//            Serial.println("[SecMon] Image unchanged, skipping redraw");
            return;   // don't redraw overlays either — screen is already correct
        }

        drawOverlays();
    }

    void pollBurst() {
        char url[128];
        snprintf(url, sizeof(url), "http://%s:%d/burst?cam=%s",
                 SERVER_HOST, SERVER_PORT, CAMERAS[_camIdx].param);

        FetchResult result;
        bool ok = _fetcher->fetchAndDrawEx(url, result);
        if (!ok) {
            Serial.println("[SecMon] /burst fetch failed");
            return;
        }

        _diskAlarm   = result.diskAlarm;
        _diskUsedPct = result.diskUsedPct;
        // Every burst frame is a new image; snapshotTime not used for dedup here.
        drawOverlays();
    }

    // ── Mode transitions ──────────────────────────────────────────────────────

    void enterBurst() {
        Serial.println("[SecMon] Entering burst mode");
        drawModeLabel();
        _mode          = MonitorMode::BURST;
        _burstStart    = millis();
        _lastBurstPoll = millis() - BURST_INTERVAL;  // immediate first poll
    }

    void exitBurst() {
        Serial.println("[SecMon] Exiting burst mode");
        _mode    = MonitorMode::NORMAL;
        _isStale = true;

        // Redraw last event image to clear burst frame, then overlay "Stale"
        _lastEventPoll = millis() - EVENT_INTERVAL;  // force event poll immediately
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

        int rowH = 52;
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
    int rowH=52;

    Serial.printf("[handleMenuTouch] x=%d y=%d\n", x, y);

    for (int i = 0; i < NUM_CAMERAS; i++) {
        int x0 = (319-52) - i * rowH;
        int x1 = x0 - rowH;
        Serial.printf("[comparing to] i=%d x=%d ... x0=%d to x=%d %s\n",i, mappedX, x0, x1, CAMERAS[i].name);

        if (mappedX <= x0 && mappedX >= x1) {

            Serial.print("selected: ");
            Serial.println(i);
            selectCamera(i);
            return;
        }
    }
    Serial.println("nothing selected");

    // Tap outside rows → cancel, return to normal
    _mode = MonitorMode::NORMAL;
    _lastEventPoll = millis() - EVENT_INTERVAL;
}

    void selectCamera(int idx) {
        Serial.printf("[SecMon] Camera selected: %s\n", CAMERAS[idx].name);
        _camIdx = idx;
        _prefs.putInt(PREFS_CAM_KEY, _camIdx);
        _lastSnapshotTime = "";   // force redraw for new camera
        _isStale          = false;
        _mode             = MonitorMode::NORMAL;
        _lastEventPoll    = millis() - EVENT_INTERVAL;  // fetch immediately
    }

    // ── Overlay rendering ─────────────────────────────────────────────────────

    void drawOverlays() {
        drawModeLabel();
        drawCameraLabel();
        if (_diskAlarm) drawDiskAlarm();
    }

    // "Current" or "Stale" rotated vertically along the left edge
    void drawModeLabel() {
        // Draw a narrow vertical strip on the left edge
        const char* label  = _isStale ? "Stale" : "Current";
        uint16_t    colour = _isStale ? COL_RED : COL_ORANGE;


    _display->setTextColor(colour);
    _display->setTextSize(2);
    _display->drawString(label, 10, 160, &fonts::FreeSans9pt7b);

    }

    // Camera name — small text, bottom-left
    void drawCameraLabel() {

    }

    // Disk alarm — small red warning, bottom-right
    void drawDiskAlarm() {
        char buf[24];
        snprintf(buf, sizeof(buf), "DISK %d%%", _diskUsedPct);
        _display->setTextSize(1);
        _display->setTextColor(COL_RED, COL_BLACK);
        int tw = strlen(buf) * 6;   // approx 6px per char at size 1
        _display->setCursor(DISP_W - tw - 4, DISP_H - 12);
        _display->print(buf);
    }

    // ── State ─────────────────────────────────────────────────────────────────

    LGFX*        _display;
    JpegFetcher* _fetcher;
    Preferences  _prefs;

    MonitorMode  _mode          = MonitorMode::NORMAL;
    int          _camIdx        = DEFAULT_CAM;

    // Normal mode
    uint32_t     _lastEventPoll = 0;
    String       _lastSnapshotTime = "";
    bool         _isStale       = false;

    // Burst mode
    uint32_t     _burstStart    = 0;
    uint32_t     _lastBurstPoll = 0;

    // Disk health
    bool         _diskAlarm     = false;
    int          _diskUsedPct   = -1;
};