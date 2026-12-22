-- Generates `src/commands.h` from Neovim's command table.
--
-- Usage: nvim -l scripts/gen-commands.lua <path-to-neovim-checkout>
--
-- Sources of truth:
--   src/nvim/ex_cmds.lua   command names, order (= abbreviation precedence) and flags
--   src/nvim/ex_docmd.c    `cmdmods[]`: command modifiers and their minimal lengths
--   src/nvim/auevents.lua  autocommand events and their aliases
--
-- Every command gets an argument class. The default follows from the flags
-- (see `separate_nextcmd()` in ex_docmd.c); `CLASS_OVERRIDES` below assigns
-- richer classes to the commands the grammar treats specially, and corrects the
-- default for commands that end at a `|` without having the flag for it.

local bit = require('bit')

local root = vim.fs.dirname(vim.fs.dirname(vim.fs.abspath(debug.getinfo(1, 'S').source:sub(2))))
local nvim = _G.arg[1]
if not nvim then
  io.stderr:write('usage: nvim -l gen-commands.lua <path-to-neovim-checkout>\n')
  os.exit(2)
end

-- Argument classes, emitted as `enum CommandClass`. The order must match the
-- command name tokens in the `externals` of grammar.js.
local CLASSES = {
  'BAR_COMMENT', -- raw arguments, ended by `|` or `"`
  'BAR', -- raw arguments, ended by `|`
  'LINE', -- raw arguments up to the end of the line
  'EXPR', -- one expression
  'EXPR_LIST', -- several expressions
  'LET', -- an assignment
  'SUBSTITUTE', -- {delim}pattern{delim}replacement{delim}flags, then `|` or `"`
  'DO', -- arguments are a command sequence
  'GLOBAL', -- {delim}pattern{delim} followed by a command sequence
  'MODIFIER', -- followed by another command
  'FILTER', -- modifier taking a pattern
  'SCRIPT', -- a line of another language, or a heredoc
  'KEYMAP', -- the rest of the file is a keymap table
  'TEXT', -- followed by lines of text up to a line with only a dot
  -- Commands whose arguments the grammar parses
  'HIGHLIGHT',
  'SET',
  'SYNTAX',
  'MAP',
  'MENU',
  'AUTOCMD',
  'COMMAND',
  -- Commands that open, continue or close a block. The scanner tracks open
  -- blocks and gives these classes only where they fit.
  'IF', -- {expr}
  'ELSEIF', -- {expr}
  'ELSE',
  'ENDIF',
  'WHILE', -- {expr}
  'ENDWHILE',
  'FOR', -- {var} in {expr}
  'ENDFOR',
  'TRY',
  'CATCH', -- {delim}pattern{delim}
  'FINALLY',
  'ENDTRY',
  'FUNCTION', -- a function declaration
  'ENDFUNCTION',
  'AUGROUP', -- {name}
  'ENDAUGROUP', -- `:augroup END`; assigned by the scanner
  'USER', -- user-defined command
  'UNKNOWN', -- lowercase word that is not a command
}

-- stylua: ignore
local CLASS_OVERRIDES = {
  -- These look for a `|` themselves (they set `eap->nextcmd`), since they accept
  -- it in some places. See the flags below.
  BAR_COMMENT = {
    'wincmd', 'match', 'sort', 'uniq', 'isearch', 'ilist', 'ijump', 'isplit',
    'dsearch', 'dlist', 'djump', 'dsplit', 'psearch',
  },
  BAR = { 'help' },
  EXPR = {
    'return', 'throw', 'call', 'eval', 'defer', 'delfunction', 'caddexpr',
    'cexpr', 'cgetexpr', 'laddexpr', 'lexpr', 'lgetexpr',
  },
  EXPR_LIST = {
    'echo', 'echon', 'echomsg', 'echoerr', 'execute', 'unlet', 'lockvar',
    'unlockvar',
  },
  LET = { 'let', 'const' },
  SUBSTITUTE = { 'substitute', 'smagic', 'snomagic', '&', '~' },
  DO = {
    'argdo', 'bufdo', 'cdo', 'cfdo', 'ldo', 'lfdo', 'tabdo', 'windo',
    'folddoopen', 'folddoclosed', 'debug',
  },
  GLOBAL = { 'global', 'vglobal' },
  SCRIPT = {
    'lua', 'perl', 'python', 'python3', 'py3', 'pythonx', 'pyx', 'ruby',
    'mzscheme', 'tcl',
  },
  KEYMAP = { 'loadkeymap' },
  TEXT = { 'append', 'insert', 'change' },
  HIGHLIGHT = { 'highlight' },
  SET = { 'set', 'setlocal', 'setglobal' },
  SYNTAX = { 'syntax' },
  AUTOCMD = { 'autocmd' },
  COMMAND = { 'command' },
  IF = { 'if' },
  ELSEIF = { 'elseif' },
  ELSE = { 'else' },
  ENDIF = { 'endif' },
  WHILE = { 'while' },
  ENDWHILE = { 'endwhile' },
  FOR = { 'for' },
  ENDFOR = { 'endfor' },
  TRY = { 'try' },
  CATCH = { 'catch' },
  FINALLY = { 'finally' },
  ENDTRY = { 'endtry' },
  FUNCTION = { 'function' },
  ENDFUNCTION = { 'endfunction' },
  AUGROUP = { 'augroup' },
}

