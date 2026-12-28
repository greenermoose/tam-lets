-- One fresh table per collector, including its JSON sentinels and test hooks.
local M = {}
local _h = os.getenv("HOME") or ""; package.cpath = (_h ~= "" and (_h .. "/.local/lib/lua/5.5/?.so;") or "") .. "/usr/lib/lua/5.5/?.so;" .. package.cpath
local ffi = require("ffi")
local bit = require("bit")
pcall(ffi.cdef, [[
int open(const char*, int, ...);
int close(int);
long write(int, const void*, unsigned long);
long read(int, void*, unsigned long);
int fsync(int);
int flock(int, int);
int fchmod(int, unsigned int);
int mkdir(const char*, unsigned int);
int getuid(void);
int rename(const char*, const char*);
int unlink(const char*);
struct stat { unsigned long st_dev; unsigned long st_ino; unsigned long st_nlink;
  unsigned int st_mode; unsigned int st_uid; unsigned int st_gid; unsigned int __pad0;
  unsigned long st_rdev; long st_size; long st_blksize; long st_blocks;
  unsigned long st_atime; unsigned long st_atimensec; unsigned long st_mtime;
  unsigned long st_mtimensec; unsigned long st_ctime; unsigned long st_ctimenssec;
  long __glibc_reserved[3]; };
int fstat(int, struct stat*);
int lstat(const char*, struct stat*);
struct timespec { long tv_sec; long tv_nsec; };
int clock_gettime(int, struct timespec*);
unsigned int sleep(unsigned int);
]])
local C = ffi.C
local O_RDONLY, O_WRONLY, O_RDWR = 0, 1, 2
local O_CREAT, O_EXCL, O_DIRECTORY, O_NOFOLLOW, O_CLOEXEC = 64, 128, 65536, 131072, 524288
local LOCK_EX, LOCK_NB = 2, 4
local S_IFMT, S_IFREG, S_IFDIR, S_IFLNK = 61440, 32768, 16384, 40960

local function getuid() return tonumber(C.getuid()) end
local function monotonic()
  local ts = ffi.new("struct timespec")
  C.clock_gettime(1, ts)
  return tonumber(ts.tv_sec) + tonumber(ts.tv_nsec) / 1e9
end
local function sleep(s) os.execute("sleep " .. tostring(s)) end
local function q(s) return "'" .. tostring(s):gsub("'", "'\\''") .. "'" end
local function isabs(p) return type(p) == "string" and p:sub(1, 1) == "/" end
local function join(base, name)
  if base:sub(-1) == "/" then return base .. name end
  return base .. "/" .. name
end
local function dirname(p) return (p:match("^(.*)/[^/]*$")) or "/" end
local function basename(p) return p:match("[^/]+$") or p end
local function realpath(p)
  local f = io.popen("readlink -f " .. q(p) .. " 2>/dev/null")
  local out = f:read("*l"); if f then f:close() end
  return (out ~= nil and out ~= "") and out or p
end
local function stat_path(p, follow)
  local st = ffi.new("struct stat")
  local rc
  if follow then
    local f = io.popen("stat -c '%a|%u|%s|%F' -- " .. q(p) .. " 2>/dev/null")
    local line = f:read("*l"); f:close()
    if not line then return nil end
    local mode, uid, size, ftype = line:match("^(%d+)|(%d+)|(%d+)|(.*)$")
    if not mode then return nil end
    return { mode = tonumber(mode, 8), uid = tonumber(uid), size = tonumber(size),
      isreg = ftype == "regular file", isdir = ftype == "directory", islink = ftype == "symbolic link" }
  end
  rc = C.lstat(p, st)
  if rc ~= 0 then return nil end
  local m = tonumber(st.st_mode)
  return { mode = bit.band(m, 4095), uid = tonumber(st.st_uid), size = tonumber(st.st_size),
    isreg = bit.band(m, S_IFMT) == S_IFREG, isdir = bit.band(m, S_IFMT) == S_IFDIR,
    islink = bit.band(m, S_IFMT) == S_IFLNK }
