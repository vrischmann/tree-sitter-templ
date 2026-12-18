// Based on
// https://github.com/tree-sitter/tree-sitter-html/blob/master/src/scanner.c

#include <string.h>
#include <wctype.h>

#include "tree_sitter/parser.h"

// Helper struct to have multicharacter lookahead

#define LOOKAHEAD_BUFFER_SIZE 16

typedef struct {
  int buf[LOOKAHEAD_BUFFER_SIZE];
  size_t write_pos;
} LookaheadBuffer;

static void lookahead_buffer_init(LookaheadBuffer *buffer) {
  memset(&buffer->buf[0], 0, LOOKAHEAD_BUFFER_SIZE);
  buffer->write_pos = 0;
}

// static void lookahead_buffer_dump(LookaheadBuffer *buffer) {
//   printf("\"");
//   for (size_t i = 0; i < buffer->write_pos; i++) {
//     printf("%c", buffer->buf[i]);
//   }
//   printf("\"\n");
// }

static bool lookahead_buffer_find_char(LookaheadBuffer *buffer,
                                       bool (*callback)(int ch)) {
  for (size_t i = 0; i < buffer->write_pos; i++) {
    if (callback(buffer->buf[i])) {
      return true;
    }
  }

  return false;
}

// Tries to find the keyword `str` in the character stream of `lexer`.
//
// Since TSLexer doesn't allow backtracking and we need it to lookup
// different keywords, we have to implement backtracking ourselves.
//
// It's relatively simple:
// * if we have any buffered data, try it first
// * otherwise pull from the stream while simultaneously adding to the
// buffer
//
// The next call will have the buffer populated.
static bool lookahead_buffer_find_keyword(LookaheadBuffer *buffer,
                                          TSLexer *lexer, const char *str) {
  size_t length = strlen(str);

  // Compare buffered bytes against the keyword prefix. Never mutate `length`.
  size_t buffered = buffer->write_pos < length ? buffer->write_pos : length;
  for (size_t i = 0; i < buffered; i++) {
    if (buffer->buf[i] != str[i]) {
      return false;
    }
  }

  // The buffer already holds the full keyword.
  if (buffered == length) {
    return true;
  }

  // Fetch the remaining bytes from the lexer stream.
  const char *str_remaining = &str[buffered];
  size_t remaining = length - buffered;

  for (size_t i = 0; i < remaining; i++) {
    if (lexer->eof(lexer) || lexer->lookahead != str_remaining[i]) {
      return false;
    }

    buffer->buf[buffer->write_pos] = lexer->lookahead;
    buffer->write_pos++;

    lexer->advance(lexer, false);
  }

  return true;
}

//

enum TokenType {
  SWITCH_ELEMENT_TEXT_CHUNK,
  ELEMENT_TEXT_CHUNK,
  ELEMENT_COMMENT,
};

// The scanner carries no state between calls, so serialize/deserialize are no-ops.
typedef struct {
  char _unused;
} Scanner;

static unsigned serialize(Scanner *scanner, char *buffer) {
  (void)scanner;
  (void)buffer;
  return 0;
}

static void deserialize(Scanner *scanner, const char *buffer, unsigned length) {
  (void)scanner;
  (void)buffer;
  (void)length;
}

static bool is_element_text_terminator(int ch) {
  switch (ch) {
  case '<':
  case '{':
  case '}':
  case '\n':
    return true;
  }

  return false;
}

// Scans an entire HTML comment (<!-- ... -->) as a single token.
//
// Uses a small state machine to detect the first occurrence of "-->":
//   state 0: normal content
//   state 1: seen one '-'
//   state 2: seen two consecutive '-' (potential "-->")
//
// In state 2, seeing '>' closes the comment. Seeing another '-' keeps
// us in state 2 (the last two dashes could still form "-->"). Any other
// character resets to state 0.
static bool scan_element_comment(Scanner *scanner, TSLexer *lexer) {
  (void)scanner;

  lexer->result_symbol = ELEMENT_COMMENT;

  // Match the opening "<!--". The caller guarantees the first char is '<'.
  // If the full pattern doesn't match we return false and tree-sitter
  // resets the lexer position.
  const char *open = "<!--";
  for (size_t i = 0; i < 4; i++) {
    if (lexer->eof(lexer) || lexer->lookahead != open[i]) {
      return false;
    }
    lexer->advance(lexer, false);
  }
  lexer->mark_end(lexer);

  int state = 0;

  while (!lexer->eof(lexer)) {
    int ch = lexer->lookahead;

    if (state == 0) {
      if (ch == '-') {
        state = 1;
      }
    } else if (state == 1) {
      state = (ch == '-') ? 2 : 0;
    } else { // state == 2
      if (ch == '>') {
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        return true;
      }
      if (ch != '-') {
        state = 0;
      }
      // If ch == '-', stay in state 2: the last two dashes still
      // form a potential "-->".
    }

    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
  }

  // EOF without finding "-->".
  return false;
}

const char *statement_keywords[] = {
    // Comments
    "//",
    "/*",
    // Other statements
    "if ",
    "else ",
    "for ",
    "switch ",
    // Switch keywords
    "case ",
    "default:",
    "fallthrough",
};
const size_t statement_keywords_count =
    sizeof(statement_keywords) / sizeof(const char *) - 3;
const size_t switch_statement_keywords_count =
    sizeof(statement_keywords) / sizeof(const char *);

