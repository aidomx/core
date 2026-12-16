#include <rupa.h>

/*
 * Anonymous function — arrow:
 *
 *   f = (x) => x * 2
 *   f = (a, b) => { return a + b }
 *   f = x => x + 1
 *   f = () => { print("hi") }
 *
 * Node yang dihasilkan = NODE_FUNCTION_DECL dengan name = -1 (tanpa
 * binding). Di posisi ekspresi, interpreter mengembalikan closure
 * (VALUE_FUNCTION) tanpa menulis env; backend C memakai trampoline
 * IR_INTERP untuk node yang sama. Body ekspresi dibungkus
 * `{ return <expr> }` agar semantik return seragam dengan body blok.
 *
 * `=>` (FAT_ARROW) sudah ada di lexer dan belum dipakai grammar lain.
 */

/* Cari FAT_ARROW di top-level rentang [a,b). */
static int arrowFindToken(Token *t, int a, int b) {
  int depth = 0;
  for (int i = a; i < b; i++) {
    TokenType q = t->data[i].type;
    if (q == LPAREN || q == LBLOCK || q == LBRACE)
      depth++;
    else if (q == RPAREN || q == RBLOCK || q == RBRACE)
      depth--;
    else if (q == FAT_ARROW && depth == 0)
      return i;
  }
  return -1;
}

/* Satu parameter: `x`, `x: number` (termasuk token gabungan dari lexer),
 * opsional `const x` (immutable). */
static int arrowParseParam(Request *r, int start, int end, bool *isConst) {
  Token *t = r->tokens;
  if (isConst) *isConst = false;
  while (start < end && grammarIsWhitespace(t, start))
    start++;
  while (end > start && grammarIsWhitespace(t, end - 1))
    end--;
  if (start >= end)
    return -1;

  if (t->data[start].type == KEYWORD && t->data[start].value &&
      !strcmp(t->data[start].value, "const")) {
    if (isConst) *isConst = true;
    start++;
    while (start < end && grammarIsWhitespace(t, start))
      start++;
    if (start >= end)
      return -1;
  }

  int pid = grammarAnnotationFromSafetyType(r, start, -1);
  if (pid >= 0)
    return pid;

  /* COLON hanya pemisah `name: Type` bila bukan kolon ternary. */
  int sep = -1, qDepth = 0;
  for (int q = start; q < end; q++) {
    if (t->data[q].type == QUESTION_MARK) {
      qDepth++;
    } else if (t->data[q].type == COLON) {
      if (qDepth == 0) {
        sep = q;
        break;
      }
      qDepth--;
    }
  }
  if (sep >= 0) {
    int pn = grammarParseExpr(r, start, sep);
    int pt = grammarParseExpr(r, sep + 1, end);
    if (pn < 0 || pt < 0)
      return -1;
    return createAnnotation(r->node, pn, pt, -1);
  }

  return grammarParseExpr(r, start, end);
}

int grammarParseArrowFunction(Request *r, int a, int b) {
  Token *t = r->tokens;
  if (!r || !t || a < 0 || b <= a)
    return GRAMMAR_NO_MATCH;

  int arrow = arrowFindToken(t, a, b);
  if (arrow < 0)
    return GRAMMAR_NO_MATCH;

  /* Parameter: `( ... )` tepat sebelum `=>`, atau identifier tunggal. */
  int pStart = -1, pEnd = -1;
  if (t->data[a].type == LPAREN) {
    int close = grammarMatchClose(t, a, b, LPAREN, RPAREN);
    if (close < 0)
      return GRAMMAR_NO_MATCH;
    int after = close + 1;
    while (after < b && grammarIsWhitespace(t, after))
      after++;
    if (after != arrow)
      return GRAMMAR_NO_MATCH;
    pStart = a + 1;
    pEnd = close;
  } else if (t->data[a].type == IDENTIFIER || t->data[a].type == LITERAL_ID) {
    int after = a + 1;
    while (after < b && grammarIsWhitespace(t, after))
      after++;
    if (after != arrow)
      return GRAMMAR_NO_MATCH;
    pStart = a;
    pEnd = a + 1;
  } else {
    return GRAMMAR_NO_MATCH;
  }

  int *ps = NULL, n = 0;
  bool *pcs = NULL; /* sejajar ps: true = parameter `const` */
  int depth = 0, start = pStart;
  for (int j = pStart; j <= pEnd; j++) {
    TokenType q = (j < pEnd) ? t->data[j].type : UNKNOWN;
    if (j < pEnd) {
      if (q == LPAREN || q == LBLOCK || q == LBRACE)
        depth++;
      else if (q == RPAREN || q == RBLOCK || q == RBRACE)
        depth--;
    }
    if (j == pEnd || (q == COMMA && depth == 0)) {
      bool isConst = false;
      int pid = arrowParseParam(r, start, j, &isConst);
      if (pid >= 0) {
        grammarPushId(&ps, &n, pid);
        bool *grown = gcrealloc(pcs, sizeof(bool) * (size_t)n);
        if (grown) {
          pcs = grown;
          pcs[n - 1] = isConst;
        }
      }
      start = j + 1;
    }
  }

  /* Body: blok `{ ... }` atau ekspresi satu baris. */
  int bs = arrow + 1;
  while (bs < b && grammarIsWhitespace(t, bs))
    bs++;
  if (bs >= b)
    return GRAMMAR_NO_MATCH;

  int body = -1;
  if (t->data[bs].type == LBRACE) {
    int close = grammarMatchClose(t, bs, b, LBRACE, RBRACE);
    if (close < 0)
      return GRAMMAR_NO_MATCH;
    int after = close + 1;
    while (after < b && grammarIsWhitespace(t, after))
      after++;
    /* Body blok harus menghabiskan rentang ekspresi. */
    if (after != b)
      return GRAMMAR_NO_MATCH;
    body = grammarParseBlock(r, bs, close);
  } else {
    int expr = grammarParseExpr(r, bs, b);
    if (expr < 0 || expr == GRAMMAR_NO_MATCH)
      return GRAMMAR_NO_MATCH;
    int ret = createReturn(r->node, expr);
    if (ret < 0)
      return GRAMMAR_NO_MATCH;
    body = createBlock(r->node, &ret, 1);
  }

  if (body < 0)
    return GRAMMAR_NO_MATCH;

  int fid = createFunctionDeclFull(r->node, -1, ps, pcs, n, body, -1, false);
  if (fid >= 0) r->node->ast[fid].function.hasYield = grammarNodeHasYield(r->node, body);
  return fid;
}
