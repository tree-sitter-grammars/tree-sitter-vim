// External scanner for Vimscript.
//
// Vimscript is lexed per command: whether `|` ends a command, whether `"`
// starts a comment and what the arguments look like are all properties of the
// command (see `do_one_cmd()` and `separate_nextcmd()` in Neovim's
// ex_docmd.c). The scanner therefore resolves the command name against the
// table generated from Neovim's sources (commands.h), emits a token for the
// command's argument class, and then lexes the arguments by that class's rules.
//
// Invariants:
//  - no token spans a line break (line continuations are extras in the grammar)
//  - no zero-width tokens
//  - `deserialize` with an empty buffer resets all state
//  - only ASCII classification; input is never copied unbounded

#include "tree_sitter/alloc.h"
#include "tree_sitter/parser.h"

#include <string.h>

#include "commands.h"

enum TokenType {
  COMMENT,
  SHEBANG,
  RANGE,
  BANG,
  // One command name token per argument class, in `CommandClass` order.
  NAME_BASE,
  NAME_END = NAME_BASE + CLASS_UNKNOWN,
  ARG_BAR_COMMENT,
  ARG_BAR,
  ARG_LINE,
  ARG_EXPR,
  ARG_EXPR_LIST,
  ARG_SUBSTITUTE,
  ARG_USER,
  PATTERN_OPEN,
  PATTERN,
  PATTERN_CLOSE,
  FILTER_PATTERN,
  VIM9_DEFINITION,
  HEREDOC_OPEN,
  HEREDOC_PARAMETER,
  HEREDOC_MARKER,
  BLOCK_NEWLINE,
  HEREDOC_BODY,
  HEREDOC_END,
  KEYMAP_BODY,
  ERROR_SENTINEL,
};

// Longer heredoc markers are compared by their first characters and length.
#define MARKER_MAX 32

enum SubstituteStage {
  SUB_START,
  SUB_PATTERN,
  SUB_REPLACEMENT,
  SUB_FLAGS,
};

typedef struct {
  uint8_t flags;         // CMD_FLAG_* of the current command
  bool pending_bang;     // the command name was just lexed and accepts `!`
  bool arg_started;      // an argument fragment was already lexed
  uint8_t quote;         // open string delimiter in expression arguments
  bool prev_operand;     // last expression token was an operand
  uint8_t sub_stage;     // progress through `:s` arguments
  bool shell;            // arguments are a shell command
  bool force_string;     // the next `"` starts a string continued on the next line
  uint32_t delimiter;    // current pattern delimiter
  bool trim;             // the heredoc end marker may be indented
  uint8_t marker_len;    // 0: not in a heredoc
  uint32_t marker[MARKER_MAX];
} Scanner;

#define STATE_SIZE 14

static inline void reset(Scanner *s) { memset(s, 0, sizeof(*s)); }

void *tree_sitter_vim_external_scanner_create(void) { return ts_calloc(1, sizeof(Scanner)); }

void tree_sitter_vim_external_scanner_destroy(void *payload) { ts_free(payload); }

unsigned tree_sitter_vim_external_scanner_serialize(void *payload, char *buffer) {
  const Scanner *s = (const Scanner *)payload;
  buffer[0] = (char)s->flags;
  buffer[1] = (char)s->pending_bang;
  buffer[2] = (char)s->arg_started;
  buffer[3] = (char)s->quote;
  buffer[4] = (char)s->prev_operand;
  buffer[5] = (char)s->sub_stage;
  buffer[6] = (char)s->shell;
  buffer[7] = (char)s->force_string;
  memcpy(buffer + 8, &s->delimiter, sizeof(uint32_t));
  buffer[12] = (char)s->trim;
  buffer[13] = (char)s->marker_len;
  unsigned stored = s->marker_len < MARKER_MAX ? s->marker_len : MARKER_MAX;
  memcpy(buffer + STATE_SIZE, s->marker, stored * sizeof(uint32_t));
  return STATE_SIZE + stored * (unsigned)sizeof(uint32_t);
}

void tree_sitter_vim_external_scanner_deserialize(void *payload, const char *buffer,
                                                  unsigned length) {
  Scanner *s = (Scanner *)payload;
  reset(s);
  if (length < STATE_SIZE) {
    return;
  }
  s->flags = (uint8_t)buffer[0];
  s->pending_bang = buffer[1] != 0;
  s->arg_started = buffer[2] != 0;
  s->quote = (uint8_t)buffer[3];
  s->prev_operand = buffer[4] != 0;
  s->sub_stage = (uint8_t)buffer[5];
  s->shell = buffer[6] != 0;
  s->force_string = buffer[7] != 0;
  memcpy(&s->delimiter, buffer + 8, sizeof(uint32_t));
  s->trim = buffer[12] != 0;
  s->marker_len = (uint8_t)buffer[13];
  unsigned stored = s->marker_len < MARKER_MAX ? s->marker_len : MARKER_MAX;
  if (length != STATE_SIZE + stored * sizeof(uint32_t)) {
    reset(s);
    return;
  }
  memcpy(s->marker, buffer + STATE_SIZE, stored * sizeof(uint32_t));
}

