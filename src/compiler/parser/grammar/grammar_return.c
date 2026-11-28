#include <rupa.h>

int grammarParseReturnKeyword(Request *r, int a, int b, int *pos) {
  Token *t = r->tokens;
  const char *k = t->data[a].value;

  if (strcmp(k, "return"))
    return GRAMMAR_NO_MATCH;

  /* The returned expression may span multiple lines, e.g.
   *   return {
   *     ok: true
   *   }
   * When the expression starts with an opening delimiter, extend b to the
   * matching close token (mirrors grammarParseAssignment). */
  int firstExpr = a + 1;
  while (firstExpr < r->tokens->length && grammarIsWhitespace(t, firstExpr))
    firstExpr++;

  /* `return (x) => { ... }` — body blok arrow ikut setelah `=>`. */
  if (firstExpr < r->tokens->length) {
    int depth = 0;
    for (int i = firstExpr; i < b; i++) {
      TokenType q = t->data[i].type;
      if (q == LPAREN || q == LBLOCK || q == LBRACE)
        depth++;
      else if (q == RPAREN || q == RBLOCK || q == RBRACE)
        depth--;
      else if (q == FAT_ARROW && depth == 0) {
        int bs = i + 1;
        while (bs < r->tokens->length && grammarIsWhitespace(t, bs))
          bs++;
        if (bs < r->tokens->length && t->data[bs].type == LBRACE) {
          int close = grammarMatchClose(t, bs, r->tokens->length, LBRACE, RBRACE);
          if (close >= 0 && close + 1 > b)
            b = close + 1;
        }
        break;
      }
    }
  }
  if (firstExpr < r->tokens->length) {
    TokenType ft = t->data[firstExpr].type;
    if (ft == LBRACE || ft == LPAREN || ft == LBLOCK) {
      TokenType close = (ft == LBRACE) ? RBRACE
                      : (ft == LPAREN) ? RPAREN : RBLOCK;
      int end = grammarMatchClose(t, firstExpr, r->tokens->length, ft, close);
      if (end >= 0 && end + 1 > b)
        b = end + 1;
    }
  }

  int e = grammarParseExpr(r, a + 1, b);
  *pos = b;
  /* return telanjang (tanpa ekspresi) sah: node RETURN dengan expression
   * -1, interpreter & IR mengembalikan null (foo(): void { return }). */
  if (e < 0) {
    *pos = b;
    return createReturn(r->node, -1);
  }
  return createReturn(r->node, e);
}
