#include <Arduino.h>
#include "LovyanGFX_config.h"
#include "WiFiProvisioner.h"
#include "OTAManager.h"
#include "TouchDimmer.h"
#include "JpegFetcher.h"
#include "SecurityMonitor.h"

// ── Globals ───────────────────────────────────────────────────────────────────

static LGFX             display;
static WiFiProvisioner  wifi;
static OTAManager       ota;
static TouchDimmer*     dimmer  = nullptr;
static JpegFetcher*     fetcher = nullptr;
static SecurityMonitor* monitor = nullptr;
static bool wifiReady = false;

// ── Touch state ───────────────────────────────────────────────────────────────

static bool     lastTouched = false;
static uint32_t touchDownAt = 0;
static int      touchDownX  = 0;
static int      touchDownY  = 0;
#define TOUCH_MIN_MS   30    // debounce
#define TOUCH_MAX_MS  800    // ignore long-press

// ── setup() ───────────────────────────────────────────────────────────────────

void setup() {
    Serial.begin(115200);
    delay(300);
    Serial.println("[Main] MaTouch Security Monitor starting");

    // Display
    display.init();
    display.setBrightness(200);
    display.fillScreen(TFT_BLACK);

    // Splash
    display.setTextColor(TFT_WHITE, TFT_BLACK);
    display.setTextSize(2);
    display.setCursor(10, 10);
    display.print("Security Monitor");
    display.setTextSize(1);
    display.setCursor(10, 40);
    display.print("Connecting to WiFi...");

    fetcher = new JpegFetcher(&display);
    monitor = new SecurityMonitor(&display, fetcher);


    // TouchDimmer — callback drives display brightness directly
    dimmer = new TouchDimmer(480, 320, [](uint8_t brightness) {
        display.setBrightness(brightness);
    });

    // WiFi — status callback echoes messages to screen
    wifiReady= wifi.begin([](const String& msg) {
        display.setTextSize(1);
        display.setTextColor(TFT_WHITE, TFT_BLACK);
        display.fillRect(10, 60, 460, 12, TFT_BLACK);
        display.setCursor(10, 60);
        display.print(msg);
    });

    // OTA
    ota.begin("matouch-secmon");

    // Security monitor state machine
    monitor->begin();

    Serial.println("[Main] Setup complete");
}

// ── loop() ────────────────────────────────────────────────────────────────────

void loop() {
    ota.handle();
    if (wifiReady) {
      wifi.maintain();
    }
    dimmer->update();

    // ── Touch handling ────────────────────────────────────────────────────────
    lgfx::touch_point_t tp[1];
    int touched = display.getTouch(tp, 1);

    if (touched) {
      // Serial.printf("[Touch] x=%d y=%d\n", tp[0].x, tp[0].y);
        if (!lastTouched) {
            // Finger just went down — latch coordinates for tap detection
            touchDownAt = millis();
            touchDownX  = tp[0].x;
            touchDownY  = tp[0].y;
            lastTouched = true;
        }
        // Feed to dimmer continuously (tracks inactivity timer)
        dimmer->onTouch(tp[0].y, tp[0].x);

    } else {
        if (lastTouched) {
            // Finger just lifted — dispatch if it was a clean tap
            uint32_t dur = millis() - touchDownAt;
            if (dur >= TOUCH_MIN_MS && dur <= TOUCH_MAX_MS) {
                // dimmer.onTouch returns true if it consumed the tap
                // (wake from dim, or double-tap dim gesture)
                bool consumed = dimmer->onTouch(touchDownX, touchDownY);
                if (!consumed) {
                    monitor->onTouch(touchDownX, touchDownY);
                }
            }
            lastTouched = false;
        }
    }

    // ── Monitor state machine ─────────────────────────────────────────────────
    // Runs regardless of dim state — image stays current when screen wakes.
    monitor->update();
}