// Character classes (ASCII only, like Vim's command parser)

static inline bool is_lower(int32_t c) { return c >= 'a' && c <= 'z'; }
static inline bool is_upper(int32_t c) { return c >= 'A' && c <= 'Z'; }
static inline bool is_alpha(int32_t c) { return is_lower(c) || is_upper(c); }
static inline bool is_digit(int32_t c) { return c >= '0' && c <= '9'; }
static inline bool is_alnum(int32_t c) { return is_alpha(c) || is_digit(c); }
static inline bool is_blank(int32_t c) { return c == ' ' || c == '\t' || c == '\r'; }

static inline bool at_eol(TSLexer *lexer) {
  return lexer->lookahead == '\n' || lexer->eof(lexer);
}

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip_blanks(TSLexer *lexer) {
  while (is_blank(lexer->lookahead)) {
    lexer->advance(lexer, true);
  }
}

// Consumes the rest of the line; a trailing carriage return is left out.
static void consume_line(TSLexer *lexer) {
  while (!at_eol(lexer)) {
    bool cr = lexer->lookahead == '\r';
    advance(lexer);
    if (!cr) {
      lexer->mark_end(lexer);
    }
  }
}

// Consumes a backslash and the character it escapes.
static inline void consume_escape(TSLexer *lexer) {
  advance(lexer);
  if (!at_eol(lexer)) {
    advance(lexer);
  }
}

// Consumes up to and including the next unescaped `delimiter` on this line.
static void consume_delimited(TSLexer *lexer, int32_t delimiter) {
  while (!at_eol(lexer)) {
    if (lexer->lookahead == '\\') {
      consume_escape(lexer);
    } else if (lexer->lookahead == delimiter) {
      advance(lexer);
      return;
    } else {
      advance(lexer);
    }
  }
}

// Consumes a `[...]` collection in a pattern, in which the pattern delimiter
// has no special meaning. Without a closing bracket this consumes the line.
static void consume_collection(TSLexer *lexer) {
  advance(lexer);
  if (lexer->lookahead == '^') {
    advance(lexer);
  }
  if (lexer->lookahead == ']') {
    advance(lexer);
  }
  consume_delimited(lexer, ']');
}

// Consumes a pattern up to and including its closing delimiter.
static void consume_pattern(TSLexer *lexer, int32_t delimiter) {
  while (!at_eol(lexer)) {
    if (lexer->lookahead == '\\') {
      consume_escape(lexer);
    } else if (lexer->lookahead == '[') {
      consume_collection(lexer);
    } else if (lexer->lookahead == delimiter) {
      advance(lexer);
      return;
    } else {
      advance(lexer);
    }
  }
}

// Ranges, see `skip_range()`.

static bool scan_range(TSLexer *lexer) {
  bool found = false;
  for (;;) {
    int32_t c = lexer->lookahead;
    if (c == ' ' || c == '\t') {
      advance(lexer);
      continue;
    }
    if (is_digit(c) || c == '.' || c == '$' || c == '%' || c == '-' || c == '+' || c == ',' ||
        c == ';') {
      advance(lexer);
    } else if (c == '\'') {
      advance(lexer);
      if (!at_eol(lexer)) {
        advance(lexer);
      }
    } else if (c == '/' || c == '?') {
      advance(lexer);
      consume_pattern(lexer, c);
    } else if (c == '\\') {
      advance(lexer);
      c = lexer->lookahead;
      if (c != '/' && c != '?' && c != '&') {
        return found;
      }
      advance(lexer);
    } else {
      break;
    }
    lexer->mark_end(lexer);
    found = true;
  }
  if (lexer->lookahead == '*') {
    advance(lexer);
    lexer->mark_end(lexer);
    found = true;
  }
  return found;
}

// Command names, see `find_ex_command()`.

#define WORD_MAX 32

static const VimCommand *find_modifier(const char *word, unsigned len) {
  for (unsigned i = 0; i < VIM_MODIFIER_COUNT; i++) {
    const VimCommand *mod = &vim_modifiers[i];
    if (len >= mod->minlen && len <= mod->len && memcmp(word, mod->name, len) == 0) {
      return mod;
    }
  }
  return NULL;
}

static const VimCommand *find_command(const char *word, unsigned len) {
  unsigned start = is_lower(word[0]) ? vim_command_index[word[0] - 'a'] : VIM_COMMAND_FIRST_OTHER;
  for (unsigned i = start; i < VIM_COMMAND_COUNT; i++) {
    const VimCommand *cmd = &vim_commands[i];
    if (cmd->name[0] != word[0]) {
      if (is_lower(word[0])) {
        break;
      }
      continue;
    }
    if (len <= cmd->len && memcmp(word, cmd->name, len) == 0) {
      return cmd;
    }
  }
  return NULL;
}

