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
//  - no zero-width tokens, except for the implicit end of a block and of the
//    last line in it, and the range of a command that is only a colon
//  - `deserialize` with an empty buffer resets all state
//  - only ASCII classification; input is never copied unbounded
//
// The scanner runs before every token, most of which are not its own, so the
// common paths avoid calls: `eof()` only at a NUL, `mark_end()` once per run of
// characters, no library calls to look up a command.

#include "tree_sitter/alloc.h"
#include "tree_sitter/parser.h"

#include <stddef.h>
#include <string.h>

#include "commands.h"

enum TokenType {
  COMMENT,
  SHEBANG,
  COLON,
  RANGE,
  BANG,
  // One command name token per argument class, in `CommandClass` order.
  NAME_BASE,
  NAME_END = NAME_BASE + CLASS_UNKNOWN,
  ARG_BAR_COMMENT,
  ARG_BAR,
  ARG_LINE,
  ARG_USER,
  PATTERN_OPEN,
  PATTERN,
  PATTERN_CLOSE,
  PATTERN_SEPARATOR,
  REPLACEMENT,
  FILTER_PATTERN,
  VIM9_DEFINITION,
  HEREDOC_OPEN,
  HEREDOC_PARAMETER,
  HEREDOC_MARKER,
  BLOCK_NEWLINE,
  HEREDOC_BODY,
  HEREDOC_END,
  KEYMAP_BODY,
  STRING,
  STRING_OPEN,
  STRING_MIDDLE,
  STRING_CLOSE,
  IMMEDIATE_STRING,
  INTERPOLATION_START,
  INTERPOLATION_CONTENT,
  INTERPOLATION_END,
  LAMBDA_OPEN,
  FIELD_DOT,
  IMPLICIT_END,
  LINE_END,
  GROUP_COMMA,
  GROUP_TRAILING_COMMA,
  AU_GROUP,
  AU_EVENT,
  AU_OPTION,
  SET_EXPRESSION,
  SET_EVAL,
  SET_TEXT,
  SET_INTERPOLATION_OPEN,
  ERROR_SENTINEL,
};

// The end marker of a heredoc is stored and compared as a 64-bit FNV-1a hash.
#define FNV_OFFSET 0xcbf29ce484222325ULL
#define FNV_PRIME 0x100000001b3ULL

static inline uint64_t hash_char(uint64_t hash, int32_t c) {
  return (hash ^ (uint32_t)c) * FNV_PRIME;
}

// Interpolated strings can be nested through their `{expr}` parts.
#define INTERPOLATION_MAX 4

// Blocks nested deeper than this are parsed as plain commands.
#define BLOCK_MAX 64

enum BlockKind {
  BLOCK_NONE,
  BLOCK_IF,
  BLOCK_WHILE,
  BLOCK_FOR,
  BLOCK_TRY,
  BLOCK_FUNCTION,
  BLOCK_AUGROUP,
};

typedef struct {
  // The current command
  uint16_t flags;        // CMD_FLAG_* of the current command
  bool pending_bang;     // the command name was just lexed and accepts `!`
  bool arg_started;      // an argument fragment was already lexed
  bool whole_line;       // `|` and `"` do not end the arguments, as in a shell command
  bool no_comment;       // a `"` in the arguments does not start a comment
  bool trim;             // the heredoc end marker may be indented
  uint8_t quote;         // delimiter of a string continued on the next line
  uint8_t interpolation_depth;
  uint8_t interpolation[INTERPOLATION_MAX];  // delimiters of open interpolated strings
  uint32_t delimiter;    // current pattern delimiter
  uint64_t marker_hash;  // end marker of the heredoc, 0: not in a heredoc
  // Open blocks, which outlive a command
  bool ended;              // the last line of the file was ended
  bool pending_end;        // a block was ended implicitly: the line it is on ends too
  uint8_t block_overflow;  // open blocks beyond BLOCK_MAX, which are not tracked
  uint8_t block_depth;
  // Only the used part of this is ever read, so it need not be cleared.
  uint8_t blocks[BLOCK_MAX];
} Scanner;

static inline void reset(Scanner *s) { memset(s, 0, offsetof(Scanner, blocks)); }

static inline void reset_command(Scanner *s) { memset(s, 0, offsetof(Scanner, ended)); }

void *tree_sitter_vim_external_scanner_create(void) { return ts_calloc(1, sizeof(Scanner)); }

void tree_sitter_vim_external_scanner_destroy(void *payload) { ts_free(payload); }

// The state is stored with every external token. Tree-sitter keeps up to 24
// bytes of it inline and allocates anything longer, so the common case is kept
// short: four bytes, half a byte for each open block, and the rest only while
// it is in use.
enum {
  STATE_PENDING_BANG = 1,
  STATE_ARG_STARTED = 2,
  STATE_WHOLE_LINE = 4,
  STATE_NO_COMMENT = 8,
  STATE_TRIM = 16,
  STATE_ENDED = 32,
  STATE_PENDING_END = 64,
  STATE_EXTRA = 128,
};

#define STATE_SIZE 4
#define STATE_EXTRA_SIZE 15

unsigned tree_sitter_vim_external_scanner_serialize(void *payload, char *buffer) {
  const Scanner *s = (const Scanner *)payload;
  bool extra = s->quote != 0 || s->interpolation_depth != 0 ||
               s->block_overflow != 0 || s->marker_hash != 0 || s->delimiter != 0;
  unsigned n = 0;
  buffer[n++] = (char)((s->pending_bang ? STATE_PENDING_BANG : 0) | (s->arg_started ? STATE_ARG_STARTED : 0) |
                       (s->whole_line ? STATE_WHOLE_LINE : 0) | (s->no_comment ? STATE_NO_COMMENT : 0) |
                       (s->trim ? STATE_TRIM : 0) | (s->ended ? STATE_ENDED : 0) |
                       (s->pending_end ? STATE_PENDING_END : 0) | (extra ? STATE_EXTRA : 0));
  buffer[n++] = (char)(s->flags & 0xff);
  buffer[n++] = (char)(s->flags >> 8);
  buffer[n++] = (char)s->block_depth;
  for (unsigned i = 0; i < s->block_depth; i += 2) {
    uint8_t second = i + 1 < s->block_depth ? s->blocks[i + 1] : 0;
    buffer[n++] = (char)(s->blocks[i] | (second << 4));
  }
  if (!extra) {
    return n;
  }
  uint8_t interpolation = s->interpolation_depth;
  for (unsigned i = 0; i < s->interpolation_depth; i++) {
    if (s->interpolation[i] == '"') {
      interpolation |= (uint8_t)(8 << i);
    }
  }
  buffer[n++] = (char)s->quote;
  buffer[n++] = (char)interpolation;
  buffer[n++] = (char)s->block_overflow;
  memcpy(buffer + n, &s->delimiter, sizeof(uint32_t));
  n += (unsigned)sizeof(uint32_t);
  memcpy(buffer + n, &s->marker_hash, sizeof(uint64_t));
  return n + (unsigned)sizeof(uint64_t);
}