end
local function islink(p) local s = stat_path(p); return s ~= nil and s.islink end
local function isfile(p) local s = stat_path(p, true); return s ~= nil and s.isreg end
local function isdir(p) local s = stat_path(p, true); return s ~= nil and s.isdir end
local function file_exists(p) local s = stat_path(p); return s ~= nil end
local function mkdir_mode(p, mode)
  if C.mkdir(p, mode) == 0 then return true end
  return false -- EEXIST or error; caller re-stats
end
local function mkdir_p(p)
  local f = io.popen("mkdir -p -- " .. q(p) .. " 2>/dev/null")
  local st = f:read("*a"); f:close()
  return isdir(p)
end
local function trim(s) return (tostring(s):gsub("^%s+", ""):gsub("%s+$", "")) end
local function random_bytes(n)
  local f = io.open("/dev/urandom", "rb")
  if not f then return string.rep("\0", n) end
  local s = f:read(n) or ""; f:close()
  while #s < n do s = s .. string.rep("\0", n - #s) end
  return s
end
local function hex_of(bytes) return (bytes:gsub(".", function(c) return string.format("%02x", c:byte()) end)) end
local function random_hex(nbytes) return hex_of(random_bytes(nbytes)) end
local function sha256_hex(s)
  local f = io.popen("printf %s " .. q(s) .. " | sha256sum 2>/dev/null")
  local out = f:read("*a"); f:close()
  return (out or ""):match("^(%x+)")
end
local function sha1_hex(s)
  local f = io.popen("printf %s " .. q(s) .. " | sha1sum 2>/dev/null")
  local out = f:read("*a"); f:close()
  return (out or ""):match("^(%x+)")
end
M._sha1_hex = sha1_hex

-- ------------------------------------------------------------------ JSON
local OBJMT = { __is_json_obj = true }
local JSON_NULL = setmetatable({}, { __tostring = function() return "null" end })
local function obj(t) return setmetatable(t or {}, OBJMT) end
local function is_obj(t) return type(t) == "table" and getmetatable(t) == OBJMT end
local function is_null(t) return t == JSON_NULL end
M.JSON_NULL = JSON_NULL
M.obj = obj
M.is_obj = is_obj