// `:k` and `:s` may be followed directly by their argument, see `one_letter_cmd()`.
static bool is_one_letter_command(const char *w) {
  if (w[0] == 'k') {
    return w[1] != 'e' || w[2] != 'e';
  }
  if (w[0] == 's') {
    return (w[1] == 'c' &&
            (w[2] == 0 || (w[2] != 's' && w[2] != 'r' && (w[3] == 0 || (w[3] != 'i' && w[4] != 'p'))))) ||
           w[1] == 'g' || (w[1] == 'i' && w[2] != 'm' && w[2] != 'l' && w[2] != 'g') || w[1] == 'I' ||
           (w[1] == 'r' && w[2] != 'e');
  }
  return false;
}

// `:dl`, `:delp` etc. are `:delete` with a print flag.
static bool is_delete_with_flag(const char *w, unsigned len) {
  static const char delete[] = "delete";
  if (len < 2 || len > 7 || (w[len - 1] != 'l' && w[len - 1] != 'p')) {
    return false;
  }
  unsigned i = 0;
  while (i < len && i < 6 && w[i] == delete[i]) {
    i++;
  }
  return i == len - 1;
}

static void begin_command(Scanner *s, uint8_t flags) {
  reset(s);
  s->flags = flags;
  s->pending_bang = (flags & CMD_FLAG_BANG) != 0;
}

// Consumes a Vim9 `:def` function up to and including its `:enddef`.
static void consume_vim9_definition(TSLexer *lexer) {
  unsigned depth = 1;
  for (;;) {
    consume_line(lexer);
    if (lexer->eof(lexer)) {
      return;
    }
    advance(lexer);  // newline
    while (is_blank(lexer->lookahead)) {
      advance(lexer);
    }
    char word[8] = {0};
    unsigned len = 0;
    while (is_alpha(lexer->lookahead)) {
      if (len < sizeof(word) - 1) {
        word[len] = (char)lexer->lookahead;
      }
      len++;
      advance(lexer);
    }
    if (len == 6 && memcmp(word, "enddef", 6) == 0) {
      if (--depth == 0) {
        lexer->mark_end(lexer);
        return;
      }
    } else if (len == 3 && memcmp(word, "def", 3) == 0) {
      depth++;
    }
  }
}

static bool scan_command_name(Scanner *s, TSLexer *lexer, const bool *valid) {
  int32_t c = lexer->lookahead;

  if (!is_alpha(c)) {
    if (c <= 0 || c > 0x7f || strchr("@!=><&~#", (int)c) == NULL) {
      return false;
    }
    advance(lexer);
    if (c == '#' && lexer->lookahead == '!' && valid[SHEBANG]) {
      consume_line(lexer);
      lexer->result_symbol = SHEBANG;
      return true;
    }
    lexer->mark_end(lexer);
    char name[2] = {(char)c, 0};
    const VimCommand *cmd = find_command(name, 1);
    if (cmd == NULL || !valid[NAME_BASE + cmd->cls]) {
      return false;
    }
    begin_command(s, cmd->flags & (uint8_t)~CMD_FLAG_BANG);
    if (cmd->cls == CLASS_SUBSTITUTE) {
      s->sub_stage = SUB_FLAGS;  // `:&&`, `:~&`: no pattern
    }
    lexer->result_symbol = (TSSymbol)(NAME_BASE + cmd->cls);
    return true;
  }

  // Zero-padded so the quirk checks can look past the end of the word.
  char word[WORD_MAX + 8] = {0};
  unsigned len = 0;
  while (is_alpha(lexer->lookahead) ||
         (len >= 2 && word[0] == 'p' && word[1] == 'y' && is_digit(lexer->lookahead))) {
    if (c == 'd') {
      lexer->mark_end(lexer);  // trails by one character, for `:dl`
    }
    if (len < WORD_MAX) {
      word[len] = (char)lexer->lookahead;
    }
    len++;
    advance(lexer);
    if (len == 1 && (c == 'k' || c == 's')) {
      lexer->mark_end(lexer);  // for one-letter commands
    }
  }

  uint8_t cls = CLASS_UNKNOWN;
  uint8_t flags = 0;

  if (is_upper(c)) {
    const VimCommand *cmd = len <= WORD_MAX ? find_command(word, len) : NULL;
    if (cmd != NULL && !is_alnum(lexer->lookahead)) {
      cls = cmd->cls;
      flags = cmd->flags;
    } else {
      while (is_alnum(lexer->lookahead)) {
        advance(lexer);
      }
      cls = CLASS_USER;
      flags = CMD_FLAG_BANG;
    }
    lexer->mark_end(lexer);
  } else if (len > WORD_MAX) {
    lexer->mark_end(lexer);
  } else {
    const VimCommand *cmd = find_modifier(word, len);
    if (cmd != NULL) {
      lexer->mark_end(lexer);
    } else if (len == 3 && memcmp(word, "def", 3) == 0 && valid[VIM9_DEFINITION]) {
      // Not a command in Neovim: Vim9 functions are kept as one opaque node.
      lexer->mark_end(lexer);
      consume_vim9_definition(lexer);
      reset(s);
      lexer->result_symbol = VIM9_DEFINITION;
      return true;
    } else if (is_one_letter_command(word)) {
      cmd = find_command(word, 1);  // token ends after the first letter
    } else if (c == 'd' && is_delete_with_flag(word, len)) {
      cmd = find_command(word, len - 1);  // token ends before the flag
    } else {
      lexer->mark_end(lexer);
      cmd = find_command(word, len);
    }
    if (cmd != NULL) {
      cls = cmd->cls;
      flags = cmd->flags;
    }
  }

  if (!valid[NAME_BASE + cls]) {
    return false;
  }
  begin_command(s, flags);
  s->trim = cls == CLASS_TEXT;  // the closing dot may be indented
  lexer->result_symbol = (TSSymbol)(NAME_BASE + cls);
  return true;
}

