#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <time.h>
#include <Arduino_GFX_Library.h>
#include "moon_texture.h"

extern "C" {
#include <lua.h>
#include <lualib.h>
#include <lauxlib.h>
}

const char* NTP_SERVER = "pool.ntp.org";
const char* MDNS_HOST  = "moonmood"; // Accessible at http://moonmood.local/

// --- Tenstar ESP32-C3 Super Mini Pins ---
const int LED_PIN  = 8;
const int LED_ON   = LOW;
const int LED_OFF  = HIGH;
const int BOOT_BTN = 9;

// --- GC9A01 Display & Canvas (Wiring: DC=3, CS=5, SCK=6, MOSI=7, RST=4) ---
Arduino_DataBus *bus = new Arduino_ESP32SPI(3, 5, 6, 7, GFX_NOT_DEFINED);
Arduino_GFX *gfx = new Arduino_GC9A01(bus, 4, 0 /* rotation */, true /* IPS */);
Arduino_Canvas *moonCanvas = new Arduino_Canvas(240, 240, gfx);

const int SCREEN_SIZE = 240;
const int CENTER      = 120;
const int MOON_RADIUS = 90;

enum MoonTint { TINT_NORMAL = 0, TINT_BLUE = 1, TINT_BLOOD = 2 };
float globalBrightness = 1.0f;

// --- Shared Live State ---
double currentLunarAge = 0.0;
int    currentTint     = 0;
float  currentTiltDeg  = 0.0f;
String currentTopLabel = "INITIALIZING";
String currentBotLabel = "";
String altBotLabel     = "";
bool   showAltBottom   = false;

struct ArcConfig {
    int val[4]        = {3, 3, 3, 2}; // 0=Mood(TL), 1=Energy(BL), 2=Sleep(TR), 3=Stress(BR)
    uint32_t color[4] = {0x38BDF8, 0x34D399, 0xA78BFA, 0xF87171};
} arcState;

lua_State *L = nullptr;
WebServer server(80);
Preferences prefs;
File uploadFile;
bool reloadRequested = false;
bool isAPMode = false;
String replOutputBuffer = "";

const char FALLBACK_IDE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><body style="background:#0d1117;color:#e6edf3;font-family:monospace;padding:20px;">
<h3>LittleFS Recovery Uploader</h3>
<p>Upload <b>/ide.html</b>, <b>/index.html</b>, <b>/setup.html</b>, or <b>/init.lua</b>:</p>
<input id="fn" value="/ide.html" style="padding:6px;width:200px;"><br><br>
<textarea id="txt" style="width:100%;height:60vh;background:#161b22;color:#c9d1d9;"></textarea><br><br>
<button onclick="const fd=new FormData();fd.append('file',new Blob([txt.value]),fn.value);fetch('/upload?file='+encodeURIComponent(fn.value),{method:'POST',body:fd}).then(r=>r.text()).then(alert)">Upload File</button>
</body></html>
)rawliteral";

