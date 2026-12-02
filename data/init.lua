-- Lunar Phase + Configurable Sky Orientation + 4-Axis Wellness Ring + Yearly Template Recall
local SYNODIC_MONTH  = 29.53058867
local KNOWN_NEW_MOON = 947182440
local HISTORY_FILE   = "/mood_history.csv"
local LOCATION_FILE  = "/location.cfg"

-- Default Observer Coordinates (overridden automatically by /location.cfg)
OBS_CITY = "Greenwich"
OBS_LAT = 51.48
OBS_LON = 0.0
TZ_OFFSET = 0

-- Arc Colors (0xRRGGBB): Mood (Sky), Energy (Emerald), Sleep (Violet), Stress (Coral Red)
local ARC_COLORS = { 0x38BDF8, 0x34D399, 0xA78BFA, 0xF87171 }

local BLOOD_MOONS = {
    { 1772532000, 1772553600 }, -- Mar 3, 2026
    { 1861884000, 1861905600 }, -- Dec 31, 2028
    { 1877040000, 1877061600 }  -- Jun 26, 2029
}

function load_location()
    local raw = moon.fs_read(LOCATION_FILE)
    if raw then
        local c, la, lo, tz = raw:match("([^\n]+)\n([%-%.%d]+)\n([%-%.%d]+)\n([%-%.%d]+)")
        if c and la and lo and tz then
            OBS_CITY  = c
            OBS_LAT   = tonumber(la)
            OBS_LON   = tonumber(lo)
            TZ_OFFSET = tonumber(tz)
        end
    end
end

function get_location_json()
    return string.format('{"city":"%s","lat":%.4f,"lon":%.4f,"tz":%.2f}', OBS_CITY, OBS_LAT, OBS_LON, TZ_OFFSET)
end

function set_location(city, lat, lon, tz)
    OBS_CITY  = city
    OBS_LAT   = lat
    OBS_LON   = lon
    TZ_OFFSET = tz
    moon.fs_write(LOCATION_FILE, string.format("%s\n%.4f\n%.4f\n%.2f", city, lat, lon, tz))
    moon.print(string.format("[LOC] Saved %s (%.4f, %.4f, UTC%+.1f)", city, lat, lon, tz))
    force_refresh()
end

function get_lunar_age(now)
    local days = (now - KNOWN_NEW_MOON) / 86400.0
    local age = days % SYNODIC_MONTH
    if age < 0 then age = age + SYNODIC_MONTH end
    return age
end

function get_sky_tilt_deg(now)
    local rad = math.pi / 180.0
    local deg = 180.0 / math.pi
    local d   = (now - 946728000) / 86400.0

    local M_sun = (357.5291 + 0.98560028 * d) % 360
    local L_sun = (280.4665 + 0.98564736 * d + 1.9148 * math.sin(M_sun * rad) + 0.0200 * math.sin(2 * M_sun * rad)) % 360
    local eps   = 23.4393 - 0.0000004 * d
    local ra_s  = math.atan(math.cos(eps * rad) * math.sin(L_sun * rad), math.cos(L_sun * rad))
    local dec_s = math.asin(math.sin(eps * rad) * math.sin(L_sun * rad))

    local L_m   = (218.316 + 13.176396 * d) % 360
    local M_m   = (134.963 + 13.064993 * d) % 360
    local F_m   = (93.272  + 13.229350 * d) % 360
    local lon_m = L_m + 6.289 * math.sin(M_m * rad)
    local lat_m = 5.128 * math.sin(F_m * rad)

    local lm_r, bm_r, ep_r = lon_m * rad, lat_m * rad, eps * rad
    local ra_m  = math.atan(math.sin(lm_r) * math.cos(ep_r) - math.tan(bm_r) * math.sin(ep_r), math.cos(lm_r))
    local dec_m = math.asin(math.sin(bm_r) * math.cos(ep_r) + math.cos(bm_r) * math.sin(ep_r) * math.sin(lm_r))

    local d_ra = ra_s - ra_m
    local chi  = math.atan(
        math.cos(dec_s) * math.sin(d_ra),
        math.sin(dec_s) * math.cos(dec_m) - math.cos(dec_s) * math.sin(dec_m) * math.cos(d_ra)
    )

    local gmst = (280.46061837 + 360.98564736629 * d) % 360
    local lst  = (gmst + OBS_LON) * rad
    local ha   = lst - ra_m
    local lat_r = OBS_LAT * rad
    local q    = math.atan(
        math.sin(ha),
        math.tan(lat_r) * math.cos(dec_m) - math.sin(dec_m) * math.cos(ha)
    )

    local age = get_lunar_age(now)
    local ref = (age < (SYNODIC_MONTH / 2.0)) and (math.pi / 2.0) or (-math.pi / 2.0)
    local tilt = (chi - q) * deg
    while tilt > 180 do tilt = tilt - 360 end
    while tilt < -180 do tilt = tilt + 360 end
    return tilt
end

