# Migrating queries from v0.8.1

The grammar was rewritten around Neovim's command table. Every builtin command
is now recognized, and most of them share one node. This lists what changed
for queries written against v0.8.1. `queries/vim/` has the reference queries.

## The general shape

A builtin command without a node of its own is a `command`:

```query
(command
  name: (command_name)     ; the name as written, possibly abbreviated
  (bang)?
  arguments: (arguments)?) ; or expressions, a heredoc, a pattern, commands
```

- Command names are no longer anonymous nodes like `"echo"`. Match the text of
  `command_name` instead, and list the abbreviations you want to cover:
  `(#any-of? @name "retu" "retur" "return")`.
- The exceptions are the commands that open, continue or close a block. Those
  are anonymous nodes named after the full command, however it was written:
  `"if"`, `"elseif"`, `"else"`, `"endif"`, `"while"`, `"endwhile"`, `"for"`,
  `"endfor"`, `"try"`, `"catch"`, `"finally"`, `"endtry"`, `"function"`,
  `"endfunction"`, `"augroup"`.
- Command modifiers (`silent`, `vertical`, `tab`, …) are `command_modifier`
  children of the command they modify, not statements wrapping it.
- A range is one opaque `range` node, in the `range` field.
- A regular expression is one opaque `pattern` node.

## Statements

| v0.8.1 | Now |
|---|---|
| `call_statement`, `echo_statement`, `echon_statement`, `echomsg_statement`, `echoerr_statement`, `execute_statement`, `eval_statement`, `return_statement`, `throw_statement`, `unlet_statement` | `command`, with the expressions as children |
| `break_statement`, `continue_statement`, `startinsert_statement`, `stopinsert_statement`, `comclear_statement`, `enew_statement` | `command` |
| `normal_statement`, `source_statement`, `runtime_statement`, `colorscheme_statement`, `scriptencoding_statement`, `filetype_statement`, `setfiletype_statement`, `echohl_statement`, `delcommand_statement`, `wincmd_statement`, `sign_statement`, `edit_statement`, `ex_statement`, `find_statement`, `view_statement`, `visual_statement`, `cnext_statement`, `cprevious_statement`, `register_statement`, `bang_filter_statement` | `command` with `arguments` |
| `global_statement` | `command` with `pattern` and the commands as children |
| `substitute_statement` | `command` with `arguments` |
| `const_statement` | `let_statement` |
| `setlocal_statement`, `options_statement` | `set_statement` |
| `lua_statement`, `python_statement`, `ruby_statement`, `perl_statement` | `command` with a `heredoc` or `arguments` |
| `silent_statement`, `tab_statement`, `vertical_statement`, `topleft_statement`, `botright_statement`, `aboveleft_statement`, `belowright_statement` | `command_modifier` in the modified command |
| `filter_command` | `command_modifier` with a `pattern` |
| `unknown_builtin_statement` | `command` |
| `unknown_command_name` | `command_name` in an `unknown_command` |
| `elseif_statement`, `else_statement` | `elseif_clause`, `else_clause` |
| `catch_statement`, `finally_statement` | `catch_clause`, `finally_clause` |

New statements: `menu_statement`, `vim9_definition` (a Vim9 `:def` function, kept
as one opaque node), `unknown_command` (a lowercase word that is not a command).

## Blocks

- The statements of a block are direct children with the field `body`; there is
  no `body` node (that name is now only the text of a heredoc).
- `augroup_statement` contains the commands of the group and ends at
  `:augroup END`.
- A block that is not closed ends where an enclosing block is closed, or with
  the file. It is not an `ERROR`. A closing command with nothing to close is a
  `command`.

## Expressions

| v0.8.1 | Now |
|---|---|
| `dictionnary`, `dictionnary_entry` | `dictionary`, `dictionary_entry` |
| `match_case` | part of the operator: `"==#"`, `"=~?"`, … |
| `list_assignment` | `list`, with the field `rest` for `[a, b; rest]` |
| `argument` | the expression itself |

New: `parenthesized_expression`, `interpolated_string` with `interpolation`,
`blob_literal`. Operators are in the `operator` field of `binary_operation`,
`unary_operation` and `let_statement`.

## Arguments

| v0.8.1 | Now |
|---|---|
| `script` | `heredoc` |
| `chunk` | `arguments` |
| `no_option`, `inv_option`, `default_option` | `set_item`; the `option_name` includes `no` or `inv`, and `!`, `?`, `&`, `<` follow it as anonymous nodes |
| `hl_groups` | the `hl_group` children of a `syntax_argument` |
| `color`, `font` | `hl_value` |
| `au_once`, `au_nested` | `au_option` |
| `behavior`, `command_argument` | `value` |
| `pattern_multi` and the anonymous parts of a pattern (`"\\("`, `"\\|"`, …) | removed; `pattern` is opaque |
| `current_line`, `last_line`, `next_line`, `mark`, `previous_pattern` | removed; `range` is opaque |
| `commands`, `encoding`, `fallback`, `file`, `file_format`, `filenames`, `filetype`, `filetypes`, `name`, `plus_cmd`, `plus_plus_opt`, `sign_argument`, `text`, `where`, `wildcard`, `bangs` | removed; part of `arguments` |

New: `hl_key`, `map_argument` (`<buffer>`, `<silent>`, …, which were anonymous
nodes), `menu_priority`, `au_pattern`, `attribute_name`,
`syntax_region_pattern`, `keymap_body`.

## Fields

| Node | v0.8.1 | Now |
|---|---|---|
| `for_loop` | `iter` | `iterable` |
| `hl_attribute`, `syntax_argument`, `command_attribute` | `val` | `value` |
| `command_statement` | `name`, `repl` | `defined`, `replacement`; `name` is the `:command` itself |
| `map_statement` | `cmd` | `name` |
| `autocmd_statement` | `command` | the commands are children; new `group`, `pattern` |
| `highlight_statement` | `from`, `to` | two `hl_group` children |
| `syntax_statement` | `sub`, `method`, `grouplist` | the subcommand is an anonymous node (`"keyword"`, `"match"`, …) |
| `range_statement` | `start`, `end` | `range` |
| `literal_dictionary` | `key`, `value` | on its `dictionary_entry` children |
| `pattern_offset` | `what` | removed |

Every statement that starts with a command has the fields `name` (except for
blocks) and `range`.
