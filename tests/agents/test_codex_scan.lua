-- The Codex session scan keeps the counts of each file and reads only what
-- was added, and the JSON decoder it shares with the other collectors.
local H = require("harness")
local ffi = require("ffi")
ffi.cdef[[int setenv(const char*, const char*, int); int unsetenv(const char*);]]
local function set_env(k, v)
  if v == nil then ffi.C.unsetenv(k) else ffi.C.setenv(k, v, 1) end
end

local BIN = debug.getinfo(1, "S").source:match("^@(.*)/[^/]+$") .. "/../../src/plugins/fred.agents/bin"
local M = assert(loadfile(BIN .. "/tam-agent-usage-codex"))()
local T = H.suite("fred.agents.test_codex_scan")

local function with_home(fn)
  local tmp = H.tmpdir("codex-scan")
  local names = { "HOME", "CODEX_HOME", "XDG_CACHE_HOME", "XDG_DATA_HOME" }
  local saved = {}
  for _, k in ipairs(names) do saved[k] = os.getenv(k) end
  set_env("HOME", tmp); set_env("CODEX_HOME", tmp .. "/codex")
  set_env("XDG_CACHE_HOME", tmp .. "/cache"); set_env("XDG_DATA_HOME", tmp .. "/data")
  H.mkdirp(tmp .. "/codex/sessions")
  local ok, err = pcall(fn, tmp .. "/codex/sessions/a.jsonl")
  for _, k in ipairs(names) do set_env(k, saved[k]) end
  if not ok then error(err, 0) end
end

local STAMP = os.date("!%Y-%m-%dT%H:%M:%SZ")
local function model(name)
  return '{"timestamp":"' .. STAMP .. '","type":"turn_context","payload":{"model":"' .. name .. '"}}\n'
end
local function tokens(input, cached, output)
  return string.format('{"timestamp":"%s","type":"event_msg","payload":{"type":"token_count","info":'
    .. '{"last_token_usage":{"input_tokens":%d,"cached_input_tokens":%d,"output_tokens":%d}}}}\n',
    STAMP, input, cached, output)
end
local function append(path, text)
  local f = assert(io.open(path, "ab")); f:write(text); f:close()
end
local function scan() return M.scan_native_codex_sessions().stats() end

T("a file that grows is read on with its model", function()
  with_home(function(path)
    H.write(path, model("one") .. tokens(100, 40, 5))
    local s = scan()
    H.eq(s.totalPrompts, 1)
    H.eq(s.modelUsage.one.inputTokens, 60)
    H.eq(s.modelUsage.one.cacheReadInputTokens, 40)
    append(path, tokens(10, 0, 1) .. model("two") .. tokens(7, 0, 2))
    s = scan()
    H.eq(s.totalPrompts, 3)
    H.eq(s.totalSessions, 1)
    H.eq(s.modelUsage.one.inputTokens, 70)
    H.eq(s.modelUsage.two.outputTokens, 2)
    H.eq(s.todayPrompts, 3)
    H.eq(scan().todayTotalTokens, s.todayTotalTokens)
  end)
end)

T("only the added part is read", function()
  with_home(function(path)
    H.write(path, model("one") .. tokens(100, 0, 5))
    scan()
    -- Spoil the part already counted, without changing its length.
    local f = assert(io.open(path, "r+b")); f:write((" "):rep(40)); f:close()
    append(path, tokens(1, 0, 1))
    local s = scan()
    H.eq(s.totalPrompts, 2)
    H.eq(s.modelUsage.one.inputTokens, 101)
  end)
end)

T("a half-written line is counted once, when it is whole", function()
  with_home(function(path)
    local line = tokens(100, 0, 5)
    H.write(path, model("one") .. line:sub(1, 90))
    H.eq(scan().totalPrompts, 0)
    append(path, line:sub(91))
    H.eq(scan().totalPrompts, 1)
    append(path, (tokens(1, 0, 1):gsub("\n$", "")))
    H.eq(scan().totalPrompts, 2)
    append(path, "\n" .. tokens(1, 0, 1))
    H.eq(scan().totalPrompts, 3)
  end)
end)

T("replaced, shortened and removed files are counted afresh", function()
  with_home(function(path)
    H.write(path, model("one") .. tokens(100, 0, 5) .. tokens(100, 0, 5))
    H.eq(scan().totalPrompts, 2)
    H.write(path .. ".new", model("three") .. tokens(1, 0, 1):rep(5))
    assert(os.rename(path .. ".new", path))
    local s = scan()
    H.eq(s.totalPrompts, 5)
    H.eq(s.modelUsage.one, nil)
    local f = assert(io.open(path, "wb")); f:write(model("four") .. tokens(9, 0, 1)); f:close()
    H.eq(scan().modelUsage.four.inputTokens, 9)
    assert(os.remove(path))
    H.eq(scan().totalPrompts, 0)
  end)
end)

T("a damaged count file is ignored", function()
  with_home(function(path)
    H.write(path, model("one") .. tokens(100, 0, 5))
    scan()
    for _, text in ipairs({ "", "{", "[]", '{"schemaVersion":1,"files":7}' }) do
      H.write(M.scan_files_path(), text)
      H.eq(scan().totalPrompts, 1)
    end
  end)
end)

T("text that quotes a token count is not one", function()
  with_home(function(path)
    H.write(path, '{"type":"response_item","payload":{"type":"message","text":"'
      .. (tokens(5, 0, 5):gsub("\n", ""):gsub('"', '\\"')) .. '"}}\n')
    H.eq(scan().totalPrompts, 0)
  end)
end)

T("the decoder reads every escape and refuses broken text", function()
  for _, agent in ipairs({ "codex", "claude", "cursor", "muse", "antigravity" }) do
    local decode = assert(loadfile(BIN .. "/tam-agent-usage-" .. agent))().json_decode
    H.eq(decode('"a\\"b\\\\c\\/d\\n\\t\\u00e9\\ud83d\\ude00z"'), 'a"b\\c/d\n\té\240\159\152\128z')
    H.eq(decode('""'), "")
    H.eq(decode(' { "k" : [ 1 , -2.5e1 , true , "x\\\\" ] } ').k[4], "x\\")
    for _, bad in ipairs({ '"abc', '"abc\\', '"a\\q"', '"\\u12"', '{"a":1', '[1,', '"a" x', "" }) do
      H.eq(decode(bad), nil, bad)
    end
  end
end)

return T
