math.randomseed(42)
wrk.method = "POST"
wrk.headers["Content-Type"] = "application/json"
local n = 0
request = function()
  n = n + 1
  local side, id
  if n % 2 == 1 then side, id = "buy", math.random(1, 8)
  else side, id = "sell", math.random(9, 16) end
  local body = string.format('{"type":"limit","side":"%s","price":100,"quantity":1,"bot_id":%d}', side, id)
  return wrk.format(nil, "/order", nil, body)
end
