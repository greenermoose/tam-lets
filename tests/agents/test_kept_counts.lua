-- The Claude, Cursor and Muse scans keep the counts of each file and read a
-- file again only when it changed.
local H = require("harness")
local ffi = require("ffi")
ffi.cdef[[int setenv(const char*, const char*, int); int unsetenv(const char*);]]
local function set_env(k, v)
  if v == nil then ffi.C.unsetenv(k) else ffi.C.setenv(k, v, 1) end
end
local BIN = debug.getinfo(1, "S").source:match("^@(.*)/[^/]+$") .. "/../../src/plugins/fred.agents/bin"
local T = H.suite("fred.agents.test_kept_counts")

local function with_home(agent, fn)
  local M = assert(loadfile(BIN .. "/tam-agent-usage-" .. agent))()
  local tmp = H.tmpdir("kept-counts")
  local names = { "HOME", "XDG_CACHE_HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME" }
  local saved = {}
  for _, k in ipairs(names) do saved[k] = os.getenv(k) end
  set_env("HOME", tmp); set_env("XDG_CACHE_HOME", tmp .. "/cache")
  set_env("XDG_DATA_HOME", tmp .. "/data"); set_env("XDG_CONFIG_HOME", tmp .. "/config")
  local ok, err = pcall(fn, M, tmp)
  for _, k in ipairs(names) do set_env(k, saved[k]) end
  if not ok then error(err, 0) end
end
local function write(path, text)
  H.mkdirp(path:match("^(.*)/")); H.write(path, text)
end
local function append(path, text)
  local f = assert(io.open(path, "ab")); f:write(text); f:close()
end
-- The second scan must come from the kept counts: they are altered on disk.
local function spoil(path, from, to)
  local text = H.read(path)
  local a, b = text:find(from, 1, true); assert(a, from .. " is not in the kept counts")
  H.write(path, text:sub(1, a - 1) .. to .. text:sub(b + 1))
end

local STAMP = os.date("!%Y-%m-%dT%H:%M:%SZ")

T("claude counts a repeated message once across files", function()
  with_home("claude", function(M, tmp)
    local root = tmp .. "/projects"
    local function line(id, session, input)
      return string.format('{"type":"assistant","timestamp":"%s","sessionId":"%s","message":{%s"role":"assistant",'
        .. '"model":"m","usage":{"input_tokens":%d,"output_tokens":1}}}\n', STAMP, session,
        id and '"id":"' .. id .. '",' or "", input)
    end
    write(root .. "/p/a.jsonl", line("m1", "s1", 100) .. line("m1", "s1", 100) .. line(nil, "s1", 7))
    write(root .. "/p/b.jsonl", line("m1", "s2", 100) .. line("m2", "s2", 50) .. line(nil, "s2", 9))
    local s = M.scan_projects(root)
    H.eq(s.totalPrompts, 4) -- m1, m2 and one message without an id in each file
    H.eq(s.totalSessions, 2)
    H.eq(s.modelUsage.m.inputTokens, 166)
    spoil(M.scan_files_path(root), "\\t50\\t", "\\t51\\t")
    H.eq(M.scan_projects(root).modelUsage.m.inputTokens, 167)
    append(root .. "/p/b.jsonl", line("m3", "s2", 1000))
    H.eq(M.scan_projects(root).modelUsage.m.inputTokens, 1166)
    assert(os.remove(root .. "/p/a.jsonl"))
    s = M.scan_projects(root)
    H.eq(s.totalSessions, 1)
    H.eq(s.modelUsage.m.inputTokens, 1159) -- b's own copy of m1 counts now
    H.write(M.scan_files_path(root), "{")
    H.eq(M.scan_projects(root).totalPrompts, 4)
  end)
end)

T("cursor adds a session's subagents and leaves other files out", function()
  with_home("cursor", function(M, tmp)
    local dir = tmp .. "/.cursor/projects/p/agent-transcripts/s1"
    local ask = '{"role":"user","message":{"content":[{"type":"text","text":"hi"}]}}\n'
    write(dir .. "/s1.jsonl", ask .. ask .. '{"role":"assistant"}\n')
    write(dir .. "/subagents/x.jsonl", ask)
    write(dir .. "/other/y.jsonl", ask)
    write(tmp .. "/.cursor/projects/p/agent-transcripts/s2/subagents/z.jsonl", ask)
    local s = M.local_stats()
    H.eq(s.totalPrompts, 3)
    H.eq(s.totalSessions, 1)
    H.eq(s.todayPrompts, 3)
    spoil(M.scan_files_path(), '"prompts":2', '"prompts":4')
    H.eq(M.local_stats().totalPrompts, 5)
    append(dir .. "/s1.jsonl", ask)
    H.eq(M.local_stats().totalPrompts, 4)
  end)
end)

T("muse keeps tokens, prompts and the last quota message", function()
  with_home("muse", function(M, tmp)
    local path = tmp .. "/data/muse/sessions/2026/12/28/s1/session.jsonl"
    local now = os.time() * 1000000
    local function reply(at, input)
      return string.format('{"recorded_at":%d,"payload_type":"runtime.session","payload":{"event":{"kind":"model_completed",'
        .. '"model":"m","usage":{"input_tokens":%d,"output_tokens":1}}}}\n', at, input)
    end
    write(path, string.format('{"recorded_at":%d,"payload_type":"runtime.user_intent.accepted","payload":{}}\n', now)
      .. reply(now, 50) .. string.format('{"recorded_at":%d,"payload_type":"runtime.session","payload":{"event":'
      .. '{"kind":"model_failure_terminal_intent","reason":"quota exhausted. Your window resets at 2099-01-01T00:00:00Z."}}}\n', now + 5))
    for _ = 1, 2 do
      local s = M.scan_muse_sessions()
      H.eq(s.totalPrompts, 1)
      H.eq(s.modelUsage.m.inputTokens, 50)
      H.eq(s._latestCompletedUs, now)
      H.eq(s._latestExhaustedUs, now + 5)
      H.eq(s._latestExhaustedReset:sub(1, 10), "2099-01-01")
    end
    append(path, reply(now + 9, 7))
    local s = M.scan_muse_sessions()
    H.eq(s.modelUsage.m.inputTokens, 57)
    H.eq(s._latestCompletedUs, now + 9)
  end)
end)

return T