// --- Fast C++ LUT Shader ---
uint16_t computeShadedRGB565(uint8_t lum, bool isLit, MoonTint tint) {
    if (lum == 0) return 0x0000;
    float base = lum * (isLit ? 1.0f : 0.18f) * globalBrightness;
    uint8_t r, g, b;
    if (tint == TINT_BLUE) {
        r = (uint8_t)(base * 0.45f);
        g = (uint8_t)(base * 0.78f);
        b = (uint8_t)min(255.0f, base * 1.25f);
    } else if (tint == TINT_BLOOD) {
        r = (uint8_t)min(255.0f, base * 1.15f);
        g = (uint8_t)(base * 0.28f);
        b = (uint8_t)(base * 0.18f);
    } else {
        r = (uint8_t)base;
        g = (uint8_t)(base * 0.96f);
        b = (uint8_t)(base * 0.88f);
    }
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

uint16_t scaleHexToRGB565(uint32_t hex, float factor) {
    factor = constrain(factor, 0.0f, 1.0f);
    uint8_t r = (uint8_t)(((hex >> 16) & 0xFF) * factor);
    uint8_t g = (uint8_t)(((hex >> 8)  & 0xFF) * factor);
    uint8_t b = (uint8_t)(( hex        & 0xFF) * factor);
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

void drawCenteredText(const char* text, int y, uint16_t color) {
    if (!text || text[0] == '\0') return;
    moonCanvas->setTextSize(1);
    moonCanvas->setTextColor(color);
    int16_t x1, y1; uint16_t w, h;
    moonCanvas->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
    moonCanvas->setCursor(CENTER - (w / 2), y);
    moonCanvas->print(text);
}

void redrawBottomBanner() {
    moonCanvas->fillRect(20, 218, 200, 18, 0x0000);
    uint8_t textVal = (uint8_t)(180.0f * globalBrightness);
    uint16_t textColor = ((textVal & 0xF8) << 8) | ((textVal & 0xFC) << 3) | (textVal >> 3);
    const char* activeBot = (showAltBottom && altBotLabel.length() > 0)
        ? altBotLabel.c_str()
        : currentBotLabel.c_str();
    drawCenteredText(activeBot, 222, textColor);
}

void drawMoodArcs() {
    const float startDeg[4] = {196.0f, 108.0f, 288.0f, 16.0f};
    const float spanDeg     = 56.0f;
    const int rInner = 95, rOuter = 101;

    for (int i = 0; i < 4; i++) {
        int v = constrain(arcState.val[i], 1, 5);
        float activeDeg = spanDeg * (v / 5.0f);
        uint16_t trackCol  = scaleHexToRGB565(arcState.color[i], 0.16f * globalBrightness);
        uint16_t activeCol = scaleHexToRGB565(arcState.color[i], 0.95f * globalBrightness);

        for (float d = 0.0f; d <= spanDeg; d += 1.0f) {
            bool isFilled = (i == 0 || i == 1) ? (d >= (spanDeg - activeDeg)) : (d <= activeDeg);
            float rad = (startDeg[i] + d) * (PI / 180.0f);
            float cosA = cosf(rad), sinA = sinf(rad);
            uint16_t col = isFilled ? activeCol : trackCol;
            for (int r = rInner; r <= rOuter; r++) {
                moonCanvas->drawPixel(CENTER + (int)roundf(r * cosA), CENTER + (int)roundf(r * sinA), col);
            }
        }
    }
}

void renderMoonNative(double lunarAge, MoonTint tint, const char* topLabel, const char* bottomLabel, float tiltDeg) {
    currentLunarAge = lunarAge;
    currentTint     = (int)tint;
    currentTiltDeg  = tiltDeg;
    currentTopLabel = topLabel ? String(topLabel) : "";
    currentBotLabel = bottomLabel ? String(bottomLabel) : "";

    uint16_t litLUT[256], shadowLUT[256];
    for (int i = 0; i < 256; i++) {
        litLUT[i]    = computeShadedRGB565((uint8_t)i, true, tint);
        shadowLUT[i] = computeShadedRGB565((uint8_t)i, false, tint);
    }

    const double SYNODIC_MONTH = 29.53058867;
    double cosPhase = cos((lunarAge / SYNODIC_MONTH) * 2.0 * PI);
    bool waxing     = (lunarAge < (SYNODIC_MONTH / 2.0));

    float tiltRad = tiltDeg * (PI / 180.0f);
    float cosT    = cosf(tiltRad);
    float sinT    = sinf(tiltRad);
    float texScale = 105.0f / (float)MOON_RADIUS;

    moonCanvas->fillScreen(0x0000);
    for (int y = -MOON_RADIUS; y <= MOON_RADIUS; y++) {
        int py = CENTER + y;
        int maxHalfWidth = (int)sqrt((double)(MOON_RADIUS * MOON_RADIUS - y * y));

        for (int x = -maxHalfWidth; x <= maxHalfWidth; x++) {
            int px = CENTER + x;

            float rx =  x * cosT + y * sinT;
            float ry = -x * sinT + y * cosT;

            double halfW_rot   = sqrt(max(0.0, (double)(MOON_RADIUS * MOON_RADIUS) - (double)(ry * ry)));
            double terminatorX = halfW_rot * cosPhase;
            bool isLit = waxing ? (rx >= terminatorX) : (rx <= -terminatorX);

            int texX = constrain(CENTER + (int)roundf(rx * texScale), 0, SCREEN_SIZE - 1);
            int texY = constrain(CENTER + (int)roundf(ry * texScale), 0, SCREEN_SIZE - 1);
            uint8_t lum = pgm_read_byte(&moon_texture[texY * SCREEN_SIZE + texX]);
            moonCanvas->drawPixel(px, py, isLit ? litLUT[lum] : shadowLUT[lum]);
        }
    }

    drawMoodArcs();

    uint8_t textVal = (uint8_t)(180.0f * globalBrightness);
    uint16_t textColor = ((textVal & 0xF8) << 8) | ((textVal & 0xFC) << 3) | (textVal >> 3);
    drawCenteredText(topLabel, 10, textColor);
    redrawBottomBanner();
    moonCanvas->flush();
}

void triggerWiFiReset() {
    prefs.begin("wifi", false);
    prefs.clear();
    prefs.end();
    WiFi.disconnect(true, true);
    delay(500);
    ESP.restart();
}

// --- Lua C Bindings (moon.*) ---
static int l_moon_render(lua_State *L) {
    renderMoonNative(luaL_checknumber(L, 1),
                     (MoonTint)(int)luaL_optnumber(L, 2, 0),
                     luaL_optstring(L, 3, ""),
                     luaL_optstring(L, 4, ""),
                     (float)luaL_optnumber(L, 5, 0.0));
    return 0;
}

static int l_moon_set_alt_bottom(lua_State *L) {
    altBotLabel = String(luaL_optstring(L, 1, ""));
    redrawBottomBanner();
    moonCanvas->flush();
    return 0;
}

static int l_moon_ip(lua_State *L) {
    lua_pushstring(L, WiFi.localIP().toString().c_str());
    return 1;
}

static int l_moon_arcs(lua_State *L) {
    for (int i = 0; i < 4; i++) {
        if (!lua_isnoneornil(L, i + 1)) arcState.val[i] = constrain((int)luaL_checknumber(L, i + 1), 1, 5);
        if (!lua_isnoneornil(L, i + 5)) arcState.color[i] = (uint32_t)luaL_checknumber(L, i + 5);
    }
    drawMoodArcs();
    moonCanvas->flush();
    return 0;
}

static int l_moon_pulse(lua_State *L) {
    return 0;
}

static int l_moon_fs_write(lua_State *L) {
    File f = LittleFS.open(luaL_checkstring(L, 1), "w");
    if (!f) { lua_pushboolean(L, false); return 1; }
    f.print(luaL_checkstring(L, 2));
    f.close();
    lua_pushboolean(L, true);
    return 1;
}

static int l_moon_fs_append(lua_State *L) {
    File f = LittleFS.open(luaL_checkstring(L, 1), "a");
    if (!f) { lua_pushboolean(L, false); return 1; }
    f.println(luaL_checkstring(L, 2));
    f.close();
    lua_pushboolean(L, true);
    return 1;
}

static int l_moon_fs_read(lua_State *L) {
    const char* path = luaL_checkstring(L, 1);
    if (!LittleFS.exists(path)) { lua_pushnil(L); return 1; }
    File f = LittleFS.open(path, "r");
    String content = f.readString();
    f.close();
    lua_pushstring(L, content.c_str());
    return 1;
}

static int l_moon_brightness(lua_State *L) {
    globalBrightness = constrain((float)luaL_checknumber(L, 1), 0.0f, 1.0f);
    return 0;
}

static int l_moon_rotation(lua_State *L) {
    int r = (int)luaL_checknumber(L, 1) & 3;
    gfx->setRotation(r);
    moonCanvas->setRotation(r);
    return 0;
}

static int l_moon_time(lua_State *L) {
    time_t now; time(&now);
    lua_pushnumber(L, (lua_Number)now);
    return 1;
}

static int l_moon_localtime(lua_State *L) {
    time_t now; time(&now);
    now += (time_t)(luaL_optnumber(L, 1, 0.0) * 3600.0);
    struct tm t; gmtime_r(&now, &t);
    lua_newtable(L);
    lua_pushinteger(L, t.tm_hour);        lua_setfield(L, -2, "hour");
    lua_pushinteger(L, t.tm_min);         lua_setfield(L, -2, "min");
    lua_pushinteger(L, t.tm_sec);         lua_setfield(L, -2, "sec");
    lua_pushinteger(L, t.tm_mday);        lua_setfield(L, -2, "day");
    lua_pushinteger(L, t.tm_mon + 1);     lua_setfield(L, -2, "month");
    lua_pushinteger(L, t.tm_year + 1900); lua_setfield(L, -2, "year");
    lua_pushinteger(L, t.tm_yday + 1);    lua_setfield(L, -2, "yday");
    return 1;
}

static int l_moon_led(lua_State *L) {
    digitalWrite(LED_PIN, lua_toboolean(L, 1) ? LED_ON : LED_OFF);
    return 0;
}

static int l_moon_delay(lua_State *L) {
    unsigned long ms = (unsigned long)luaL_checknumber(L, 1);
    unsigned long start = millis();
    while (millis() - start < ms) {
        server.handleClient();
        ArduinoOTA.handle();
        delay(2);
    }
    return 0;
}

static int l_moon_reset_wifi(lua_State *L) { triggerWiFiReset(); return 0; }

static int l_custom_print(lua_State *L) {
    int n = lua_gettop(L);
    String line = "";
    for (int i = 1; i <= n; i++) {
        size_t len; const char *s = luaL_tolstring(L, i, &len);
        if (i > 1) line += "\t";
        line += s;
        lua_pop(L, 1);
    }
    Serial.println(line);
    replOutputBuffer += line + "\n";
    return 0;
}

static const luaL_Reg moon_lib[] = {
    {"render", l_moon_render}, {"set_alt_bottom", l_moon_set_alt_bottom}, {"ip", l_moon_ip},
    {"arcs", l_moon_arcs}, {"pulse", l_moon_pulse},
    {"fs_write", l_moon_fs_write}, {"fs_append", l_moon_fs_append}, {"fs_read", l_moon_fs_read},
    {"brightness", l_moon_brightness}, {"rotation", l_moon_rotation},
    {"time", l_moon_time}, {"localtime", l_moon_localtime},
    {"led", l_moon_led}, {"delay", l_moon_delay},
    {"reset_wifi", l_moon_reset_wifi}, {"print", l_custom_print}, {NULL, NULL}
};

String evalLuaREPL(const String& cmd) {
    if (L == nullptr) return "ERROR: Lua VM not initialized\n";
    replOutputBuffer = "";
    int topBefore = lua_gettop(L);
    String exprCode = "return " + cmd;
    int status = luaL_loadbuffer(L, exprCode.c_str(), exprCode.length(), "=cli");
    if (status != LUA_OK) {
        lua_pop(L, 1);
        status = luaL_loadbuffer(L, cmd.c_str(), cmd.length(), "=cli");
    }
    if (status != LUA_OK) {
        String err = String("Syntax Error: ") + lua_tostring(L, -1) + "\n";
        lua_settop(L, topBefore); return err;
    }
    if (lua_pcall(L, 0, LUA_MULTRET, 0) != LUA_OK) {
        String err = String("Runtime Error: ") + lua_tostring(L, -1) + "\n";
        lua_settop(L, topBefore); return err;
    }
    int nResults = lua_gettop(L) - topBefore;
    for (int i = 1; i <= nResults; i++) {
        size_t len; const char *s = luaL_tolstring(L, topBefore + i, &len);
        if (i > 1) replOutputBuffer += "\t";
        replOutputBuffer += s;
        lua_pop(L, 1);
    }
    if (nResults > 0) replOutputBuffer += "\n";
    lua_settop(L, topBefore);
    return replOutputBuffer;
}

void startLuaVM() {
    if (L != nullptr) { lua_close(L); L = nullptr; }
    L = luaL_newstate();
    luaL_openlibs(L);
    lua_pushcfunction(L, l_custom_print);
    lua_setglobal(L, "print");
    luaL_newlib(L, moon_lib);
    lua_setglobal(L, "moon");

    if (!LittleFS.exists("/init.lua")) return;
    File f = LittleFS.open("/init.lua", "r");
    String script = f.readString();
    f.close();
    if (luaL_dostring(L, script.c_str()) != LUA_OK) {
        Serial.printf("[LUA ERROR] %s\n", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}

void callLuaTick() {
    if (L == nullptr) return;
    lua_getglobal(L, "on_tick");
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            Serial.printf("[LUA TICK ERROR] %s\n", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else lua_pop(L, 1);
}

bool serveLittleFSFile(const char* path, const char* contentType) {
    if (!LittleFS.exists(path)) return false;
    File f = LittleFS.open(path, "r");
    if (!f) return false;
    server.setContentLength(f.size());
    server.send(200, contentType, "");
    WiFiClient client = server.client();
    uint8_t buf[512];
    while (f.available()) {
        size_t len = f.read(buf, sizeof(buf));
        client.write(buf, len);
    }
    f.close();
    return true;
}

void setupOTA() {
    ArduinoOTA.setHostname(MDNS_HOST);
    ArduinoOTA.onStart([]() {
        moonCanvas->fillScreen(0x0000);
        drawCenteredText("FIRMWARE UPDATE", 95, 0x7E1F);
        drawCenteredText("Do not unplug...", 120, 0xBDF7);
        moonCanvas->flush();
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        int pct = (progress * 100) / total;
        int barW = (pct * 160) / 100;
        moonCanvas->fillRect(40, 145, barW, 8, 0x7FE0);
        moonCanvas->flush();
    });
    ArduinoOTA.onEnd([]() {
        moonCanvas->fillScreen(0x0000);
        drawCenteredText("UPDATE COMPLETE", 105, 0x7FE0);
        drawCenteredText("Rebooting...", 128, 0xFFFF);
        moonCanvas->flush();
    });
    ArduinoOTA.begin();
}

void startAPSetupMode() {
    isAPMode = true;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP("LunarMoon-Setup");
    delay(200);

    moonCanvas->fillScreen(0x0000);
    drawCenteredText("WIFI SETUP MODE", 70, 0x7E1F);
    drawCenteredText("Connect to Wi-Fi:", 105, 0xFFFF);
    drawCenteredText("LunarMoon-Setup", 122, 0x7FE0);
    drawCenteredText("Open: 192.168.4.1", 155, 0xBDF7);
    moonCanvas->flush();

    server.on("/", HTTP_GET, []() {
        if (!serveLittleFSFile("/setup.html", "text/html")) {
            server.send(200, "text/html", "<form method='POST' action='/save_wifi'>SSID:<input name='ssid'><br>Pass:<input name='pass' type='password'><br><button>Save</button></form>");
        }
    });
    server.on("/scan", HTTP_GET, []() {
        int n = WiFi.scanNetworks();
        String json = "[";
        for (int i = 0; i < n; i++) {
            if (i > 0) json += ",";
            String s = WiFi.SSID(i); s.replace("\"", "\\\"");
            json += "{\"ssid\":\"" + s + "\",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
        }
        json += "]";
        server.send(200, "application/json", json);
    });
    server.on("/save_wifi", HTTP_POST, []() {
        String ssid = server.arg("ssid"), pass = server.arg("pass");
        if (ssid.length() > 0) {
            prefs.begin("wifi", false);
            prefs.putString("ssid", ssid);
            prefs.putString("pass", pass);
            prefs.end();
            server.send(200, "text/plain", "Saved! Rebooting...");
            delay(1000);
            ESP.restart();
        } else server.send(400, "text/plain", "Missing SSID");
    });
    server.begin();
}

void setupWebServer() {
    server.on("/", HTTP_GET, []() {
        if (!serveLittleFSFile("/index.html", "text/html")) {
            server.send_P(200, "text/html", FALLBACK_IDE);
        }
    });

    server.on("/ide", HTTP_GET, []() {
        if (!serveLittleFSFile("/ide.html", "text/html")) {
            server.send_P(200, "text/html", FALLBACK_IDE);
        }
    });

    server.on("/texture", HTTP_GET, []() {
        server.sendHeader("Cache-Control", "public, max-age=86400");
        server.send_P(200, "application/octet-stream", (const char*)moon_texture, SCREEN_SIZE * SCREEN_SIZE);
    });

    server.on("/status", HTTP_GET, []() {
        time_t now; time(&now);
        struct tm t; gmtime_r(&now, &t);
        char timeBuf[32], colBuf[64];
        snprintf(timeBuf, sizeof(timeBuf), "%04d-%02d-%02d %02d:%02d UTC",
                 t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
        snprintf(colBuf, sizeof(colBuf), "[\"#%06X\",\"#%06X\",\"#%06X\",\"#%06X\"]",
                 arcState.color[0], arcState.color[1], arcState.color[2], arcState.color[3]);

        String topEsc = currentTopLabel; topEsc.replace("\"", "\\\"");
        String botEsc = currentBotLabel; botEsc.replace("\"", "\\\"");

        String json = "{";
        json += "\"age\":" + String(currentLunarAge, 3) + ",";
        json += "\"tint\":" + String(currentTint) + ",";
        json += "\"tilt\":" + String(currentTiltDeg, 1) + ",";
        json += "\"topLabel\":\"" + topEsc + "\",";
        json += "\"botLabel\":\"" + botEsc + "\",";
        json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
        json += "\"mdns\":\"moonmood.local\",";
        json += "\"brightness\":" + String(globalBrightness, 2) + ",";
        json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
        json += "\"arcs\":[" + String(arcState.val[0]) + "," + String(arcState.val[1]) + "," + String(arcState.val[2]) + "," + String(arcState.val[3]) + "],";
        json += "\"arcColors\":" + String(colBuf) + ",";
        json += "\"pulse\":false,";
        json += "\"pulseSpeed\":0,";
        json += "\"timeStr\":\"" + String(timeBuf) + "\"";
        json += "}";
        server.send(200, "application/json", json);
    });

    server.on("/mood", HTTP_POST, []() {
        int m  = constrain(server.arg("m").toInt(), 1, 5);
        int e  = constrain(server.arg("e").toInt(), 1, 5);
        int s  = constrain(server.arg("s").toInt(), 1, 5);
        int st = constrain(server.arg("st").toInt(), 1, 5);
        arcState.val[0] = m; arcState.val[1] = e; arcState.val[2] = s; arcState.val[3] = st;

        if (L != nullptr) {
            lua_getglobal(L, "on_mood_update");
            if (lua_isfunction(L, -1)) {
                lua_pushinteger(L, m); lua_pushinteger(L, e);
                lua_pushinteger(L, s); lua_pushinteger(L, st);
                if (lua_pcall(L, 4, 0, 0) != LUA_OK) lua_pop(L, 1);
            } else lua_pop(L, 1);
        }
        server.send(200, "text/plain", "Saved & updated display!");
    });

    server.on("/location", HTTP_GET, []() {
        if (L != nullptr) {
            lua_getglobal(L, "get_location_json");
            if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == LUA_OK) {
                const char* res = lua_tostring(L, -1);
                String json = res ? String(res) : "{}";
                lua_pop(L, 1);
                server.send(200, "application/json", json);
                return;
            }
            lua_pop(L, 1);
        }
        server.send(200, "application/json", "{\"city\":\"Default\",\"lat\":43.62,\"lon\":6.99,\"tz\":1}");
    });

    server.on("/location", HTTP_POST, []() {
        float lat   = server.arg("lat").toFloat();
        float lon   = server.arg("lon").toFloat();
        float tz    = server.arg("tz").toFloat();
        String city = server.arg("city");
        city.replace("\"", ""); city.replace("\n", ""); city.replace("\r", "");
        if (city.length() == 0) city = "Custom";

        if (L != nullptr) {
            lua_getglobal(L, "set_location");
            if (lua_isfunction(L, -1)) {
                lua_pushstring(L, city.c_str());
                lua_pushnumber(L, lat);
                lua_pushnumber(L, lon);
                lua_pushnumber(L, tz);
                if (lua_pcall(L, 4, 0, 0) != LUA_OK) lua_pop(L, 1);
            } else lua_pop(L, 1);
        }
        server.send(200, "text/plain", "Location updated & sky angle recalculated!");
    });

    server.on("/templates", HTTP_GET, []() {
        if (L != nullptr) {
            lua_getglobal(L, "get_similar_templates");
            if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == LUA_OK) {
                const char* res = lua_tostring(L, -1);
                String json = res ? String(res) : "[]";
                lua_pop(L, 1);
                server.send(200, "application/json", json);
                return;
            }
            lua_pop(L, 1);
        }
        server.send(200, "application/json", "[]");
    });

    server.on("/file", HTTP_GET, []() {
        String path = server.hasArg("name") ? server.arg("name") : "/init.lua";
        if (!path.startsWith("/")) path = "/" + path;
        if (!serveLittleFSFile(path.c_str(), "text/plain")) {
            server.send(200, "text/plain", "-- File not found: " + path + "\n");
        }
    });

    server.on("/upload", HTTP_POST,
        []() {
            server.sendHeader("Connection", "close");
            server.send(200, "text/plain", "Saved!");
        },
        []() {
            HTTPUpload& upload = server.upload();
            if (upload.status == UPLOAD_FILE_START) {
                String path = server.hasArg("file") ? server.arg("file") : "/init.lua";
                if (!path.startsWith("/")) path = "/" + path;
                uploadFile = LittleFS.open(path, "w");
            } else if (upload.status == UPLOAD_FILE_WRITE) {
                if (uploadFile) uploadFile.write(upload.buf, upload.currentSize);
            } else if (upload.status == UPLOAD_FILE_END) {
                if (uploadFile) {
                    uploadFile.close();
                    String path = server.hasArg("file") ? server.arg("file") : "/init.lua";
                    if (path == "/init.lua" || path == "init.lua") reloadRequested = true;
                }
            }
        }
    );

    server.on("/exec", HTTP_POST, []() {
        if (server.hasArg("plain")) server.send(200, "text/plain", evalLuaREPL(server.arg("plain")));
        else server.send(400, "text/plain", "No command provided\n");
    });

    server.on("/reset_wifi", HTTP_POST, []() {
        server.send(200, "text/plain", "Wi-Fi cleared. Connect to LunarMoon-Setup at http://192.168.4.1/");
        delay(500);
        triggerWiFiReset();
    });

    server.begin();
}

void setup() {
    Serial.begin(115200);
    delay(1500);
    pinMode(LED_PIN, OUTPUT);
    pinMode(BOOT_BTN, INPUT_PULLUP);
    digitalWrite(LED_PIN, LED_OFF);

    LittleFS.begin(true);
    gfx->begin();
    gfx->fillScreen(0x0000);
    moonCanvas->begin();

    prefs.begin("wifi", true);
    String savedSSID = prefs.getString("ssid", "");
    String savedPass = prefs.getString("pass", "");
    prefs.end();

    if (savedSSID.length() == 0) { startAPSetupMode(); return; }

    WiFi.mode(WIFI_STA);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    WiFi.begin(savedSSID.c_str(), savedPass.c_str());

    unsigned long startAttempt = millis(), lastBlink = 0;
    bool ledState = false;
    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - startAttempt > 15000UL) { startAPSetupMode(); return; }
        if (millis() - lastBlink >= 500) {
            lastBlink = millis(); ledState = !ledState;
            digitalWrite(LED_PIN, ledState ? LED_ON : LED_OFF);
        }
        delay(10);
    }

    if (MDNS.begin(MDNS_HOST)) {
        MDNS.addService("http", "tcp", 80);
    }
    setupOTA();

    configTime(0, 0, NTP_SERVER);
    struct tm timeinfo;
    while (!getLocalTime(&timeinfo, 50)) {
        if (millis() - lastBlink >= 100) {
            lastBlink = millis(); ledState = !ledState;
            digitalWrite(LED_PIN, ledState ? LED_ON : LED_OFF);
        }
    }

    setupWebServer();
    startLuaVM();
}

void loop() {
    server.handleClient();
    ArduinoOTA.handle();
    yield();

    static unsigned long btnPressStart = 0;
    if (digitalRead(BOOT_BTN) == LOW) {
        if (btnPressStart == 0) btnPressStart = millis();
        else if (millis() - btnPressStart > 3000UL) triggerWiFiReset();
    } else btnPressStart = 0;

    if (isAPMode) return;

    if (Serial.available()) {
        String serialCmd = Serial.readStringUntil('\n');
        serialCmd.trim();
        if (serialCmd.length() > 0) evalLuaREPL(serialCmd);
    }

    if (reloadRequested) {
        reloadRequested = false;
        startLuaVM();
    }

    static unsigned long lastBotToggle = 0;
    if (altBotLabel.length() > 0 && (millis() - lastBotToggle >= 5000UL)) {
        lastBotToggle = millis();
        showAltBottom = !showAltBottom;
        redrawBottomBanner();
        moonCanvas->flush();
    }

    static unsigned long lastTick = 0;
    if (millis() - lastTick > 60000UL) {
        lastTick = millis();
        callLuaTick();
    }
}