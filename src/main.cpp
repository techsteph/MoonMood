#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <time.h>
#include <math.h>
#include <Arduino_GFX_Library.h>
#include "moon_texture.h"

extern "C" {
#include <lua.h>
#include <lualib.h>
#include <lauxlib.h>
}

const char* NTP_SERVER   = "pool.ntp.org";
const char* MDNS_HOST    = "moonmood";

// --- Tenstar ESP32-C3 Super Mini Pins ---
const int LED_PIN  = 8; // Onboard Blue LED (Active-LOW)
const int LED_ON   = LOW;
const int LED_OFF  = HIGH;
const int BOOT_BTN = 9; // Onboard BOOT button (Active-LOW, hold 3s to reset Wi-Fi)

// --- GC9A01 Display (Wiring: DC=3, CS=5, SCK=6, MOSI=7, RST=4) ---
Arduino_DataBus *bus = new Arduino_ESP32SPI(3, 5, 6, 7, GFX_NOT_DEFINED);
Arduino_GFX *gfx = new Arduino_GC9A01(bus, 4, 0 /* rotation */, true /* IPS */);

const int SCREEN_SIZE = 240;
const int CENTER      = 120;
const int MOON_RADIUS = 88;

enum MoonTint {
    TINT_NORMAL = 0,
    TINT_BLUE   = 1,
    TINT_BLOOD  = 2
};

// --- Brightness State ---
float globalBrightness = 1.0f;
bool  autoBrightness   = true;
float manualBrightness = 1.0f;

// --- Shared Telemetry State for Dashboard ---
double currentLunarAge    = 0.0;
int    currentTint        = 0;
double currentSkyTilt     = 0.0;
double currentMoonAlt     = 0.0;
bool   currentMoonVisible = false;
String currentRiseStr     = "--:--";
String currentSetStr      = "--:--";
String currentTopLabel    = "INITIALIZING";
String currentBotLabel    = "--";

// --- 4-Axis Wellness State (0: Mood, 1: Energy, 2: Sleep, 3: Stress) ---
int    axisValues[4]      = {3, 3, 3, 2};
String axisColors[4]      = {"#38bdf8", "#34d399", "#a78bfa", "#f87171"};
bool   arcPulseEnabled    = true;
float  arcPulseSpeed      = 2.0f;

// --- Observer Location State ---
String obsCity            = "Greenwich";
double obsLat             = 51.48;
double obsLon             = 0.0;
double obsTz              = 0.0;

// --- Lua VM, NVS Preferences, IDE Pause State & HTTP Server ---
lua_State *L = nullptr;
WebServer server(80);
Preferences prefs;
bool reloadRequested = false;
bool isAPMode = false;
bool ideMode = false;
unsigned long ideLastActivity = 0;
const unsigned long IDE_TIMEOUT_MS = 300000UL; // 5 minutes
String replOutputBuffer = "";

// --- Forward Declarations ---
void callLuaTick();

