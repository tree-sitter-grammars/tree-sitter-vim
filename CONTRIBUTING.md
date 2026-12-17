# Contributing to this repository

Hey, and thank you for wanting to help me build this project !

There is still quite a lot to do, and the main axes of improvements
are:

- Add support for more builtin commands: the list of currently
  supported builtin commands can be found in the [keywords file]
- Add support for language constructs.

## How commands are parsed

How a command's arguments are lexed depends on the command: whether `|` ends
it, whether `"` starts a comment, and so on. The external [scanner file]
resolves each command name against a table generated from Neovim's own
command table and reports the command's *argument class*; the [grammar] has
one rule per class.

The table lives in `src/commands.h` and is generated:

```sh
nvim -l scripts/gen-commands.lua path/to/neovim
```

Do not edit it by hand. A command gets a default class from its flags in
Neovim's `ex_cmds.lua`; to give it a richer one, add it to `CLASS_OVERRIDES`
in `scripts/gen-commands.lua` and regenerate. A new class needs a name token and
usually an argument token: add them to `CLASSES` in the generator, to
`externals` in the [grammar] and to `enum TokenType` in the [scanner file]
(all three in the same order).

Blocks (`:if`, `:while`, `:for`, `:try`, `:function`, `:augroup`) are tracked
by the scanner, which keeps a stack of the open ones. A command like `:endif`
gets its own token only where it closes or continues the innermost block;
anywhere else it is an ordinary command. A block that is never closed ends
where an enclosing block is closed, or with the file. Unbalanced code therefore
does not produce errors.

## Measuring

`scripts/metrics.js` parses a directory of Vim scripts and reports errors,
unknown commands, speed and parser size:

```sh
node scripts/metrics.js --compare test/metrics/v0.8.1-runtime.json path/to/neovim/runtime
```

CI parses the Neovim runtime and fails on any error outside the files excluded
in `.github/workflows/ci.yml`; remove a file from that list when it parses.

## Tests

Add a test for every construct in `test/corpus`, and highlighting tests in
`test/highlight`. The tests and queries of the previous grammar are kept in
`test/legacy` as a reference while the rewrite catches up; they are not run.

[scanner file]: ./src/scanner.c
[grammar]: ./grammar.js