static bool scan_element_text(Scanner *scanner, TSLexer *lexer,
                              bool in_switch) {
  (void)scanner;

  int symbol = in_switch ? SWITCH_ELEMENT_TEXT_CHUNK : ELEMENT_TEXT_CHUNK;
  lexer->result_symbol = symbol;

  size_t keywords_count =
      (in_switch) ? switch_statement_keywords_count : statement_keywords_count;

  // Start by marking the end so the following calls to advance don't
  // increase the token size
  lexer->mark_end(lexer);

  LookaheadBuffer buffer;
  lookahead_buffer_init(&buffer);

  bool has_marked = false;
  size_t count = 0;
  bool prev_was_space = false;

  if (lexer->eof(lexer)) {
    return false;
  }

  // Stateless: decline if the chunk would start with import-continuation
  // punctuation, so the grammar can parse it as part of a component_import
  // (argument list, selector, index) or as a low-precedence punctuation token.
  // Exception: "..." (ellipsis) is scanned as text, since it commonly follows
  // an inline component import (e.g. "Loading @icon()..."). Without this
  // exception the grammar would try to parse the first '.' as a selector.
  {
    int la = lexer->lookahead;
    if (la == '.' || la == '(' || la == ')' || la == '[' || la == ']') {
      if (la == '.') {
        // Check for ellipsis "...". We advance to check; if it turns out
        // not to be "..." we return false, which causes tree-sitter to
        // reset the lexer position (no other scanner is valid for '.'
        // input, so scan() returns false).
        lexer->advance(lexer, false);
        if (lexer->eof(lexer) || lexer->lookahead != '.') {
          return false;
        }
        lexer->advance(lexer, false);
        if (lexer->eof(lexer) || lexer->lookahead != '.') {
          return false;
        }
        // Confirmed "...". Consume the third dot and mark the token end.
        // count is set to 3 so the token spans the ellipsis. Then fall
        // through to scan any remaining text after it.
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        count = 3;
        prev_was_space = false; // last char was '.', not a space
        goto scan_stream;
      }
      return false;
    }
  }

  // Detect if the node starts with a keyword that makes it a statement instead.
  for (size_t i = 0; i < keywords_count; i++) {
    const char *keyword = statement_keywords[i];

    // Since we're looking for a multicharacter token we need backtracking but
    // TSLexer doesn't provide it so we have to do it ourselves.
    if (lookahead_buffer_find_keyword(&buffer, lexer, keyword)) {
      goto done;
    }
  }

  // Try for a "@" which signals a component import expression. Decline (count
  // stays 0) so the grammar parses a component_import instead.
  if (lookahead_buffer_find_keyword(&buffer, lexer, "@")) {
    goto done;
  }

  // 2. We looked for a statement keyword but found none.

  // Process the remaining data in the buffer to look for terminator characters.
  if (lookahead_buffer_find_char(&buffer, is_element_text_terminator)) {
    goto done;
  }

  // Everything up to this
  count += buffer.write_pos;

  // 3. We looked for a terminator in the buffer but found none. Now we can
  // start processing the lexer stream itself.
  //
  // There's no need for backtracking here since we only need a single character
  // lookahead.

  // Update prev_was_space based on the last buffered character, so we can
  // detect an inline component import (@ preceded by whitespace) at the
  // buffer/stream boundary.
  if (buffer.write_pos > 0) {
    int last = buffer.buf[buffer.write_pos - 1];
    prev_was_space = (last == ' ' || last == '\t');
  }

scan_stream:
  while (!lexer->eof(lexer)) {
    if (is_element_text_terminator(lexer->lookahead)) {
      goto done;
    }

    // Stop before an inline component import: @ preceded by space or tab.
    // This lets the grammar parse a component_import instead of absorbing
    // the @ into the surrounding text.
    if (lexer->lookahead == '@' && prev_was_space) {
      goto done;
    }

    prev_was_space = (lexer->lookahead == ' ' || lexer->lookahead == '\t');
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    count++;
  }

done:

  if (count > 0) {
    lexer->mark_end(lexer);
    has_marked = true;
  }

  /* printf("done: %b, chars: %zu\n", has_marked, count); */

  return has_marked;
}

static bool scan(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
  while (!lexer->eof(lexer) && iswspace(lexer->lookahead)) {
    lexer->advance(lexer, true);
  }

  // Only try comment scanning when the input starts with '<'.
  // scan_element_comment may consume input during its '<!--' check, so on
  // failure we return false directly rather than falling through to the
  // text scanners (which would start from the wrong lexer position).
  // The parser will then use internal tokens for non-comment '<' input.
  if (valid_symbols[ELEMENT_COMMENT] && lexer->lookahead == '<') {
    return scan_element_comment(scanner, lexer);
  }

  if (valid_symbols[SWITCH_ELEMENT_TEXT_CHUNK] &&
      scan_element_text(scanner, lexer, true)) {
    return true;
  }

  if (valid_symbols[ELEMENT_TEXT_CHUNK] &&
      scan_element_text(scanner, lexer, false)) {
    return true;
  }

  return false;
}

void *tree_sitter_templ_external_scanner_create() {
  Scanner *scanner = (Scanner *)calloc(1, sizeof(Scanner));

  return scanner;
}

bool tree_sitter_templ_external_scanner_scan(void *payload, TSLexer *lexer,
                                             const bool *valid_symbols) {
  Scanner *scanner = (Scanner *)payload;
  return scan(scanner, lexer, valid_symbols);
}

unsigned tree_sitter_templ_external_scanner_serialize(void *payload,
                                                      char *buffer) {
  Scanner *scanner = (Scanner *)payload;
  return serialize(scanner, buffer);
}

void tree_sitter_templ_external_scanner_deserialize(void *payload,
                                                    const char *buffer,
                                                    unsigned length) {
  Scanner *scanner = (Scanner *)payload;
  deserialize(scanner, buffer, length);
}

void tree_sitter_templ_external_scanner_destroy(void *payload) {
  Scanner *scanner = (Scanner *)payload;
  free(scanner);
}