void tree_sitter_vim_external_scanner_deserialize(void *payload, const char *buffer,
                                                  unsigned length) {
  Scanner *s = (Scanner *)payload;
  reset(s);
  if (length < STATE_SIZE) {
    return;
  }
  uint8_t bits = (uint8_t)buffer[0];
  uint8_t depth = (uint8_t)buffer[3];
  unsigned n = STATE_SIZE + (depth + 1u) / 2;
  if (depth > BLOCK_MAX || length < n) {
    return;
  }
  s->pending_bang = (bits & STATE_PENDING_BANG) != 0;
  s->arg_started = (bits & STATE_ARG_STARTED) != 0;
  s->whole_line = (bits & STATE_WHOLE_LINE) != 0;
  s->no_comment = (bits & STATE_NO_COMMENT) != 0;
  s->trim = (bits & STATE_TRIM) != 0;
  s->ended = (bits & STATE_ENDED) != 0;
  s->pending_end = (bits & STATE_PENDING_END) != 0;
  s->flags = (uint16_t)((uint8_t)buffer[1] | ((uint8_t)buffer[2] << 8));
  s->block_depth = depth;
  for (unsigned i = 0; i < depth; i++) {
    uint8_t pair = (uint8_t)buffer[STATE_SIZE + i / 2];
    s->blocks[i] = i % 2 == 0 ? pair & 15 : pair >> 4;
  }
  if (!(bits & STATE_EXTRA)) {
    if (length != n) {
      reset(s);
    }
    return;
  }
  if (length != n + STATE_EXTRA_SIZE) {
    reset(s);
    return;
  }
  uint8_t interpolation = (uint8_t)buffer[n + 1];
  if ((interpolation & 7) > INTERPOLATION_MAX) {
    reset(s);
    return;
  }
  s->quote = (uint8_t)buffer[n];
  s->interpolation_depth = interpolation & 7;
  s->block_overflow = (uint8_t)buffer[n + 2];
  memcpy(&s->delimiter, buffer + n + 3, sizeof(uint32_t));
  memcpy(&s->marker_hash, buffer + n + 7, sizeof(uint64_t));
  for (unsigned i = 0; i < s->interpolation_depth; i++) {
    s->interpolation[i] = (interpolation & (8 << i)) ? '"' : '\'';
  }
}

// Character classes (ASCII only, like Vim's command parser)

static inline bool is_lower(int32_t c) { return c >= 'a' && c <= 'z'; }
static inline bool is_upper(int32_t c) { return c >= 'A' && c <= 'Z'; }
static inline bool is_alpha(int32_t c) { return is_lower(c) || is_upper(c); }
static inline bool is_digit(int32_t c) { return c >= '0' && c <= '9'; }
static inline bool is_alnum(int32_t c) { return is_alpha(c) || is_digit(c); }
static inline bool is_blank(int32_t c) { return c == ' ' || c == '\t' || c == '\r'; }

// The lookahead is 0 at the end of the file, so `eof()` is only called then.
static inline bool at_eof(TSLexer *lexer) { return lexer->lookahead == 0 && lexer->eof(lexer); }

static inline bool at_eol(TSLexer *lexer) { return lexer->lookahead == '\n' || at_eof(lexer); }

// Commands whose name is not a word: `:@`, `:!`, `:=`, `:>`, `:<`, `:&`, `:~`, `:#`
static inline bool is_symbol_command(int32_t c) {
  switch (c) {
    case '@': case '!': case '=': case '>': case '<': case '&': case '~': case '#':
      return true;
    default:
      return false;
  }
}

static inline bool is_range_start(int32_t c) {
  if (is_digit(c)) {
    return true;
  }
  switch (c) {
    case '.': case '$': case '%': case '\'': case '/': case '?': case '-': case '+': case ',':
    case ';': case '\\': case '*':
      return true;
    default:
      return false;
  }
}

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip_blanks(TSLexer *lexer) {
  while (is_blank(lexer->lookahead)) {
    lexer->advance(lexer, true);
  }
}

