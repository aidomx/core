#include <rupa.h>

int grammarParseAssignment(Request *r, int a, int b, int *pos) {
  Token *t = r->tokens;

  /* `const x: number = 1` / `const x = 1`: keyword const di-posisi a,
   * declaration sesungguhnya mulai a+1. Flag lexer isConst memberitahu
   * kata `const` sudah diproses — tapi karena posisi statement tetap a,
   * deteksi di sini berbasis token KEYWORD("const"). */
  bool isConst = false;
  if (t->data[a].type == KEYWORD && t->data[a].value &&
      !strcmp(t->data[a].value, "const")) {
    isConst = true;
    a++;
    while (a < b && grammarIsWhitespace(t, a))
      a++;
  }

  /* `pub x = 10` (design namespace): binding publik — ikut export
   * surface module. Boleh dikombinasikan dengan const. */
  bool isPub = false;
  if (t->data[a].type == KEYWORD && t->data[a].value &&
      !strcmp(t->data[a].value, "pub")) {
    isPub = true;
    a++;
    while (a < b && grammarIsWhitespace(t, a))
      a++;
  }

  /* Find the ASSIGN token at depth 0 to avoid matching '=' inside nested
   * parentheses/brackets/braces. */
  int assignPos = -1;
  for (int i = a + 1; i < b; i++) {
    if (t->data[i].type == ASSIGN) {
      assignPos = i;
      break;
    }
  }
  if (assignPos < 0) return GRAMMAR_NO_MATCH;

  /* Arrow RHS: `f = (x) => { ... }` / `f = x => { ... }` — body blok
   * ikut baris berikutnya. Tanpa ini b berhenti di `=>`/`{` dan body
   * arrow hilang (parameter tidak terikat, simbol body tak dikenal). */
  {
    int depth = 0;
    for (int i = assignPos + 1; i < b; i++) {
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

  /* If the expression after '=' starts with {, (, or [, it may span
   * multiple lines. Extend b to the matching close token. */
  int firstExpr = assignPos + 1;
  while (firstExpr < r->tokens->length && grammarIsWhitespace(t, firstExpr))
    firstExpr++;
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

  /* Destructuring: `[a, b] = expr` atau `{name, age} = expr`.
   * Pola harus berupa satu bracket/brace seimbang yang diikuti `=`.
   * Array: entry berurutan posisional. Object: `{key}` (nama sama) atau
   * `{key: var}` (rename). `...rest` hanya boleh di akhir pola. */
  if (t->data[a].type == LBLOCK || t->data[a].type == LBRACE) {
    bool isObject = t->data[a].type == LBRACE;
    TokenType closeType = isObject ? RBRACE : RBLOCK;
    int close = grammarMatchClose(t, a, assignPos, t->data[a].type, closeType);
    int after = close + 1;
    while (after < assignPos && grammarIsWhitespace(t, after)) after++;
    if (close > a && after == assignPos) {
      struct AstDestructureEntry *entries = NULL;
      int n = 0;
      bool ok = true;
      int i = a + 1;
      while (i < close && ok) {
        while (i < close && (grammarIsWhitespace(t, i) || t->data[i].type == COMMA)) i++;
        if (i >= close) break;
        bool rest = false;
        if (t->data[i].type == ELLIPSIS) {
          rest = true;
          i++;
          while (i < close && grammarIsWhitespace(t, i)) i++;
        }
        if (i >= close ||
            (t->data[i].type != IDENTIFIER && t->data[i].type != LITERAL_ID)) {
          ok = false;
          break;
        }
        const char *first = t->data[i].value;
        i++;
        while (i < close && grammarIsWhitespace(t, i)) i++;
        const char *key = NULL;
        const char *name = first;
        if (isObject) {
          key = first;
          if (i < close && t->data[i].type == COLON) {
            i++;
            while (i < close && grammarIsWhitespace(t, i)) i++;
            if (i >= close ||
                (t->data[i].type != IDENTIFIER && t->data[i].type != LITERAL_ID)) {
              ok = false;
              break;
            }
            name = t->data[i].value;
            i++;
          }
        }
        int index = isObject ? -1 : n;
        entries = gcrealloc(entries, sizeof(*entries) * (n + 1));
        entries[n++] = (struct AstDestructureEntry){.key = key,
                                                    .name = name,
                                                    .index = index,
                                                    .rest = rest};
        while (i < close && grammarIsWhitespace(t, i)) i++;
        if (rest) {
          /* rest harus entry terakhir. */
          if (i < close) {
            ok = false;
            break;
          }
          break;
        }
        if (i < close) {
          if (t->data[i].type != COMMA) {
            ok = false;
            break;
          }
          i++;
        }
      }
      if (!ok || n == 0) return -1;
      int rr = grammarParseExpr(r, assignPos + 1, b);
      if (rr < 0) return -1;
      *pos = b;
      int id = createDestructure(r->node, isObject, isConst, isPub, rr, entries, n);
      return id >= 0 ? id : -1;
    }
  }

  int rr = grammarParseExpr(r, assignPos + 1, b);
  if (rr < 0) return -1;

  /* Simple identifier target: name = expr */
  if (assignPos == a + 1 &&
      (t->data[a].type == IDENTIFIER || t->data[a].type == LITERAL_ID)) {
    int l = createId(r->node, t->data[a].value);
    int type = -1;
    if (t->data[a].type == IDENTIFIER && t->data[a].safetyType)
      type = createTypeNode(r->node, t->data[a].safetyType);
    *pos = b;
    if (l >= 0) {
      int id = isConst ? createAssignmentConst(r->node, l, type, rr, true)
                       : createAssignment(r->node, l, type, rr);
      if (id >= 0 && isPub)
        r->node->ast[id].assign.isPub = true;
      return id;
    }
    return -1;
  }

  /* Member / subscript target: obj.field = expr, arr[i] = expr */
  int target = grammarParsePostfixExpr(r, a, assignPos);
  if (target >= 0) {
    *pos = b;
    return createMemberAssign(r->node, target, rr);
  }

  return GRAMMAR_NO_MATCH;
}

int grammarParseConditionalAssignment(Request *r, int a, int b, int *pos) {
  Token *t = r->tokens;
  for (int i = a + 1; i < b; i++) {
    if (t->data[i].type != CONDITIONAL_ASSIGN)
      continue;
    int target = (i == a + 1 &&
                  (t->data[a].type == IDENTIFIER || t->data[a].type == LITERAL_ID))
                     ? createId(r->node, t->data[a].value)
                     : -1;
    int value = grammarParseExpr(r, i + 1, b);
    *pos = b;
    if (target >= 0 && value >= 0)
      return createConditionalAssignment(r->node, target, value);
    return -1;
  }
  return GRAMMAR_NO_MATCH;
}

int grammarParseExpressionStatement(Request *r, int a, int b, int *pos) {
  Token *t = r->tokens;

  /* Ekspresi call yang mengandung literal multiline ({ di dalam () atau
   * object/array literal langsung) MELINTASI batas baris — b (line-end)
   * terlalu pendek, sisa object terparse sebagai statement lain (bug:
   * `o.set({\n a: 1\n})` menghasilkan object kosong + Annotation liar).
   * Extend b ke penutup delimiter terluar bila a dimulai bentuk postfix. */
  {
    int d = a;
    while (d < b && grammarIsWhitespace(t, d))
      d++;
    if (d < b && (t->data[d].type == IDENTIFIER || t->data[d].type == LITERAL_ID ||
                  t->data[d].type == STRING || t->data[d].type == HTML)) {
      int j = d + 1;
      while (j < b && grammarIsWhitespace(t, j))
        j++;
      /* Rantai .member / (...) / [...] — cari delimiter terbuka pertama. */
      while (j < b) {
        if (t->data[j].type == DOT && j + 1 < b) {
          j += 2;
          continue;
        }
        break;
      }
      if (j < b && (t->data[j].type == LPAREN || t->data[j].type == LBRACE ||
                    t->data[j].type == LBLOCK)) {
        TokenType open = t->data[j].type;
        TokenType close = (open == LPAREN) ? RPAREN
                        : (open == LBRACE) ? RBRACE
                                           : RBLOCK;
        int end = grammarMatchClose(t, j, r->tokens->length, open, close);
        if (end >= 0 && end + 1 > b)
          b = end + 1;
      }
    }
  }

  int e = grammarParseExpr(r, a, b);
  *pos = b;
  return e >= 0 ? createExpressionStatement(r->node, e) : -1;
}
