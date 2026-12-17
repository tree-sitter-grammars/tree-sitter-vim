; Variables
(identifier) @variable

(scope) @module

(parameters
  (identifier) @variable.parameter)

(default_parameter
  name: (identifier) @variable.parameter)

(lambda_expression
  (identifier) @variable.parameter)

[
  (option)
  (env_variable)
  (register)
] @variable.builtin

; Functions
(function_declaration
  name: (identifier) @function)

(function_declaration
  name: (scoped_identifier
    (identifier) @function))

(function_declaration
  name: (field_expression
    field: (identifier) @function.method))

(call_expression
  function: (identifier) @function.call)

(call_expression
  function: (scoped_identifier
    (identifier) @function.call))

(call_expression
  function: (field_expression
    field: (identifier) @function.method.call))

(method_expression
  function: (identifier) @function.method.call)

(method_expression
  function: (scoped_identifier
    (identifier) @function.method.call))

(field_expression
  field: (identifier) @variable.member)

; Commands
(command
  name: (command_name) @keyword)

(let_statement
  name: (command_name) @keyword)

(command_modifier
  name: (command_name) @keyword.modifier)

(unknown_command
  name: (command_name) @keyword)

(user_command
  name: (command_name) @function.macro)

; Blocks
[
  "if"
  "elseif"
  "else"
  "endif"
] @keyword.conditional

[
  "while"
  "endwhile"
  "for"
  "endfor"
] @keyword.repeat

(for_loop
  "in" @keyword.repeat)

[
  "try"
  "catch"
  "finally"
  "endtry"
] @keyword.exception

[
  "function"
  "endfunction"
] @keyword.function

[
  "augroup"
  "END"
] @keyword

(augroup_name) @module

[
  "range"
  "abort"
  "dict"
  "closure"
] @keyword

(heredoc
  (parameter) @keyword)

[
  (marker_definition)
  (endmarker)
] @label

(bang) @punctuation.special

(range) @constant

(pattern) @string.regexp

; Literals
[
  (string_literal)
  (interpolated_string)
] @string

(heredoc
  (body) @string)

(integer_literal) @number

(float_literal) @number.float

(blob_literal) @number

(literal_key) @property

(spread) @punctuation.special

; Operators
(binary_operation
  operator: _ @operator)

(unary_operation
  operator: _ @operator)

(let_statement
  operator: _ @operator)

(ternary_expression
  [
    "?"
    ":"
  ] @keyword.conditional.ternary)

"->" @operator

; Punctuation
[
  "("
  ")"
  "["
  "]"
  "{"
  "}"
  "#{"
] @punctuation.bracket

(interpolation
  [
    "{"
    "}"
  ] @punctuation.special)

[
  ","
  ";"
  "|"
] @punctuation.delimiter

; Comments
[
  (comment)
  (line_continuation_comment)
] @comment

(shebang) @keyword.directive
