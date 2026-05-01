#include <Arduino.h>
#include "LovyanGFX_config.h"
#include "WiFiProvisioner.h"
#include "OTAManager.h"
#include "TouchDimmer.h"
#include "SecurityMonitor.h"

// ── Globals ───────────────────────────────────────────────────────────────────

static LGFX             display;
static WiFiProvisioner  wifi;
static OTAManager       ota;
static TouchDimmer*     dimmer  = nullptr;
static JpegFetcher*     fetcher = nullptr;
static SecurityMonitor* monitor = nullptr;
static bool             wifiReady = false;

// ── Touch configuration ───────────────────────────────────────────────────────

#define TOUCH_DEBOUNCE_MS    30    // ignore taps shorter than this
#define TOUCH_LONGPRESS_MS  600    // finger held this long → long-press
#define TOUCH_TAP_MAX_MS    599    // clean tap upper bound (< TOUCH_LONGPRESS_MS)

// Dim corner zone — touch coordinates are NOT the same as drawing coordinates.
// TouchDimmer places its corner at low-x / high-y in touch space:
//   x <= CORNER_PX  &&  y >= (320 - CORNER_PX)
#define DIM_CORNER_PX   80

static bool     lastTouched    = false;
static uint32_t touchDownAt    = 0;
static int      touchDownX     = 0;
static int      touchDownY     = 0;
static bool     longPressFired = false;   // prevents repeat firing while held


// ── setup() ───────────────────────────────────────────────────────────────────

void setup() {
    Serial.begin(115200);
    delay(1500);
    Serial.println("[Main] MaTouch Security Monitor 2.0 starting");

    display.init();
    display.setBrightness(200);
    display.fillScreen(TFT_BLACK);

    display.setTextColor(TFT_WHITE, TFT_BLACK);
    display.setTextSize(2);
    display.setCursor(10, 10);
    display.print("Security Monitor 2.0");
    display.setTextSize(1);
    display.setCursor(10, 40);
    display.print("Connecting to WiFi...");

    fetcher = new JpegFetcher(&display);
    monitor = new SecurityMonitor(&display, fetcher);

    dimmer = new TouchDimmer(480, 320, [](uint8_t brightness) {
        display.setBrightness(brightness);
    });

    wifiReady = wifi.begin([](const String& msg) {
        display.setTextSize(1);
        display.setTextColor(TFT_WHITE, TFT_BLACK);
        display.fillRect(10, 60, 460, 12, TFT_BLACK);
        display.setCursor(10, 60);
        display.print(msg);
    });

    ota.begin("matouch-secmon");
    monitor->begin();

    Serial.println("[Main] Setup complete");
}


// ── Helpers ───────────────────────────────────────────────────────────────────

static bool inDimCorner(int x, int y) {
    Serial.printf("DIM test: %d %d\n",x,y);
    return (x <= DIM_CORNER_PX) && (y >= (320 - DIM_CORNER_PX));
}

void centerMessage(const char * text) {
        display.setFont(&fonts::Font0);   // reset from any proportional font
        display.setTextSize(2);
        display.setTextColor(COL_WHITE);  // black text, no background arg → transparent
        display.setCursor(480/2-100, 320/2-20);
        display.printf(text);
}

// ── loop() ────────────────────────────────────────────────────────────────────

void loop() {
    ota.handle();
    if (wifiReady) wifi.maintain();
    dimmer->update();

    // ── Touch handling ────────────────────────────────────────────────────────
    lgfx::touch_point_t tp[1];
    bool touched = display.getTouch(tp, 1);

    if (touched) {
        if (!lastTouched) {
            // Finger just went down
            touchDownAt    = millis();
            touchDownX     = tp[0].x;
            touchDownY     = tp[0].y;
            lastTouched    = true;
            longPressFired = false;
        }

        // Feed to dimmer continuously (keeps inactivity timer alive)
        dimmer->onTouch(tp[0].y, tp[0].x);


        if (monitor->mode()==MonitorMode::MENU) {
            Serial.printf("menu: (%d,%d)\n",tp[0].x,tp[0].y);

            monitor->handleMenuTouch(tp[0].x,tp[0].y);
        }
        else if (monitor->mode()==MonitorMode::EVENT) {
            monitor->clearEvent(touchDownX, touchDownY);
            lastTouched = false;
            Serial.printf("event touch: (%d,%d)\n",tp[0].x,tp[0].y);
        } 
        else if ((monitor->mode()==MonitorMode::UPDATE1) || (monitor->mode()==MonitorMode::UPDATE2)) {
            if (tp[0].y<50) {
               Serial.printf("enter menu: (%d,%d)\n",tp[0].x,tp[0].y);
                monitor->enterMenu();
            }

            else if ((monitor->mode()==MonitorMode::UPDATE1)&&(tp[0].y>260)&&(tp[0].x>80)) {
                monitor->enterUpdate2();
                display.clear();
                centerMessage("Entering fast mode.");
                delay(500);
            }
            else if ((monitor->mode()==MonitorMode::UPDATE2)&&(tp[0].y>260)&&(tp[0].x>80)) {
                monitor->_mode = MonitorMode::UPDATE1;
                display.clear();
                centerMessage("Entering slow mode.");
                delay(500);
            }

            // check for lower right dim corner

            else if ((tp[0].y>260)&&(tp[0].x<80)) {
                if (dimmer->isDimmed()) {
                    dimmer->_wake();
                }
                else {
                    // dim the screen
                    dimmer->_dim();
                }
            }
        }
    }

    // main update for the screen.

    monitor->update();
}