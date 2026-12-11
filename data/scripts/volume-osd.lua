-- The volume keys: raise, lower or mute the default output with wpctl
-- (PipeWire's), and show the level on screen. Enable it in rc.xml:
--   <waybox><scripts><script>/usr/share/waybox/scripts/volume-osd.lua</script></scripts></waybox>
-- (or copy it to ~/.config/waybox/ and change the settings below).
-- Script bindings come before rc.xml's: this one's volume keys win.

local step = "5%"
local max = 1.5  -- up to 150% (1.0: never past 100%)
local sink = "@DEFAULT_AUDIO_SINK@"

local function show()
  wb.spawn({ "wpctl", "get-volume", sink }, function(out, code)
    if code ~= 0 then return end
    local level = tonumber(out:match("Volume:%s*([%d%.]+)"))
    if not level then return end
    local muted = out:find("[MUTED]", 1, true) ~= nil
    local icon = muted and "audio-volume-muted-symbolic"
      or level < 0.34 and "audio-volume-low-symbolic"
      or level < 0.67 and "audio-volume-medium-symbolic"
      or "audio-volume-high-symbolic"
    -- (one id: pressed again and again, it updates in place)
    wb.osd{ id = "volume", text = muted and "Muted" or "Volume", level = level, max = max,
            icon = icon }
  end)
end

local function wpctl(...)
  wb.spawn({ "wpctl", ... }, show)
end

wb.bind("XF86AudioRaiseVolume", function()
  wpctl("set-volume", "-l", tostring(max), sink, step .. "+")
end)
wb.bind("XF86AudioLowerVolume", function() wpctl("set-volume", sink, step .. "-") end)
wb.bind("XF86AudioMute", function() wpctl("set-mute", sink, "toggle") end)
