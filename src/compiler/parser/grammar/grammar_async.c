#include <rupa.h>

static int findTopLevel(Token *t, int a, int b, TokenType type) {
  int paren = 0, block = 0, brace = 0;
  for (int i = a; i < b; i++) {
    TokenType q = t->data[i].type;
    if (q == LPAREN)
      paren++;
    else if (q == RPAREN)
      paren--;
    else if (q == LBLOCK)
      block++;
    else if (q == RBLOCK)
      block--;
    else if (q == LBRACE)
      brace++;
    else if (q == RBRACE)
      brace--;
    else if (q == type && paren == 0 && block == 0 && brace == 0)
      return i;
  }
  return -1;
}

int grammarParseAsyncExpr(Request *r, int a, int b) {
  Token *t = r->tokens;
  if (a >= b || t->data[a].type != KEYWORD || strcmp(t->data[a].value, "async"))
    return GRAMMAR_NO_MATCH;

  /* Find "->" (then) after request expression */
  int arrow = findTopLevel(t, a + 1, b, ARROW);

  int requestEnd = arrow >= 0 ? arrow : b;
  int request = grammarParseExpr(r, a + 1, requestEnd);
  if (request < 0) return -1;

  int loaderId = -1;
  int timeoutId = -1;

  /* `async request -> {loader, timeout}` — satu-satunya bentuk `->` yang
   * valid untuk async. `->` di sini adalah grammar "then" biasa (bukan
   * block handler); isi `{}` SELALU pasangan (loader, timeout), dua slot
   * dipisah koma. loader = referensi ke function yang sudah dideklarasikan
   * terpisah; timeout = angka literal langsung atau referensi identifier
   * ke variabel yang sudah didefinisikan. `->` boleh tidak ada sama sekali
   * (mis. `users = async db.getUser()`), keduanya lalu tetap -1. */
  if (arrow >= 0) {
    int hs = arrow + 1;
    int he = b;
    while (hs < he && grammarIsWhitespace(t, hs))
      hs++;
    while (he > hs && grammarIsWhitespace(t, he - 1))
      he--;
    if (hs >= he || t->data[hs].type != LBRACE)
      return -1;

    int close = grammarMatchClose(t, hs, he, LBRACE, RBRACE);
    if (close < 0) return -1;

    int p = hs + 1;
    while (p < close && grammarIsWhitespace(t, p)) p++;
    if (p >= close || (t->data[p].type != IDENTIFIER && t->data[p].type != LITERAL_ID))
      return -1;
    int id1 = p;
    p++;
    while (p < close && grammarIsWhitespace(t, p)) p++;
    if (p >= close || t->data[p].type != COMMA)
      return -1;
    p++;
    while (p < close && grammarIsWhitespace(t, p)) p++;
    if (p >= close || (t->data[p].type != IDENTIFIER && t->data[p].type != LITERAL_ID &&
                       t->data[p].type != NUMBER))
      return -1;
    int id2 = p;
    p++;
    while (p < close && grammarIsWhitespace(t, p)) p++;
    if (p != close) return -1;

    loaderId = createId(r->node, t->data[id1].value);
    /* Timeout: angka literal langsung, atau referensi identifier */
    if (t->data[id2].type == NUMBER)
      timeoutId = createNumber(r->node, strtoll(t->data[id2].value, NULL, 10));
    else
      timeoutId = createId(r->node, t->data[id2].value);
    if (loaderId < 0 || timeoutId < 0) return -1;
  }

  return createAsync(r->node, request, -1, -1, loaderId, timeoutId);
}

/* `(await expr){loader, timeout}` — opsi loader/timeout menempel pada
 * await. loader: referensi identifier (`loader`) atau deklarasi inline
 * (`loader() { ... }`); timeout: angka literal atau referensi variabel.
 * Blok opsi wajib; `await expr` tanpa blok memakai grammar lama. */
