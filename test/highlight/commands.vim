silent! 1,5normal! gg
" <- @keyword.modifier
"     ^ @punctuation.special
"       ^^^ @constant
"          ^^^^^^ @keyword
"                ^ @punctuation.special

Plug 'a/b'
" <- @function.macro

g/pat/d | redraw " comment
" <- @keyword
" ^^^ @string.regexp
"     ^ @keyword
"       ^ @punctuation.delimiter
"         ^^^^^^ @keyword
"                ^^^^^^^^^ @comment
