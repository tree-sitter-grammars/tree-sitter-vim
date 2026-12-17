; For the indent module of nvim-treesitter.
[
  (function_definition)
  (if_statement)
  (for_loop)
  (while_loop)
  (try_statement)
  (augroup_statement)
] @indent

[
  "endfunction"
  "endif"
  "endfor"
  "endwhile"
  "endtry"
  "elseif"
  "else"
  "catch"
  "finally"
] @outdent

; `:augroup END`, as opposed to the `:augroup` that opens the block
(augroup_statement
  "augroup" @outdent
  .
  "END")

; Continuation lines keep their indentation.
[
  (dictionary)
  (literal_dictionary)
  (list)
  (call_expression)
] @indent @opaque

; So does text that is not Vim script.
[
  (heredoc)
  (vim9_definition)
] @opaque
