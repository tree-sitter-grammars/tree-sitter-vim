/// <reference types="tree-sitter-cli/dsl" />

// Vimscript is a line-oriented, command-dispatched language: how a command's
// arguments are lexed depends on the command. The external scanner resolves
// command names against Neovim's command table (see scripts/gen-commands.lua)
// and reports the argument class; each class has one rule here.

export default grammar({
  name: "vim",

  // Keep in sync with `enum TokenType` in src/scanner.c.
  externals: ($) => [
    $.comment,
    $.shebang,
    $._range,
    $.bang,
    // Command names, one token per argument class
    $._name_bar_comment,
    $._name_bar,
    $._name_line,
    $._name_expr,
    $._name_expr_list,
    $._name_substitute,
    $._name_do,
    $._name_global,
    $._name_modifier,
    $._name_filter,
    $._name_script,
    $._name_keymap,
    $._name_text,
    $._name_user,
    $._name_unknown,
    // Arguments
    $._arg_bar_comment,
    $._arg_bar,
    $._arg_line,
    $._arg_expr,
    $._arg_expr_list,
    $._arg_substitute,
    $._arg_user,
    $._pattern_open,
    $._pattern,
    $._pattern_close,
    $._filter_pattern,
    $.vim9_definition,
    $._heredoc_open,
    $._heredoc_parameter,
    $._heredoc_marker,
    $._block_newline,
    $._heredoc_body,
    $._heredoc_end,
    $.keymap_body,
    $._error_sentinel,
  ],

  extras: ($) => [/[ \t\r]/, $._line_continuation, $.line_continuation_comment],

  rules: {
    script_file: ($) =>
      seq(repeat(seq(optional($._line), $._newline)), optional($._line)),

    _newline: (_) => /\n/,

    // :h line-continuation
    // A line starting with a backslash continues the previous one, whatever
    // that line contains. No token spans a line break, so this is all that is
    // needed to support continuation everywhere.
    _line_continuation: (_) => /\n[ \t]*\\/,
    line_continuation_comment: (_) => /\n[ \t]*"\\ [^\n]*/,

    _line: ($) =>
      choice(seq($._commands, optional($.comment)), $.comment, $.shebang),

    // :h :bar
    _commands: ($) =>
      prec.right(seq(choice($._statement, $._next), repeat($._next))),
    _next: ($) => prec.right(seq("|", optional($._statement))),

    _statement: ($) =>
      choice(
        $.command,
        $.user_command,
        $.unknown_command,
        $.range_statement,
        $.vim9_definition,
      ),

    // :h :command-modifiers
    command_modifier: ($) =>
      choice(
        seq(optional(field("range", $.range)), field("name", alias($._name_modifier, $.command_name)), optional($.bang)),
        seq(
          field("name", alias($._name_filter, $.command_name)),
          optional($.bang),
          alias($._filter_pattern, $.pattern),
        ),
      ),
    _modifiers: ($) => repeat1($.command_modifier),

    // A builtin command.
    command: ($) =>
      prec.right(choice(
        $._modifiers,
        command($, $._name_bar_comment, args($, $._arg_bar_comment)),
        command($, $._name_bar, args($, $._arg_bar)),
        command($, $._name_line, args($, $._arg_line)),
        command(
          $,
          $._name_expr,
          choice(
            args($, $._arg_expr),
            seq(optional(args($, $._arg_expr)), $.heredoc),
          ),
        ),
        command($, $._name_expr_list, args($, $._arg_expr_list)),
        command($, $._name_substitute, args($, $._arg_substitute)),
        // :h :lua-heredoc, :h script-here
        command($, $._name_script, choice(args($, $._arg_line), $.heredoc)),
        // :h :loadkeymap
        command(
          $,
          $._name_keymap,
          seq($._block_newline, optional($.keymap_body)),
        ),
        // :h :append
        command(
          $,
          $._name_text,
          seq(
            $._block_newline,
            optional(alias($._heredoc_body, $.body)),
            optional(alias($._heredoc_end, $.endmarker)),
          ),
        ),
        // :h :windo etc.: the rest of the line is a command sequence
        command($, $._name_do, $._commands),
        // :h :global
        command(
          $,
          $._name_global,
          seq(
            $._pattern_open,
            optional($.pattern),
            optional(seq($._pattern_close, optional($._commands))),
          ),
        ),
      )),

    // :h user-commands
    // Whether `|` and `"` belong to the arguments depends on how the command
    // was defined. They are taken to end the command, as for most commands,
    // unless quoted.
    user_command: ($) => command($, $._name_user, args($, $._arg_user)),

    // A lowercase word that is not a command.
    unknown_command: ($) => command($, $._name_unknown, args($, $._arg_line)),

    // A range without a command jumps to the line.
    range_statement: ($) => seq(optional($._modifiers), field("range", $.range)),

    // :h :range
    // More than one token only if split by a line continuation.
    range: ($) => repeat1($._range),

    pattern: ($) => repeat1($._pattern),

    // :h :let-heredoc
    // The body is not Vimscript: line continuations do not apply in it.
    heredoc: ($) =>
      seq(
        $._heredoc_open,
        repeat(alias($._heredoc_parameter, $.parameter)),
        optional(alias($._heredoc_marker, $.marker_definition)),
        optional($.comment),
        $._block_newline,
        optional(alias($._heredoc_body, $.body)),
        // A heredoc may also run to the end of the file.
        optional(alias($._heredoc_end, $.endmarker)),
      ),
  },
});

function command($, name_token, arguments_rule) {
  return seq(
    optional($._modifiers),
    optional(field("range", $.range)),
    field("name", alias(name_token, $.command_name)),
    optional($.bang),
    optional(arguments_rule),
  );
}

function args($, token) {
  return field("arguments", alias(repeat1(token), $.arguments));
}