function get_phase_name(age)
    local f = age / SYNODIC_MONTH
    if f < 0.03 or f >= 0.97 then return "NEW MOON"
    elseif f < 0.22 then return "WAXING CRESCENT"
    elseif f < 0.28 then return "FIRST QUARTER"
    elseif f < 0.47 then return "WAXING GIBBOUS"
    elseif f < 0.53 then return "FULL MOON"
    elseif f < 0.72 then return "WANING GIBBOUS"
    elseif f < 0.78 then return "LAST QUARTER"
    else return "WANING CRESCENT" end
end

function get_tint(now, age)
    for _, e in ipairs(BLOOD_MOONS) do
        if now >= e[1] and now <= e[2] then return 2 end
    end
    local half = SYNODIC_MONTH / 2.0
    if math.abs(age - half) <= 1.5 then
        local fm_curr = os.date("!*t", now - math.floor((age - half) * 86400))
        local fm_prev = os.date("!*t", now - math.floor((age + half) * 86400))
        if fm_curr.month == fm_prev.month then return 1 end
    end
    return 0
end

function on_mood_update(m, e, s, st)
    local now = moon.time()
    local lt  = moon.localtime(TZ_OFFSET)
    local age = get_lunar_age(now)

    moon.arcs(m, e, s, st, ARC_COLORS[1], ARC_COLORS[2], ARC_COLORS[3], ARC_COLORS[4])

    local speed = 1.6 + ((st - s) * 0.25)
    if speed < 1.0 then speed = 1.0 end
    moon.pulse(true, speed)

    local date_str = string.format("%04d-%02d-%02d", lt.year, lt.month, lt.day)
    local row = string.format("%s,%d,%d,%.2f,%d,%d,%d,%d", date_str, lt.year, lt.yday, age, m, e, s, st)
    moon.fs_append(HISTORY_FILE, row)
    moon.print("[MOOD] Logged: " .. row)
end

function get_similar_templates()
    local raw = moon.fs_read(HISTORY_FILE)
    if not raw then return "[]" end

    local now     = moon.time()
    local lt      = moon.localtime(TZ_OFFSET)
    local cur_age = get_lunar_age(now)
    local items   = {}

    for line in raw:gmatch("[^\r\n]+") do
        local d_str, yr, yday, age, m, e, s, st = line:match("([^,]+),(%d+),(%d+),([%d%.]+),(%d),(%d),(%d),(%d)")
        if d_str then
            yr, yday, age = tonumber(yr), tonumber(yday), tonumber(age)
            if yr < lt.year then
                local day_diff = math.abs(yday - lt.yday)
                if day_diff > 182 then day_diff = 365 - day_diff end
                local age_diff = math.abs(age - cur_age)
                if age_diff > (SYNODIC_MONTH / 2) then age_diff = SYNODIC_MONTH - age_diff end

                if day_diff <= 14 and age_diff <= 1.5 then
                    table.insert(items, string.format(
                        '{"date":"%s","age":%.1f,"m":%s,"e":%s,"s":%s,"st":%s}',
                        d_str, age, m, e, s, st
                    ))
                end
            end
        end
    end
    return "[" .. table.concat(items, ",") .. "]"
end

function restore_last_mood()
    local raw = moon.fs_read(HISTORY_FILE)
    local m, e, s, st = 3, 3, 3, 2
    if raw then
        for line in raw:gmatch("[^\r\n]+") do
            local lm, le, ls, lst = line:match("[^,]+,%d+,%d+,[%d%.]+,(%d),(%d),(%d),(%d)")
            if lm then m, e, s, st = tonumber(lm), tonumber(le), tonumber(ls), tonumber(lst) end
        end
    end
    moon.arcs(m, e, s, st, ARC_COLORS[1], ARC_COLORS[2], ARC_COLORS[3], ARC_COLORS[4])
    local speed = 1.6 + ((st - s) * 0.25)
    if speed < 1.0 then speed = 1.0 end
    moon.pulse(true, speed)
end

function update_night_dimming()
    local lt = moon.localtime(TZ_OFFSET)
    if lt.hour >= 22 or lt.hour < 7 then moon.brightness(0.25)
    else moon.brightness(1.0) end
end

local last_draw = 0
local REFRESH_INTERVAL = 900

function force_refresh()
    last_draw = 0
    on_tick()
end

function on_tick()
    local now = moon.time()
    if (now - last_draw) < REFRESH_INTERVAL then return end
    last_draw = now

    update_night_dimming()
    local age   = get_lunar_age(now)
    local tint  = get_tint(now, age)
    local tilt  = get_sky_tilt_deg(now)
    local name  = get_phase_name(age)
    if tint == 1 then name = "BLUE MOON"
    elseif tint == 2 then name = "BLOOD MOON" end

    local illum = math.floor((1.0 - math.cos((age / SYNODIC_MONTH) * 2.0 * math.pi)) / 2.0 * 100.0)
    local stats = string.format("%d%% | DAY %.1f", illum, age)

    moon.set_alt_bottom(moon.ip())
    moon.render(age, tint, name, stats, tilt)
end

load_location()
restore_last_mood()
on_tick()