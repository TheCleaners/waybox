-- Picture-in-picture windows stay on every desktop. Enable it in rc.xml:
--   <waybox><scripts><script>/usr/share/waybox/scripts/pip.lua</script></scripts></waybox>
--
-- A window counts when the program says so itself: its xdg-toplevel-tag is
-- "pip" or "picture-in-picture". Programs that don't tag their PiP window
-- can be added by title: copy this script and fill in `titles` with Lua
-- patterns for the titles your programs use (they differ by program and
-- language), such as "^Picture%-in%-Picture$".

local tags = { pip = true, ["picture-in-picture"] = true }
local titles = {}

local function is_pip(w)
  if w.tag and tags[w.tag] then return true end
  for _, t in ipairs(titles) do
    if (w.title or ""):match(t) then return true end
  end
  return false
end

local function place(w)
  if is_pip(w) and not w.omnipresent then w:toggle_omnipresent() end
end

wb.on("window.new", place)
-- Some programs set the title only after the window opens.
wb.on("window.title", place)
