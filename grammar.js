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
    $._name_let,
    $._name_for,
    $._name_function,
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
    // Expressions
    $._string,
    $._string_open,
    $._string_middle,
    $._string_close,
    $._immediate_string,
    $._interpolation_start,
    $._interpolation_content,
    $._interpolation_end,
    $._lambda_open,
    $._field_dot,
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
        $.let_statement,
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
        command($, $._name_expr, $._expression),
        command($, $._name_expr_list, $._expressions),
        // :h :for
        command(
          $,
          $._name_for,
          seq(
            field("variable", $._expression),
            "in",
            field("iterable", $._expression),
          ),
        ),
        // :h :function
        command(
          $,
          $._name_function,
          seq($.function_declaration, repeat(choice("range", "abort", "dict", "closure"))),
        ),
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

    function_declaration: ($) =>
      seq(
        field("name", choice($._identifier, alias($._function_field, $.field_expression))),
        optional(field("parameters", $.parameters)),
      ),
    // `dict.name` as the name of a function
    _function_field: ($) =>
      seq(
        field("value", choice($._identifier, alias($._function_field, $.field_expression))),
        $._field_dot,
        field("field", alias($._immediate_name, $.identifier)),
      ),
    parameters: ($) =>
      seq(
        "(",
        optional(
          seq(
            commaSep1(choice(alias($._name, $.identifier), $.default_parameter, $.spread)),
            optional(","),
          ),
        ),
        ")",
      ),
    default_parameter: ($) =>
      seq(field("name", alias($._name, $.identifier)), "=", field("value", $._expression)),
    spread: (_) => "...",

    // :h expression-syntax

    _expressions: ($) => prec(PREC.LIST, repeat1(prec(PREC.LIST, $._expression))),

    _expression: ($) =>
      choice(
        $._dict_like,
        $.integer_literal,
        $.float_literal,
        $.blob_literal,
        $.string_literal,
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
    _dict_like: ($) =>
      choice(
        $._identifier,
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
          $._field_dot,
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
    // A string is more than one token only if split by a line continuation.
    string_literal: ($) =>
      choice($._string, seq($._string_open, repeat($._string_middle), $._string_close)),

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
        $._lambda_open,
        optional(commaSep1(choice(alias($._name, $.identifier), $.spread))),
        "->",
        $._expression,
        "}",
      ),

    // :h internal-variables, :h curly-braces-names
    _identifier: ($) => choice($.identifier, $.scoped_identifier),
    identifier: ($) =>
      seq(
        choice($._name, $.curly_braces_name),
        repeat(choice($._immediate_name, alias($._immediate_curly_braces_name, $.curly_braces_name))),
      ),
    scoped_identifier: ($) =>
      seq($.scope, alias($._immediate_identifier, $.identifier)),
    _immediate_identifier: ($) =>
      repeat1(choice($._immediate_name, alias($._immediate_curly_braces_name, $.curly_braces_name))),
    curly_braces_name: ($) => seq("{", $._expression, "}"),
    _immediate_curly_braces_name: ($) => seq(token.immediate("{"), $._expression, "}"),
    _name: (_) => /[a-zA-Z_][a-zA-Z0-9_#]*/,
    _immediate_name: (_) => token.immediate(/[a-zA-Z0-9_#]+/),

    // A scope without a name is the Dictionary of its variables.
    scope_dict: ($) => $.scope,
    scope: (_) => choice(/[bwtglsav]:/, "<SID>"),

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

function commaSep1(rule) {
  return seq(rule, repeat(seq(",", rule)));
}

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
