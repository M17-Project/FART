-- Helpers of ham-base.sty (loaded once with dofile).
ham = ham or {}
local en = {"January","February","March","April","May","June","July","August","September",
  "October","November","December"}
local cz = {"ledna","února","března","dubna","května","června","července","srpna","září","října",
  "listopadu","prosince"}
-- ISO date "2026-11-22" in words: "22~November 2026", Czech "22.~listopadu 2026"
function ham.date(iso, lang)
  local y, m, d = iso:match("^(%d+)-(%d+)-(%d+)$")
  if not y then tex.sprint(iso) return end
  m, d = tonumber(m), tonumber(d)
  if lang == "czech" then tex.sprint(d .. ".~" .. cz[m] .. "~" .. y)
  else tex.sprint(d .. "~" .. en[m] .. "~" .. y) end
end
return ham