// Raw arguments, see `separate_nextcmd()`.
// The caller guarantees that the lookahead is part of the arguments.
static void scan_raw(Scanner *s, TSLexer *lexer, bool bar, bool comment) {
  int32_t prev = 0;

  if (s->shell) {
    bar = comment = false;
  }
  if (!s->arg_started) {
    if ((s->flags & CMD_FLAG_SHELL) && lexer->lookahead == '!') {
      s->shell = true;  // `:r !cmd`, `:w !cmd`
      bar = comment = false;
    } else if (s->flags & CMD_FLAG_REGISTER) {
      // `:@"` and `:redir @">`: the quote is a register name.
      if (lexer->lookahead == '@') {
        advance(lexer);
      }
      if (lexer->lookahead == '"') {
        advance(lexer);
      }
      lexer->mark_end(lexer);
    } else if ((s->flags & CMD_FLAG_GREP_PATTERN) && !is_alnum(lexer->lookahead) &&
               lexer->lookahead != '_') {
      int32_t delimiter = lexer->lookahead;
      advance(lexer);
      consume_delimited(lexer, delimiter);
      lexer->mark_end(lexer);
    }
  }

  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == 0x16) {  // CTRL-V quotes the next character
      consume_escape(lexer);
      lexer->mark_end(lexer);
      prev = 0;
      continue;
    }
    if (c == '`' && (s->flags & CMD_FLAG_XFILE)) {
      advance(lexer);
      if (lexer->lookahead == '=') {
        consume_delimited(lexer, '`');
      }
      lexer->mark_end(lexer);
      prev = 0;
      continue;
    }
    if (prev != '\\' && ((c == '|' && bar) || (c == '"' && comment))) {
      break;
    }
    advance(lexer);
    if (!is_blank(c)) {
      lexer->mark_end(lexer);
    }
    prev = c;
  }
}

// Whether the line after the current one continues it. Only call this at the
// end of a line, after the end of the token has been marked.
static bool next_line_continues(TSLexer *lexer) {
  if (lexer->eof(lexer)) {
    return false;
  }
  advance(lexer);
  while (is_blank(lexer->lookahead)) {
    advance(lexer);
  }
  return lexer->lookahead == '\\';
}

// Skips a string up to its closing quote or the end of the line.
static void consume_string(TSLexer *lexer, int32_t quote) {
  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == '\\' && quote == '"') {
      consume_escape(lexer);
      continue;
    }
    advance(lexer);
    if (c == quote) {
      if (quote == '\'' && lexer->lookahead == '\'') {
        advance(lexer);
      } else {
        return;
      }
    }
  }
}

// Skips an interpolated string (`$"..."`, `$'...'`), whose `{expr}` parts can
// contain quotes themselves.
static void consume_interpolated_string(TSLexer *lexer, int32_t quote) {
  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == '\\' && quote == '"') {
      consume_escape(lexer);
      continue;
    }
    advance(lexer);
    if (c == quote) {
      if (quote == '\'' && lexer->lookahead == '\'') {
        advance(lexer);
      } else {
        return;
      }
    } else if (c == '{') {
      if (lexer->lookahead == '{') {
        advance(lexer);
        continue;
      }
      for (unsigned depth = 1; depth > 0 && !at_eol(lexer);) {
        c = lexer->lookahead;
        advance(lexer);
        if (c == '{') {
          depth++;
        } else if (c == '}') {
          depth--;
        } else if (c == '\'' || c == '"') {
          consume_string(lexer, c);
        }
      }
    }
  }
}

