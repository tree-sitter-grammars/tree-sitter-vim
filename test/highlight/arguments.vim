hi! def link Foo Bar
" <- @keyword
" ^ @punctuation.special
"   ^^^ @keyword
"       ^^^^ @keyword
"            ^^^ @type
"                ^^^ @type

hi Foo guifg=#ff0000 gui=NONE
"  ^^^ @type
"      ^^^^^ @property
"            ^^^^^^^ @constant
"                    ^^^ @property

setlocal nowrap ts=8 path+=a
" <- @keyword
"        ^^^^^^ @variable.builtin
"               ^^ @variable.builtin
"                 ^ @operator
"                  ^ @string
"                        ^^ @operator
