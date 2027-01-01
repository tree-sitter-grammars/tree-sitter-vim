/// <reference types="tree-sitter-cli/dsl" />

// Vimscript is a line-oriented, command-dispatched language: how a command's
// arguments are lexed depends on the command. The external scanner resolves
// command names against Neovim's command table (see scripts/gen-commands.lua)
// and reports the argument class; each class has one rule here.

const PREC = {
  LIST: -1, // juxtaposed expressions, as in `:echo a b`
  TERNARY: 1, // ?: ??
  OR: 2, // ||
  AND: 3, // &&
  COMPARE: 4, // == != > >= < <= =~ !~ is isnot
  PLUS: 5, // + - . ..
  MULTI: 6, // * / %
  UNARY: 7, // ! - +
  POSTFIX: 8, // expr[n] expr[n:m] expr.name expr(...) expr->name(...)
  NUMBER: 9, // -1 +1
};

const COMPARISONS = ["==", "!=", ">", ">=", "<", "<=", "=~", "!~", "is", "isnot"];

// The operators of `:set`
const SET_OPERATORS = ["=", ":", "+=", "^=", "-="];

export default grammar({
  name: "vim",

  // Keep in sync with `enum TokenType` in src/scanner.c.
  externals: ($) => [
    $.comment,
    $.shebang,
    $._colon,
    $._range,
    $.bang,
    // Command names, one token per argument class
    $._name_bar_comment,
    $._name_bar,
    $._name_line,
    $._name_expr,
    $._name_expr_list,
    $._name_let,
    $._name_substitute,
    $._name_do,
    $._name_global,
    $._name_modifier,
    $._name_filter,
    $._name_script,
    $._name_keymap,
    $._name_text,
    $._name_highlight,
    $._name_set,
    $._name_syntax,
    $._name_map,
    $._name_menu,
    $._name_autocmd,
    $._name_command,
    $._name_if,
    $._name_elseif,
    $._name_else,
    $._name_endif,
    $._name_while,
    $._name_endwhile,
    $._name_for,
    $._name_endfor,
    $._name_try,
    $._name_catch,
    $._name_finally,
    $._name_endtry,
    $._name_function,
    $._name_endfunction,
    $._name_augroup,
    $._name_endaugroup,
    $._name_user,
    $._name_unknown,
    // Arguments
    $._arg_bar_comment,
    $._arg_bar,
    $._arg_line,
    $._arg_user,
    $._pattern_open,
    $._pattern,
    $._pattern_close,
    $._pattern_separator,
    $._replacement,
    $._filter_pattern,
    $.vim9_definition,
    $._heredoc_open,
    $._heredoc_parameter,
    $._heredoc_marker,
    $._block_newline,
    $._heredoc_body,
    $._heredoc_end,
    $.keymap_body,
    // Expressions
    $.string_literal,
    $._string_open,
    $._string_middle,
    $._string_close,
    $._immediate_string,
    $._interpolation_start,
    $._interpolation_content,
    $._interpolation_end,
    $._lambda_open,
    $._field_dot,
    $._implicit_end,
    $._line_end,
    $._group_comma,
    $._group_trailing_comma,
    $._au_group,
    $._au_event,
    $._au_option,
    $._set_expression,
    $._set_eval,
    $._set_text,
    $._set_interpolation_open,
    $._error_sentinel,
  ],

  extras: ($) => [/[ \t\r]/, $._line_continuation, $.line_continuation_comment],

  // Rules that only group others. Inlining them saves the parser a reduction
  // each time, which is most of the work for the statements of a block and
  // for the operands of an expression.
  inline: ($) => [
    $._expression,
    $._dict_like,
    $._identifier,
    $._end,
    $._block_item,
    $._leading_colon,
    $._expressions,
    $._syntax_pattern,
    $._syntax_groups,
    $._syntax_sync,
    $._set_suffix,
  ],

  rules: {
    script_file: ($) =>
      seq(
        repeat(choice($._leading_colon, seq($._statement, $._end), $._end, seq($.shebang, $._end))),
        // The last line needs no line break.
        optional(choice(seq($._statement, optional($.comment)), $.comment, $.shebang)),
      ),

    _newline: (_) => /\n/,

    // :h line-continuation
    // A line starting with a backslash continues the previous one, whatever
    // that line contains. No token spans a line break, so this is all that is
    // needed to support continuation everywhere.
    _line_continuation: (_) => /\n[ \t]*\\/,
    line_continuation_comment: (_) => /\n[ \t]*"\\ [^\n]*/,

    // What ends a statement: the end of the line, or a bar. In a block, the
    // scanner ends the last line of a file that has no line break, and it ends
    // a block that it ended implicitly.
    _end: ($) => choice(seq(optional($.comment), choice($._newline, $._line_end)), "|"),

    // The statements of a block or of a clause. They start on a new line or
    // after a bar, so the command before them is always ended.
    _body: ($) => seq($._end, repeat($._block_item)),
    _block_item: ($) =>
      choice($._leading_colon, seq(field("body", $._statement), $._end), $._end),

    // Colons before a command are ignored. They are nodes of their own rather than
    // part of the statement, which costs no parser states. The scanner skips the
    // ones after a modifier, a range or a command like `:windo`.
    _leading_colon: ($) => alias($._colon, ":"),

    // :h :bar
    // The commands that a command like `:windo` takes as its arguments.
    _commands: ($) =>
      prec.right(seq(choice($._statement, $._next), repeat($._next))),
    _next: ($) => prec.right(seq("|", optional($._statement))),

    _statement: ($) =>
      choice(
        $.command,
        $.let_statement,
        $.user_command,
        $.unknown_command,
        $.range_statement,
        $.vim9_definition,
        $.if_statement,
        $.while_loop,
        $.for_loop,
        $.try_statement,
        $.function_definition,
        $.augroup_statement,
        $.highlight_statement,
        $.set_statement,
        $.syntax_statement,
        $.map_statement,
        $.menu_statement,
        $.autocmd_statement,
        $.command_statement,
      ),

    // Blocks
    //
    // The scanner knows which blocks are open. It ends a block that was not
    // closed where an enclosing block or the file ends, and makes `:endif` and
    // the like ordinary commands where there is nothing for them to close.

    // :h :if
    if_statement: ($) =>
      seq(
        keyword($, $._name_if, "if"),
        optional(field("condition", $._expression)),
        $._body,
        repeat(choice($.elseif_clause, $.else_clause)),
        choice(alias($._name_endif, "endif"), $._implicit_end),
      ),
    elseif_clause: ($) =>
      seq(
        alias($._name_elseif, "elseif"),
        optional(field("condition", $._expression)),
        $._body,
      ),
    else_clause: ($) => seq(alias($._name_else, "else"), $._body),

    // :h :while
    while_loop: ($) =>
      seq(
        keyword($, $._name_while, "while"),
        optional(field("condition", $._expression)),
        $._body,
        choice(alias($._name_endwhile, "endwhile"), $._implicit_end),
      ),

    // :h :for
    for_loop: ($) =>
      seq(
        keyword($, $._name_for, "for"),
        optional(
          seq(field("variable", $._expression), "in", field("iterable", $._expression)),
        ),
        $._body,
        choice(alias($._name_endfor, "endfor"), $._implicit_end),
      ),

    // :h :try
    try_statement: ($) =>
      seq(
        keyword($, $._name_try, "try"),
        $._body,
        repeat(choice($.catch_clause, $.finally_clause)),
        choice(alias($._name_endtry, "endtry"), $._implicit_end),
      ),
    catch_clause: ($) =>
      seq(
        alias($._name_catch, "catch"),
        optional(seq($._pattern_open, optional(pattern($)), optional($._pattern_close))),
        $._body,
      ),
    finally_clause: ($) => seq(alias($._name_finally, "finally"), $._body),

    // :h :function
    // Without a parameter list, `:function` lists functions and is a `command`.
    function_definition: ($) =>
      seq(
        keyword($, $._name_function, "function"),
        optional($.bang),
        optional(
          seq($.function_declaration, repeat(choice("range", "abort", "dict", "closure"))),
        ),
        $._body,
        choice(
          // Anything after `:endfunction` is ignored.
          seq(alias($._name_endfunction, "endfunction"), optional(args($, $._arg_bar_comment))),
          $._implicit_end,
        ),
      ),

    // :h :augroup
    augroup_statement: ($) =>
      seq(
        keyword($, $._name_augroup, "augroup"),
        optional(field("name", alias($._arg_bar_comment, $.augroup_name))),
        $._body,
        choice(
          seq(alias($._name_endaugroup, "augroup"), alias($._arg_bar_comment, "END")),
          $._implicit_end,
        ),
      ),

    // :h :command-modifiers
    command_modifier: ($) =>
      choice(
        seq(optional(field("range", range($))), field("name", alias($._name_modifier, $.command_name)), optional($.bang)),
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
        command($, $._name_expr, $._expression),
        command($, $._name_expr_list, $._expressions),
        // :h :substitute
        command($, $._name_substitute, $._substitute_arguments),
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
            optional(pattern($)),
            optional(seq($._pattern_close, optional($._commands))),
          ),
        ),
      )),

    // :h :let, :h :const
    let_statement: ($) =>
      command(
        $,
        $._name_let,
        choice(
          seq(
            field("left", $._expression),
            field("operator", choice("=", "+=", "-=", "*=", "/=", "%=", ".=", "..=")),
            field("right", $._expression),
          ),
          seq(field("left", $._expression), $.heredoc),
          $._expressions, // lists the variables
        ),
      ),

    // :h :highlight
    highlight_statement: ($) =>
      command(
        $,
        $._name_highlight,
        choice(
          seq(alias($._hl_clear, "clear"), optional($.hl_group)),
          seq(
            optional(alias($._hl_default, "default")),
            choice(
              seq(alias($._hl_link, "link"), $.hl_group, $.hl_group),
              seq($.hl_group, repeat(choice($.hl_attribute, "NONE"))),
            ),
          ),
        ),
      ),
    // These may be shortened to any length.
    _hl_clear: (_) => /c(l(e(ar?)?)?)?/,
    _hl_default: (_) => /d(e(f(a(u(lt?)?)?)?)?)?/,
    _hl_link: (_) => /l(i(nk?)?)?/,
    hl_group: (_) => /[a-zA-Z0-9_.@-]+/,
    hl_attribute: ($) =>
      seq(
        field("key", alias(/[a-zA-Z]+/, $.hl_key)),
        "=",
        field("value", alias(/'[^'\n]*'|[^ \t\r\n|"']+/, $.hl_value)),
      ),

    // :h :set
    set_statement: ($) => command($, $._name_set, repeat1($.set_item)),
    set_item: ($) =>
      choice(
        seq(field("option", $.option_name), optional($._set_suffix)),
        // The scanner only starts an expression that can be parsed. Any other
        // value is a plain `set_value`.
        seq(
          field("option", alias($._expression_option, $.option_name)),
          optional(
            choice(
              $._set_suffix,
              seq(setOperator("="), $._set_expression, field("value", $._expression)),
            ),
          ),
        ),
        seq(
          field("option", alias($._format_option, $.option_name)),
          optional(
            choice(
              $._set_suffix,
              seq(
                setOperator("="),
                alias($._set_eval, "%!"),
                field("value", $._expression),
              ),
              seq(
                setOperator(...SET_OPERATORS),
                field("value", alias($._format_value, $.set_value)),
              ),
            ),
          ),
        ),
      ),
    _set_suffix: ($) =>
      choice(
        ...["!", "?", "<", "&", "&vim", "&vi"].map((suffix) => token.immediate(suffix)),
        seq(setOperator(...SET_OPERATORS), optional(field("value", $.set_value))),
      ),
    _format_value: ($) =>
      repeat1(choice($._set_text, alias($._set_interpolation, $.interpolation))),
    _set_interpolation: ($) =>
      seq(alias($._set_interpolation_open, "%{"), $._expression, choice("}", "%}")),
    // Options whose value is an expression: those of type `expr` and `func` in
    // Neovim's options.lua. These come before `option_name`, so that they win.
    _expression_option: (_) =>
      token(
        choice(
          ...["charconvert", "ccv", "diffexpr", "dex", "foldexpr", "fde", "foldtext", "fdt"],
          ...["formatexpr", "fex", "includeexpr", "inex", "indentexpr", "inde", "patchexpr", "pex"],
          ...["completefunc", "cfu", "findfunc", "ffu", "omnifunc", "ofu", "operatorfunc", "opfunc"],
          ...["quickfixtextfunc", "qftf", "tagfunc", "tfu", "thesaurusfunc", "tsrfu"],
        ),
      ),
    // Options in the format of 'statusline', with `%{expr}` items, or `%!expr`.
    _format_option: (_) =>
      token(
        choice(
          ...["statusline", "stl", "tabline", "tal", "winbar", "wbr", "statuscolumn", "stc"],
          ...["rulerformat", "ruf", "titlestring", "iconstring"],
          ...["guitablabel", "gtl", "guitabtooltip", "gtt"],
        ),
      ),
    option_name: (_) => /[a-zA-Z0-9_]+|<[^> \t\n]+>/,
    // A backslash escapes blanks, bars and double quotes.
    set_value: (_) => token.immediate(/([^ \t\r\n|"\\]|\\.?)+/),

    // :h :syntax
    syntax_statement: ($) =>
      command(
        $,
        $._name_syntax,
        choice(
          seq("keyword", $.hl_group, repeat(choice($.syntax_argument, $.keyword))),
          seq(
            "match",
            $.hl_group,
            repeat($.syntax_argument),
            $._syntax_pattern,
            repeat($.syntax_argument),
          ),
          seq("region", $.hl_group, repeat(choice($.syntax_argument, $.syntax_region_pattern))),
          seq("cluster", $.hl_group, repeat($.syntax_argument)),
          seq("sync", repeat($._syntax_sync)),
          seq(choice("clear", "list"), repeat($.hl_group)),
          seq(
            "include",
            optional(alias(/@[^ \t\r\n|]+/, $.hl_group)),
            alias(/[^ \t\r\n|"@]([^\r\n|]*[^ \t\r\n|])?/, $.filename),
          ),
          seq(
            choice(
              "case",
              "spell",
              "conceal",
              "foldlevel",
              "iskeyword",
              "on",
              "off",
              "enable",
              "manual",
              "reset",
            ),
            repeat(alias($._syntax_word, $.value)),
          ),
        ),
      ),

    // :h :syn-arguments
    // The names are not case sensitive. An argument with a value includes its
    // `=`, so that a keyword can start with the name of an argument.
    syntax_argument: ($) =>
      choice(
        ...[
          "contained",
          "transparent",
          "oneline",
          "fold",
          "display",
          "extend",
          "conceal",
          "concealends",
          "keepend",
          "excludenl",
          "skipwhite",
          "skipnl",
          "skipempty",
        ].map((name) => field("name", alias(caseInsensitive(name), name))),
        seq(
          field(
            "name",
            choice(
              ...["contains", "containedin", "nextgroup", "matchgroup", "add", "remove"].map(
                (name) => alias(token(prec(1, key(name))), name),
              ),
            ),
          ),
          $._syntax_groups,
        ),
        seq(
          field("name", alias(token(prec(1, key("cchar"))), "cchar")),
          field("value", alias(token.immediate(/[^\r\n]/), $.value)),
        ),
      ),
    // Blanks are allowed around the commas. The scanner lexes them, since a
    // comma could also start a pattern.
    _syntax_groups: ($) =>
      seq(
        alias($._listed_group, $.hl_group),
        repeat(seq(alias($._group_comma, ","), alias($._listed_group, $.hl_group))),
        optional(alias($._group_trailing_comma, ",")),
      ),
    // Group names here may also be patterns, so a bar does not end the command.
    _listed_group: (_) => /[^ \t\r\n,]+/,

    // A keyword may contain anything but blanks and bars. These rules come
    // after the arguments, which win where both match.
    keyword: (_) => /([^ \t\r\n|"\\]|\\.?)([^ \t\r\n|\\]|\\.?)*/,
    _syntax_word: (_) => /[^ \t\r\n|"][^ \t\r\n|]*/,

    // :h :syn-pattern
    _syntax_pattern: ($) =>
      seq(
        $._pattern_open,
        optional(pattern($)),
        optional(seq($._pattern_close, optional($.pattern_offset))),
      ),
    pattern_offset: (_) => token.immediate(/[a-z]+=[^ \t\r\n|]*/),
    syntax_region_pattern: ($) =>
      seq(
        field(
          "name",
          choice(
            ...["start", "skip", "end"].map((name) => alias(token(prec(1, key(name))), name)),
          ),
        ),
        $._syntax_pattern,
      ),

    // :h :syn-sync
    _syntax_sync: ($) =>
      choice(
        "fromstart",
        seq("ccomment", optional($.hl_group)),
        seq(
          field(
            "name",
            choice(
              ...["minlines", "maxlines", "lines", "linebreaks"].map((name) =>
                alias(token(prec(1, key(name))), name),
              ),
            ),
          ),
          field("value", alias(/[0-9]+/, $.integer_literal)),
        ),
        seq("linecont", $._syntax_pattern),
        seq("clear", repeat($.hl_group)),
        prec.right(seq(
          "match",
          $.hl_group,
          optional(seq(choice("grouphere", "groupthere"), $.hl_group)),
          $._syntax_pattern,
          repeat($.syntax_argument),
        )),
        prec.right(seq(
          "region",
          $.hl_group,
          repeat1(choice($.syntax_argument, $.syntax_region_pattern)),
        )),
      ),

    // :h :map, :h :abbreviate
    // Also the commands that remove a mapping, which have no right-hand side.
    map_statement: ($) =>
      command(
        $,
        $._name_map,
        seq(
          repeat($.map_argument),
          optional(
            seq(field("lhs", $.map_side), optional(field("rhs", alias($._map_rhs, $.map_side)))),
          ),
        ),
      ),
    // :h :map-arguments
    map_argument: (_) =>
      token(
        prec(
          1,
          new RegExp(
            "<(" +
              ["buffer", "nowait", "silent", "special", "script", "expr", "unique"]
                .map((name) => caseInsensitive(name).source)
                .join("|") +
              ")>",
          ),
        ),
      ),
    // Ends at a blank.
    map_side: ($) =>
      seq(
        choice($.keycode, $._map_text, "<"),
        repeat(
          choice(
            alias($._immediate_keycode, $.keycode),
            $._immediate_map_text,
            token.immediate("<"),
          ),
        ),
      ),
    // Ends at a bar.
    _map_rhs: ($) => repeat1(choice($.keycode, $._map_rhs_text, "<")),
    // :h key-notation
    keycode: (_) => /<[^<>| \t\r\n]+>/,
    _immediate_keycode: (_) => token.immediate(/<[^<>| \t\r\n]+>/),
    // A backslash or CTRL-V escapes the next character.
    _map_text: (_) => /([^<| \t\r\n\\\x16]|\\.?|\x16.?)+/,
    _immediate_map_text: (_) =>
      token.immediate(prec(1, /([^<| \t\r\n\\\x16]|\\.?|\x16.?)+/)),
    // The same, running across blanks: fewer tokens for the right-hand side.
    // Directly after the left-hand side, the token above takes precedence.
    _map_rhs_text: (_) =>
      /([^<| \t\r\n\\\x16]|\\.?|\x16.?)+([ \t]+([^<| \t\r\n\\\x16]|\\.?|\x16.?)+)*/,

    // :h :menu
    menu_statement: ($) =>
      command(
        $,
        $._name_menu,
        seq(
          repeat($.map_argument),
          optional(field("priority", $.menu_priority)),
          optional(
            seq(field("path", $.map_side), optional(field("rhs", alias($._map_rhs, $.map_side)))),
          ),
        ),
      ),
    menu_priority: (_) => token(prec(1, /[0-9.]+/)),

    // :h :autocmd
    // The scanner tells a group from an event by the names of the events.
    autocmd_statement: ($) =>
      prec.right(command(
        $,
        $._name_autocmd,
        choice(
          field("group", alias($._au_group, $.augroup_name)),
          seq(
            optional(field("group", alias($._au_group, $.augroup_name))),
            $.au_event_list,
            optional(
              seq(
                field("pattern", $.au_pattern),
                repeat(alias($._au_option, $.au_option)),
                optional($._commands),
              ),
            ),
          ),
        ),
      )),
    au_event_list: ($) =>
      seq(
        alias($._au_event, $.au_event),
        repeat(seq(token.immediate(prec(1, ",")), alias($._au_event, $.au_event))),
      ),
    // Ends at a blank.
    au_pattern: (_) => /([^ \t\r\n\\]|\\.?)+/,

    // :h :command
    // The replacement text is not parsed: it is a command only after `<args>`
    // and the like are filled in.
    command_statement: ($) =>
      command(
        $,
        $._name_command,
        seq(
          repeat($.command_attribute),
          optional(
            seq(
              field("defined", alias(/[A-Z][a-zA-Z0-9]*/, $.command_name)),
              optional(
                field(
                  "replacement",
                  oneOrSeveral($, $._arg_line, $.arguments),
                ),
              ),
            ),
          ),
        ),
      ),
    // :h :command-attributes
    command_attribute: ($) =>
      seq(
        field("name", alias(/-[a-zA-Z]+/, $.attribute_name)),
        optional(
          seq(
            token.immediate("="),
            field("value", alias(token.immediate(/[^ \t\r\n]+/), $.value)),
          ),
        ),
      ),

    // Hidden rules, which keep the many forms of a command from multiplying these.
    _substitute_arguments: ($) =>
      choice(
        seq($._pattern_open, optional(pattern($)), optional($._substitution)),
        $._substitution, // `:s\/replacement/`
        flags($),
      ),
    _substitution: ($) =>
      seq(
        $._pattern_separator,
        optional(oneOrSeveral($, $._replacement, $.replacement)),
        optional(seq($._pattern_close, optional(flags($)))),
      ),

    // Arguments, patterns and ranges in more than one token, see `args()`.
    ...Object.fromEntries(
      [
        "_arg_bar_comment",
        "_arg_bar",
        "_arg_line",
        "_arg_user",
        "_pattern",
        "_replacement",
        "_range",
      ].map(
        (name) => ["_several" + name, ($) => seq($[name], repeat1($[name]))],
      ),
    ),

    // :h user-commands
    // Whether `|` and `"` belong to the arguments depends on how the command
    // was defined. They are taken to end the command, as for most commands,
    // unless quoted.
    user_command: ($) => command($, $._name_user, args($, $._arg_user)),

    // A lowercase word that is not a command.
    unknown_command: ($) => command($, $._name_unknown, args($, $._arg_line)),

    // A range without a command jumps to the line.
    range_statement: ($) => seq(optional($._modifiers), field("range", range($))),

    function_declaration: ($) =>
      seq(field("name", $._function_name), optional(field("parameters", $.parameters))),
    // A plain name, `dict.name` or `dict['name']`
    _function_name: ($) =>
      choice(
        $._identifier,
        alias($._function_field, $.field_expression),
        alias($._function_index, $.index_expression),
      ),
    _function_field: ($) =>
      seq(
        field("value", $._function_name),
        alias($._field_dot, "."),
        field("field", alias($._immediate_name, $.identifier)),
      ),
    _function_index: ($) =>
      seq(
        field("value", $._function_name),
        $._immediate_bracket,
        field("index", $._expression),
        "]",
      ),
    parameters: ($) =>
      seq(
        "(",
        optional(
          seq(
            commaSep1(choice($.identifier, $.default_parameter, $.spread)),
            optional(","),
          ),
        ),
        ")",
      ),
    default_parameter: ($) =>
      seq(field("name", $.identifier), "=", field("value", $._expression)),
    spread: (_) => "...",

    // :h expression-syntax

    _expressions: ($) => prec(PREC.LIST, repeat1(prec(PREC.LIST, $._expression))),

    // An expression is one of a few kinds, which is all that the rules below
    // tell apart. This rule is inlined: reducing every operand to it would cost
    // a third of the time it takes to parse an expression.
    _expression: ($) => choice($._dict_like, $._value),

    _value: ($) =>
      choice(
        $.integer_literal,
        $.float_literal,
        $.blob_literal,
        $.string_literal,
        alias($._continued_string, $.string_literal),
        $.interpolated_string,
        $.list,
        $.dictionary,
        $.literal_dictionary,
        $.lambda_expression,
        $.option,
        $.env_variable,
        $.register,
        $.unary_operation,
        $.binary_operation,
        $.ternary_expression,
      ),

    // Expressions that can be a Dictionary, and so can be followed by `.name`.
    // Also inlined, so that a plain identifier is used as it is.
    _dict_like: ($) => choice($.identifier, $._compound),

    _compound: ($) =>
      choice(
        alias($._curly_identifier, $.identifier),
        $.scoped_identifier,
        $.scope_dict,
        $.field_expression,
        $.index_expression,
        $.slice_expression,
        $.call_expression,
        $.method_expression,
        $.parenthesized_expression,
      ),

    ternary_expression: ($) =>
      prec.right(
        PREC.TERNARY,
        seq(
          field("condition", $._expression),
          "?",
          field("left", $._expression),
          ":",
          field("right", $._expression),
        ),
      ),

    binary_operation: ($) =>
      choice(
        prec.right(PREC.TERNARY, binary($, "??")),
        prec.left(PREC.OR, binary($, "||")),
        prec.left(PREC.AND, binary($, "&&")),
        // An appended `#` or `?` matches or ignores case.
        ...COMPARISONS.flatMap((op) => [op, op + "#", op + "?"]).map((op) =>
          prec.left(PREC.COMPARE, binary($, op)),
        ),
        ...["+", "-", ".", ".."].map((op) => prec.left(PREC.PLUS, binary($, op))),
        ...["*", "/", "%"].map((op) => prec.left(PREC.MULTI, binary($, op))),
      ),

    unary_operation: ($) =>
      choice(
        prec(
          PREC.UNARY,
          seq(field("operator", choice("!", "-", "+")), field("argument", $._expression)),
        ),
        // A sign belongs to a number before anything else: `-1->abs()`
        prec(
          PREC.NUMBER,
          seq(
            field("operator", choice("-", "+")),
            field("argument", choice($.integer_literal, $.float_literal)),
          ),
        ),
      ),

    // No blanks are allowed before the bracket: `:echo a [1]` shows two values.
    index_expression: ($) =>
      prec(
        PREC.POSTFIX,
        seq(
          field("value", $._expression),
          $._immediate_bracket,
          field("index", $._expression),
          "]",
        ),
      ),

    slice_expression: ($) =>
      prec(
        PREC.POSTFIX,
        seq(
          field("value", $._expression),
          $._immediate_bracket,
          optional(field("start", $._expression)),
          ":",
          optional(field("stop", $._expression)),
          "]",
        ),
      ),

    field_expression: ($) =>
      prec(
        PREC.POSTFIX,
        seq(
          field("value", $._dict_like),
          alias($._field_dot, "."),
          field("field", alias($._immediate_name, $.identifier)),
        ),
      ),

    call_expression: ($) =>
      prec(
        PREC.POSTFIX,
        choice(
          seq(field("function", $._dict_like), "(", optional(call_arguments($)), ")"),
          seq(
            field("function", $.lambda_expression),
            $._immediate_parenthesis,
            optional(call_arguments($)),
            ")",
          ),
          // :h v:lua-call
          seq(
            field("function", $._dict_like),
            alias($._immediate_string, $.string_literal),
          ),
        ),
      ),

    // :h method
    method_expression: ($) =>
      prec(
        PREC.POSTFIX,
        seq(
          field("value", $._expression),
          "->",
          field("function", choice($._identifier, $.lambda_expression)),
          $._immediate_parenthesis,
          optional(call_arguments($)),
          ")",
        ),
      ),

    parenthesized_expression: ($) => seq("(", $._expression, ")"),

    _immediate_bracket: (_) => token.immediate("["),
    _immediate_parenthesis: (_) => token.immediate("("),

    // :h expr-number
    integer_literal: (_) =>
      token(choice(/0[xX][0-9a-fA-F]+/, /0[bB][01]+/, /0[oO][0-7]+/, /[0-9]+/)),
    float_literal: (_) => /[0-9]+\.[0-9]+([eE][+-]?[0-9]+)?/,
    blob_literal: (_) => /0[zZ][0-9a-fA-F.]*/,

    // :h expr-string
    // A string is a single token from the scanner, unless it is split by a
    // line continuation.
    _continued_string: ($) =>
      seq($._string_open, repeat($._string_middle), $._string_close),

    // :h interpolated-string
    interpolated_string: ($) =>
      seq(
        $._interpolation_start,
        repeat(choice($._interpolation_content, $.interpolation)),
        $._interpolation_end,
      ),
    interpolation: ($) => seq("{", $._expression, "}"),

    // The last item of a list to unpack into (`:let [a, b; rest] = ...`) is
    // accepted everywhere.
    list: ($) =>
      seq(
        "[",
        optional(seq(commaSep1($._expression), optional(","))),
        optional(seq(";", field("rest", $._expression))),
        "]",
      ),

    dictionary: ($) =>
      seq("{", optional(seq(commaSep1($.dictionary_entry), optional(","))), "}"),
    dictionary_entry: ($) =>
      seq(field("key", $._expression), ":", field("value", $._expression)),

    // :h literal-Dict
    literal_dictionary: ($) =>
      seq(
        "#{",
        optional(seq(commaSep1(alias($._literal_entry, $.dictionary_entry)), optional(","))),
        "}",
      ),
    _literal_entry: ($) =>
      seq(field("key", $.literal_key), ":", field("value", $._expression)),
    literal_key: (_) => /[0-9a-zA-Z_-]+/,

    // :h lambda
    // The scanner looks ahead for the arrow to tell this from a dictionary.
    lambda_expression: ($) =>
      seq(
        alias($._lambda_open, "{"),
        optional(commaSep1(choice($.identifier, $.spread))),
        "->",
        $._expression,
        "}",
      ),

    // :h internal-variables, :h curly-braces-names
    // A plain name is a single token, so that the most common operand needs
    // no reduction at all.
    identifier: (_) => /[a-zA-Z_][a-zA-Z0-9_#]*/,
    _identifier: ($) =>
      choice($.identifier, alias($._curly_identifier, $.identifier), $.scoped_identifier),
    // A name with `{expr}` parts
    _curly_identifier: ($) =>
      seq(
        choice(
          seq(
            alias($.identifier, "name"),
            alias($._immediate_curly_braces_name, $.curly_braces_name),
          ),
          $.curly_braces_name,
        ),
        repeat(choice($._immediate_name, alias($._immediate_curly_braces_name, $.curly_braces_name))),
      ),
    scoped_identifier: ($) =>
      seq(
        $.scope,
        choice(
          alias($._immediate_name, $.identifier),
          alias($._immediate_curly_identifier, $.identifier),
        ),
      ),
    // A name with `{expr}` parts after a scope
    _immediate_curly_identifier: ($) =>
      seq(
        optional($._immediate_name),
        alias($._immediate_curly_braces_name, $.curly_braces_name),
        repeat(choice($._immediate_name, alias($._immediate_curly_braces_name, $.curly_braces_name))),
      ),
    curly_braces_name: ($) => seq("{", $._expression, "}"),
    _immediate_curly_braces_name: ($) => seq(token.immediate("{"), $._expression, "}"),
    _immediate_name: (_) => token.immediate(/[a-zA-Z0-9_#]+/),

    // A scope without a name is the Dictionary of its variables.
    scope_dict: ($) => $.scope,
    scope: (_) => token(choice(/[bwtglsav]:/, /<[sS][iI][dD]>/)),

    // :h expr-option, :h expr-env, :h expr-register
    option: (_) => /&([lg]:)?[a-zA-Z_][a-zA-Z0-9_]*/,
    env_variable: (_) => /\$[a-zA-Z0-9_]*/,
    register: (_) => /@["0-9a-zA-Z:.%#=*+~_\/@-]/,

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

function binary($, operator) {
  return seq(
    field("left", $._expression),
    field("operator", operator),
    field("right", $._expression),
  );
}

function call_arguments($) {
  return seq(commaSep1($._expression), optional(","));
}

// A word in any case.
function caseInsensitive(word) {
  return new RegExp(
    word.replace(/[a-z]/g, (letter) => `[${letter}${letter.toUpperCase()}]`),
  );
}

// The name of an argument with a value, including its `=`.
function key(name) {
  return new RegExp(caseInsensitive(name).source + "[ \\t]*=");
}

function commaSep1(rule) {
  return seq(rule, repeat(seq(",", rule)));
}

// The command that opens a block. Its name, like those of the commands that
// continue or close the block, is an anonymous node named after the command,
// however the command was abbreviated.
function keyword($, name_token, name) {
  return seq(
    optional($._modifiers),
    optional(field("range", range($))),
    alias(name_token, name),
  );
}

function command($, name_token, arguments_rule) {
  return seq(
    optional($._modifiers),
    optional(field("range", range($))),
    field("name", alias(name_token, $.command_name)),
    optional($.bang),
    optional(arguments_rule),
  );
}

// A node that is one token from the scanner, unless a line continuation
// splits it. The token itself is the node then, which saves a reduction.
function oneOrSeveral($, token, node) {
  return choice(alias(token, node), alias($["_several" + token.name], node));
}

function setOperator(...operators) {
  return field("operator", choice(...operators.map((op) => token.immediate(op))));
}

function args($, token) {
  return field("arguments", oneOrSeveral($, token, $.arguments));
}

// :h :s_flags, with the count
function flags($) {
  return oneOrSeveral($, $._arg_bar_comment, $.flags);
}

// :h :range
function range($) {
  return oneOrSeveral($, $._range, $.range);
}

function pattern($) {
  return oneOrSeveral($, $._pattern, $.pattern);
}