static bool is_operator_word(const char *word, unsigned len) {
  return (len == 2 && (memcmp(word, "in", 2) == 0 || memcmp(word, "is", 2) == 0)) ||
         (len == 5 && memcmp(word, "isnot", 5) == 0);
}

// Expression arguments. This only finds where they end: at an unquoted `|`
// (but not `||`) or, for commands taking a single expression, at a `"` that
// follows an operand.
typedef enum {
  EXPR_NONE,        // nothing found; the lookahead may have moved
  EXPR_FOUND,
  EXPR_IS_COMMENT,  // an unterminated `"`: the token is marked as the whole comment
} ExpressionResult;

static ExpressionResult scan_expression(Scanner *s, TSLexer *lexer, bool list) {
  bool found = false;

  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;

    if (s->quote == '\'' || (s->quote == 0 && c == '\'')) {
      if (s->quote == 0) {
        advance(lexer);
      }
      s->quote = '\'';
      while (!at_eol(lexer)) {
        c = lexer->lookahead;
        advance(lexer);
        if (c == '\'') {
          if (lexer->lookahead == '\'') {
            advance(lexer);
          } else {
            s->quote = 0;
            break;
          }
        }
      }
    } else if (s->quote == '"' || c == '"') {
      bool was_open = s->quote != 0 || s->force_string;
      if (s->quote == 0) {
        if (!list && s->prev_operand && !s->force_string) {
          return found ? EXPR_FOUND : EXPR_NONE;  // comment
        }
        advance(lexer);
      }
      s->force_string = false;
      s->quote = '"';
      while (!at_eol(lexer)) {
        if (lexer->lookahead == '\\') {
          consume_escape(lexer);
        } else if (lexer->lookahead == '"') {
          advance(lexer);
          s->quote = 0;
          break;
        } else {
          advance(lexer);
        }
      }
      if (s->quote != 0 && !list && !was_open) {
        // No closing quote: a comment, unless the next line continues it.
        if (found) {
          // The token ends before the quote; lex the string on the next call.
          s->quote = 0;
          s->force_string = next_line_continues(lexer);
          return EXPR_FOUND;
        }
        lexer->mark_end(lexer);
        if (!next_line_continues(lexer)) {
          s->quote = 0;
          return EXPR_IS_COMMENT;
        }
        s->prev_operand = true;
        return EXPR_FOUND;
      }
    } else if (c == '|') {
      advance(lexer);
      if (lexer->lookahead != '|') {
        return found ? EXPR_FOUND : EXPR_NONE;  // next command
      }
      advance(lexer);
      s->prev_operand = false;
      lexer->mark_end(lexer);
      found = true;
      continue;
    } else if (is_blank(c)) {
      advance(lexer);
      continue;
    } else if (c == '@') {
      advance(lexer);
      if (!at_eol(lexer) && !is_blank(lexer->lookahead)) {
        advance(lexer);  // register name, possibly `"`
      }
    } else if (c == '=' && (s->flags & CMD_FLAG_HEREDOC)) {
      advance(lexer);
      if (lexer->lookahead == '<') {
        advance(lexer);
        if (lexer->lookahead == '<') {
          return found ? EXPR_FOUND : EXPR_NONE;  // `=<<`: the token ends before it
        }
      }
      s->prev_operand = false;
      lexer->mark_end(lexer);
      found = true;
      continue;
    } else if (c == '$') {
      advance(lexer);
      c = lexer->lookahead;
      if (c == '"' || c == '\'') {
        advance(lexer);
        consume_interpolated_string(lexer, c);
      }
    } else if (is_alpha(c) || c == '_') {
      char word[8] = {0};
      unsigned len = 0;
      while (is_alnum(lexer->lookahead) || lexer->lookahead == '_') {
        if (len < sizeof(word) - 1) {
          word[len] = (char)lexer->lookahead;
        }
        len++;
        advance(lexer);
      }
      s->prev_operand = !is_operator_word(word, len);
      lexer->mark_end(lexer);
      found = true;
      continue;
    } else {
      advance(lexer);
      s->prev_operand = is_digit(c) || c == ')' || c == ']' || c == '}';
      lexer->mark_end(lexer);
      found = true;
      continue;
    }
    s->prev_operand = true;
    lexer->mark_end(lexer);
    found = true;
  }
  return found ? EXPR_FOUND : EXPR_NONE;
}

