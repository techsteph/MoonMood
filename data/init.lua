-- MoonMood init.lua (Lua 5.4 Astronomical Sky-Tilt, Dimming & Wellness Logger)
local SYNODIC_MONTH  = 29.53058867
local KNOWN_NEW_MOON = 947182440 -- Jan 6, 2000 18:14 UTC

last_draw = 0
REFRESH_INTERVAL = 900 -- 15 minutes

local BLOOD_MOONS = {
    { 1772532000, 1772553600 }, -- Mar 3, 2026
    { 1861884000, 1861905600 }, -- Dec 31, 2028
    { 1877040000, 1877061600 }  -- Jun 26, 2029
}

function get_lunar_age(now)
    local days = (now - KNOWN_NEW_MOON) / 86400.0
    local age = days % SYNODIC_MONTH
    if age < 0 then age = age + SYNODIC_MONTH end
    return age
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

-- Compute horizon-referenced bright-limb orientation (chi - q) in degrees
function compute_sky_tilt(now, lat_deg, lon_deg)
    local rad = math.pi / 180.0
    local deg = 180.0 / math.pi
    local d = (now - 946728000) / 86400.0 -- Days since J2000.0

    -- Sun low-precision ecliptic & equatorial coordinates
    local g_sun = (357.529 + 0.98560028 * d) * rad
    local q_sun = (280.459 + 0.98564736 * d) % 360.0
    local l_sun = (q_sun + 1.915 * math.sin(g_sun) + 0.020 * math.sin(2 * g_sun)) * rad
    local eps   = (23.439 - 0.00000036 * d) * rad

    local ra_sun  = math.atan(math.cos(eps) * math.sin(l_sun), math.cos(l_sun))
    local dec_sun = math.asin(math.sin(eps) * math.sin(l_sun))

    -- Moon low-precision ecliptic & equatorial coordinates
    local L_m = (218.316 + 13.176396 * d) * rad
    local M_m = (134.963 + 13.064993 * d) * rad
    local F_m = (93.272  + 13.229350 * d) * rad

    local lon_m = L_m + (6.289 * math.sin(M_m)) * rad
    local lat_m = (5.128 * math.sin(F_m)) * rad

    local sin_lm = math.sin(lon_m)
    local cos_lm = math.cos(lon_m)
    local sin_bm = math.sin(lat_m)
    local cos_bm = math.cos(lat_m)

    local ra_m  = math.atan(sin_lm * math.cos(eps) - math.tan(lat_m) * math.sin(eps), cos_lm)
    local dec_m = math.asin(sin_bm * math.cos(eps) + cos_bm * math.sin(eps) * sin_lm)

    -- Position angle of Moon's bright limb (chi)
    local d_ra = ra_sun - ra_m
    local y_chi = math.cos(dec_sun) * math.sin(d_ra)
    local x_chi = math.sin(dec_sun) * math.cos(dec_m) - math.cos(dec_sun) * math.sin(dec_m) * math.cos(d_ra)
    local chi = math.atan(y_chi, x_chi)

    -- Local Hour Angle & Parallactic Angle (q)
    local gmst = (18.697374558 + 24.06570982441908 * d) % 24.0
    local lst  = (gmst * 15.0 + lon_deg) * rad
    local ha   = lst - ra_m
    local lat_r = lat_deg * rad

    local y_q = math.sin(ha)
    local x_q = math.tan(lat_r) * math.cos(dec_m) - math.sin(dec_m) * math.cos(ha)
    local q   = math.atan(y_q, x_q)

    -- Rotate from standard +x (right) reference to bright-limb sky angle
    local tilt = ((chi - q) * deg) - 90.0
    while tilt > 180.0 do tilt = tilt - 360.0 end
    while tilt < -180.0 do tilt = tilt + 360.0 end
    return tilt
end

function update_night_dimming(tz)
    local lt = moon.localtime(tz)
    if lt.hour >= 22 or lt.hour < 7 then
        moon.brightness(0.25)
    else
        moon.brightness(1.0)
    end
end

-- Save check-in to /mood_history.csv
function on_mood_saved(m, e, s, st)
    local loc = moon.get_location()
    local lt  = moon.localtime(loc.tz)
    local now = moon.time()
    local age = get_lunar_age(now)
    local date_str = string.format("%04d-%02d-%02d", lt.year, lt.month, lt.day)

    local f = io.open("/mood_history.csv", "a")
    if f then
        f:write(string.format("%s,%d,%.2f,%d,%d,%d,%d\n", date_str, lt.yday, age, m, e, s, st))
        f:close()
    end
    last_draw = 0
    on_tick()
end

-- Recall entries from prior years within +/-14 calendar days & +/-1.5 lunar days
function get_similar_templates_json()
    local f = io.open("/mood_history.csv", "r")
    if not f then return "[]" end

    local loc = moon.get_location()
    local lt  = moon.localtime(loc.tz)
    local cur_age = get_lunar_age(moon.time())
    local cur_date = string.format("%04d-%02d-%02d", lt.year, lt.month, lt.day)

    local items = {}
    for line in f:lines() do
        local d_str, yday_s, age_s, m_s, e_s, s_s, st_s =
            line:match("([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+)")
        if d_str and d_str ~= cur_date then
            local yd = tonumber(yday_s) or 0
            local ag = tonumber(age_s) or 0
            local day_diff = math.abs(yd - lt.yday)
            if day_diff > 180 then day_diff = 365 - day_diff end
            local age_diff = math.abs(ag - cur_age)
            if age_diff > 14.76 then age_diff = 29.53 - age_diff end

            if day_diff <= 14 and age_diff <= 1.5 then
                table.insert(items, string.format(
                    '{"date":"%s","age":%.2f,"m":%d,"e":%d,"s":%d,"st":%d}',
                    d_str, ag, tonumber(m_s), tonumber(e_s), tonumber(s_s), tonumber(st_s)
                ))
            end
        end
    end
    f:close()
    return "[" .. table.concat(items, ",") .. "]"
end

function on_tick()
    local now = moon.time()
    if (now - last_draw) < REFRESH_INTERVAL then
        return
    end
    last_draw = now

    local loc = moon.get_location()
    update_night_dimming(loc.tz)

    local age   = get_lunar_age(now)
    local tint  = get_tint(now, age)
    local tilt  = compute_sky_tilt(now, loc.lat, loc.lon)
    local name  = get_phase_name(age)
    if tint == 1 then name = "BLUE MOON"
    elseif tint == 2 then name = "BLOOD MOON" end

    local illum = math.floor((1.0 - math.cos((age / SYNODIC_MONTH) * 2.0 * math.pi)) / 2.0 * 100.0)
    local stats = string.format("%d%% | DAY %.1f", illum, age)

    moon.render(age, tint, name, stats, tilt)
end

-- Boot rendering
moon.led(false)
on_tick()