// Consumes the rest of the line; a trailing carriage return is left out.
static void consume_line(TSLexer *lexer) {
  bool pending = false;  // characters after the marked end belong to the token
  while (!at_eol(lexer)) {
    if (lexer->lookahead != '\r') {
      pending = true;
    } else if (pending) {
      lexer->mark_end(lexer);
      pending = false;
    }
    advance(lexer);
  }
  if (pending) {
    lexer->mark_end(lexer);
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

// Consumes a pattern up to and including its closing delimiter. Returns false if
// it does not end on this line.
static bool consume_pattern(TSLexer *lexer, int32_t delimiter) {
  while (!at_eol(lexer)) {
    if (lexer->lookahead == '\\') {
      consume_escape(lexer);
    } else if (lexer->lookahead == '[') {
      consume_collection(lexer);
    } else if (lexer->lookahead == delimiter) {
      advance(lexer);
      return true;
    } else {
      advance(lexer);
    }
  }
  return false;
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

// This runs for every command, so it avoids calls to `memcmp()`.
static inline bool has_prefix(const char *name, const char *word, unsigned len) {
  for (unsigned i = 0; i < len; i++) {
    if (name[i] != word[i]) {
      return false;
    }
  }
  return true;
}

// `word` starts with a lowercase letter. The modifiers are sorted by name.
static const VimCommand *find_modifier(const char *word, unsigned len) {
  unsigned letter = (unsigned)(word[0] - 'a');
  for (unsigned i = vim_modifier_index[letter]; i < vim_modifier_index[letter + 1]; i++) {
    const VimCommand *mod = &vim_modifiers[i];
    if (len >= mod->minlen && len <= mod->len && has_prefix(mod->name, word, len)) {
      return mod;
    }
  }
  return NULL;
}

// The first command in table order that starts with the word. The search
// starts at the first command with the same two letters, since no earlier one
// can match.
static const VimCommand *find_command(const char *word, unsigned len) {
  char first = word[0];
  unsigned start = VIM_COMMAND_FIRST_OTHER;
  if (is_lower(first)) {
    start = len > 1 && is_lower(word[1]) ? vim_command_index2[first - 'a'][word[1] - 'a']
                                         : vim_command_index[first - 'a'];
  }
  for (unsigned i = start; i < VIM_COMMAND_COUNT; i++) {
    const VimCommand *cmd = &vim_commands[i];
    if (cmd->name[0] != first) {
      if (is_lower(first)) {
        break;
      }
      continue;
    }
    if (len <= cmd->len && has_prefix(cmd->name, word, len)) {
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

static void begin_command(Scanner *s, uint16_t flags) {
  reset_command(s);
  s->flags = flags;
  s->pending_bang = (flags & CMD_FLAG_BANG) != 0;
}

// Consumes a Vim9 `:def` function up to and including its `:enddef`.
static void consume_vim9_definition(TSLexer *lexer) {
  unsigned depth = 1;
  for (;;) {
    consume_line(lexer);
    if (at_eof(lexer)) {
      return;
    }
    advance(lexer);  // newline
    while (is_blank(lexer->lookahead) || lexer->lookahead == ':') {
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

// Blocks
//
// The scanner keeps a stack of the open blocks, so that a command like
// `:endif` is only special where it closes something. Anywhere else it is an
// ordinary command, and a missing one does not derail the rest of the file:
// a block is ended implicitly by the end of an enclosing block or of the file.

// The kind of block that a command opens, continues or closes.
static uint8_t block_kind(uint8_t cls) {
  switch (cls) {
    case CLASS_IF:
    case CLASS_ELSEIF:
    case CLASS_ELSE:
    case CLASS_ENDIF:
      return BLOCK_IF;
    case CLASS_WHILE:
    case CLASS_ENDWHILE:
      return BLOCK_WHILE;
    case CLASS_FOR:
    case CLASS_ENDFOR:
      return BLOCK_FOR;
    case CLASS_TRY:
    case CLASS_CATCH:
    case CLASS_FINALLY:
    case CLASS_ENDTRY:
      return BLOCK_TRY;
    case CLASS_FUNCTION:
    case CLASS_ENDFUNCTION:
      return BLOCK_FUNCTION;
    case CLASS_AUGROUP:
    case CLASS_ENDAUGROUP:
      return BLOCK_AUGROUP;
    default:
      return BLOCK_NONE;
  }
}

// The class of a block command where it is not part of a block.
static uint8_t plain_class(uint8_t cls) {
  switch (cls) {
    case CLASS_IF:
    case CLASS_ELSEIF:
    case CLASS_WHILE:
      return CLASS_EXPR;
    case CLASS_FOR:
    case CLASS_CATCH:
    case CLASS_FUNCTION:
      return CLASS_LINE;
    default:
      return CLASS_BAR_COMMENT;
  }
}

#define IMPLICIT_END_FOUND (-1)

// Decides what a block command is here and marks the end of its name. Returns
// its class, or `IMPLICIT_END_FOUND` if an open block has to end first; the
// token is empty then.
static int scan_block_command(Scanner *s, TSLexer *lexer, const bool *valid, uint8_t cls) {
  bool opens = cls == CLASS_IF || cls == CLASS_WHILE || cls == CLASS_FOR || cls == CLASS_TRY ||
               cls == CLASS_FUNCTION || cls == CLASS_AUGROUP;
  bool marked = false;

  if (cls == CLASS_FUNCTION) {
    // Without a parameter list, `:function` lists functions.
    lexer->mark_end(lexer);
    marked = true;
    while (is_blank(lexer->lookahead)) {
      advance(lexer);
    }
    if (lexer->lookahead == '|' || lexer->lookahead == '"' || lexer->lookahead == '/') {
      return CLASS_BAR_COMMENT;
    }
    while (!at_eol(lexer) && lexer->lookahead != '(') {
      advance(lexer);
    }
    if (at_eol(lexer)) {
      return CLASS_BAR_COMMENT;
    }
  } else if (cls == CLASS_AUGROUP) {
    lexer->mark_end(lexer);
    marked = true;
    if (lexer->lookahead == '!') {
      return CLASS_BAR_COMMENT;  // deletes the group
    }
    while (is_blank(lexer->lookahead)) {
      advance(lexer);
    }
    static const char end[] = "end";
    unsigned len = 0;
    while (len < 3 && (lexer->lookahead | 0x20) == end[len]) {
      len++;
      advance(lexer);
    }
    if (len == 3 && !is_alnum(lexer->lookahead) && lexer->lookahead != '_') {
      cls = CLASS_ENDAUGROUP;
      opens = false;
    }
  }

  if (opens) {
    if (!marked) {
      lexer->mark_end(lexer);
    }
    if (!valid[NAME_BASE + cls]) {
      return plain_class(cls);
    }
    if (s->block_depth == BLOCK_MAX) {
      if (s->block_overflow < UINT8_MAX) {
        s->block_overflow++;
      }
      return plain_class(cls);
    }
    s->blocks[s->block_depth++] = block_kind(cls);
    return cls;
  }

  bool closes = cls != CLASS_ELSEIF && cls != CLASS_ELSE && cls != CLASS_CATCH && cls != CLASS_FINALLY;
  uint8_t kind = block_kind(cls);
  unsigned open = s->block_depth;  // index of the innermost open block of this kind, plus one
  while (open > 0 && s->blocks[open - 1] != kind) {
    open--;
  }

  if (s->block_overflow > 0) {
    if (closes) {
      s->block_overflow--;
    }
  } else if (open == s->block_depth && open > 0) {
    if (valid[NAME_BASE + cls]) {
      if (closes) {
        s->block_depth--;
      }
      if (!marked) {
        lexer->mark_end(lexer);
      }
      return cls;
    }
  } else if (open > 0 && !marked && valid[IMPLICIT_END]) {
    // Blocks inside the one that this command belongs to were not closed.
    s->block_depth--;
    s->pending_end = true;
    return IMPLICIT_END_FOUND;
  }
  if (!marked) {
    lexer->mark_end(lexer);
  }
  return plain_class(cls);
}

static bool scan_command_name(Scanner *s, TSLexer *lexer, const bool *valid) {
  int32_t c = lexer->lookahead;

  if (!is_alpha(c)) {
    if (!is_symbol_command(c)) {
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
    begin_command(s, cmd->flags & (uint16_t)~CMD_FLAG_BANG);
    lexer->result_symbol = (TSSymbol)(NAME_BASE + cmd->cls);
    return true;
  }

  // Zero-padded so the quirk checks can look past the end of the word.
  char word[WORD_MAX + 8] = {0};
  unsigned len = 0;
  if (valid[IMPLICIT_END]) {
    lexer->mark_end(lexer);  // an implicit end of a block is an empty token
  }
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
  uint16_t flags = 0;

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
    if (valid[AU_OPTION] && len == 6 && memcmp(word, "nested", 6) == 0 &&
        (at_eol(lexer) || is_blank(lexer->lookahead))) {
      // `:autocmd ... nested`, as `++nested` used to be written
      lexer->mark_end(lexer);
      lexer->result_symbol = AU_OPTION;
      return true;
    }
    if (cmd != NULL) {
      lexer->mark_end(lexer);
    } else if (len == 3 && memcmp(word, "def", 3) == 0 && valid[VIM9_DEFINITION]) {
      // Not a command in Neovim: Vim9 functions are kept as one opaque node.
      lexer->mark_end(lexer);
      consume_vim9_definition(lexer);
      reset_command(s);
      lexer->result_symbol = VIM9_DEFINITION;
      return true;
    } else if (is_one_letter_command(word)) {
      cmd = find_command(word, 1);  // token ends after the first letter
    } else if (c == 'd' && is_delete_with_flag(word, len)) {
      cmd = find_command(word, len - 1);  // token ends before the flag
    } else {
      cmd = find_command(word, len);
      if (cmd != NULL && block_kind(cmd->cls) != BLOCK_NONE) {
        int result = scan_block_command(s, lexer, valid, cmd->cls);
        if (result == IMPLICIT_END_FOUND) {
          lexer->result_symbol = IMPLICIT_END;
          return true;
        }
        if (!valid[NAME_BASE + result]) {
          return false;
        }
        begin_command(s, cmd->flags);
        lexer->result_symbol = (TSSymbol)(NAME_BASE + result);
        return true;
      }
      lexer->mark_end(lexer);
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
  s->no_comment = cls == CLASS_MAP || cls == CLASS_MENU;
  lexer->result_symbol = (TSSymbol)(NAME_BASE + cls);
  return true;
}

// Consumes the arguments before a {delim}pattern{delim}. Returns false if there
// is none on this line.
static bool find_pattern_argument(Scanner *s, TSLexer *lexer) {
  bool group = (s->flags & CMD_FLAG_GROUP) != 0;
  bool slash = (s->flags & CMD_FLAG_SLASH) != 0;

  if (group) {  // see `ex_match()`
    static const char none[] = "none";
    unsigned len = 0;
    while (len < 4 && (lexer->lookahead | 0x20) == none[len]) {
      len++;
      advance(lexer);
    }
    s->flags &= (uint16_t)~CMD_FLAG_GROUP;
    bool is_none = len == 4;
    while (!at_eol(lexer) && !is_blank(lexer->lookahead) && lexer->lookahead != '|') {
      is_none = false;
      advance(lexer);
    }
    lexer->mark_end(lexer);
    if (is_none) {
      s->flags &= (uint16_t)~CMD_FLAG_PATTERN;
      return false;
    }
    while (is_blank(lexer->lookahead)) {
      advance(lexer);
    }
  } else {  // the options of `:sort`, the count of `:ijump`
    while (is_digit(lexer->lookahead) || is_blank(lexer->lookahead) ||
           (!slash && is_alpha(lexer->lookahead))) {
      bool blank = is_blank(lexer->lookahead);
      advance(lexer);
      if (!blank) {
        lexer->mark_end(lexer);
      }
    }
  }

  // Without a pattern on this line, it can be on a continuation line.
  int32_t c = lexer->lookahead;
  if (at_eol(lexer)) {
    return false;
  }
  if (slash && c != '/') {
    s->flags &= (uint16_t)~CMD_FLAG_PATTERN;
    s->whole_line = (s->flags & CMD_FLAG_FIND) != 0;  // see `ex_findpat()`
    return false;
  }
  if (c == '|' || (c == '"' && !group)) {
    return false;
  }
  s->delimiter = (uint32_t)c;
  advance(lexer);
  return true;
}

// Consumes the arguments up to and including a {delim}pattern{delim}, in which
// `|` and `"` are text. The pattern can go on on a continuation line.
static void consume_pattern_argument(Scanner *s, TSLexer *lexer) {
  if (s->delimiter == 0 && !find_pattern_argument(s, lexer)) {
    return;
  }
  if (consume_pattern(lexer, (int32_t)s->delimiter)) {
    s->delimiter = 0;
    s->flags &= (uint16_t)~CMD_FLAG_PATTERN;
  }
  lexer->mark_end(lexer);
}

// Raw arguments, see `separate_nextcmd()`.
// The caller guarantees that the lookahead is part of the arguments.
static void scan_raw(Scanner *s, TSLexer *lexer, bool bar, bool comment) {
  int32_t prev = 0;

  if ((s->flags & CMD_FLAG_PATTERN) && !s->whole_line) {
    consume_pattern_argument(s, lexer);
  } else if (!s->arg_started) {
    if ((s->flags & CMD_FLAG_SHELL) && lexer->lookahead == '!') {
      s->whole_line = true;  // `:r !cmd`, `:w !cmd`
    } else if (s->flags & CMD_FLAG_WINDOW_KEY) {
      // See `ex_wincmd()`; the first key can also be CTRL-G.
      int32_t key = lexer->lookahead;
      advance(lexer);
      if ((key == 'g' || key == 0x07) && !at_eol(lexer) && !is_blank(lexer->lookahead)) {
        advance(lexer);
      }
      lexer->mark_end(lexer);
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

  if (s->whole_line) {
    bar = comment = false;
  }

  // The token ends after its last character that is not a blank. The end is
  // marked when a blank follows such a character, not after every character.
  bool pending = false;
  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == 0x16) {  // CTRL-V quotes the next character
      consume_escape(lexer);
      lexer->mark_end(lexer);
      pending = false;
      prev = 0;
      continue;
    }
    if (c == '`' && (s->flags & CMD_FLAG_XFILE)) {
      advance(lexer);
      if (lexer->lookahead == '=') {
        consume_delimited(lexer, '`');
      }
      lexer->mark_end(lexer);
      pending = false;
      prev = 0;
      continue;
    }
    if (c == '|' && (s->flags & CMD_FLAG_HELP_BAR)) {  // see `ex_help()`
      if (pending) {
        lexer->mark_end(lexer);
      }
      advance(lexer);
      if (!at_eol(lexer) && lexer->lookahead != '|') {
        return;  // the token ends before the bar
      }
      pending = true;
      continue;
    }
    if (prev != '\\' && ((c == '|' && bar) || (c == '"' && comment))) {
      break;
    }
    if (!is_blank(c)) {
      pending = true;
    } else if (pending) {
      lexer->mark_end(lexer);
      pending = false;
    }
    advance(lexer);
    prev = c;
  }
  if (pending) {
    lexer->mark_end(lexer);
  }
}

// Whether the line after the current one continues it. Only call this at the
// end of a line, after the end of the token has been marked.
static bool next_line_continues(TSLexer *lexer) {
  if (at_eof(lexer)) {
    return false;
  }
  advance(lexer);
  while (is_blank(lexer->lookahead)) {
    advance(lexer);
  }
  return lexer->lookahead == '\\';
}

// At the end of a line, skips to the text that continues it: past the backslash
// of a continuation line, or to the end of a `"\ ` comment between such lines.
// Returns false if the next line is neither. Like `next_line_continues()`, only
// for looking ahead.
static bool skip_line_continuation(TSLexer *lexer) {
  if (next_line_continues(lexer)) {
    advance(lexer);
    return true;
  }
  for (const char *c = "\"\\ "; *c != 0; c++) {
    if (lexer->lookahead != *c) {
      return false;
    }
    advance(lexer);
  }
  while (!at_eol(lexer)) {
    advance(lexer);
  }
  return true;
}

// Consumes a string, whose opening quote was already consumed, up to its
// closing quote. Returns false if it does not end on this line.
static bool consume_closed_string(TSLexer *lexer, int32_t quote) {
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
        return true;
      }
    }
  }
  return false;
}

typedef enum {
  ARGS_NONE,
  ARGS_FOUND,
  ARGS_ARE_COMMENT,  // an unterminated `"`: the token is marked as the whole comment
} ArgumentsResult;

// Arguments of a user command: up to a `|` or `"` that is not in a string.
// A `"` at the start of a word without a closing quote on the line starts a
// comment.
static ArgumentsResult scan_user_arguments(TSLexer *lexer) {
  bool found = false;
  bool pending = false;  // characters after the marked end belong to the token
  int32_t prev = 0;

  while (!at_eol(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == '|' && prev != '\\') {
      break;
    }
    if (is_blank(c)) {
      if (pending) {
        lexer->mark_end(lexer);
        pending = false;
      }
      advance(lexer);
      prev = c;
      continue;
    }
    if (c == '\'') {
      advance(lexer);
      consume_closed_string(lexer, c);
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
          return ARGS_FOUND;  // the token ends before the comment
        }
        lexer->mark_end(lexer);
        return ARGS_ARE_COMMENT;
      }
    } else {
      advance(lexer);
    }
    prev = c;
    pending = true;
    found = true;
  }
  if (pending) {
    lexer->mark_end(lexer);
  }
  return found ? ARGS_FOUND : ARGS_NONE;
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
      if (c == '[' && lexer->lookahead == ':') {
        // A character class like `[:alpha:]` has its own closing bracket.
        advance(lexer);
        while (is_alpha(lexer->lookahead)) {
          advance(lexer);
        }
        if (lexer->lookahead == ':') {
          advance(lexer);
          if (lexer->lookahead == ']') {
            advance(lexer);
          }
        }
      }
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

// Consumes the line if it is exactly the end marker, which may be indented with
// `trim`. With `mark`, the token ends after the marker.
static bool consume_end_marker(const Scanner *s, TSLexer *lexer, bool mark) {
  if (s->trim) {
    while (is_blank(lexer->lookahead)) {
      advance(lexer);
    }
  }
  uint64_t hash = FNV_OFFSET;
  while (!at_eol(lexer) && !is_blank(lexer->lookahead)) {
    hash = hash_char(hash, lexer->lookahead);
    advance(lexer);
  }
  if (hash != s->marker_hash) {
    return false;
  }
  if (mark) {
    lexer->mark_end(lexer);
  }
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
    if (at_eof(lexer)) {
      return found ? HEREDOC_FOUND_BODY : HEREDOC_NONE;
    }
    // If this is not the end, the token's end is marked again on the next line.
    if (consume_end_marker(s, lexer, !found)) {
      return found ? HEREDOC_FOUND_BODY : HEREDOC_FOUND_END;
    }
    while (!at_eol(lexer)) {
      advance(lexer);
    }
    if (!at_eof(lexer)) {
      advance(lexer);
    }
    found = true;
  }
}

// Autocommands, see `do_autocmd()`.

// The events are sorted, and `name` is in lower case without NUL characters.
static bool is_event(const char *name, unsigned len) {
  unsigned low = 0;
  unsigned high = VIM_EVENT_COUNT;
  while (low < high) {
    unsigned middle = (low + high) / 2;
    const char *event = vim_events[middle];
    unsigned i = 0;
    while (i < len && event[i] == name[i]) {
      i++;
    }
    if (i == len) {
      if (event[len] == 0) {
        return true;
      }
      high = middle;  // the name is a prefix of the event
    } else if ((unsigned char)name[i] < (unsigned char)event[i]) {
      high = middle;
    } else {
      low = middle + 1;
    }
  }
  return false;
}

static inline bool ends_au_word(TSLexer *lexer) {
  return at_eol(lexer) || is_blank(lexer->lookahead) || lexer->lookahead == '|';
}

// The first argument of `:autocmd` is a group unless it is a list of events.
// The token is the group, or the first event of the list.
static bool scan_au_word(TSLexer *lexer, const bool *valid) {
  char name[32];
  unsigned len = 0;
  bool is_first = true;
  bool all_events = true;

  for (;;) {
    bool at_end = ends_au_word(lexer);
    if (at_end || lexer->lookahead == ',') {
      if (is_first) {
        if (len == 0) {
          return false;
        }
        lexer->mark_end(lexer);
        is_first = false;
      }
      bool known = len <= sizeof(name) && ((len == 1 && name[0] == '*') || is_event(name, len));
      all_events = all_events && known;
      len = 0;
      if (at_end) {
        break;
      }
    } else {
      if (len < sizeof(name)) {
        int32_t c = lexer->lookahead;
        name[len] = (char)(is_upper(c) ? c + 0x20 : (c > 0 && c < 0x80 ? c : 0x7f));
      }
      len++;
    }
    advance(lexer);
  }

  if (valid[AU_EVENT] && (all_events || !valid[AU_GROUP])) {
    lexer->result_symbol = AU_EVENT;
    return true;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = AU_GROUP;
  return true;
}

static bool is_pattern_delimiter(int32_t c) {
  return c != 0 && !is_alnum(c) && !is_blank(c) && c != '\n' && c != '\\' && c != '"' && c != '|';
}

// Values of options, see `do_set()`.

static inline bool at_value_end(TSLexer *lexer) {
  return at_eol(lexer) || is_blank(lexer->lookahead) || lexer->lookahead == '|' || lexer->lookahead == '"';
}

// Whether the text up to the end of the value, or to the closing brace of an
// `%{expr}` item, can be parsed as an expression: strings are closed, and there
// are no escapes, which would have to be removed first. Only looks ahead.
static bool scan_set_expression(TSLexer *lexer, bool item) {
  bool found = false;
  bool string = false;
  while (!at_value_end(lexer)) {
    int32_t c = lexer->lookahead;
    if (item && c == '}') {
      return found && !string;  // Vim ends the item here even in a string
    }
    if ((c == '\\' && (item || !string)) || (item && c == '{')) {
      return false;
    }
    found = found || c != '%';  // `%{%%}` is empty
    string = string != (c == '\'');
    advance(lexer);
  }
  if (item || !found || string || lexer->lookahead == '|' || lexer->lookahead == '"') {
    return false;
  }
  // The next option must not look like an operator: `is` or `<F1>`.
  while (is_blank(lexer->lookahead)) {
    advance(lexer);
  }
  if (lexer->lookahead == 'i') {
    advance(lexer);
    if (lexer->lookahead != 's') {
      return true;
    }
    advance(lexer);
    return is_alnum(lexer->lookahead) || lexer->lookahead == '_';
  }
  return lexer->lookahead != '<';
}

// The value of an option like 'statusline': text, or the start of an expression
// that can be parsed. Not called at the end of the value.
static bool scan_set_format(TSLexer *lexer, const bool *valid) {
  for (bool start = true; !at_value_end(lexer); start = false) {
    lexer->mark_end(lexer);
    int32_t c = lexer->lookahead;
    advance(lexer);
    if (c == '\\' && !at_eol(lexer)) {
      advance(lexer);
    }
    if (c != '%') {
      continue;
    }
    if (lexer->lookahead == '%') {
      advance(lexer);
      continue;
    }
    if (start && valid[SET_EVAL] && lexer->lookahead == '!') {
      advance(lexer);
      lexer->mark_end(lexer);
      lexer->result_symbol = SET_EVAL;
      return scan_set_expression(lexer, false);
    }
    // The item can have a width: `%-10.20{expr}`
    while (is_digit(lexer->lookahead) || lexer->lookahead == '-' || lexer->lookahead == '.') {
      advance(lexer);
    }
    if (lexer->lookahead != '{') {
      continue;
    }
    advance(lexer);
    if (lexer->lookahead == '%') {
      advance(lexer);
    }
    if (start) {
      lexer->mark_end(lexer);
    }
    if (scan_set_expression(lexer, true)) {
      lexer->result_symbol = start ? SET_INTERPOLATION_OPEN : SET_TEXT;
      return true;
    }
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = SET_TEXT;
  return true;
}

bool tree_sitter_vim_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid) {
  Scanner *s = (Scanner *)payload;

  if (valid[ERROR_SENTINEL]) {
    return false;
  }

  // The end of the file ends the last line by itself, except in a block.
  if (s->pending_end) {
    s->pending_end = false;
    if (valid[LINE_END] && (s->block_depth > 0 || !at_eof(lexer))) {
      lexer->result_symbol = LINE_END;
      return true;
    }
  }

  if (valid[BANG] && s->pending_bang && lexer->lookahead == '!') {
    advance(lexer);
    s->pending_bang = false;
    if (s->flags & CMD_FLAG_SHELL_BANG) {
      s->whole_line = true;  // `:r!cmd`
    }
    lexer->result_symbol = BANG;
    return true;
  }
  s->pending_bang = false;

  // Tokens for which blanks matter come first.
  if (valid[SET_TEXT] && !at_value_end(lexer)) {
    return scan_set_format(lexer, valid);
  }
  if (valid[SET_EXPRESSION] && !at_value_end(lexer)) {
    lexer->mark_end(lexer);
    lexer->result_symbol = SET_EXPRESSION;
    return scan_set_expression(lexer, false);
  }
  if (valid[FIELD_DOT] && lexer->lookahead == '.') {
    // `dict.key`, as opposed to concatenation, has no blanks around the dot.
    advance(lexer);
    lexer->mark_end(lexer);
    int32_t first = lexer->lookahead;
    if (!is_alnum(first) && first != '_') {
      return false;
    }
    advance(lexer);
    if (lexer->lookahead == ':' && strchr("bwtglsav", (int)first) != NULL) {
      return false;  // `a.s:b` concatenates with a scoped variable
    }
    lexer->result_symbol = FIELD_DOT;
    return true;
  }
  if (valid[IMMEDIATE_STRING] && lexer->lookahead == '\'') {
    // `v:lua.require'module'`
    advance(lexer);
    consume_closed_string(lexer, '\'');
    lexer->result_symbol = IMMEDIATE_STRING;
    return true;
  }
  if (valid[STRING_MIDDLE] || valid[STRING_CLOSE]) {
    if (at_eol(lexer) || s->quote == 0) {
      return false;
    }
    if (consume_closed_string(lexer, s->quote)) {
      s->quote = 0;
      lexer->result_symbol = STRING_CLOSE;
      return valid[STRING_CLOSE];
    }
    lexer->result_symbol = STRING_MIDDLE;
    return valid[STRING_MIDDLE];
  }
  if (valid[INTERPOLATION_CONTENT] || valid[INTERPOLATION_END]) {
    if (at_eol(lexer) || s->interpolation_depth == 0) {
      return false;
    }
    int32_t quote = s->interpolation[s->interpolation_depth - 1];
    bool found = false;
    while (!at_eol(lexer)) {
      int32_t c = lexer->lookahead;
      if (c == '\\' && quote == '"') {
        consume_escape(lexer);
      } else if (c == quote) {
        if (found) {
          break;
        }
        advance(lexer);
        if (quote == '\'' && lexer->lookahead == '\'') {
          advance(lexer);  // a doubled quote is text
        } else {
          s->interpolation_depth--;
          lexer->result_symbol = INTERPOLATION_END;
          return valid[INTERPOLATION_END];
        }
      } else if (c == '{' || c == '}') {
        lexer->mark_end(lexer);
        advance(lexer);
        if (lexer->lookahead != c) {
          if (found) {
            lexer->result_symbol = INTERPOLATION_CONTENT;
            return valid[INTERPOLATION_CONTENT];  // the token ends before the brace
          }
          return false;
        }
        advance(lexer);  // a doubled brace is text
      } else {
        advance(lexer);
      }
      found = true;
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = INTERPOLATION_CONTENT;
    return found && valid[INTERPOLATION_CONTENT];
  }

  // Patterns and replacements start right after the delimiter, blanks included.
  if (valid[PATTERN] || valid[PATTERN_CLOSE] || valid[REPLACEMENT]) {
    if (at_eol(lexer)) {
      return false;
    }
    if ((uint32_t)lexer->lookahead == s->delimiter) {
      if (valid[PATTERN_SEPARATOR]) {
        advance(lexer);
        lexer->result_symbol = PATTERN_SEPARATOR;
        return true;
      }
      if (!valid[PATTERN_CLOSE]) {
        return false;
      }
      advance(lexer);
      s->delimiter = 0;
      lexer->result_symbol = PATTERN_CLOSE;
      return true;
    }
    if (valid[PATTERN] && scan_pattern(s, lexer)) {
      lexer->result_symbol = PATTERN;
      return true;
    }
    if (valid[REPLACEMENT]) {
      // No collections here: the first unescaped delimiter ends it.
      while (!at_eol(lexer) && (uint32_t)lexer->lookahead != s->delimiter) {
        if (lexer->lookahead == '\\') {
          consume_escape(lexer);
        } else {
          advance(lexer);
        }
      }
      lexer->result_symbol = REPLACEMENT;
      return true;
    }
    return false;
  }

  // Block contents are not Vimscript, so they come before anything else.
  // At the end of the file there is nothing left of them; see below.
  if ((valid[HEREDOC_BODY] || valid[HEREDOC_END]) && !at_eof(lexer)) {
    if (valid[HEREDOC_BODY]) {
      HeredocResult result = scan_heredoc_body(s, lexer);
      if (result == HEREDOC_FOUND_BODY) {
        lexer->result_symbol = HEREDOC_BODY;
        return true;
      }
      if (result == HEREDOC_FOUND_END && valid[HEREDOC_END]) {
        s->marker_hash = 0;
        s->trim = false;
        lexer->result_symbol = HEREDOC_END;
        return true;
      }
      return false;
    }
    if (s->trim) {
      skip_blanks(lexer);
    }
    if (!consume_end_marker(s, lexer, true)) {
      return false;
    }
    s->marker_hash = 0;
    s->trim = false;
    lexer->result_symbol = HEREDOC_END;
    return true;
  }
  if (valid[KEYMAP_BODY] && !at_eof(lexer)) {
    while (!at_eof(lexer)) {
      advance(lexer);
    }
    lexer->result_symbol = KEYMAP_BODY;
    return true;
  }

  skip_blanks(lexer);
  if (valid[BLOCK_NEWLINE] && lexer->lookahead == '\n') {
    advance(lexer);
    if (s->marker_hash == 0) {
      s->marker_hash = hash_char(FNV_OFFSET, '.');  // `:lua <<` without a marker ends at a dot
    }
    lexer->result_symbol = BLOCK_NEWLINE;
    return true;
  }
  // Colons are ignored wherever a command can start. Those at the start of a
  // statement are nodes; anywhere else (after a modifier, a range or `:windo`)
  // they are skipped like blanks.
  if (valid[NAME_BASE] && lexer->lookahead == ':') {
    if (valid[COLON]) {
      advance(lexer);
      lexer->result_symbol = COLON;
      return true;
    }
    while (lexer->lookahead == ':' || is_blank(lexer->lookahead)) {
      lexer->advance(lexer, true);
    }
    // A colon with nothing after it is an empty range, which does nothing.
    if (valid[RANGE] && (at_eol(lexer) || lexer->lookahead == '|' || lexer->lookahead == '"')) {
      lexer->result_symbol = RANGE;
      return true;
    }
  }
  // The last line of the file ends there, with or without a line break.
  if (valid[LINE_END] && !s->ended && s->block_depth > 0 && at_eof(lexer)) {
    s->ended = true;
    lexer->result_symbol = LINE_END;
    return true;
  }
  // So do the blocks that are still open.
  if (valid[IMPLICIT_END] && at_eof(lexer)) {
    if (s->block_depth > 0) {
      s->block_depth--;
    }
    s->pending_end = true;
    lexer->result_symbol = IMPLICIT_END;
    return true;
  }
  if (at_eol(lexer)) {
    return false;
  }
  int32_t c = lexer->lookahead;

  if ((valid[AU_GROUP] || valid[AU_EVENT]) && c != '|' && c != '"') {
    return scan_au_word(lexer, valid);
  }
  if (valid[AU_OPTION] && c == '+') {
    // `++once` or `++nested`; anything else is the range of a command.
    advance(lexer);
    if (lexer->lookahead == '+') {
      advance(lexer);
      char word[8] = {0};
      unsigned len = 0;
      while (len < sizeof(word) - 1 && is_lower(lexer->lookahead)) {
        word[len++] = (char)lexer->lookahead;
        advance(lexer);
      }
      if (ends_au_word(lexer) && (strcmp(word, "once") == 0 || strcmp(word, "nested") == 0)) {
        lexer->result_symbol = AU_OPTION;
        return true;
      }
      return false;
    }
    lexer->mark_end(lexer);
    if (valid[RANGE]) {
      scan_range(lexer);
      lexer->result_symbol = RANGE;
      return true;
    }
    return false;
  }

  if (valid[GROUP_COMMA] && c == ',') {
    // A comma in a list of groups. One at the end of the command is ignored,
    // and so are repeated ones.
    while (lexer->lookahead == ',') {
      advance(lexer);
    }
    lexer->mark_end(lexer);
    while (is_blank(lexer->lookahead)) {
      advance(lexer);
    }
    bool trailing = at_eol(lexer) && !next_line_continues(lexer);
    if (trailing && !valid[GROUP_TRAILING_COMMA]) {
      return false;
    }
    lexer->result_symbol = trailing ? GROUP_TRAILING_COMMA : GROUP_COMMA;
    return true;
  }

  if (valid[PATTERN_OPEN] && !(s->flags & CMD_FLAG_NO_PATTERN) &&
      (is_pattern_delimiter(c) || ((s->flags & CMD_FLAG_ANY_DELIMITER) && !is_alnum(c)))) {
    s->delimiter = (uint32_t)c;
    advance(lexer);
    lexer->result_symbol = PATTERN_OPEN;
    return true;
  }
  if (valid[PATTERN_SEPARATOR] && c == '\\') {
    // `:s\/replacement/` uses the last search pattern.
    advance(lexer);
    c = lexer->lookahead;
    if (c != '/' && c != '?' && c != '&') {
      return false;
    }
    s->delimiter = (uint32_t)c;
    advance(lexer);
    lexer->result_symbol = PATTERN_SEPARATOR;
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
    uint64_t hash = FNV_OFFSET;
    int32_t word[4] = {0};  // for the parameters
    unsigned len = 0;
    while (!at_eol(lexer) && !is_blank(lexer->lookahead)) {
      hash = hash_char(hash, lexer->lookahead);
      if (len < 4) {
        word[len] = lexer->lookahead;
      }
      len++;
      advance(lexer);
    }
    lexer->mark_end(lexer);
    bool is_trim = len == 4 && word[0] == 't' && word[1] == 'r' && word[2] == 'i' && word[3] == 'm';
    bool is_eval = len == 4 && word[0] == 'e' && word[1] == 'v' && word[2] == 'a' && word[3] == 'l';
    if (valid[HEREDOC_PARAMETER] && (is_trim || is_eval)) {
      // `eval` is a parameter only if something follows; otherwise it is the
      // marker. `:lua << trim` ends at a dot.
      while (is_blank(lexer->lookahead)) {
        advance(lexer);
      }
      if (is_trim || !at_eol(lexer)) {
        s->trim = s->trim || is_trim;
        lexer->result_symbol = HEREDOC_PARAMETER;
        return true;
      }
    }
    if (!valid[HEREDOC_MARKER]) {
      return false;
    }
    s->marker_hash = hash;
    lexer->result_symbol = HEREDOC_MARKER;
    return true;
  }

  if (valid[HEREDOC_OPEN] && (c == '<' || c == '=')) {
    // `:lua << EOF` or `:let x =<< EOF`
    if (c == '=') {
      advance(lexer);
    }
    bool heredoc = lexer->lookahead == '<';
    if (heredoc) {
      advance(lexer);
      heredoc = lexer->lookahead == '<';
    }
    if (heredoc) {
      advance(lexer);
      lexer->result_symbol = HEREDOC_OPEN;
      return true;
    }
    if (!valid[ARG_LINE]) {
      return false;
    }
    // Not a heredoc: an ordinary argument starting with `<`, lexed below.
  }

  // Expressions
  if ((c == '"' || c == '\'') && (valid[STRING] || valid[STRING_OPEN])) {
    advance(lexer);
    if (consume_closed_string(lexer, c)) {
      lexer->result_symbol = STRING;
      return true;
    }
    // No closing quote on this line: the string continues on the next one,
    // or this is a comment.
    lexer->mark_end(lexer);
    if (valid[STRING_OPEN] && next_line_continues(lexer)) {
      s->quote = (uint8_t)c;
      lexer->result_symbol = STRING_OPEN;
      return true;
    }
    lexer->result_symbol = c == '"' && valid[COMMENT] ? COMMENT : STRING;
    return true;
  }
  if (c == '$' && valid[INTERPOLATION_START]) {
    advance(lexer);
    c = lexer->lookahead;
    if ((c != '"' && c != '\'') || s->interpolation_depth >= INTERPOLATION_MAX) {
      return false;
    }
    advance(lexer);
    s->interpolation[s->interpolation_depth++] = (uint8_t)c;
    lexer->result_symbol = INTERPOLATION_START;
    return true;
  }
  if (c == '{' && valid[LAMBDA_OPEN]) {
    // A lambda if a parameter list and an arrow follow: `{a, b -> a + b}`
    advance(lexer);
    lexer->mark_end(lexer);
    // The parameter list can continue on the next line.
    for (;;) {
      int32_t p = lexer->lookahead;
      if (is_alnum(p) || p == '_' || p == ',' || p == '.' || is_blank(p)) {
        advance(lexer);
      } else if (p != '\n' || !skip_line_continuation(lexer)) {
        break;
      }
    }
    if (lexer->lookahead != '-') {
      return false;
    }
    advance(lexer);
    if (lexer->lookahead != '>') {
      return false;
    }
    lexer->result_symbol = LAMBDA_OPEN;
    return true;
  }

  if (valid[ARG_USER]) {
    ArgumentsResult result = scan_user_arguments(lexer);
    if (result == ARGS_FOUND) {
      lexer->result_symbol = ARG_USER;
      return true;
    }
    if (result == ARGS_ARE_COMMENT && valid[COMMENT]) {
      lexer->result_symbol = COMMENT;
      return true;
    }
    return false;
  }

  if (valid[ARG_LINE]) {
    if (c == '|' && !s->arg_started && (s->flags & CMD_FLAG_NO_ARGUMENT_BAR)) {
      return false;
    }
    scan_raw(s, lexer, false, false);
    s->arg_started = true;
    lexer->result_symbol = ARG_LINE;
    return true;
  }

  if (valid[ARG_BAR] || valid[ARG_BAR_COMMENT]) {
    bool comment = !valid[ARG_BAR];
    // The name of a register can be `"`, and the key of `:wincmd` can also be `|`.
    // Both are text in a pattern that started on the line before, and anywhere
    // but after a pattern for `:ilist` etc.
    bool literal = ((s->flags & CMD_FLAG_PATTERN) &&
                    (s->delimiter != 0 || (s->flags & CMD_FLAG_FIND))) ||
                   (!s->arg_started && ((s->flags & CMD_FLAG_WINDOW_KEY) ||
                                        ((s->flags & CMD_FLAG_REGISTER) && c == '"')));
    if (c == '|' && !s->whole_line && !literal) {
      if (!(s->flags & CMD_FLAG_HELP_BAR)) {
        return false;
      }
      advance(lexer);
      if (!at_eol(lexer) && lexer->lookahead != '|') {
        return false;
      }
      lexer->mark_end(lexer);
    }
    if (s->whole_line || literal || !(comment && c == '"')) {
      scan_raw(s, lexer, true, comment);
      lexer->result_symbol = comment ? ARG_BAR_COMMENT : ARG_BAR;
      s->arg_started = true;
      return true;
    }
  }

  // Where a command can start, the arguments of the last one are over.
  if (c == '"' && valid[COMMENT] && (!s->no_comment || valid[NAME_BASE])) {
    consume_line(lexer);
    lexer->result_symbol = COMMENT;
    return true;
  }

  if (valid[NAME_BASE]) {
    if (c == '|') {
      return false;
    }
    if (valid[RANGE] && is_range_start(c)) {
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