local function json_decode(s)
  if type(s) ~= "string" then return nil, "not a string" end
  local pos, len = 1, #s
  local parse_value
  local function err(m) return nil, m .. " at " .. pos end
  local function ws()
    pos = s:find("[^ \t\n\r]", pos) or len + 1
  end
  local function parse_string()
    -- Take whole runs up to the next quote or backslash: session logs hold
    -- strings of many kilobytes, and one character at a time is too slow.
    pos = pos + 1
    local stop = s:find('["\\]', pos)
    if stop and s:byte(stop) == 34 then
      local text = s:sub(pos, stop - 1)
      pos = stop + 1
      return text
    end
    local out = {}
    while stop do
      if stop > pos then out[#out + 1] = s:sub(pos, stop - 1); pos = stop end
      if s:byte(pos) == 34 then
        pos = pos + 1; return table.concat(out)
      else
        local e = s:sub(pos + 1, pos + 1)
        if e == '"' then out[#out + 1] = '"'; pos = pos + 2
        elseif e == "\\" then out[#out + 1] = "\\"; pos = pos + 2
        elseif e == "/" then out[#out + 1] = "/"; pos = pos + 2
        elseif e == "b" then out[#out + 1] = "\b"; pos = pos + 2
        elseif e == "f" then out[#out + 1] = "\f"; pos = pos + 2
        elseif e == "n" then out[#out + 1] = "\n"; pos = pos + 2
        elseif e == "r" then out[#out + 1] = "\r"; pos = pos + 2
        elseif e == "t" then out[#out + 1] = "\t"; pos = pos + 2
        elseif e == "u" then
          local hex = s:sub(pos + 2, pos + 5)
          local cp = tonumber(hex, 16)
          if not cp then return nil, "bad \\u escape" end
          pos = pos + 6
          if cp >= 0xD800 and cp <= 0xDBFF and s:sub(pos, pos + 1) == "\\u" then
            local lo = tonumber(s:sub(pos + 2, pos + 5), 16)
            if lo and lo >= 0xDC00 and lo <= 0xDFFF then
              cp = 0x10000 + (cp - 0xD800) * 1024 + (lo - 0xDC00); pos = pos + 6
            end
          end
          if cp < 0x80 then out[#out + 1] = string.char(cp)
          elseif cp < 0x800 then out[#out + 1] = string.char(192 + math.floor(cp / 64), 128 + cp % 64)
          elseif cp < 0x10000 then out[#out + 1] = string.char(224 + math.floor(cp / 4096), 128 + math.floor(cp / 64) % 64, 128 + cp % 64)
          else out[#out + 1] = string.char(240 + math.floor(cp / 262144), 128 + math.floor(cp / 4096) % 64, 128 + math.floor(cp / 64) % 64, 128 + cp % 64) end
        else return nil, "bad escape" end
      end
      stop = s:find('["\\]', pos)
    end
    return nil, "unterminated string"
  end
  parse_value = function()
    ws()
    if pos > len then return nil, "unexpected end" end
    local c = s:sub(pos, pos)
    if c == "{" then
      pos = pos + 1; local t = obj({}); ws()
      if s:sub(pos, pos) == "}" then pos = pos + 1; return t end
      while true do
        ws(); local k, e = parse_string(); if k == nil then return nil, e end
        ws(); if s:sub(pos, pos) ~= ":" then return nil, "expected :" end; pos = pos + 1
        local v, e2 = parse_value(); if e2 then return nil, e2 end
        t[k] = v; ws()
        local cc = s:sub(pos, pos)
        if cc == "}" then pos = pos + 1; return t
        elseif cc == "," then pos = pos + 1 else return nil, "expected , or }" end
      end
    elseif c == "[" then
      pos = pos + 1; local t = {}; ws()
      if s:sub(pos, pos) == "]" then pos = pos + 1; return t end
      while true do
        local v, e = parse_value(); if e then return nil, e end
        t[#t + 1] = v; ws()
        local cc = s:sub(pos, pos)
        if cc == "]" then pos = pos + 1; return t
        elseif cc == "," then pos = pos + 1 else return nil, "expected , or ]" end
      end
    elseif c == '"' then
      return parse_string()
    elseif s:sub(pos, pos + 3) == "true" then pos = pos + 4; return true
    elseif s:sub(pos, pos + 4) == "false" then pos = pos + 5; return false
    elseif s:sub(pos, pos + 3) == "null" then pos = pos + 4; return JSON_NULL
    else
      local num = s:match("^%-?%d+%.?%d*[eE][%+%-]?%d+", pos) or s:match("^%-?%d+%.?%d*", pos)
      if not num then return nil, "invalid value" end
      pos = pos + #num
      return tonumber(num)
    end
  end
  local v, e = parse_value()
  if e then return nil, e end
  ws()
  if pos <= len then return nil, "trailing data" end
  return v
end
M.json_decode = json_decode

local function json_escape(s)
  return (tostring(s):gsub('[%z\1-\31\\"]', function(c)
    if c == '"' then return '\\"'
    elseif c == "\\" then return "\\\\"
    elseif c == "\n" then return "\\n"
    elseif c == "\t" then return "\\t"
    elseif c == "\r" then return "\\r"
    elseif c == "\b" then return "\\b"
    elseif c == "\f" then return "\\f"
    else return string.format("\\u%04x", c:byte()) end
  end))
end
local function is_array(t)
  if is_null(t) or is_obj(t) then return false end
  local n = #t
  if n == 0 then
    for k in pairs(t) do if k ~= nil then return false end end
    return true
  end
  for k in pairs(t) do if type(k) ~= "number" or k < 1 or k > n or math.floor(k) ~= k then return false end end
  return true
end
local encode_value
encode_value = function(v)
  if is_null(v) then return "null" end
  local t = type(v)
  if t == "string" then return '"' .. json_escape(v) .. '"' end
  if t == "boolean" then return v and "true" or "false" end
  if t == "number" then
    if v ~= v or v == math.huge or v == -math.huge then error("non-finite JSON number") end
    if v == math.floor(v) and math.abs(v) < 1e15 then return string.format("%d", math.floor(v)) end
    return tostring(v)
  end
  if t == "table" then
    if is_array(v) then
      local parts = {}
      for i = 1, #v do parts[#parts + 1] = encode_value(v[i]) end
      return "[" .. table.concat(parts, ",") .. "]"
    end
    local keys = {}
    for k in pairs(v) do keys[#keys + 1] = k end
    table.sort(keys, function(a, b) return tostring(a) < tostring(b) end)
    local parts = {}
    for _, k in ipairs(keys) do parts[#parts + 1] = '"' .. json_escape(k) .. '":' .. encode_value(v[k]) end
    return "{" .. table.concat(parts, ",") .. "}"
  end
  error("cannot JSON-encode " .. t)
end
local function json_encode(v) return encode_value(v) end
M.json_encode = json_encode
-- ------------------------------------------------------------- processes
local function decode_status(st, why, n)
  if st == true then return 0 end
  if type(n) == "number" then return why == "signal" and (128 + n) or n end
  if st == nil then return 127 end
  if type(st) == "boolean" then return st and 0 or 1 end
  if type(st) ~= "number" then return 127 end
  if st == 0 then return 0 end
  if st >= 256 then return math.floor(st / 256) end
  return st
end
local function tmp_path(prefix)
  local base = os.getenv("TMPDIR") or "/tmp"
  local f = io.popen("mktemp " .. q(join(base, prefix .. ".XXXXXX")) .. " 2>/dev/null")
  local p = f:read("*l"); f:close()
  return p
end
-- run_cmd(argv, {timeout=, env={k=v} (replace-all if env_replace), input=})
-- returns code, out, err
local function run_cmd(argv, opts)
  opts = opts or {}
  local outf, errf = tmp_path("ms-out"), tmp_path("ms-err")
  local inf = nil
  if opts.input ~= nil then
    inf = tmp_path("ms-in")
    local f = assert(io.open(inf, "wb")); f:write(opts.input); f:close()
  end
  local qa = {}
  for _, a in ipairs(argv) do qa[#qa + 1] = q(a) end
  local parts = {}
  if opts.timeout then parts[#parts + 1] = "timeout -s KILL " .. tonumber(opts.timeout) end
  if opts.env then
    local e = { "env", "-i" }
    for k, v in pairs(opts.env) do e[#e + 1] = q(k .. "=" .. v) end
    parts[#parts + 1] = table.concat(e, " ")
  elseif opts.env_override then
    local e = { "env" }
    for k, v in pairs(opts.env_override) do e[#e + 1] = q(k .. "=" .. v) end
    parts[#parts + 1] = table.concat(e, " ")
  end
  parts[#parts + 1] = table.concat(qa, " ")
  local scriptf = tmp_path("ms-script")
  local sf = assert(io.open(scriptf, "w")); sf:write(table.concat(parts, " ") .. "\n"); sf:close()
  local cmd = table.concat(parts, " ") -- replaced below
  local full = (opts.timeout and ("timeout -s KILL " .. tonumber(opts.timeout) .. " ") or "")
    .. "sh " .. q(scriptf)
    .. " <" .. (inf and q(inf) or "/dev/null")
    .. " >" .. q(outf) .. " 2>" .. q(errf)
  local st, why, n = os.execute(full)
  local function slurp(p) local f = io.open(p, "rb"); if not f then return "" end local d = f:read("*a") or ""; f:close(); return d end
  local res = { code = decode_status(st, why, n), out = slurp(outf), err = slurp(errf) }
  os.remove(scriptf); os.remove(outf); os.remove(errf)
  if inf then os.remove(inf) end
  return res
end
M._run_cmd = run_cmd

-- ------------------------------------------------------------- fd helpers
local function fd_open(path, flags, mode)
  local fd
  if mode ~= nil then fd = tonumber(C.open(path, flags, ffi.cast("unsigned int", mode))) else fd = tonumber(C.open(path, flags)) end
  if fd == nil or fd < 0 then return nil end
  -- The umask may have cleared bits; set the exact mode.
  if mode ~= nil then C.fchmod(fd, mode) end
  return fd
end
local function fd_read_all(fd)
  local chunks = {}
  local buf = ffi.new("char[65536]")
  while true do
    local n = tonumber(C.read(fd, buf, 65536))
    if n == nil or n <= 0 then break end
    chunks[#chunks + 1] = ffi.string(buf, n)
  end
  return table.concat(chunks)
end
local function fd_write_all(fd, data)
  local off = 1
  while off <= #data do
    local n = tonumber(C.write(fd, data:sub(off), #data - off + 1))
    if n == nil or n <= 0 then return false end
    off = off + n
  end
  return true
end
local function fd_fstat(fd)
  local st = ffi.new("struct stat")
  if C.fstat(fd, st) ~= 0 then return nil end
  local m = tonumber(st.st_mode)
  return { mode = bit.band(m, 4095), uid = tonumber(st.st_uid), size = tonumber(st.st_size),
    isreg = bit.band(m, S_IFMT) == S_IFREG, isdir = bit.band(m, S_IFMT) == S_IFDIR,
    islink = bit.band(m, S_IFMT) == S_IFLNK }
end
local function fsync_fd(fd) if fd ~= nil and fd >= 0 then C.fsync(fd) end end
local function fsync_dir(path)
  local fd = fd_open(path, O_RDONLY + O_DIRECTORY + O_NOFOLLOW + O_CLOEXEC)
  if fd then C.fsync(fd); C.close(fd) end
end

-- Agent usage and cache helpers
local function home_dir()
  local h = os.getenv("HOME")
  if h and h ~= "" then return h end
  local f = io.popen("getent passwd " .. q(tostring(tonumber(io.popen("id -u"):read("*l")) or 0)) .. " 2>/dev/null")
  local line = f:read("*l"); f:close()
  if line then local home = line:match("^[^:]*:[^:]*:[^:]*:[^:]*:[^:]*:([^:]*)"); if home and home ~= "" then return home end end
  return "/"
end
M._home_dir = home_dir
local function today_str() return os.date("%Y-%m-%d") end
local function recent_date_strings()
  local now = os.time()
  local out = {}
  for offset = 6, 0, -1 do out[#out + 1] = os.date("%Y-%m-%d", now - offset * 86400) end
  return out
end
local function days_from_civil(y, m, d)
  local yy = m <= 2 and y - 1 or y
  local era = math.floor(yy / 400)
  local yoe = yy - era * 400
  local mp = (m + 9) % 12
  local doy = math.floor((153 * mp + 2) / 5) + d - 1
  local doe = yoe * 365 + math.floor(yoe / 4) - math.floor(yoe / 100) + doy
  return era * 146097 + doe - 719468
end
-- Parse ISO-8601 (Z or offset, optional fractional) to epoch seconds (UTC). nil on failure.
local function parse_iso_ts(s)
  if type(s) ~= "string" then return nil end
  local body = s:gsub("^%s+", ""):gsub("%s+$", "")
  local offset = 0
  local core = body
  if body:sub(-1) == "Z" or body:sub(-1) == "z" then
    core = body:sub(1, -2)
  else
    local i, j, sign, th, tm = body:find("([+%-])(%d%d):?(%d%d)$")
    if i then
      offset = (sign == "-" and -1 or 1) * (tonumber(th) * 3600 + tonumber(tm) * 60)
      core = body:sub(1, i - 1)
    end
  end
  local y, mo, d, hh, mi, ss, frac = core:match("^(%d%d%d%d)%-(%d%d)%-(%d%d)[Tt ](%d%d):(%d%d):(%d%d)(%.%d+)$")
  if not y then y, mo, d, hh, mi, ss = core:match("^(%d%d%d%d)%-(%d%d)%-(%d%d)[Tt ](%d%d):(%d%d):(%d%d)$") end
  if not y then
    local y2, mo2, d2 = core:match("^(%d%d%d%d)%-(%d%d)%-(%d%d)$")
    if not y2 then return nil end
    return days_from_civil(tonumber(y2), tonumber(mo2), tonumber(d2)) * 86400 - offset
  end
  local ts = days_from_civil(tonumber(y), tonumber(mo), tonumber(d)) * 86400
    + tonumber(hh) * 3600 + tonumber(mi) * 60 + tonumber(ss)
  if frac then ts = ts + tonumber("0" .. frac) end
  return ts - offset
end
M._parse_iso_ts = parse_iso_ts
local function iso_utc_from_ts(ts)
  return os.date("!%Y-%m-%dT%H:%M:%S+00:00", math.floor(ts))
end
M._iso_utc_from_ts = iso_utc_from_ts
local function iso_now_utc() return iso_utc_from_ts(os.time()) end
-- Local stamp like "%Y-%m-%d %H:%M %Z" for an ISO string; "" when unparsable.
local function format_local_stamp(iso_str)
  local ts = parse_iso_ts(iso_str or "")
  if ts == nil then return "" end
  return os.date("%Y-%m-%d %H:%M %Z", math.floor(ts))
end
local function local_day_from_ts(ts) return os.date("%Y-%m-%d", math.floor(ts)) end
local function xdg_dir(envname, fallback_suffix)
  local v = os.getenv(envname)
  if v and v ~= "" then return v end
  return join(home_dir(), fallback_suffix)
end
local function cache_root()
  local root = join(join(xdg_dir("XDG_CACHE_HOME", ".cache"), "tamlinux"), "agents")
  mkdir_p(root)
  return root
end
M._cache_root = cache_root
local function runtime_path()
  local parts = { os.getenv("PATH") or "", join(home_dir(), ".local/bin"),
    join(home_dir(), ".npm-global/bin"), join(home_dir(), ".local/share/mise/shims") }
  local out = {}
  for _, p in ipairs(parts) do if p ~= "" then out[#out + 1] = p end end
  return table.concat(out, ":")
end
M._runtime_path = runtime_path
local function which_cmd(name, path)
  local f = io.popen("PATH=" .. q(path or runtime_path()) .. " command -v " .. q(name) .. " 2>/dev/null")
  local out = f:read("*l"); f:close()
  if out and out ~= "" then return out end
  return nil
end
M._which = which_cmd
local function find_files(root, name_pat)
  local out = {}
  if not isdir(root) then return out end
  local cmd = "find " .. q(root) .. " -name " .. q(name_pat) .. " -type f -print 2>/dev/null"
  local f = io.popen(cmd)
  for line in f:lines() do out[#out + 1] = line end
  f:close()
  table.sort(out)
  return out
end
local function read_file_lines(path)
  local lines = {}
  local f = io.open(path, "rb")
  if not f then return lines end
  for line in f:lines() do lines[#lines + 1] = line end
  f:close()
  return lines
end
local function stat_mtime_size(path)
  local f = io.popen("stat -c '%Y|%s' -- " .. q(path) .. " 2>/dev/null")
  local line = f:read("*l"); f:close()
  if not line then return nil, nil end
  local mt, sz = line:match("^(%d+)|(%d+)$")
  return tonumber(mt), tonumber(sz)
end
local function read_fresh_json(path, max_age, allow_future)
  if max_age == nil or max_age <= 0 or not isfile(path) then return nil end
  local mt = stat_mtime_size(path)
  if mt == nil then return nil end
  local age = os.time() - mt
  if (allow_future or age >= 0) and age <= max_age then
    local f = io.open(path, "rb"); if not f then return nil end
    local data = f:read("*a") or ""; f:close()
    local v = json_decode(data)
    return v
  end
  return nil
end
M._read_fresh_json = read_fresh_json
local function write_json_file(path, payload)
  local dir = dirname(path)
  mkdir_p(dir)
  local tmp = join(dir, "." .. basename(path) .. "." .. random_hex(6) .. ".tmp")
  local fd = fd_open(tmp, O_WRONLY + O_CREAT + O_EXCL + O_NOFOLLOW + O_CLOEXEC, 384)
  if not fd then error("cannot write " .. path) end
  fd_write_all(fd, json_encode(payload) .. "\n")
  C.close(fd)
  os.execute("chmod 0644 -- " .. q(tmp) .. " 2>/dev/null")
  if C.rename(tmp, path) ~= 0 then C.unlink(tmp); error("cannot write " .. path) end
end
M._write_json_file = write_json_file
local function acquire_file_lock(path)
  mkdir_p(dirname(path))
  local fd = fd_open(path, O_RDWR + O_CREAT + O_NOFOLLOW + O_CLOEXEC, 384)
  if not fd then return nil end
  if C.flock(fd, LOCK_EX) ~= 0 then C.close(fd); return nil end
  return fd
end
local function release_file_lock(fd) if fd then C.close(fd) end end
local function num_value(v)
  if type(v) == "number" then return math.floor(v) end
  if type(v) == "string" then local n = tonumber(v); return n and math.floor(n) or 0 end
  if v == true then return 1 end
  return 0
end
local function float_value(v)
  if type(v) == "number" then return v end
  if type(v) == "string" then return tonumber(v) end
  return nil
end
local function empty_bucket()
  return obj({ inputTokens = 0, outputTokens = 0, cacheReadInputTokens = 0, cacheCreationInputTokens = 0 })
end
local function bucket_add(bucket, model, inp, outp, cr, cw)
  local b = bucket[model]
  if not b then b = empty_bucket(); bucket[model] = b end
  b.inputTokens = b.inputTokens + inp
  b.outputTokens = b.outputTokens + outp
  b.cacheReadInputTokens = b.cacheReadInputTokens + cr
  b.cacheCreationInputTokens = b.cacheCreationInputTokens + cw
  return b
end
local function set_new() local s = {}; return s, function(set, v) set[v] = true end end
local function sqlite_json_query(db_path, sql)
  local r = run_cmd({ "sqlite3", "-readonly", "-json", db_path, sql }, { timeout = 10 })
  if r.code ~= 0 then return nil end
  local body = trim(r.out)
  if body == "" then return {} end
  local v = json_decode(body)
  if type(v) ~= "table" or is_obj(v) then return nil end
  return v
end
M._sqlite_json_query = sqlite_json_query
-- HTTP via curl. Returns {status=, body=, headers=} or {transport=true}.
local function http_request(url, opts)
  opts = opts or {}
  local headerf = tmp_path("ms-hdr")
  local argv = { "curl", "-sS", "-m", tostring(opts.timeout or 10), "-D", headerf,
    "-w", "\n%{http_code}" }
  if opts.method and opts.method ~= "GET" then argv[#argv + 1] = "-X"; argv[#argv + 1] = opts.method end
  if opts.headers then
    for k, v in pairs(opts.headers) do argv[#argv + 1] = "-H"; argv[#argv + 1] = k .. ": " .. v end
  end
  if opts.body ~= nil then argv[#argv + 1] = "--data-binary"; argv[#argv + 1] = "@-"; end
  argv[#argv + 1] = url
  local r = run_cmd(argv, { timeout = (opts.timeout or 10) + 5, input = opts.body })
  local headers = ""
  local hf = io.open(headerf, "rb"); if hf then headers = hf:read("*a") or ""; hf:close() end
  os.remove(headerf)
  if r.code ~= 0 then return { transport = true } end
  local body, status = r.out:match("^(.*)\n(%d%d%d)%s*$")
  if not status then return { transport = true } end
  return { status = tonumber(status), body = body, headers = headers }
end
M._http_request = http_request
M.C = C
M.acquire_file_lock = acquire_file_lock
M.basename = basename
M.bit = bit
M.bucket_add = bucket_add
M.cache_root = cache_root
M.dirname = dirname
M.empty_bucket = empty_bucket
M.fd_write_all = fd_write_all
M.ffi = ffi
M.find_files = find_files
M.float_value = float_value
M.format_local_stamp = format_local_stamp
M.home_dir = home_dir
M.http_request = http_request
M.is_null = is_null
M.isdir = isdir
M.isfile = isfile
M.iso_now_utc = iso_now_utc
M.iso_utc_from_ts = iso_utc_from_ts
M.join = join
M.local_day_from_ts = local_day_from_ts
M.monotonic = monotonic
M.num_value = num_value
M.parse_iso_ts = parse_iso_ts
M.q = q
M.random_bytes = random_bytes
M.read_file_lines = read_file_lines
M.read_fresh_json = read_fresh_json
M.recent_date_strings = recent_date_strings
M.release_file_lock = release_file_lock
M.run_cmd = run_cmd
M.runtime_path = runtime_path
M.sha1_hex = sha1_hex
M.sha256_hex = sha256_hex
M.sleep = sleep
M.sqlite_json_query = sqlite_json_query
M.stat_mtime_size = stat_mtime_size
M.today_str = today_str
M.trim = trim
M.which_cmd = which_cmd
M.write_json_file = write_json_file
M.xdg_dir = xdg_dir
return M