-- Classes for families of commands, by Lua pattern on the name.
local CLASS_PATTERNS = {
  MAP = { '^%l?map$', '^%l?noremap$', '^%l?unmap$', 'abbrev' },
  MENU = { '^%l?menu$', '^%l?noremenu$', '^%l?unmenu$', '^tl%l*menu$' },
}

-- Flags the scanner needs beyond the class.
local FLAGS = {
  { 'BANG', 1 }, -- `!` directly after the name is a bang
  { 'XFILE', 2 }, -- skip over `=expr` when looking for the end
  { 'GREP_PATTERN', 4 }, -- arguments start with a {delim}pattern{delim}
  { 'REGISTER', 8 }, -- a leading `"` is a register name, not a comment
  { 'SHELL', 16 }, -- arguments starting with `!` are a shell command up to the end of the line
  { 'SHELL_BANG', 32 }, -- so are all arguments after a bang (`:r!cmd`)
  { 'ANY_DELIMITER', 64 }, -- patterns can be delimited by any character
  { 'NO_PATTERN', 128 }, -- there are only flags: `:&&`, `:~&`
  { 'WINDOW_KEY', 256 }, -- arguments start with a key, or `g` and a key: `:wincmd |`
  { 'HELP_BAR', 512 }, -- a `|` before another one or the end of the line is text: `:help ||`
  { 'PATTERN', 1024 }, -- a {delim}pattern{delim} follows the options: `:sort n /a|b/`
  { 'GROUP', 2048 }, -- the first argument is a group, or `none` without a pattern
  { 'SLASH', 4096 }, -- only a `/` starts a pattern: `:function /a|b/`
  { 'FIND', 8192 }, -- without a pattern, the arguments go to the end of the line
  { 'NO_ARGUMENT_BAR', 16384 }, -- a `|` only ends the command right after its name: `:= |`
}
-- Commands that get the flags Neovim's table does not have.
local EXTRA_FLAGS = {
  GREP_PATTERN = { 'vimgrep', 'vimgrepadd', 'lvimgrep', 'lvimgrepadd' },
  REGISTER = { '@', 'redir' },
  SHELL = { 'read', 'write' },
  SHELL_BANG = { 'read' },
  ANY_DELIMITER = { 'syntax' },
  NO_PATTERN = { '&', '~' },
  WINDOW_KEY = { 'wincmd' },
  HELP_BAR = { 'help' },
  PATTERN = {
    'function', 'match', 'sort', 'uniq', 'isearch', 'ilist', 'ijump', 'isplit',
    'dsearch', 'dlist', 'djump', 'dsplit', 'psearch',
  },
  GROUP = { 'match' },
  SLASH = {
    'function', 'isearch', 'ilist', 'ijump', 'isplit', 'dsearch', 'dlist', 'djump',
    'dsplit', 'psearch',
  },
  FIND = {
    'isearch', 'ilist', 'ijump', 'isplit', 'dsearch', 'dlist', 'djump', 'dsplit',
    'psearch',
  },
  NO_ARGUMENT_BAR = { '=' },
}

-- `EX_*` flags from src/nvim/ex_cmds_defs.h; ex_cmds.lua does not export them all.
local EX = { RANGE = 0x001, BANG = 0x002, XFILE = 0x008, TRLBAR = 0x100, NOTRLCOM = 0x800 }

local function has(flags, flag)
  return bit.band(flags, flag) ~= 0
end

local function read(path)
  local file = assert(io.open(vim.fs.joinpath(nvim, path)))
  local text = file:read('*a')
  file:close()
  return text
end

local table_path = vim.fs.joinpath(nvim, 'src/nvim/ex_cmds.lua')
local ex_cmds = dofile(table_path)
assert(ex_cmds.flags.RANGE == EX.RANGE, 'EX_* flag values have changed')

