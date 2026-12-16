#include <rupa.h>

/* ============================================================
 * grammar_try.c — try { ... } catch(error) { ... }
 *
 * Bentuk:
 *   try { body }
 *   try { body } catch(error) { handler }
 *   try { body } catch { handler }
 *
 * Token `try`/`catch` adalah KEYWORD. Block try dan block catch
 * diparse dengan grammarParseBlock (rentang `{`...`}`), lalu *pos
 * diarahkan ke token setelah `}` catch supaya statement berikutnya
 * diparse normal. `catch` boleh berada di baris baru setelah `}`.
 * ============================================================ */

/* Cari token pertama bertipe `want` mulai `from` (lewati NEWLINE/TAB). */
static int tryFindOpen(Request *r, int from, int limit, TokenType want) {
  Token *t = r->tokens;
  int p = from;
  while (p < limit && grammarIsWhitespace(t, p))
    p++;
  if (p < limit && t->data[p].type == want)
    return p;
  return -1;
}

int grammarParseTry(Request *r, int a, int b, int limit, int *pos) {
  (void)b;
  Token *t = r->tokens;
  if (a >= limit || t->data[a].type != KEYWORD)
    return GRAMMAR_NO_MATCH;

  const char *k = t->data[a].value;
  if (!k || strcmp(k, "try"))
    return GRAMMAR_NO_MATCH;

  int open = tryFindOpen(r, a + 1, limit, LBRACE);
  if (open < 0)
    return -1;
  int close = grammarMatchClose(t, open, limit, LBRACE, RBRACE);
  if (close < 0)
    return -1;

  int body = grammarParseBlock(r, open, close);
  if (body < 0)
    return -1;

  int p = close + 1;
  while (p < limit && grammarIsWhitespace(t, p))
    p++;

  /* catch wajib: try tanpa catch bukan statement yang sah. */
  if (p >= limit || t->data[p].type != KEYWORD || !t->data[p].value ||
      strcmp(t->data[p].value, "catch"))
    return -1;

  int handler = -1;
  const char *errorVar = NULL;
  {
    p++;
    while (p < limit && grammarIsWhitespace(t, p))
      p++;

    /* Parameter opsional: catch(error) atau catch. */
    if (p < limit && t->data[p].type == LPAREN) {
      int cp = grammarMatchClose(t, p, limit, LPAREN, RPAREN);
      if (cp < 0)
        return -1;
      int v = p + 1;
      while (v < cp && grammarIsWhitespace(t, v))
        v++;
      if (v < cp) {
        /* Nama variable bisa datang sebagai IDENTIFIER atau LITERAL_ID
         * (lexer kadang menandai kata tertentu sebagai literal id). */
        if (t->data[v].type != IDENTIFIER && t->data[v].type != LITERAL_ID)
          return -1;
        errorVar = t->data[v].value;
      }
      p = cp + 1;
      while (p < limit && grammarIsWhitespace(t, p))
        p++;
    }

    if (p >= limit || t->data[p].type != LBRACE)
      return -1;
    int cclose = grammarMatchClose(t, p, limit, LBRACE, RBRACE);
    if (cclose < 0)
      return -1;

    handler = grammarParseBlock(r, p, cclose);
    if (handler < 0)
      return -1;
    p = cclose + 1;
  }

  *pos = p;
  return createTry(r->node, body, errorVar, handler);
}
