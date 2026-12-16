#!/usr/bin/env node
// Generates `src/commands.h` from Neovim's command table.
//
// Usage: node scripts/gen-commands.js <path-to-neovim-checkout>
//
// Sources of truth:
//   src/nvim/ex_cmds.lua   command names, order (= abbreviation precedence) and flags
//   src/nvim/ex_docmd.c    `cmdmods[]`: command modifiers and their minimal lengths
//
// Every command gets an argument class. The default follows from the flags
// (see `separate_nextcmd()` in ex_docmd.c); `CLASS_OVERRIDES` below assigns
// richer classes to the commands the grammar treats specially.

import { readFileSync, writeFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { execFileSync } from "node:child_process";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const nvim = process.argv[2];
if (!nvim) {
  console.error("usage: gen-commands.js <path-to-neovim-checkout>");
  process.exit(2);
}

// Argument classes. Order must match `enum CommandClass` in src/scanner.c
// (the enum itself is emitted into commands.h, so there is nothing to sync).
const CLASSES = [
  "BAR_COMMENT", // raw arguments, ended by `|` or `"`
  "BAR", // raw arguments, ended by `|`
  "LINE", // raw arguments up to the end of the line
  "EXPR", // one expression (or names): `"` after an operand is a comment
  "EXPR_LIST", // several expressions: `"` always starts a string
  "SUBSTITUTE", // {delim}pattern{delim}replacement{delim}flags, then `|` or `"`
  "DO", // arguments are a command sequence
  "GLOBAL", // {delim}pattern{delim} followed by a command sequence
  "MODIFIER", // followed by another command
  "FILTER", // modifier taking a pattern
  "SCRIPT", // a line of another language, or a heredoc
  "KEYMAP", // the rest of the file is a keymap table
  "TEXT", // followed by lines of text up to a line with only a dot
  "USER", // user-defined command
  "UNKNOWN", // lowercase word that is not a command
];

const CLASS_OVERRIDES = {
  EXPR: [
    "if", "elseif", "while", "for", "return", "throw", "call", "eval", "let",
    "const", "unlet", "lockvar", "unlockvar", "defer", "delfunction",
    "function", "caddexpr", "cexpr", "cgetexpr", "laddexpr", "lexpr",
    "lgetexpr",
  ],
  EXPR_LIST: ["echo", "echon", "echomsg", "echoerr", "execute"],
  SUBSTITUTE: ["substitute", "smagic", "snomagic", "&", "~"],
  DO: [
    "argdo", "bufdo", "cdo", "cfdo", "ldo", "lfdo", "tabdo", "windo",
    "folddoopen", "folddoclosed", "debug",
  ],
  GLOBAL: ["global", "vglobal"],
  SCRIPT: [
    "lua", "perl", "python", "python3", "py3", "pythonx", "pyx", "ruby",
    "mzscheme", "tcl",
  ],
  KEYMAP: ["loadkeymap"],
  TEXT: ["append", "insert", "change"],
};

// Flags the scanner needs beyond the class.
const FLAGS = {
  BANG: 1, // `!` directly after the name is a bang
  XFILE: 2, // skip over `=expr` when looking for the end
  GREP_PATTERN: 4, // arguments start with a {delim}pattern{delim}
  REGISTER: 8, // a leading `"` is a register name, not a comment
  SHELL: 16, // arguments starting with `!` are a shell command up to the end of the line
  SHELL_BANG: 32, // so are all arguments after a bang (`:r!cmd`)
  HEREDOC: 64, // `=<<` starts a heredoc
};
const GREP_PATTERN = ["vimgrep", "vimgrepadd", "lvimgrep", "lvimgrepadd"];
const REGISTER = ["@", "redir"];
const SHELL = ["read", "write"];
const HEREDOC = ["let", "const"];

function parseCommands(text) {
  const commands = [];
  for (const block of text.split(/\n  \{\n/).slice(1)) {
    const name = /command = '([^']+)'/.exec(block)?.[1];
    if (!name) continue;
    const flags = new Set(
      /flags = (.*?),\n\s*addr_type/s.exec(block)?.[1].match(/[A-Z][A-Z0-9_]+/g),
    );
    if (flags.has("FILES") || flags.has("FILE1")) flags.add("XFILE").add("EXTRA");
    if (flags.has("WORD1")) flags.add("EXTRA");
    commands.push({ name, flags });
  }
  return commands;
}

function parseModifiers(text) {
  const body = /cmdmods\[\] = \{(.*?)\n\};/s.exec(text)[1];
  return [...body.matchAll(/\{ "(\w+)", (\d+), (true|false) \}/g)].map((m) => ({
    name: m[1],
    minlen: Number(m[2]),
  }));
}

const commands = parseCommands(
  readFileSync(join(nvim, "src/nvim/ex_cmds.lua"), "utf8"),
);
const modifiers = parseModifiers(
  readFileSync(join(nvim, "src/nvim/ex_docmd.c"), "utf8"),
);
if (commands.length < 500 || modifiers.length < 20) {
  throw new Error("failed to parse the Neovim sources");
}