---@type { name: string, flags: integer, minlen: integer }[]
local commands = {}
local by_name = {}
for _, cmd in ipairs(ex_cmds.cmds) do
  local entry = { name = cmd.command, flags = cmd.flags }
  commands[#commands + 1] = entry
  by_name[entry.name] = entry
end

---@type { name: string, minlen: integer }[]
local modifiers = {}
local is_modifier = {}
local cmdmods = assert(read('src/nvim/ex_docmd.c'):match('cmdmods%[%] = (%b{})'), 'cmdmods[] not found')
for name, minlen in cmdmods:gmatch('{ "(%a+)", (%d+), %a+ }') do
  modifiers[#modifiers + 1] = { name = name, minlen = tonumber(minlen) }
  is_modifier[name] = true
end
assert(#commands >= 500 and #modifiers >= 20, 'failed to read the Neovim sources')
-- A modifier matches from its minimal length on, so their order does not
-- matter; sorted, they can be indexed by their first letter.
table.sort(modifiers, function(a, b)
  return a.name < b.name
end)

-- Autocommand events, in lower case: their names are not case sensitive.
local auevents = dofile(vim.fs.joinpath(nvim, 'src/nvim/auevents.lua'))
local events = {}
for _, names in ipairs({ auevents.events, auevents.aliases }) do
  for name in pairs(names) do
    events[#events + 1] = name:lower()
  end
end
table.sort(events)
assert(#events >= 100, 'failed to read the autocommand events')

local overrides = {}
for class, names in pairs(CLASS_OVERRIDES) do
  for _, name in ipairs(names) do
    assert(by_name[name], 'override for unknown command: ' .. name)
    overrides[name] = class
  end
end
for class, patterns in pairs(CLASS_PATTERNS) do
  local found = false
  for _, cmd in ipairs(commands) do
    for _, pattern in ipairs(patterns) do
      if cmd.name:match(pattern) and cmd.name ~= 'emenu' then
        assert(not overrides[cmd.name], 'two classes for command: ' .. cmd.name)
        overrides[cmd.name] = class
        found = true
      end
    end
  end
  assert(found, 'no commands for class: ' .. class)
end
local extra_flags = {}
for flag, names in pairs(EXTRA_FLAGS) do
  for _, name in ipairs(names) do
    assert(by_name[name], 'flag for unknown command: ' .. name)
    extra_flags[name] = extra_flags[name] or {}
    extra_flags[name][flag] = true
  end
end

local function class_of(cmd)
  if cmd.name == 'filter' then
    return 'FILTER'
  elseif is_modifier[cmd.name] then
    return 'MODIFIER'
  elseif overrides[cmd.name] then
    return overrides[cmd.name]
  elseif not has(cmd.flags, EX.TRLBAR) then
    return 'LINE'
  end
  return has(cmd.flags, EX.NOTRLCOM) and 'BAR' or 'BAR_COMMENT'
end

local function flags_of(cmd)
  local set = vim.deepcopy(extra_flags[cmd.name] or {})
  set.BANG = has(cmd.flags, EX.BANG) or nil
  set.XFILE = has(cmd.flags, EX.XFILE) or nil
  local out = {}
  for _, flag in ipairs(FLAGS) do
    if set[flag[1]] then
      out[#out + 1] = 'CMD_FLAG_' .. flag[1]
    end
  end
  return #out > 0 and table.concat(out, ' | ') or '0'
end

-- Lookup in Vim is "first entry in table order that starts with the typed
-- word", so a command is reachable from the prefix one longer than the longest
-- prefix it shares with any earlier entry.
for i, cmd in ipairs(commands) do
  local shared = 0
  for j = 1, i - 1 do
    local prev, n = commands[j].name, 0
    while n < #prev and prev:byte(n + 1) == cmd.name:byte(n + 1) do
      n = n + 1
    end
    shared = math.max(shared, n)
  end
  cmd.minlen = math.min(shared + 1, #cmd.name)
end

-- Commands must be grouped by first character for the per-letter index.
local first = {}
local first_other
for i, cmd in ipairs(commands) do
  local ch = cmd.name:sub(1, 1)
  if i == 1 or commands[i - 1].name:sub(1, 1) ~= ch then
    assert(not first[ch], ("commands starting with '%s' are not contiguous"):format(ch))
    first[ch] = i - 1
  end
  if not first_other and not ch:match('%l') then
    first_other = i - 1
  end
end
local letter_index = {}
for c = ('a'):byte(), ('z'):byte() do
  letter_index[#letter_index + 1] = first[string.char(c)] or #commands
end
-- The same for the first two letters.
local first2 = {}
for i, cmd in ipairs(commands) do
  local prefix = cmd.name:match('^%l%l')
  if prefix and not first2[prefix] then
    first2[prefix] = i - 1
  end
end

local describe = vim.system({ 'git', '-C', nvim, 'describe', '--tags', '--always' }, { text = true }):wait()
local rev = describe.code == 0 and vim.trim(describe.stdout) or 'unknown'

local out = {}
local function emit(fmt, ...)
  out[#out + 1] = select('#', ...) > 0 and fmt:format(...) or fmt
end

emit('// Generated by scripts/gen-commands.lua from Neovim %s. DO NOT EDIT.', rev)
emit('#ifndef TREE_SITTER_VIM_COMMANDS_H_')
emit('#define TREE_SITTER_VIM_COMMANDS_H_')
emit('')
emit('#include <stdint.h>')
emit('')
emit('typedef enum {')
for _, class in ipairs(CLASSES) do
  emit('  CLASS_%s,', class)
end
emit('} CommandClass;')
emit('')
emit('enum {')
for _, flag in ipairs(FLAGS) do
  emit('  CMD_FLAG_%s = %d,', flag[1], flag[2])
end
emit('};')
emit('')
emit('typedef struct {')
emit('  const char *name;')
emit('  uint8_t len;')
emit('  uint8_t minlen;  // shortest accepted abbreviation')
emit('  uint8_t cls;')
emit('  uint16_t flags;')
emit('} VimCommand;')
emit('')
emit('#define VIM_COMMAND_COUNT %d', #commands)
emit('#define VIM_COMMAND_FIRST_OTHER %d', first_other)
emit('#define VIM_MODIFIER_COUNT %d', #modifiers)
emit('#define VIM_EVENT_COUNT %d', #events)
emit('')
emit('// In Neovim\'s table order: the first entry that starts with the typed word wins.')
emit('static const VimCommand vim_commands[VIM_COMMAND_COUNT] = {')
for _, cmd in ipairs(commands) do
  emit('  {"%s", %d, %d, CLASS_%s, %s},', cmd.name, #cmd.name, cmd.minlen, class_of(cmd), flags_of(cmd))
end
emit('};')
emit('')
emit('// Index of the first command starting with each lowercase letter.')
emit('static const uint16_t vim_command_index[26] = {')
emit('  %s,', table.concat(letter_index, ', '))
emit('};')
emit('')
emit('// Index of the first command starting with each pair of lowercase letters.')
emit('static const uint16_t vim_command_index2[26][26] = {')
for a = ('a'):byte(), ('z'):byte() do
  local row = {}
  for b = ('a'):byte(), ('z'):byte() do
    row[#row + 1] = first2[string.char(a, b)] or #commands
  end
  emit('  {%s},', table.concat(row, ', '))
end
emit('};')
emit('')
emit('// Index of the first modifier starting with each lowercase letter, and the end.')
do
  local index = {}
  local next_modifier = 1
  for c = ('a'):byte(), ('z'):byte() do
    while modifiers[next_modifier] and modifiers[next_modifier].name:byte() < c do
      next_modifier = next_modifier + 1
    end
    index[#index + 1] = next_modifier - 1
  end
  index[#index + 1] = #modifiers
  emit('static const uint8_t vim_modifier_index[27] = {')
  emit('  %s,', table.concat(index, ', '))
  emit('};')
  emit('')
end
emit('// Command modifiers, sorted; `minlen` is the shortest accepted abbreviation.')
emit('static const VimCommand vim_modifiers[VIM_MODIFIER_COUNT] = {')
for _, mod in ipairs(modifiers) do
  local cmd = assert(by_name[mod.name], 'modifier is not a command: ' .. mod.name)
  -- The bang of `:silent!` and `:filter!` is part of the modifier.
  local flags = (mod.name == 'silent' or mod.name == 'filter') and 'CMD_FLAG_BANG' or '0'
  emit('  {"%s", %d, %d, CLASS_%s, %s},', mod.name, #mod.name, mod.minlen, class_of(cmd), flags)
end
emit('};')
emit('')
emit('// Autocommand events, in lower case.')
emit('static const char *const vim_events[VIM_EVENT_COUNT] = {')
for _, event in ipairs(events) do
  emit('  "%s",', event)
end
emit('};')
emit('')
emit('#endif  // TREE_SITTER_VIM_COMMANDS_H_')
emit('')

local file = assert(io.open(vim.fs.joinpath(root, 'src/commands.h'), 'w'))
file:write(table.concat(out, '\n'))
file:close()

local counts = {}
for _, cmd in ipairs(commands) do
  local class = class_of(cmd)
  counts[class] = (counts[class] or 0) + 1
end
print(('src/commands.h: %d commands, %d modifiers, %d events (Neovim %s)'):format(#commands, #modifiers, #events, rev))
for _, class in ipairs(CLASSES) do
  if counts[class] then
    print(('  %-12s %d'):format(class, counts[class]))
  end
end