int grammarParseAwaitOptions(Request *r, int a, int b) {
  Token *t = r->tokens;
  if (a >= b || t->data[a].type != LPAREN) return GRAMMAR_NO_MATCH;

  int close = grammarMatchClose(t, a, b, LPAREN, RPAREN);
  if (close < 0) return GRAMMAR_NO_MATCH;

  int inner = a + 1;
  while (inner < close && grammarIsWhitespace(t, inner)) inner++;
  if (inner >= close || t->data[inner].type != KEYWORD || !t->data[inner].value ||
      strcmp(t->data[inner].value, "await"))
    return GRAMMAR_NO_MATCH;

  int open = close + 1;
  while (open < b && grammarIsWhitespace(t, open)) open++;
  if (open >= b || t->data[open].type != LBRACE) return GRAMMAR_NO_MATCH;
  int end = grammarMatchClose(t, open, b, LBRACE, RBRACE);
  if (end < 0) return GRAMMAR_NO_MATCH;
  for (int i = end + 1; i < b; i++)
    if (!grammarIsWhitespace(t, i) && t->data[i].type != COMMENT) return GRAMMAR_NO_MATCH;

  int awaited = grammarParseAwaitExpr(r, inner, close);
  if (awaited < 0) return -1;
  /* Buang wrapper Await dari `(await expr)`: node opsi menyimpan
   * expression-nya langsung agar tidak ada await bersarang. */
  if (r->node->ast[awaited].type == NODE_AWAIT)
    awaited = r->node->ast[awaited].await.expression;

  int comma = -1, depth = 0;
  for (int i = open + 1; i < end; i++) {
    TokenType q = t->data[i].type;
    if (q == LPAREN || q == LBLOCK || q == LBRACE)
      depth++;
    else if (q == RPAREN || q == RBLOCK || q == RBRACE)
      depth--;
    else if (q == COMMA && depth == 0) {
      comma = i;
      break;
    }
  }
  if (comma < 0) return -1;

  int ls = open + 1, le = comma;
  while (ls < le && grammarIsWhitespace(t, ls)) ls++;
  while (le > ls && grammarIsWhitespace(t, le - 1)) le--;
  if (ls >= le) return -1;

  int loader = -1;
  if (t->data[ls].type == IDENTIFIER || t->data[ls].type == LITERAL_ID) {
    if (ls + 1 < le && t->data[ls + 1].type == LPAREN) {
      /* loader inline: `loader() { ... }` — deklarasi fungsi tanpa pub. */
      int pos = -1;
      loader = grammarParseFunction(r, ls, le, le, &pos);
      if (loader < 0) return -1;
    } else {
      loader = createId(r->node, t->data[ls].value);
    }
  }
  if (loader < 0) return -1;

  int ts = comma + 1, te = end;
  while (ts < te && grammarIsWhitespace(t, ts)) ts++;
  while (te > ts && grammarIsWhitespace(t, te - 1)) te--;
  if (ts >= te) return -1;

  int timeout = -1;
  if (t->data[ts].type == NUMBER)
    timeout = createNumber(r->node, strtoll(t->data[ts].value, NULL, 10));
  else if (t->data[ts].type == IDENTIFIER || t->data[ts].type == LITERAL_ID)
    timeout = createId(r->node, t->data[ts].value);
  if (timeout < 0) return -1;

  return createAwaitOptions(r->node, awaited, loader, timeout);
}

int grammarParseAwaitExpr(Request *r, int a, int b) {
  Token *t = r->tokens;
  if (a >= b || t->data[a].type != KEYWORD || strcmp(t->data[a].value, "await"))
    return GRAMMAR_NO_MATCH;

  /* await adalah prefix expression: operand-nya rantai postfix penuh
   * (member/call/subscript), berhenti di operator biner pertama:
   *   `await db.getUser()` berarti `await (db.getUser())`
   *   `await value != null` berarti `(await value) != null`
   * Member access TIDAK memotong operand — tanpa ini, `db.getUser()`
   * terpecah menjadi `(await db) . getUser()` dan call-nya gagal. */
  int paren = 0, block = 0, brace = 0, split = -1;
  for (int i = a + 1; i < b; i++) {
    TokenType q = t->data[i].type;
    if (q == LPAREN)
      paren++;
    else if (q == RPAREN)
      paren--;
    else if (q == LBLOCK)
      block++;
    else if (q == RBLOCK)
      block--;
    else if (q == LBRACE)
      brace++;
    else if (q == RBRACE)
      brace--;
    else if (paren == 0 && block == 0 && brace == 0 &&
             getPrecedence(&t->data[i]) >= 0) {
      split = i;
      break;
    }
  }

  int operandEnd = split >= 0 ? split : b;
  int operand = grammarParseExpr(r, a + 1, operandEnd);
  if (operand < 0) return -1;
  int awaited = createAwait(r->node, operand);
  if (awaited < 0 || split < 0) return awaited;

  int right = grammarParseExpr(r, split + 1, b);
  if (right < 0) return -1;
  return createBinary(r->node, &t->data[split], awaited, right);
}