// Arguments of a user command: up to a `|` or `"` that is not in a string.
// A `"` at the start of a word without a closing quote on the line starts a
// comment.
static ExpressionResult scan_user_arguments(TSLexer *lexer) {
  bool found = false;
  int32_t prev = 0;

  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == '|' && prev != '\\') {
      break;
    }
    if (is_blank(c)) {
      advance(lexer);
      prev = c;
      continue;
    }
    if (c == '\'') {
      advance(lexer);
      consume_string(lexer, c);
    } else if (c == '"' && prev != '\\') {
      advance(lexer);
      bool closed = false;
      while (!at_eol(lexer) && !closed) {
        if (lexer->lookahead == '\\') {
          consume_escape(lexer);
        } else {
          closed = lexer->lookahead == '"';
          advance(lexer);
        }
      }
      if (!closed && (prev == 0 || is_blank(prev))) {
        if (found) {
          return EXPR_FOUND;  // the token ends before the comment
        }
        lexer->mark_end(lexer);
        return EXPR_IS_COMMENT;
      }
    } else {
      advance(lexer);
    }
    prev = c;
    lexer->mark_end(lexer);
    found = true;
  }
  return found ? EXPR_FOUND : EXPR_NONE;
}

// `:s{delim}pattern{delim}replacement{delim}flags`
// The caller guarantees that the lookahead is part of the arguments.
static void scan_substitute(Scanner *s, TSLexer *lexer) {
  if (s->sub_stage == SUB_START) {
    int32_t c = lexer->lookahead;
    if (is_alnum(c) || c == '\\' || c == '"' || c == '|') {
      s->sub_stage = SUB_FLAGS;  // `:s g 3`
    } else {
      s->delimiter = (uint32_t)c;
      s->sub_stage = SUB_PATTERN;
      advance(lexer);
      lexer->mark_end(lexer);
    }
  }
  while (s->sub_stage == SUB_PATTERN || s->sub_stage == SUB_REPLACEMENT) {
    if (at_eol(lexer)) {
      return;
    }
    int32_t c = lexer->lookahead;
    if (c == '\\') {
      consume_escape(lexer);
    } else if ((uint32_t)c == s->delimiter) {
      advance(lexer);
      s->sub_stage++;
    } else if (c == '[' && s->sub_stage == SUB_PATTERN) {
      consume_collection(lexer);
    } else {
      advance(lexer);
    }
    if (!is_blank(c)) {
      lexer->mark_end(lexer);
    }
  }
  scan_raw(s, lexer, true, true);
}

// The body of a delimited pattern, up to the delimiter or the end of the line.
static bool scan_pattern(Scanner *s, TSLexer *lexer) {
  bool found = false;
  bool in_collection = false;
  bool marked = false;  // saw the delimiter inside a possibly unterminated `[`

  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == '\\') {
      consume_escape(lexer);
    } else if (in_collection) {
      if (c == ']') {
        in_collection = false;
        marked = false;
      } else if ((uint32_t)c == s->delimiter && !marked) {
        lexer->mark_end(lexer);
        marked = true;
      }
      advance(lexer);
    } else if ((uint32_t)c == s->delimiter) {
      break;
    } else if (c == '[') {
      in_collection = true;
      advance(lexer);
      if (lexer->lookahead == '^') {
        advance(lexer);
      }
      if (lexer->lookahead == ']') {
        advance(lexer);
      }
    } else {
      advance(lexer);
    }
    found = true;
  }
  if (!marked) {
    lexer->mark_end(lexer);
  }
  return found;
}

// Heredocs, see `heredoc_get()`.

// Consumes the end marker if the rest of the line is exactly that.
static bool consume_end_marker(const Scanner *s, TSLexer *lexer) {
  unsigned stored = s->marker_len < MARKER_MAX ? s->marker_len : MARKER_MAX;
  unsigned len = 0;
  while (!at_eol(lexer) && !is_blank(lexer->lookahead)) {
    if (len < stored && (uint32_t)lexer->lookahead != s->marker[len]) {
      return false;
    }
    len++;
    advance(lexer);
  }
  if (len != s->marker_len) {
    return false;
  }
  lexer->mark_end(lexer);
  while (is_blank(lexer->lookahead)) {
    advance(lexer);
  }
  return at_eol(lexer);
}

typedef enum {
  HEREDOC_NONE,
  HEREDOC_FOUND_BODY,
  HEREDOC_FOUND_END,  // no body: the token is the end marker
} HeredocResult;

// All lines up to the one with the end marker.
static HeredocResult scan_heredoc_body(const Scanner *s, TSLexer *lexer) {
  bool found = false;
  for (;;) {
    lexer->mark_end(lexer);
    if (lexer->eof(lexer)) {
      return found ? HEREDOC_FOUND_BODY : HEREDOC_NONE;
    }
    if (s->trim) {
      while (is_blank(lexer->lookahead)) {
        advance(lexer);
      }
    }
    // Checking for the end marker moves the end of the token; put it back.
    bool is_end = false;
    {
      unsigned stored = s->marker_len < MARKER_MAX ? s->marker_len : MARKER_MAX;
      unsigned len = 0;
      bool matches = true;
      while (!at_eol(lexer) && !is_blank(lexer->lookahead)) {
        if (len < stored && (uint32_t)lexer->lookahead != s->marker[len]) {
          matches = false;
          break;
        }
        len++;
        advance(lexer);
      }
      if (matches && len == s->marker_len) {
        if (!found) {
          lexer->mark_end(lexer);  // moved again below if this is not the end
        }
        while (is_blank(lexer->lookahead)) {
          advance(lexer);
        }
        is_end = at_eol(lexer);
      }
    }
    if (is_end) {
      return found ? HEREDOC_FOUND_BODY : HEREDOC_FOUND_END;
    }
    while (!at_eol(lexer)) {
      advance(lexer);
    }
    if (!lexer->eof(lexer)) {
      advance(lexer);
    }
    found = true;
  }
}