// --- Color & Text Helpers ---
uint16_t hexToRGB565(const String& hexStr, float scale = 1.0f) {
    String h = hexStr;
    if (h.startsWith("#")) h.remove(0, 1);
    if (h.length() != 6) return 0xFFFF;
    long rgb = strtol(h.c_str(), nullptr, 16);
    uint8_t r = (uint8_t)(((rgb >> 16) & 0xFF) * scale);
    uint8_t g = (uint8_t)(((rgb >> 8)  & 0xFF) * scale);
    uint8_t b = (uint8_t)(( rgb        & 0xFF) * scale);
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

void drawCenteredText(const char* text, int y, uint16_t color) {
    if (!text || text[0] == '\0') return;
    gfx->setTextSize(1);
    gfx->setTextColor(color, 0x0000);
    int16_t x1, y1;
    uint16_t w, h;
    gfx->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(CENTER - (w / 2), y);
    gfx->print(text);
}

// --- IDE Pause / Resume Helpers ---
void drawIdeOverlay() {
    gfx->fillScreen(0x0000);
    drawCenteredText("CONFIGURATION", 104, 0x7E1F);
    drawCenteredText("IN PROGRESS", 122, 0xFFFF);
}

void enterIdeMode() {
    ideLastActivity = millis();
    if (!ideMode) {
        ideMode = true;
        Serial.println("[IDE] Entering configuration mode (pausing background ticks).");
        drawIdeOverlay();
    }
}

void exitIdeMode() {
    if (ideMode) {
        ideMode = false;
        Serial.println("[IDE] Resuming normal display operations.");
        if (L != nullptr) {
            luaL_dostring(L, "last_draw = 0");
        }
        callLuaTick();
    }
}

// --- Draw 4 Segmented Wellness Arcs Around the Moon ---
void drawWellnessArcs(float breathScale) {
    const int startDeg[4] = {196, 108, 288, 16};
    const int spanDeg = 56;
    const int rInner  = 95;
    const int rOuter  = 100;

    for (int i = 0; i < 4; i++) {
        uint16_t bgCol = hexToRGB565(axisColors[i], 0.16f * globalBrightness);
        uint16_t fgCol = hexToRGB565(axisColors[i], breathScale * globalBrightness);
        int activeSpan = (spanDeg * constrain(axisValues[i], 1, 5)) / 5;

        for (int a = 0; a < spanDeg; a++) {
            float rad = (startDeg[i] + a) * (PI / 180.0f);
            float ca = cosf(rad), sa = sinf(rad);
            bool isActive = (i == 0 || i == 1) ? (a >= (spanDeg - activeSpan)) : (a < activeSpan);
            uint16_t col = isActive ? fgCol : bgCol;

            for (int r = rInner; r <= rOuter; r++) {
                gfx->drawPixel(CENTER + (int)(r * ca), CENTER + (int)(r * sa), col);
            }
        }
    }
}

void renderMoonNative(double lunarAge, MoonTint tint, const char* topLabel, const char* bottomLabel, double tiltDeg) {
    currentLunarAge = lunarAge;
    currentTint     = (int)tint;
    currentSkyTilt  = tiltDeg;
    currentTopLabel = String(topLabel ? topLabel : "");
    currentBotLabel = String(bottomLabel ? bottomLabel : "");

    // 32-level brightness LUT with 0.65 twilight curve baked in (stored in static BSS, 0 bytes on stack)
// 32-level brightness LUT: 4% earthshine floor, high-contrast sunlit crescent
    static const int SHADE_LEVELS = 32;
    static uint16_t shadeLUT[SHADE_LEVELS][256];
    for (int s = 0; s < SHADE_LEVELS; s++) {
        float norm  = (float)s / (float)(SHADE_LEVELS - 1);
        float curve = (s == 0) ? 0.0f : powf(norm, 0.38f);
        float level = 0.04f + 0.96f * curve;
        for (int i = 0; i < 256; i++) {
            if (i == 0) {
                shadeLUT[s][i] = 0x0000;
                continue;
            }
            float gain = (s > 0) ? 1.22f : 1.0f;
            float base = min(255.0f, i * level * gain) * globalBrightness;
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
            shadeLUT[s][i] = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
        }
    }

    const double SYNODIC_MONTH = 29.53058867;
    double phaseAngle = (lunarAge / SYNODIC_MONTH) * 2.0 * PI;
    float sinPhase    = sinf((float)phaseAngle);
    float cosPhase    = cosf((float)phaseAngle);
    float dirSign     = (lunarAge < (SYNODIC_MONTH / 2.0)) ? -1.0f : 1.0f;

    float tiltRad = -(float)tiltDeg * (PI / 180.0f);
    float cosT    = cosf(tiltRad);
    float sinT    = sinf(tiltRad);
    const float invR = 1.0f / (float)MOON_RADIUS;
    const float r2   = (float)(MOON_RADIUS * MOON_RADIUS);

    // Clear top/bottom text bands & stream Moon scanlines via a 480-byte line buffer
    static uint16_t lineBuf[SCREEN_SIZE];
    gfx->fillRect(0, 0, SCREEN_SIZE, CENTER - MOON_RADIUS, 0x0000);
    gfx->fillRect(0, CENTER + MOON_RADIUS + 1, SCREEN_SIZE, SCREEN_SIZE - (CENTER + MOON_RADIUS + 1), 0x0000);

    for (int y = -MOON_RADIUS; y <= MOON_RADIUS; y++) {
        int py = CENTER + y;
        memset(lineBuf, 0, sizeof(lineBuf));
        int maxHalfWidth = (int)sqrtf(fmaxf(0.0f, r2 - (float)(y * y)));

        for (int x = -maxHalfWidth; x <= maxHalfWidth; x++) {
            int px = CENTER + x;

            float rx =  x * cosT + y * sinT;
            float ry = -x * sinT + y * cosT;
            float rz = sqrtf(fmaxf(0.0f, r2 - rx * rx - ry * ry));

            float sunDot = (dirSign * rx * sinPhase - rz * cosPhase) * invR;
            int shadeIdx = 0;
            if (sunDot > 0.0f) {
                shadeIdx = (int)(fminf(1.0f, sunDot) * (SHADE_LEVELS - 1) + 0.5f);
            }

            int texX = constrain(CENTER + (int)((rx * 105.0f) * invR), 0, 239);
            int texY = constrain(CENTER + (int)((ry * 105.0f) * invR), 0, 239);
            uint8_t lum = pgm_read_byte(&moon_texture[texY * SCREEN_SIZE + texX]);
            lineBuf[px] = shadeLUT[shadeIdx][lum];
        }
        gfx->draw16bitRGBBitmap(0, py, lineBuf, SCREEN_SIZE, 1);
    }

    drawWellnessArcs(1.0f);

    uint8_t textVal = (uint8_t)(190.0f * globalBrightness);
    uint16_t textColor = ((textVal & 0xF8) << 8) | ((textVal & 0xFC) << 3) | (textVal >> 3);
    drawCenteredText(topLabel, 8, textColor);
    drawCenteredText(bottomLabel, 224, textColor);
}

// --- Load / Save Location, Mood & Brightness in NVS ---
void loadSavedState() {
    prefs.begin("moonmood", true);
    axisValues[0]    = prefs.getInt("m", 3);
    axisValues[1]    = prefs.getInt("e", 3);
    axisValues[2]    = prefs.getInt("s", 3);
    axisValues[3]    = prefs.getInt("st", 2);
    axisColors[0]    = prefs.getString("c0", "#38bdf8");
    axisColors[1]    = prefs.getString("c1", "#34d399");
    axisColors[2]    = prefs.getString("c2", "#a78bfa");
    axisColors[3]    = prefs.getString("c3", "#f87171");
    arcPulseEnabled  = prefs.getBool("pulse", true);
    arcPulseSpeed    = prefs.getFloat("pspd", 2.0f);
    obsCity          = prefs.getString("city", "Greenwich");
    obsLat           = prefs.getDouble("lat", 51.48);
    obsLon           = prefs.getDouble("lon", 0.0);
    obsTz            = prefs.getDouble("tz", 0.0);
    autoBrightness   = prefs.getBool("abright", true);
    manualBrightness = prefs.getFloat("mbright", 1.0f);
    prefs.end();

    if (!autoBrightness) {
        globalBrightness = constrain(manualBrightness, 0.05f, 1.0f);
    }
}

void saveMoodNVS() {
    prefs.begin("moonmood", false);
    prefs.putInt("m",  axisValues[0]);
    prefs.putInt("e",  axisValues[1]);
    prefs.putInt("s",  axisValues[2]);
    prefs.putInt("st", axisValues[3]);
    prefs.end();
}

void saveLocationNVS() {
    prefs.begin("moonmood", false);
    prefs.putString("city", obsCity);
    prefs.putDouble("lat",  obsLat);
    prefs.putDouble("lon",  obsLon);
    prefs.putDouble("tz",   obsTz);
    prefs.end();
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
    double age          = luaL_checknumber(L, 1);
    int tint            = (int)luaL_optnumber(L, 2, 0);
    const char* topLbl  = luaL_optstring(L, 3, "");
    const char* botLbl  = luaL_optstring(L, 4, "");
    double tiltDeg      = luaL_optnumber(L, 5, 0.0);
    renderMoonNative(age, (MoonTint)tint, topLbl, botLbl, tiltDeg);
    return 0;
}

static int l_moon_set_visibility(lua_State *L) {
    currentMoonAlt     = luaL_checknumber(L, 1);
    currentMoonVisible = lua_toboolean(L, 2);
    currentRiseStr     = String(luaL_optstring(L, 3, "--:--"));
    currentSetStr      = String(luaL_optstring(L, 4, "--:--"));
    return 0;
}

static int l_moon_brightness(lua_State *L) {
    globalBrightness = constrain((float)luaL_checknumber(L, 1), 0.0f, 1.0f);
    return 0;
}

static int l_moon_is_auto_brightness(lua_State *L) {
    lua_pushboolean(L, autoBrightness);
    return 1;
}

static int l_moon_rotation(lua_State *L) {
    int r = (int)luaL_checknumber(L, 1) & 3;
    gfx->setRotation(r);
    return 0;
}

static int l_moon_time(lua_State *L) {
    time_t now;
    time(&now);
    lua_pushnumber(L, (lua_Number)now);
    return 1;
}

static int l_moon_localtime(lua_State *L) {
    double offsetHours = luaL_optnumber(L, 1, obsTz);
    time_t now;
    time(&now);
    now += (time_t)(offsetHours * 3600.0);
    struct tm t;
    gmtime_r(&now, &t);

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

static int l_moon_get_location(lua_State *L) {
    lua_newtable(L);
    lua_pushstring(L, obsCity.c_str()); lua_setfield(L, -2, "city");
    lua_pushnumber(L, obsLat);          lua_setfield(L, -2, "lat");
    lua_pushnumber(L, obsLon);          lua_setfield(L, -2, "lon");
    lua_pushnumber(L, obsTz);           lua_setfield(L, -2, "tz");
    return 1;
}

static int l_moon_set_location(lua_State *L) {
    obsCity = String(luaL_checkstring(L, 1));
    obsLat  = luaL_checknumber(L, 2);
    obsLon  = luaL_checknumber(L, 3);
    obsTz   = luaL_checknumber(L, 4);
    saveLocationNVS();
    return 0;
}

static int l_moon_get_axes(lua_State *L) {
    lua_newtable(L);
    for (int i = 0; i < 4; i++) {
        lua_pushinteger(L, axisValues[i]);
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

static int l_moon_set_axes(lua_State *L) {
    for (int i = 0; i < 4; i++) {
        axisValues[i] = constrain((int)luaL_optnumber(L, i + 1, axisValues[i]), 1, 5);
    }
    saveMoodNVS();
    return 0;
}

static int l_moon_set_arc_colors(lua_State *L) {
    for (int i = 0; i < 4; i++) {
        const char* c = luaL_optstring(L, i + 1, nullptr);
        if (c && c[0] == '#') axisColors[i] = String(c);
    }
    prefs.begin("moonmood", false);
    prefs.putString("c0", axisColors[0]);
    prefs.putString("c1", axisColors[1]);
    prefs.putString("c2", axisColors[2]);
    prefs.putString("c3", axisColors[3]);
    prefs.end();
    return 0;
}

static int l_moon_set_pulse(lua_State *L) {
    arcPulseEnabled = lua_toboolean(L, 1);
    arcPulseSpeed   = (float)luaL_optnumber(L, 2, 2.0);
    prefs.begin("moonmood", false);
    prefs.putBool("pulse", arcPulseEnabled);
    prefs.putFloat("pspd", arcPulseSpeed);
    prefs.end();
    return 0;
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

static int l_moon_reset_wifi(lua_State *L) {
    triggerWiFiReset();
    return 0;
}

static int l_custom_print(lua_State *L) {
    int n = lua_gettop(L);
    String line = "";
    for (int i = 1; i <= n; i++) {
        size_t len;
        const char *s = luaL_tolstring(L, i, &len);
        if (i > 1) line += "\t";
        line += s;
        lua_pop(L, 1);
    }
    Serial.println(line);
    replOutputBuffer += line + "\n";
    return 0;
}

static const luaL_Reg moon_lib[] = {
    {"render",             l_moon_render},
    {"set_visibility",     l_moon_set_visibility},
    {"brightness",         l_moon_brightness},
    {"is_auto_brightness", l_moon_is_auto_brightness},
    {"rotation",           l_moon_rotation},
    {"time",               l_moon_time},
    {"localtime",          l_moon_localtime},
    {"get_location",       l_moon_get_location},
    {"set_location",       l_moon_set_location},
    {"get_axes",           l_moon_get_axes},
    {"set_axes",           l_moon_set_axes},
    {"set_arc_colors",     l_moon_set_arc_colors},
    {"set_pulse",          l_moon_set_pulse},
    {"led",                l_moon_led},
    {"delay",              l_moon_delay},
    {"reset_wifi",         l_moon_reset_wifi},
    {"print",              l_custom_print},
    {NULL, NULL}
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
        lua_settop(L, topBefore);
        return err;
    }
    if (lua_pcall(L, 0, LUA_MULTRET, 0) != LUA_OK) {
        String err = String("Runtime Error: ") + lua_tostring(L, -1) + "\n";
        lua_settop(L, topBefore);
        return err;
    }
    int nResults = lua_gettop(L) - topBefore;
    if (nResults > 0) {
        for (int i = 1; i <= nResults; i++) {
            size_t len;
            const char *s = luaL_tolstring(L, topBefore + i, &len);
            if (i > 1) replOutputBuffer += "\t";
            replOutputBuffer += s;
            lua_pop(L, 1);
        }
        replOutputBuffer += "\n";
    }
    lua_settop(L, topBefore);
    return replOutputBuffer;
}

void startLuaVM() {
    if (L != nullptr) {
        lua_close(L);
        L = nullptr;
    }
    L = luaL_newstate();
    luaL_openlibs(L);

    lua_pushcfunction(L, l_custom_print);
    lua_setglobal(L, "print");
    luaL_newlib(L, moon_lib);
    lua_setglobal(L, "moon");

    if (!LittleFS.exists("/init.lua")) {
        Serial.println("[LUA] /init.lua not found on LittleFS!");
        return;
    }
    File f = LittleFS.open("/init.lua", "r");
    String script = f.readString();
    f.close();

    Serial.printf("[LUA] Running /init.lua (%u bytes)...\n", script.length());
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
    } else {
        lua_pop(L, 1);
    }
}

// --- AP Mode Setup Portal ---
const char HTML_WIFI_SETUP_FALLBACK[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Lunar Moon Wi-Fi Setup</title><style>body{background:#090d14;color:#e6edf3;font-family:sans-serif;padding:20px;}
.card{max-width:420px;margin:auto;background:#121824;border:1px solid #232d3f;border-radius:14px;padding:20px;}
input,select,button{width:100%;padding:10px;margin:8px 0 14px;border-radius:8px;border:1px solid #30363d;background:#0d121b;color:#e6edf3;box-sizing:border-box;}
button{background:#238636;border:none;font-weight:700;cursor:pointer;}</style></head>
<body><div class="card"><h2>Lunar Moon Wi-Fi Setup</h2>
<input id="ssid" placeholder="Wi-Fi SSID"><input id="pass" type="password" placeholder="Password">
<button onclick="fetch('/save_wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'ssid='+encodeURIComponent(ssid.value)+'&pass='+encodeURIComponent(pass.value)}).then(r=>r.text()).then(alert)">Save & Connect</button>
</div></body></html>
)rawliteral";

void startAPSetupMode() {
    isAPMode = true;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP("LunarMoon-Setup");
    delay(200);

    gfx->fillScreen(0x0000);
    drawCenteredText("WIFI SETUP MODE", 70, 0x7E1F);
    drawCenteredText("Connect to Wi-Fi:", 105, 0xFFFF);
    drawCenteredText("LunarMoon-Setup", 122, 0x7FE0);
    drawCenteredText("Open: 192.168.4.1", 155, 0xBDF7);

    server.on("/", HTTP_GET, []() {
        if (LittleFS.exists("/setup.html")) {
            File f = LittleFS.open("/setup.html", "r");
            server.streamFile(f, "text/html");
            f.close();
        } else {
            server.send_P(200, "text/html", HTML_WIFI_SETUP_FALLBACK);
        }
    });

    server.on("/scan", HTTP_GET, []() {
        int n = WiFi.scanNetworks();
        String json = "[";
        for (int i = 0; i < n; i++) {
            if (i > 0) json += ",";
            String s = WiFi.SSID(i);
            s.replace("\"", "\\\"");
            json += "{\"ssid\":\"" + s + "\",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
        }
        json += "]";
        server.send(200, "application/json", json);
    });

    server.on("/save_wifi", HTTP_POST, []() {
        String ssid = server.arg("ssid");
        String pass = server.arg("pass");
        if (ssid.length() > 0) {
            prefs.begin("wifi", false);
            prefs.putString("ssid", ssid);
            prefs.putString("pass", pass);
            prefs.end();
            server.send(200, "text/plain", "Saved! Rebooting to connect to " + ssid + "...");
            delay(1000);
            ESP.restart();
        } else {
            server.send(400, "text/plain", "Missing SSID");
        }
    });

    server.begin();
}

void setupWebServer() {
    // Public Dashboard
    server.on("/", HTTP_GET, []() {
        exitIdeMode();
        if (LittleFS.exists("/index.html")) {
            File f = LittleFS.open("/index.html", "r");
            server.streamFile(f, "text/html");
            f.close();
        } else {
            server.send(404, "text/plain", "/index.html not found on LittleFS. Run Upload Filesystem Image.");
        }
    });

    // Developer Lua IDE & Live CLI
    server.on("/ide", HTTP_GET, []() {
        enterIdeMode();
        if (LittleFS.exists("/ide.html")) {
            File f = LittleFS.open("/ide.html", "r");
            server.streamFile(f, "text/html");
            f.close();
        } else {
            server.send(404, "text/plain", "/ide.html not found on LittleFS.");
        }
    });

    server.on("/ide_exit", HTTP_POST, []() {
        exitIdeMode();
        server.send(200, "text/plain", "OK");
    });

    // Stream 57.6KB lunar surface map from PROGMEM
    server.on("/texture", HTTP_GET, []() {
        server.sendHeader("Cache-Control", "public, max-age=86400");
        server.setContentLength(57600);
        server.send(200, "application/octet-stream", "");
        WiFiClient client = server.client();
        const size_t chunk = 1024;
        uint8_t buf[chunk];
        for (size_t offset = 0; offset < 57600; offset += chunk) {
            size_t len = min(chunk, (size_t)(57600 - offset));
            memcpy_P(buf, &moon_texture[offset], len);
            client.write(buf, len);
        }
    });

    // Live JSON Status Telemetry
    server.on("/status", HTTP_GET, []() {
        time_t now;
        time(&now);
        now += (time_t)(obsTz * 3600.0);
        struct tm t;
        gmtime_r(&now, &t);
        char timeBuf[64];
        snprintf(timeBuf, sizeof(timeBuf), "%04d-%02d-%02d %02d:%02d",
                 t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);

        String topEsc = currentTopLabel; topEsc.replace("\"", "\\\"");
        String botEsc = currentBotLabel; botEsc.replace("\"", "\\\"");

        String json = "{";
        json += "\"age\":" + String(currentLunarAge, 4) + ",";
        json += "\"tint\":" + String(currentTint) + ",";
        json += "\"tilt\":" + String(currentSkyTilt, 1) + ",";
        json += "\"alt\":" + String(currentMoonAlt, 1) + ",";
        json += "\"visible\":" + String(currentMoonVisible ? "true" : "false") + ",";
        json += "\"rise\":\"" + currentRiseStr + "\",";
        json += "\"set\":\"" + currentSetStr + "\",";
        json += "\"brightness\":" + String(globalBrightness, 2) + ",";
        json += "\"autoBrightness\":" + String(autoBrightness ? "true" : "false") + ",";
        json += "\"topLabel\":\"" + topEsc + "\",";
        json += "\"botLabel\":\"" + botEsc + "\",";
        json += "\"arcs\":[" + String(axisValues[0]) + "," + String(axisValues[1]) + "," + String(axisValues[2]) + "," + String(axisValues[3]) + "],";
        json += "\"arcColors\":[\"" + axisColors[0] + "\",\"" + axisColors[1] + "\",\"" + axisColors[2] + "\",\"" + axisColors[3] + "\"],";
        json += "\"pulse\":" + String(arcPulseEnabled ? "true" : "false") + ",";
        json += "\"pulseSpeed\":" + String(arcPulseSpeed, 2) + ",";
        json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
        json += "\"mdns\":\"" + String(MDNS_HOST) + ".local\",";
        json += "\"timeStr\":\"" + String(timeBuf) + "\",";
        json += "\"rssi\":" + String(WiFi.RSSI());
        json += "}";
        server.send(200, "application/json", json);
    });

    // Brightness Control (Auto vs Manual)
    server.on("/brightness", HTTP_POST, []() {
        if (server.hasArg("auto")) {
            autoBrightness = (server.arg("auto") == "1" || server.arg("auto") == "true");
        }
        if (server.hasArg("val")) {
            manualBrightness = constrain(server.arg("val").toFloat(), 0.05f, 1.0f);
        }
        prefs.begin("moonmood", false);
        prefs.putBool("abright", autoBrightness);
        prefs.putFloat("mbright", manualBrightness);
        prefs.end();

        if (!autoBrightness) {
            globalBrightness = manualBrightness;
        }
        if (L != nullptr) {
            luaL_dostring(L, "last_draw = 0");
            callLuaTick();
        }
        server.send(200, "text/plain", autoBrightness ? "Auto brightness enabled" : "Manual brightness saved");
    });

    // Save 4-Axis Wellness Check-In & Log to CSV via Lua
    server.on("/mood", HTTP_POST, []() {
        if (server.hasArg("m"))  axisValues[0] = constrain(server.arg("m").toInt(),  1, 5);
        if (server.hasArg("e"))  axisValues[1] = constrain(server.arg("e").toInt(),  1, 5);
        if (server.hasArg("s"))  axisValues[2] = constrain(server.arg("s").toInt(),  1, 5);
        if (server.hasArg("st")) axisValues[3] = constrain(server.arg("st").toInt(), 1, 5);
        saveMoodNVS();

        if (L != nullptr) {
            lua_getglobal(L, "on_mood_saved");
            if (lua_isfunction(L, -1)) {
                lua_pushinteger(L, axisValues[0]);
                lua_pushinteger(L, axisValues[1]);
                lua_pushinteger(L, axisValues[2]);
                lua_pushinteger(L, axisValues[3]);
                if (lua_pcall(L, 4, 0, 0) != LUA_OK) {
                    Serial.printf("[LUA MOOD ERR] %s\n", lua_tostring(L, -1));
                    lua_pop(L, 1);
                }
            } else {
                lua_pop(L, 1);
            }
        }
        server.send(200, "text/plain", "Saved to display & logged to /mood_history.csv!");
    });

    // Observer Location GET / POST
    server.on("/location", HTTP_GET, []() {
        String c = obsCity; c.replace("\"", "\\\"");
        String json = "{\"city\":\"" + c + "\",\"lat\":" + String(obsLat, 4) +
                      ",\"lon\":" + String(obsLon, 4) + ",\"tz\":" + String(obsTz, 1) + "}";
        server.send(200, "application/json", json);
    });

    server.on("/location", HTTP_POST, []() {
        if (server.hasArg("city")) obsCity = server.arg("city");
        if (server.hasArg("lat"))  obsLat  = server.arg("lat").toDouble();
        if (server.hasArg("lon"))  obsLon  = server.arg("lon").toDouble();
        if (server.hasArg("tz"))   obsTz   = server.arg("tz").toDouble();
        saveLocationNVS();

        if (L != nullptr) {
            luaL_dostring(L, "last_draw = 0");
            callLuaTick();
        }
        server.send(200, "text/plain", "Location saved (" + obsCity + ") & sky recalculated!");
    });

    // Similar Seasonal & Lunar Recall Templates from Lua
    server.on("/templates", HTTP_GET, []() {
        if (L != nullptr) {
            lua_getglobal(L, "get_similar_templates_json");
            if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == LUA_OK) {
                const char* res = lua_tostring(L, -1);
                String out = res ? String(res) : "[]";
                lua_pop(L, 1);
                server.send(200, "application/json", out);
                return;
            }
            lua_pop(L, 1);
        }
        server.send(200, "application/json", "[]");
    });

    // File Read / Write / REPL Endpoints for Web IDE
    server.on("/script", HTTP_GET, []() {
        enterIdeMode();
        String path = server.hasArg("file") ? server.arg("file") : "/init.lua";
        if (!path.startsWith("/")) path = "/" + path;
        if (LittleFS.exists(path)) {
            File f = LittleFS.open(path, "r");
            server.streamFile(f, "text/plain");
            f.close();
        } else {
            server.send(200, "text/plain", "-- File not found\n");
        }
    });

    server.on("/upload", HTTP_POST, []() {
        enterIdeMode();
        String path = server.hasArg("file") ? server.arg("file") : "/init.lua";
        if (!path.startsWith("/")) path = "/" + path;
        if (server.hasArg("plain")) {
            File f = LittleFS.open(path, "w");
            if (f) {
                f.print(server.arg("plain"));
                f.close();
                if (path == "/init.lua") reloadRequested = true;
                server.send(200, "text/plain", "Saved " + path + "!");
                return;
            }
        }
        server.send(400, "text/plain", "Upload failed");
    });

    server.on("/exec", HTTP_POST, []() {
        enterIdeMode();
        if (server.hasArg("plain")) {
            String output = evalLuaREPL(server.arg("plain"));
            server.send(200, "text/plain", output);
        } else {
            server.send(400, "text/plain", "No command provided\n");
        }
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

    gfx->begin(27000000);
    gfx->fillScreen(0x0000);
    drawCenteredText("MOONMOOD BOOTING...", 116, 0xFFFF);
    Serial.printf("[BOOT] Display ready. Free heap: %lu bytes\n", ESP.getFreeHeap());

    if (!LittleFS.begin(true)) {
        Serial.println("ERROR: LittleFS mount failed!");
    }

    loadSavedState();

    prefs.begin("wifi", true);
    String savedSSID = prefs.getString("ssid", "");
    String savedPass = prefs.getString("pass", "");
    prefs.end();

    if (savedSSID.length() == 0) {
        startAPSetupMode();
        return;
    }

    Serial.printf("[STATE 1] Connecting to %s", savedSSID.c_str());
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    WiFi.begin(savedSSID.c_str(), savedPass.c_str());

    unsigned long startAttempt = millis();
    unsigned long lastBlink = 0;
    bool ledState = false;

    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - startAttempt > 15000UL) {
            Serial.println("\n[STATE 1] Connection timed out! Switching to AP Setup Mode...");
            startAPSetupMode();
            return;
        }
        if (millis() - lastBlink >= 500) {
            lastBlink = millis();
            ledState = !ledState;
            digitalWrite(LED_PIN, ledState ? LED_ON : LED_OFF);
            Serial.print(".");
        }
        delay(10);
    }

    if (MDNS.begin(MDNS_HOST)) {
        MDNS.addService("http", "tcp", 80);
    }

    ArduinoOTA.setHostname(MDNS_HOST);
    ArduinoOTA.onStart([]() {
        gfx->fillScreen(0x0000);
        drawCenteredText("FIRMWARE OTA", 104, 0x7E1F);
        drawCenteredText("UPDATING...", 122, 0xFFFF);
    });
    ArduinoOTA.begin();

    Serial.printf("\n[STATE 1] Connected! Open http://%s.local/ or http://%s/\n",
                  MDNS_HOST, WiFi.localIP().toString().c_str());

    configTime(0, 0, NTP_SERVER);
    struct tm timeinfo;
    while (!getLocalTime(&timeinfo, 50)) {
        if (millis() - lastBlink >= 100) {
            lastBlink = millis();
            ledState = !ledState;
            digitalWrite(LED_PIN, ledState ? LED_ON : LED_OFF);
        }
    }
    Serial.println("[STATE 2] SNTP synchronized!");

    setupWebServer();
    startLuaVM();
}

void loop() {
    server.handleClient();
    ArduinoOTA.handle();

    static unsigned long btnPressStart = 0;
    if (digitalRead(BOOT_BTN) == LOW) {
        if (btnPressStart == 0) btnPressStart = millis();
        else if (millis() - btnPressStart > 3000UL) {
            triggerWiFiReset();
        }
    } else {
        btnPressStart = 0;
    }

    if (isAPMode) {
        static unsigned long apBlink = 0;
        static bool apLed = false;
        if (millis() - apBlink >= 1000) {
            apBlink = millis();
            apLed = !apLed;
            digitalWrite(LED_PIN, apLed ? LED_ON : LED_OFF);
        }
        return;
    }

    if (ideMode && (millis() - ideLastActivity > IDE_TIMEOUT_MS)) {
        Serial.println("[IDE] 5-minute timeout reached, resuming normal operations.");
        exitIdeMode();
    }

    if (Serial.available()) {
        String serialCmd = Serial.readStringUntil('\n');
        serialCmd.trim();
        if (serialCmd.length() > 0) {
            evalLuaREPL(serialCmd);
        }
    }

    if (reloadRequested) {
        reloadRequested = false;
        Serial.println("[LUA] Hot-reloading /init.lua...");
        startLuaVM();
        if (ideMode) {
            drawIdeOverlay();
        }
    }

    static unsigned long lastTick = 0;
    if (!ideMode && (millis() - lastTick > 60000UL)) {
        lastTick = millis();
        callLuaTick();
    }
}