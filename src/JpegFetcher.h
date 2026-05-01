#pragma once
#include "LovyanGFX_config.h"
#include <HTTPClient.h>

// Result returned by fetchAndDrawEx().
// snapshotTime is the raw X-Snapshot-Time header string — compare with != to
// detect a new image; no need to parse the number.
struct FetchResult {
    bool    ok           = false;
    String  snapshotTime = "";    // X-Snapshot-Time header (empty if absent)
    bool    diskAlarm    = false; // true when X-Disk-Alarm: 1
    int     diskUsedPct  = -1;   // X-Disk-Used-Pct (-1 if absent)
};

class JpegFetcher {
public:
    JpegFetcher(LGFX* display) : _display(display) {}

    // Original API — unchanged, calls through to fetchAndDrawEx.
    bool fetchAndDraw(const char* url, int x = 0, int y = 0,
                      int maxW = 480, int maxH = 320,
                      bool scale = true) {
        FetchResult dummy;
        return fetchAndDrawEx(url, dummy, x, y, maxW, maxH, scale);
    }

    // Extended API — same behaviour but also fills in result headers.
    bool fetchAndDrawEx(const char* url, FetchResult& result,
                        int x = 0, int y = 0,
                        int maxW = 480, int maxH = 320,
                        bool scale = true) {
        result = FetchResult{};   // clear

        HTTPClient http;
        http.begin(url);
        http.setTimeout(10000);

        // Must declare desired headers BEFORE GET() or http.header() returns "".
        static const char* TRACKED[] = {
            "X-Snapshot-Time", "X-Disk-Alarm", "X-Disk-Used-Pct"
        };
        http.collectHeaders(TRACKED, 3);

        int code = http.GET();
        if (code != HTTP_CODE_OK) {
            Serial.printf("[JpegFetcher] HTTP GET failed: %d\n", code);
            http.end();
            return false;
        }

        // ── Read headers we care about ────────────────────────────────────
        result.snapshotTime = http.header("X-Snapshot-Time");
        result.diskAlarm    = (http.header("X-Disk-Alarm") == "1");
        String pct          = http.header("X-Disk-Used-Pct");
        if (pct.length() > 0) result.diskUsedPct = pct.toInt();

        // ── Buffer the body ───────────────────────────────────────────────
        int len     = http.getSize();
        int bufSize = (len > 0) ? len : 150000;

        uint8_t* buf = (uint8_t*)heap_caps_malloc(bufSize, MALLOC_CAP_SPIRAM);
        if (!buf) {
            Serial.printf("[JpegFetcher] PSRAM alloc failed for %d bytes\n", bufSize);
            http.end();
            return false;
        }

        WiFiClient* stream = http.getStreamPtr();
        int bytesRead = 0;
        uint32_t deadline = millis() + 10000;

        while ((http.connected() || stream->available()) &&
               bytesRead < bufSize &&
               millis() < deadline) {
            int avail = stream->available();
            if (avail) {
                bytesRead += stream->readBytes(buf + bytesRead, avail);
            } else {
                delay(1);
            }
        }

        http.end();
    //    Serial.printf("[JpegFetcher] Fetched %d bytes  snap=%s  alarm=%d\n",
    //                  bytesRead,
    //                  result.snapshotTime.c_str(),
    //                  result.diskAlarm ? 1 : 0);

        // ── Decode and draw ───────────────────────────────────────────────

        if (bytesRead > 0) {
            int imgW = 0, imgH = 0;
            for (int i = 0; i < bytesRead - 8; i++) {
                if (buf[i] == 0xFF &&
                   (buf[i+1] == 0xC0 || buf[i+1] == 0xC2)) {
                    imgH = (buf[i+5] << 8) | buf[i+6];
                    imgW = (buf[i+7] << 8) | buf[i+8];
                }
            }
        //    Serial.printf("[JpegFetcher] Image: %dx%d, target: %dx%d\n",
        //                  imgW, imgH, maxW, maxH);

            if (scale && imgW > 0 && (imgW > maxW || imgH > maxH)) {
                float sx = (float)maxW / imgW;
                float sy = (float)maxH / imgH;
                float s  = min(sx, sy);
                int drawW = (int)(imgW * s);
                int drawH = (int)(imgH * s);
                int offX  = x + (maxW - drawW) / 2;
                int offY  = y + (maxH - drawH) / 2;
                Serial.printf("[JpegFetcher] Scale: %.3f  output: %dx%d @ (%d,%d)\n",
                              s, drawW, drawH, offX, offY);
                _display->drawJpg(buf, bytesRead,
                                  offX, offY,
                                  drawW, drawH,
                                  0, 0,
                                  s, s);
            } else {
                _display->drawJpg(buf, bytesRead, x, y, maxW, maxH);
            }
        }

        heap_caps_free(buf);
        result.ok = (bytesRead > 0);
        return result.ok;
    }

private:
    LGFX* _display;
};