const overrides = new Map();
for (const [cls, names] of Object.entries(CLASS_OVERRIDES)) {
  for (const name of names) overrides.set(name, cls);
}
const known = new Set(commands.map((c) => c.name));
for (const name of [...overrides.keys(), ...GREP_PATTERN, ...REGISTER, ...SHELL, ...HEREDOC]) {
  if (!known.has(name)) throw new Error(`override for unknown command: ${name}`);
}
const modifierNames = new Set(modifiers.map((m) => m.name));

function classOf({ name, flags }) {
  if (name === "filter") return "FILTER";
  if (modifierNames.has(name)) return "MODIFIER";
  if (overrides.has(name)) return overrides.get(name);
  if (!flags.has("TRLBAR")) return "LINE";
  return flags.has("NOTRLCOM") ? "BAR" : "BAR_COMMENT";
}

function flagsOf({ name, flags }) {
  const out = [];
  if (flags.has("BANG")) out.push("BANG");
  if (flags.has("XFILE")) out.push("XFILE");
  if (GREP_PATTERN.includes(name)) out.push("GREP_PATTERN");
  if (REGISTER.includes(name)) out.push("REGISTER");
  if (SHELL.includes(name)) out.push("SHELL");
  if (name === "read") out.push("SHELL_BANG");
  if (HEREDOC.includes(name)) out.push("HEREDOC");
  return out;
}

// Lookup in Vim is "first entry in table order that starts with the typed
// word", so a command is reachable from the prefix one longer than the longest
// prefix it shares with any earlier entry.
commands.forEach((cmd, i) => {
  let shared = 0;
  for (const prev of commands.slice(0, i)) {
    let n = 0;
    while (n < prev.name.length && prev.name[n] === cmd.name[n]) n++;
    shared = Math.max(shared, n);
  }
  cmd.minlen = Math.min(shared + 1, cmd.name.length);
});

// Commands must be grouped by first character for the per-letter index.
const first = [];
for (const [i, { name }] of commands.entries()) {
  if (i === 0 || commands[i - 1].name[0] !== name[0]) {
    if (first.some((f) => f.ch === name[0])) {
      throw new Error(`commands starting with '${name[0]}' are not contiguous`);
    }
    first.push({ ch: name[0], index: i });
  }
}
const letterIndex = [];
for (let c = 0; c < 26; c++) {
  const ch = String.fromCharCode(97 + c);
  letterIndex.push(first.find((f) => f.ch === ch)?.index ?? commands.length);
}
const firstOther = commands.findIndex((c) => !/^[a-z]/.test(c.name));

let rev = "unknown";
try {
  rev = execFileSync("git", ["-C", nvim, "describe", "--tags", "--always"], {
    encoding: "utf8",
  }).trim();
} catch {
  // not a git checkout
}

const flagExpr = (list) =>
  list.length ? list.map((f) => `CMD_FLAG_${f}`).join(" | ") : "0";
const entry = (c) =>
  `  {"${c.name}", ${c.name.length}, ${c.minlen}, CLASS_${classOf(c)}, ${flagExpr(flagsOf(c))}},`;

const out = `// Generated by scripts/gen-commands.js from Neovim ${rev}. DO NOT EDIT.
#ifndef TREE_SITTER_VIM_COMMANDS_H_
#define TREE_SITTER_VIM_COMMANDS_H_

#include <stdint.h>

typedef enum {
${CLASSES.map((c) => `  CLASS_${c},`).join("\n")}
} CommandClass;

enum {
${Object.entries(FLAGS)
  .map(([k, v]) => `  CMD_FLAG_${k} = ${v},`)
  .join("\n")}
};

typedef struct {
  const char *name;
  uint8_t len;
  uint8_t minlen;  // shortest accepted abbreviation
  uint8_t cls;
  uint8_t flags;
} VimCommand;

#define VIM_COMMAND_COUNT ${commands.length}
#define VIM_COMMAND_FIRST_OTHER ${firstOther}
#define VIM_MODIFIER_COUNT ${modifiers.length}

// In Neovim's table order: the first entry that starts with the typed word wins.
static const VimCommand vim_commands[VIM_COMMAND_COUNT] = {
${commands.map(entry).join("\n")}
};

// Index of the first command starting with each lowercase letter.
static const uint16_t vim_command_index[26] = {
  ${letterIndex.join(", ")},
};

// Command modifiers; \`minlen\` is the shortest accepted abbreviation.
static const VimCommand vim_modifiers[VIM_MODIFIER_COUNT] = {
${modifiers
  .map((m) => {
    const cmd = commands.find((c) => c.name === m.name);
    return `  {"${m.name}", ${m.name.length}, ${m.minlen}, CLASS_${classOf(cmd)}, ${flagExpr(m.name === "silent" || m.name === "filter" ? ["BANG"] : [])}},`;
  })
  .join("\n")}
};

#endif  // TREE_SITTER_VIM_COMMANDS_H_
`;

writeFileSync(join(root, "src/commands.h"), out);
const counts = {};
for (const c of commands) counts[classOf(c)] = (counts[classOf(c)] ?? 0) + 1;
console.log(`src/commands.h: ${commands.length} commands, ${modifiers.length} modifiers (Neovim ${rev})`);
console.log(counts);
