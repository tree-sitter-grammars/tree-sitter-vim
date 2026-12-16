; Commands
(command
  name: (command_name) @keyword)

(command_modifier
  name: (command_name) @keyword.modifier)

(unknown_command
  name: (command_name) @keyword)

(user_command
  name: (command_name) @function.macro)

(bang) @punctuation.special

"|" @punctuation.delimiter

(range) @constant

(pattern) @string.regexp

; Comments
[
  (comment)
  (line_continuation_comment)
] @comment

(shebang) @keyword.directive