static bool is_pattern_delimiter(int32_t c) {
  return c != 0 && !is_alnum(c) && !is_blank(c) && c != '\n' && c != '\\' && c != '"' && c != '|';
}

bool tree_sitter_vim_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid) {
  Scanner *s = (Scanner *)payload;

  if (valid[ERROR_SENTINEL]) {
    return false;
  }

  if (valid[BANG] && s->pending_bang && lexer->lookahead == '!') {
    advance(lexer);
    s->pending_bang = false;
    if (s->flags & CMD_FLAG_SHELL_BANG) {
      s->shell = true;  // `:r!cmd`
    }
    lexer->result_symbol = BANG;
    return true;
  }
  s->pending_bang = false;

  // Pattern bodies start right after the delimiter, blanks included.
  if (valid[PATTERN] || valid[PATTERN_CLOSE]) {
    if (at_eol(lexer)) {
      return false;
    }
    if ((uint32_t)lexer->lookahead == s->delimiter) {
      if (!valid[PATTERN_CLOSE]) {
        return false;
      }
      advance(lexer);
      lexer->result_symbol = PATTERN_CLOSE;
      return true;
    }
    if (valid[PATTERN] && scan_pattern(s, lexer)) {
      lexer->result_symbol = PATTERN;
      return true;
    }
    return false;
  }

  // Block contents are not Vimscript, so they come before anything else.
  if (valid[HEREDOC_BODY] || valid[HEREDOC_END]) {
    if (valid[HEREDOC_BODY]) {
      HeredocResult result = scan_heredoc_body(s, lexer);
      if (result == HEREDOC_FOUND_BODY) {
        lexer->result_symbol = HEREDOC_BODY;
        return true;
      }
      if (result == HEREDOC_FOUND_END && valid[HEREDOC_END]) {
        s->marker_len = 0;
        s->trim = false;
        lexer->result_symbol = HEREDOC_END;
        return true;
      }
      return false;
    }
    if (s->trim) {
      skip_blanks(lexer);
    }
    if (!consume_end_marker(s, lexer)) {
      return false;
    }
    s->marker_len = 0;
    s->trim = false;
    lexer->result_symbol = HEREDOC_END;
    return true;
  }
  if (valid[KEYMAP_BODY]) {
    if (lexer->eof(lexer)) {
      return false;
    }
    while (!lexer->eof(lexer)) {
      advance(lexer);
    }
    lexer->result_symbol = KEYMAP_BODY;
    return true;
  }

  skip_blanks(lexer);
  if (valid[BLOCK_NEWLINE] && lexer->lookahead == '\n') {
    advance(lexer);
    if (s->marker_len == 0) {
      s->marker[0] = '.';  // `:lua <<` without a marker ends at a dot
      s->marker_len = 1;
    }
    lexer->result_symbol = BLOCK_NEWLINE;
    return true;
  }
  // A leading colon is ignored wherever a command can start.
  if (valid[NAME_BASE]) {
    while (lexer->lookahead == ':' || is_blank(lexer->lookahead)) {
      lexer->advance(lexer, true);
    }
  }
  if (at_eol(lexer)) {
    return false;
  }
  int32_t c = lexer->lookahead;

  if (valid[PATTERN_OPEN]) {
    if (!is_pattern_delimiter(c)) {
      return false;
    }
    s->delimiter = (uint32_t)c;
    advance(lexer);
    lexer->result_symbol = PATTERN_OPEN;
    return true;
  }

  if (valid[FILTER_PATTERN]) {
    if (c == '"' || c == '|') {
      return false;
    }
    advance(lexer);
    if (is_alnum(c) || c == '_') {
      while (!at_eol(lexer) && !is_blank(lexer->lookahead)) {
        advance(lexer);
      }
    } else {
      consume_delimited(lexer, c);
    }
    lexer->result_symbol = FILTER_PATTERN;
    return true;
  }

  if (valid[HEREDOC_PARAMETER] || valid[HEREDOC_MARKER]) {
    if (c == '"' && valid[COMMENT] && !valid[HEREDOC_PARAMETER]) {
      consume_line(lexer);
      lexer->result_symbol = COMMENT;
      return true;
    }
    uint32_t word[MARKER_MAX] = {0};
    unsigned len = 0;
    while (!at_eol(lexer) && !is_blank(lexer->lookahead)) {
      if (len < MARKER_MAX) {
        word[len] = (uint32_t)lexer->lookahead;
      }
      len++;
      advance(lexer);
    }
    lexer->mark_end(lexer);
    bool is_trim = len == 4 && word[0] == 't' && word[1] == 'r' && word[2] == 'i' && word[3] == 'm';
    bool is_eval = len == 4 && word[0] == 'e' && word[1] == 'v' && word[2] == 'a' && word[3] == 'l';
    if (valid[HEREDOC_PARAMETER] && (is_trim || is_eval)) {
      // A parameter only if something follows; otherwise it is the marker.
      while (is_blank(lexer->lookahead)) {
        advance(lexer);
      }
      if (!at_eol(lexer)) {
        s->trim = s->trim || is_trim;
        lexer->result_symbol = HEREDOC_PARAMETER;
        return true;
      }
    }
    if (!valid[HEREDOC_MARKER] || len > UINT8_MAX) {
      return false;
    }
    memcpy(s->marker, word, sizeof(word));
    s->marker_len = (uint8_t)len;
    lexer->result_symbol = HEREDOC_MARKER;
    return true;
  }

  bool consumed = false;
  if (valid[HEREDOC_OPEN]) {
    if (valid[ARG_LINE] && c == '<') {
      advance(lexer);
      if (lexer->lookahead == '<') {
        advance(lexer);
        lexer->result_symbol = HEREDOC_OPEN;
        return true;
      }
      consumed = true;  // not a heredoc: an ordinary argument starting with `<`
    } else if ((s->flags & CMD_FLAG_HEREDOC) && c == '=') {
      advance(lexer);
      if (lexer->lookahead == '<') {
        advance(lexer);
        if (lexer->lookahead == '<') {
          advance(lexer);
          lexer->result_symbol = HEREDOC_OPEN;
          return true;
        }
      }
      consumed = true;
      c = 0;
      lexer->mark_end(lexer);
    }
  }

  if (valid[ARG_USER]) {
    ExpressionResult result = scan_user_arguments(lexer);
    if (result == EXPR_FOUND) {
      lexer->result_symbol = ARG_USER;
      return true;
    }
    if (result == EXPR_IS_COMMENT && valid[COMMENT]) {
      lexer->result_symbol = COMMENT;
      return true;
    }
    return false;
  }

  if (valid[ARG_LINE]) {
    scan_raw(s, lexer, false, false);
    s->arg_started = true;
    lexer->result_symbol = ARG_LINE;
    return true;
  }

  if (valid[ARG_BAR] || valid[ARG_BAR_COMMENT] || valid[ARG_SUBSTITUTE]) {
    bool comment = !valid[ARG_BAR];
    bool is_register = !s->arg_started && (s->flags & CMD_FLAG_REGISTER) && c == '"';
    if (c == '|' && !s->shell) {
      return false;
    }
    if (s->shell || !(comment && c == '"' && !is_register)) {
      if (valid[ARG_SUBSTITUTE]) {
        scan_substitute(s, lexer);
        lexer->result_symbol = ARG_SUBSTITUTE;
      } else {
        scan_raw(s, lexer, true, comment);
        lexer->result_symbol = comment ? ARG_BAR_COMMENT : ARG_BAR;
      }
      s->arg_started = true;
      return true;
    }
  } else if (valid[ARG_EXPR] || valid[ARG_EXPR_LIST]) {
    bool list = valid[ARG_EXPR_LIST];
    bool at_comment = c == '"' && !list && s->prev_operand && s->quote == 0 && !s->force_string;
    if (!at_comment) {
      ExpressionResult result = scan_expression(s, lexer, list);
      if (result == EXPR_FOUND || (consumed && result == EXPR_NONE)) {
        s->arg_started = true;
        lexer->result_symbol = list ? ARG_EXPR_LIST : ARG_EXPR;
        return true;
      }
      if (result == EXPR_IS_COMMENT && valid[COMMENT]) {
        lexer->result_symbol = COMMENT;
        return true;
      }
      return false;
    }
  }

  if (c == '"' && valid[COMMENT]) {
    consume_line(lexer);
    lexer->result_symbol = COMMENT;
    return true;
  }

  if (valid[NAME_BASE]) {
    if (c == '|') {
      return false;
    }
    if (valid[RANGE] && c > 0 && c < 0x80 && strchr("0123456789.$%'/?-+,;\\*", (int)c) != NULL) {
      if (scan_range(lexer)) {
        lexer->result_symbol = RANGE;
        return true;
      }
      return false;
    }
    return scan_command_name(s, lexer, valid);
  }

  return false;
}
