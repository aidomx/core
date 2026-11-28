#include <rupa.h>

int grammarParseComment(Request *r, int a, int b, int *pos) {
  if (!r || a < 0 || b < 0 || a >= b) return GRAMMAR_NO_MATCH;

  Token *t = r->tokens;

  /* Lexer memancarkan SATU token COMMENT per komentar (tanpa token '/'
   * pembuka). Komentar hanya menjadi statement bila ia MEMBUKA statement;
   * komentar ekor (`x = 1 // c`) bukan statement dan tidak boleh menelan
   * kode di depannya — statement-nya sudah diurai grammar lain. */
  if (t->data[a].type != COMMENT) return GRAMMAR_NO_MATCH;

  /* Cabang HASHTAG dihapus: `#` bukan komentar lagi (design/next_print.txt
   * — hex color literal) dan lexer menolak `#` non-hex langsung, sehingga
   * token HASHTAG tak pernah ada di token stream. */
  const char *text = t->data[a].value;
  const char *safe = text ? text : "";
  int id;
  if (safe[0] == '/' && safe[1] == '*') {
    /* slash-star ... star-slash → NODE_BLOCK_COMMENT */
    id = createComment(r->node, safe, NODE_BLOCK_COMMENT);
  } else {
    /* // comment → NODE_INLINE_COMMENT */
    id = createComment(r->node, safe, NODE_INLINE_COMMENT);
  }

  if (id < 0) return GRAMMAR_NO_MATCH;
  *pos = b;

  return id;
}
