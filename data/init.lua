-- MoonMood Lua 5.4 Engine: Sky Visibility (Rise/Set/Alt), Tilt, Wellness Baseline & Auto Brightness
local SYNODIC_MONTH  = 29.53058867
local KNOWN_NEW_MOON = 947182440
local deg = 180.0 / math.pi
local rad = math.pi / 180.0

local BLOOD_MOONS = {
    { 1772532000, 1772553600 }, -- Mar 3, 2026
    { 1861884000, 1861905600 }, -- Dec 31, 2028
    { 1877040000, 1877061600 }  -- Jun 26, 2029
}

local manual_override_yday = nil
last_draw = 0

function get_lunar_age(now)
    local days = (now - KNOWN_NEW_MOON) / 86400.0
    local age = days % SYNODIC_MONTH
    if age < 0 then age = age + SYNODIC_MONTH end
    return age
end

function get_phase_name(age)
    if age < 1.85 or age >= 27.68 then return "NEW MOON"
    elseif age < 5.54 then return "WAXING CRESCENT"
    elseif age < 9.23 then return "FIRST QUARTER"
    elseif age < 12.91 then return "WAXING GIBBOUS"
    elseif age < 16.61 then return "FULL MOON"
    elseif age < 20.30 then return "WANING GIBBOUS"
    elseif age < 23.99 then return "LAST QUARTER"
    else return "WANING CRESCENT" end
end

function get_tint(now, age)
    for _, e in ipairs(BLOOD_MOONS) do
        if now >= e[1] and now <= e[2] then return 2 end
    end
    local half = SYNODIC_MONTH / 2.0
    if math.abs(age - half) <= 1.5 then
        local fm1 = os.date("!*t", now - math.floor((age - half) * 86400))
        local fm0 = os.date("!*t", now - math.floor((age + half) * 86400))
        if fm1.month == fm0.month then return 1 end
    end
    return 0
end

-- Compute lunar equatorial coords (RA, Dec) and Local Hour Angle at UTC unix timestamp
function get_lunar_equatorial(now, lonDeg)
    local d = (now - 946728000.0) / 86400.0 -- Days since J2000.0
    local L = (218.316 + 13.176396 * d) % 360.0
    local M = (134.963 + 13.064993 * d) % 360.0
    local F = (93.272  + 13.229350 * d) % 360.0

    local lon = (L + 6.289 * math.sin(M * rad)) * rad
    local lat = (5.128 * math.sin(F * rad)) * rad
    local eps = 23.439 * rad

    local sinDec = math.sin(lat) * math.cos(eps) + math.cos(lat) * math.sin(eps) * math.sin(lon)
    local dec = math.asin(math.max(-1.0, math.min(1.0, sinDec)))
    local ra  = math.atan(math.sin(lon) * math.cos(eps) - math.tan(lat) * math.sin(eps), math.cos(lon))

    local gmst = (280.46061837 + 360.98564736629 * d) % 360.0
    local lst  = (gmst + lonDeg) * rad
    local H    = lst - ra
    return ra, dec, H
end

-- Compute altitude (deg), sky tilt (deg), and today's Moonrise / Moonset strings
function compute_sky_geometry(now, loc)
    local latRad = loc.lat * rad
    local _, dec, H = get_lunar_equatorial(now, loc.lon)

    local sinAlt = math.sin(latRad) * math.sin(dec) + math.cos(latRad) * math.cos(dec) * math.cos(H)
    local altDeg = math.asin(math.max(-1.0, math.min(1.0, sinAlt))) * deg

    -- Parallactic + solar bright-limb tilt angle
    local q = math.atan(math.sin(H), math.tan(latRad) * math.cos(dec) - math.sin(dec) * math.cos(H))
    local d = (now - 946728000.0) / 86400.0
    local gSun = (357.529 + 0.98560028 * d) * rad
    local sunLon = (280.459 + 0.98564736 * d + 1.915 * math.sin(gSun)) * rad
    local eps = 23.439 * rad
    local sunDec = math.asin(math.sin(eps) * math.sin(sunLon))
    local sunRa  = math.atan(math.cos(eps) * math.sin(sunLon), math.cos(sunLon))

    local _, moonDec, _ = get_lunar_equatorial(now, loc.lon)
    local moonRa = ( (280.46061837 + 360.98564736629 * d + loc.lon) * rad ) - H
    local dRa = sunRa - moonRa
    local chi = math.atan(math.cos(sunDec) * math.sin(dRa),
                           math.sin(sunDec) * math.cos(moonDec) - math.cos(sunDec) * math.sin(moonDec) * math.cos(dRa))
    local tiltDeg = ((chi - q) * deg) - 90.0

    -- Sweep local midnight -> +24h in 10-min steps to find Moonrise and Moonset (horizon = -0.3 deg)
    local localNow = now + math.floor(loc.tz * 3600)
    local midnightUtc = (localNow - (localNow % 86400)) - math.floor(loc.tz * 3600)
    local riseStr, setStr = "--:--", "--:--"
    local prevAlt = nil
    local horizon = -0.3

    for step = 0, 144 do
        local t = midnightUtc + step * 600
        local _, dStep, hStep = get_lunar_equatorial(t, loc.lon)
        local sAlt = math.sin(latRad) * math.sin(dStep) + math.cos(latRad) * math.cos(dStep) * math.cos(hStep)
        local aStep = math.asin(math.max(-1.0, math.min(1.0, sAlt))) * deg

        if prevAlt ~= nil then
            if prevAlt < horizon and aStep >= horizon and riseStr == "--:--" then
                local frac = (horizon - prevAlt) / (aStep - prevAlt)
                local tEvent = (t - 600 + frac * 600) + math.floor(loc.tz * 3600)
                local mins = math.floor((tEvent % 86400) / 60)
                riseStr = string.format("%02d:%02d", math.floor(mins / 60), mins % 60)
            elseif prevAlt >= horizon and aStep < horizon and setStr == "--:--" then
                local frac = (prevAlt - horizon) / (prevAlt - aStep)
                local tEvent = (t - 600 + frac * 600) + math.floor(loc.tz * 3600)
                local mins = math.floor((tEvent % 86400) / 60)
                setStr = string.format("%02d:%02d", math.floor(mins / 60), mins % 60)
            end
        end
        prevAlt = aStep
    end

    return altDeg, tiltDeg, riseStr, setStr
