-- wrk -s scripts/load.lua http://127.0.0.1:8080 -- A|B|C|D|E
function init(args)
  local scenario = args[1]
  local headers = {["Content-Type"] = "application/json"}
  local create = wrk.format("POST", "/items", headers, '{"name":"load","value":0}')
  local health = wrk.format("GET", "/health")
  local list = wrk.format("GET", "/items?limit=8")
  local increment = wrk.format("POST", "/items/1/increment", headers, '{"delta":1}')
  local get, patch, put = {}, {}, {}
  for i = 1, 128 do
    local path = "/items/" .. i
    get[i] = wrk.format("GET", path)
    patch[i] = wrk.format("PATCH", path, headers, '{"value":1}')
    put[i] = wrk.format("PUT", path, headers, '{"name":"load","value":1}')
  end
  local index = 0
  local ids = {}
  if scenario == "C" or scenario == "E" then
    response = function(status, _, body)
      if status == 201 and #ids < 10000 then
        ids[#ids + 1] = body:match('"id":(%d+)')
      end
    end
  end
  local function remove()
    local id = table.remove(ids)
    if id then return wrk.format("DELETE", "/items/" .. id) end
    return create
  end
  request = function()
    index = index + 1
    local key = 1 + index % 128
    local slot = index % 10
    if scenario == "A" then return health end
    if scenario == "D" then return increment end
    if scenario == "B" then
      if slot == 0 then return patch[key] end
      return get[key]
    end
    if scenario == "C" then
      if slot < 5 then return create end
      if slot < 7 then return patch[key] end
      if slot == 7 then return put[key] end
      return remove()
    end
    local op = index % 8
    if op == 0 then return health end
    if op == 1 then return list end
    if op == 2 then return get[key] end
    if op == 3 then return create end
    if op == 4 then return put[key] end
    if op == 5 then return patch[key] end
    if op == 6 then return increment end
    return remove()
  end
end

function done(summary, latency, _)
  local e = summary.errors
  print(string.format("RESULT %.0f %.3f %.3f %.3f %d %d %d %d %d %d",
    summary.requests * 1e6 / summary.duration, latency:percentile(50)/1000,
    latency:percentile(99)/1000, latency:percentile(99.9)/1000,
    summary.requests, e.status, e.connect, e.read, e.write, e.timeout))
end
