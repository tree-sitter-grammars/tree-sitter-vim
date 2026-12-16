#!/usr/bin/env node
// Measures a parser against real Vimscript files.
//
// Usage: node scripts/metrics.js [options] <dir-or-file>...
//   --grammar <dir>    grammar directory to measure (default: this repository)
//   --json <file>      write the metrics as JSON
//   --compare <file>   compare against metrics written earlier with --json
//   --max-error-files <n>, --max-error-lines <percent>
//                      exit with an error if exceeded (for CI)
//
// Typical: node scripts/metrics.js ~/neovim/runtime ~/neovim/test

import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, rmSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const args = process.argv.slice(2);
const opts = { grammar: join(dirname(fileURLToPath(import.meta.url)), ".."), paths: [] };
while (args.length) {
  const arg = args.shift();
  if (arg === "--grammar") opts.grammar = resolve(args.shift());
  else if (arg === "--json") opts.json = args.shift();
  else if (arg === "--compare") opts.compare = args.shift();
  else if (arg === "--max-error-files") opts.maxErrorFiles = Number(args.shift());
  else if (arg === "--max-error-lines") opts.maxErrorLines = Number(args.shift());
  else opts.paths.push(resolve(arg));
}
if (!opts.paths.length) {
  console.error("usage: metrics.js [--grammar <dir>] [--json <file>] [--compare <file>] <dir-or-file>...");
  process.exit(2);
}

function collect(path, out) {
  if (statSync(path).isDirectory()) {
    for (const entry of readdirSync(path).sort()) collect(join(path, entry), out);
  } else if (path.endsWith(".vim")) {
    out.push(path);
  }
  return out;
}

const files = opts.paths.flatMap((p) => collect(p, []));
const tmp = mkdtempSync(join(tmpdir(), "vim-metrics-"));
const list = join(tmp, "files.txt");
writeFileSync(list, files.join("\n") + "\n");

function run(cmd) {
  try {
    return execFileSync("tree-sitter", cmd, { encoding: "utf8", maxBuffer: 1 << 30, stdio: ["ignore", "pipe", "ignore"] });
  } catch (e) {
    return e.stdout ?? "";  // `parse` exits non-zero when any file has errors
  }
}

// Build into a private library: the CLI caches compiled parsers by language
// name, which mixes up different checkouts of the same grammar.
const lib = join(tmp, "parser.so");
execFileSync("tree-sitter", ["build", "-o", lib, opts.grammar], { stdio: ["ignore", "ignore", "inherit"] });
const language = JSON.parse(readFileSync(join(opts.grammar, "src/grammar.json"), "utf8")).name;
const parser = ["--lib-path", lib, "--lang-name", language];

// Parse: success and timing per file.
const parsed = run(["parse", ...parser, "--paths", list, "-q", "-j"]);
// Files with errors are listed before the summary; without any, it comes first.
const summary = JSON.parse(parsed.slice(parsed.lastIndexOf("\n{") + 1));

// Query: every ERROR and MISSING node, and every command the grammar does not know.
const nodeTypes = JSON.parse(readFileSync(join(opts.grammar, "src/node-types.json"), "utf8"));
const unknown = ["unknown_command", "unknown_builtin_statement"].find((t) => nodeTypes.some((n) => n.type === t));
const query = join(tmp, "metrics.scm");
writeFileSync(query, `(ERROR) @error\n(MISSING) @missing\n${unknown ? `(${unknown}) @unknown\n` : ""}`);
const captures = run(["query", ...parser, query, "--paths", list, "--captures"]);
rmSync(tmp, { recursive: true });

const perFile = new Map(files.map((f) => [f, { errorRows: new Set(), errors: 0, missing: 0, unknown: 0 }]));
let current;
for (const line of captures.split("\n")) {
  if (perFile.has(line)) {
    current = perFile.get(line);
    continue;
  }
  const m = /capture: \d+ - (\w+), start: \((\d+), \d+\), end: \((\d+), \d+\)/.exec(line);
  if (!m || !current) continue;
  if (m[1] === "unknown") {
    current.unknown++;
    continue;
  }
  if (m[1] === "error") current.errors++;
  else current.missing++;
  for (let row = Number(m[2]); row <= Number(m[3]); row++) current.errorRows.add(row);
}

let lines = 0;
let errorLines = 0;
const worst = [];
for (const [file, info] of perFile) {
  const n = readFileSync(file, "latin1").split("\n").length;
  lines += n;
  errorLines += info.errorRows.size;
  if (info.errorRows.size) worst.push({ file, share: info.errorRows.size / n, errorLines: info.errorRows.size });
}
worst.sort((a, b) => b.errorLines - a.errorLines);

const parserC = readFileSync(join(opts.grammar, "src/parser.c"), "utf8");
const define = (name) => Number(new RegExp(`#define ${name} (\\d+)`).exec(parserC)?.[1]);
const seconds = summary.cumulative_stats.total_duration.secs + summary.cumulative_stats.total_duration.nanos / 1e9;
const sum = (key) => [...perFile.values()].reduce((a, i) => a + i[key], 0);

const metrics = {
  files: files.length,
  bytes: summary.cumulative_stats.total_bytes,
  lines,
  filesWithErrors: files.length - summary.cumulative_stats.successful_parses,
  errorNodes: sum("errors"),
  missingNodes: sum("missing"),
  errorLines,
  errorLinePercent: Number(((100 * errorLines) / lines).toFixed(3)),
  filesMostlyErrors: worst.filter((w) => w.share > 0.3).length,
  unknownCommands: sum("unknown"),
  megabytesPerSecond: Number((summary.cumulative_stats.total_bytes / 1e6 / seconds).toFixed(1)),
  states: define("STATE_COUNT"),
  largeStates: define("LARGE_STATE_COUNT"),
  symbols: define("SYMBOL_COUNT"),
  externalTokens: define("EXTERNAL_TOKEN_COUNT"),
  parserBytes: parserC.length,
};

const previous = opts.compare ? JSON.parse(readFileSync(opts.compare, "utf8")) : null;
for (const [key, value] of Object.entries(metrics)) {
  const before = previous?.[key];
  console.log(`${key.padEnd(20)} ${String(value).padStart(10)}${before === undefined ? "" : `   (was ${before})`}`);
}
if (worst.length) {
  console.log("\nfiles with the most error lines:");
  for (const w of worst.slice(0, 15)) {
    console.log(`  ${String(w.errorLines).padStart(5)} (${Math.round(100 * w.share)}%)  ${w.file}`);
  }
}
if (opts.json) writeFileSync(opts.json, JSON.stringify(metrics, null, 2) + "\n");

let failed = false;
if (opts.maxErrorFiles !== undefined && metrics.filesWithErrors > opts.maxErrorFiles) {
  console.error(`\n${metrics.filesWithErrors} files with errors (limit ${opts.maxErrorFiles})`);
  failed = true;
}
if (opts.maxErrorLines !== undefined && metrics.errorLinePercent > opts.maxErrorLines) {
  console.error(`\n${metrics.errorLinePercent}% of lines in errors (limit ${opts.maxErrorLines}%)`);
  failed = true;
}
process.exit(failed ? 1 : 0);