end

function compute_lunar_seasonal_baseline(lt, age)
    local season_wave = math.cos(((lt.yday - 172) / 365.25) * 2.0 * math.pi)
    local full_prox   = 0.5 * (1.0 - math.cos((age / SYNODIC_MONTH) * 2.0 * math.pi))

    local mood   = math.floor(3.2 + 0.9 * season_wave + 0.3 * full_prox + 0.5)
    local energy = math.floor(3.1 + 1.0 * season_wave + 0.4 * full_prox + 0.5)
    local sleep  = math.floor(3.6 - 1.1 * full_prox + 0.3 * season_wave + 0.5)
    local stress = math.floor(2.4 - 0.6 * season_wave + 0.5 * full_prox + 0.5)

    local function clamp(v) return math.max(1, math.min(5, v)) end
    return clamp(mood), clamp(energy), clamp(sleep), clamp(stress)
end

function update_auto_brightness(loc)
    if not moon.is_auto_brightness() then
        return
    end
    local lt = moon.localtime(loc.tz)
    if lt.hour >= 22 or lt.hour < 7 then
        moon.brightness(0.35)
    else
        moon.brightness(1.0)
    end
end

function on_mood_saved(m, e, s, st)
    local loc = moon.get_location()
    local lt = moon.localtime(loc.tz)
    manual_override_yday = lt.yday

    local now = moon.time()
    local age = get_lunar_age(now)
    local f = io.open("/mood_history.csv", "a")
    if f then
        f:write(string.format("%04d-%02d-%02d,%d,%.2f,%d,%d,%d,%d\n",
                lt.year, lt.month, lt.day, lt.yday, age, m, e, s, st))
        f:close()
    end
    last_draw = 0
    on_tick()
end

function get_similar_templates_json()
    local loc = moon.get_location()
    local lt = moon.localtime(loc.tz)
    local age = get_lunar_age(moon.time())
    local f = io.open("/mood_history.csv", "r")
    if not f then return "[]" end

    local items = {}
    for line in f:lines() do
        local dt, yd, lAge, m, e, s, st = line:match("([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+)")
        if dt and tonumber(yd) then
            local dDay = math.abs(tonumber(yd) - lt.yday)
            if dDay > 182 then dDay = 365 - dDay end
            local dAge = math.abs(tonumber(lAge) - age)
            if dAge > (SYNODIC_MONTH / 2) then dAge = SYNODIC_MONTH - dAge end
            if dDay <= 14 and dAge <= 1.5 then
                table.insert(items, string.format(
                    '{"date":"%s","age":%.1f,"m":%d,"e":%d,"s":%d,"st":%d}',
                    dt, tonumber(lAge), tonumber(m), tonumber(e), tonumber(s), tonumber(st)
                ))
            end
        end
    end
    f:close()
    return "[" .. table.concat(items, ",") .. "]"
end

function on_tick()
    local now = moon.time()
    local loc = moon.get_location()
    local lt  = moon.localtime(loc.tz)
    local age = get_lunar_age(now)
    local tint = get_tint(now, age)

    update_auto_brightness(loc)

    if manual_override_yday ~= lt.yday then
        local bm, be, bs, bst = compute_lunar_seasonal_baseline(lt, age)
        moon.set_axes(bm, be, bs, bst)
    end

    local altDeg, tiltDeg, riseStr, setStr = compute_sky_geometry(now, loc)
    local isVisible = (altDeg > 0.0)
    moon.set_visibility(altDeg, isVisible, riseStr, setStr)

    local illum = math.floor((1.0 - math.cos((age / SYNODIC_MONTH) * 2.0 * math.pi)) / 2.0 * 100.0)
    local skyTag = isVisible and string.format("SKY +%d°", math.floor(altDeg + 0.5)) or ("RISE " .. riseStr)
    local botLabel = string.format("%d%% | %s", illum, skyTag)

    moon.render(age, tint, get_phase_name(age), botLabel, tiltDeg)
end

moon.led(false)
on_tick()