#include <rupa.h>

static TokenType last_token_type(State *state) {
  if (!state || !state->tokens || state->tokens->length == 0) return UNKNOWN;
  return state->tokens->data[state->tokens->length - 1].type;
}

static bool parseComment(Token *t, const char *s, int *p, int end, int line) {
  char c = s[*p];
  char next = (*p + 1 < end) ? s[*p + 1] : 0;

  /* Single-line comment : // (design/next_print.txt Color print:
   * '#' dilepas dari peran komentar — kini token hex color literal
   * #abc / #aabbcc, diproses di bawah). */
  if (c == '/' && next == '/') {
    int start = *p;
    int pos = start + 2;
    while (pos < end && s[pos] != '\n')
      pos++;
    *p = pos;

    /* Komentar = SATU token COMMENT. Dulu ada addDelim('/') di sini,
     * tapi token '/' itu terbaca parser sebagai operator pembagian:
     * `x = 1 // c` diurai sebagai `x = 1 / <komentar>` → ekspresi
     * gagal, lalu grammar komentar menelan seluruh statement sehingga
     * `x = 1` hilang dari AST. Pemulaian komentar bukan operator. */
    char *str = substring(s, start + 2, pos);
    addToken(t, createDataToken(str, NULL, COMMENT, line, pos));

    return true;
  }

  /* Block comment: slash-star ... star-slash */
  if (c == '/' && next == '*') {
    int start = *p;
    /* Advance past opening block comment marker */
    (*p) += 2;

    /* Scan for closing block comment end marker */
    while (*p < end - 1) {
      if (s[*p] == '*' && s[*p + 1] == '/') {
        (*p) += 2; /* advance past end marker */
        char *str = substring(s, start, *p);
        addToken(t, createDataToken(str, NULL, COMMENT, line, *p));
        return true;
      }
      (*p)++;
    }
    /* Unterminated block comment — consume to end of input */
    char *str = substring(s, start, end);
    addToken(t, createDataToken(str, NULL, COMMENT, line, end));
    *p = end;
    return true;
  }

  return false;
}

/* ===== Pragma @unsafe:html =====
 *
 * Diterima tiga ejaan yang setara: @unsafe:html, `unsafe html`, dan
 * 'unsafe html'. Pragma harus berada sebelum kode: hanya boleh didahului
 * baris kosong, komentar //, dan baris import. Baris pragma tidak menjadi
 * token; lexer cukup melewatinya. Mengembalikan offset awal pragma, atau
 * -1 bila tidak ada. */
static const char *const kUnsafeHtmlPragma[] = {"@unsafe:html", "`unsafe html`", "'unsafe html'"};

static bool lineTrim(const char *s, int from, int to, int *a, int *b) {
  while (from < to && (s[from] == ' ' || s[from] == '\t' || s[from] == '\r'))
    from++;
  while (to > from && (s[to - 1] == ' ' || s[to - 1] == '\t' || s[to - 1] == '\r'))
    to--;
  *a = from;
  *b = to;
  return from < to;
}

static bool isPragmaLine(const char *s, int a, int b) {
  for (size_t i = 0; i < sizeof(kUnsafeHtmlPragma) / sizeof(kUnsafeHtmlPragma[0]); i++) {
    size_t len = strlen(kUnsafeHtmlPragma[i]);
    if ((size_t)(b - a) == len && !strncmp(s + a, kUnsafeHtmlPragma[i], len)) return true;
  }
  return false;
}

/* Cari baris pragma di mana pun (untuk mendeteksi pragma yang salah
 * tempat, mis. setelah kode). Mengembalikan offset awal baris atau -1. */
static int findPragmaLine(const char *s, int from, int end) {
  int pos = from;
  while (pos < end) {
    int eol = pos;
    while (eol < end && s[eol] != '\n')
      eol++;
    int a = pos, b = eol;
    if (lineTrim(s, a, b, &a, &b) && isPragmaLine(s, a, b)) return a;
    pos = eol < end ? eol + 1 : end;
  }
  return -1;
}

int findUnsafeHtmlPragma(const char *s, int end) {
  int pos = 0;
  while (pos < end) {
    int eol = pos;
    while (eol < end && s[eol] != '\n')
      eol++;
    int a = pos, b = eol;
    int next = eol < end ? eol + 1 : end;
    if (!lineTrim(s, a, b, &a, &b)) {
      pos = next;
      continue;
    }
    if (b - a >= 2 && s[a] == '/' && s[a + 1] == '/') {
      pos = next;
      continue;
    }
    if (isPragmaLine(s, a, b)) return a;
    /* Import boleh mendahului pragma. */
    if (b - a >= 7 && !strncmp(s + a, "import ", 7)) {
      pos = next;
      continue;
    }
    break;
  }
  return -1;
}

/* Deteksi `{ ... } =` di awal statement (object destructuring).
 * Tanpa ini lexer menganggap `{` sebagai block, lalu `x: p` di dalamnya
 * dimakan sebagai anotasi tipe (identifier x + safetyType p) sehingga
 * rename key:variabel tidak pernah sampai ke parser. */
static bool looksLikeObjectDestructure(const char *s, int open, int end) {
  if (!s || open < 0 || open >= end || s[open] != '{') return false;
  int depth = 0;
  int i = open;
  for (; i < end; i++) {
    char c = s[i];
    if (c == '\'' || c == '"' || c == '`') {
      char quote = c;
      i++;
      while (i < end && s[i] != quote) {
        if (s[i] == '\\' && i + 1 < end) i++;
        i++;
      }
      if (i >= end) return false;
      continue;
    }
    if (c == '{' || c == '[' || c == '(') depth++;
    else if (c == '}' || c == ']' || c == ')') {
      depth--;
      if (depth == 0) {
        if (c != '}') return false;
        i++;
        break;
      }
      if (depth < 0) return false;
    }
  }
  if (depth != 0) return false;
  while (i < end && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
  if (i >= end || s[i] != '=') return false;
  /* Bukan `==` / `=>`. */
  if (i + 1 < end && (s[i + 1] == '=' || s[i + 1] == '>')) return false;
  return true;
}

int processConstruct(State *state, int start, int end, bool *waiting) {
  if (!state || !state->input || !state->tokens || !waiting) return -1;

  const char *s = state->input->content;
  int p = start;
  StateContext *ctx = state->context;
  int brace = ctx ? ctx->brace : 0;
  int bracket = ctx ? ctx->bracket : 0;
  int paren = ctx ? ctx->paren : 0;
  bool expectValue = false;
  bool singleStatement = ctx && ctx->colon > 0;
  bool statementStarted = false;

  /* Pragma hanya dicari dari awal file; hasilnya idempoten saat
   * processConstruct dipanggil ulang untuk input yang belum lengkap. */
  int pragmaStart = start == 0 ? findUnsafeHtmlPragma(s, end) : -1;
  if (pragmaStart < 0 && start == 0) {
    /* Pragma yang ditulis setelah kode tidak berlaku. Jangan diamkan:
     * tanpa error, tag HTML berikutnya dibaca sebagai operator dan
     * statement hilang tanpa jejak. */
    int stray = findPragmaLine(s, 0, end);
    if (stray >= 0) {
      addSourceErrorAt(state->error, "LexerError",
                       "pragma @unsafe:html must be at the top of the file, before any code",
                       s, stray, ERR_UNEXPECTED_CHAR);
      return -1;
    }
  }
  if (pragmaStart >= 0 && state->input->flags) state->input->flags->unsafeHtml = true;
  bool htmlMode = state->input->flags && state->input->flags->unsafeHtml;

  /* Posisi baris/kolom dihitung inkremental: hanya byte antara lokasi
   * terakhir dan `p` saat ini yang dipindai. Versi lama mengulang dari
   * awal file untuk SETIAP token — O(n²) dan membuat file 1.200 baris
   * butuh ~1 detik hanya untuk lexing. `p` selalu maju di loop ini. */
  int line = 1, row = 1, locPos = 0;

  while (p < end) {
    char c = s[p];
    for (int i = locPos; i < p; i++) {
      if (s[i] == '\n') {
        line++;
        row = 1;
      } else {
        row++;
      }
    }
    locPos = p;
    state->input->line = line;
    state->input->row = row;

    if (c == ' ' || c == '\t' || c == '\r') {
      p++;
      continue;
    }

    /* Comments are tokenized by the lexer. After parseComment returns,
       *p points to the next character. Let the main loop handle it
       naturally so NEWLINE tokens are emitted as statement separators. */
    if (parseComment(state->tokens, s, &p, end, state->input->line)) {
      continue;
    }

    /* Baris pragma: izinkan HTML mentah untuk file ini, tanpa token. */
    if (pragmaStart >= 0 && p == pragmaStart) {
      setUnsafeHtmlMode(true);
      while (p < end && s[p] != '\n')
        p++;
      continue;
    }

    if (c == '\n') {
      /* `:` selalu membatasi body satu statement fisik, termasuk ketika
         statement berada di dalam `{ ... }`. Tangani lebih dulu sebelum
         newline biasa diabaikan karena brace depth. */
      if (singleStatement) {
        /* Keep physical statement boundaries in the token stream.  The smart
         * lexer may consider `:` bodies complete, but the parser still needs
         * NEWLINE to prevent the following statement being absorbed. */
        addDelim(state->tokens, '\n', NULL, state->input->line, p++);
        singleStatement = false;
        /* Body `:` sudah selesai di newline ini. Reset expectValue agar
         * newline berikutnya (mis. baris kosong) tidak menunggu value
         * setelah `return` telanjang. */
        expectValue = false;
        if (ctx) ctx->colon = 0;
        continue;
      }
      /* NEWLINE tetap penting sebagai batas statement di dalam `{ ... }`.
       * Array dan argument masih boleh multiline, sehingga hanya `[]` dan
       * `()` yang menyerap newline sebagai whitespace internal. Untuk object,
       * NEWLINE aman dipertahankan karena parser grammar sudah
       * memperlakukannya sebagai whitespace pada expression. */
      /* Newline inside arrays, argument lists, and object literals is
       * structural whitespace. A normal `{ ... }` block still keeps NEWLINE
       * as a statement boundary, while an object literal is identified by
       * objectDepth. This is especially important after a property comma:
       *
       *   people: People = {
       *     name: "rupa",
       *     age: 20
       *   }
       *
       * The comma expects the next value, but the physical newline must not
       * make the smart lexer think the expression is incomplete. */
      if (bracket || paren || (ctx && ctx->objectDepth > 0 && brace >= ctx->objectDepth)) {
        p++;
        continue;
      }
      if (expectValue && tokenTypeContinuesLine(last_token_type(state))) {
        /* Operator infix menunggu operand: `x = 1 +` lanjut di baris
         * berikutnya, bukan akhir statement. Hanya lanjut bila baris
         * berikutnya benar-benar diawali value — `}`/`)`/EOF tetap
         * dianggap input tidak lengkap, bukan ekspresi setengah jadi. */
        int q = p + 1;
        while (q < end && (s[q] == ' ' || s[q] == '\t' || s[q] == '\r'))
          q++;
        bool valueNext = q < end && s[q] != '\n' &&
                         (isalnum((unsigned char)s[q]) || s[q] == '_' || s[q] == '"' ||
                          s[q] == '\'' || s[q] == '(' || s[q] == '[' || s[q] == '{' ||
                          s[q] == '-' || s[q] == '+' || s[q] == '!' || s[q] == '~' ||
                          s[q] == '@' || s[q] == '#');
        if (valueNext) {
          p++;
          continue;
        }
      }
      if (expectValue) {
        /* Bare `return` diikuti newline: di file mode (non-REPL) tanpa
         * delimiter terbuka, newline mengakhiri statement — return
         * telanjang sah (mengembalikan null), dipakai untuk early-exit
         * (mis. `foo(): void { return }`). REPL tetap menunggu karena
         * kelanjutan multiline (`return {` dst.) disatukan di sana.
         * Cek token terakhir, bukan flag: `return 1` (last = NUMBER)
         * tetap jalur waiting lama. */
        Token *tk = state->tokens;
        bool bareReturn = tk && tk->length > 0 && tk->data[tk->length - 1].type == KEYWORD &&
                          !strcmp(tk->data[tk->length - 1].value, "return");
        /* brace > 0 sah: bare return memang hidup di dalam block body
         * fungsi, dan newline di block = boundary statement. Yang tidak
         * boleh: di dalam [] / () (newline hanya whitespace di sana). */
        if (bareReturn && !state->isRepl && !bracket && !paren) {
          addDelim(state->tokens, '\n', NULL, state->input->line, p++);
          expectValue = false;
          *waiting = false;
          continue;
        }
        *waiting = true;
        if (ctx) {
          ctx->brace = brace;
          ctx->bracket = bracket;
          ctx->paren = paren;
        }
        return p;
      }
      addDelim(state->tokens, '\n', NULL, state->input->line, p++);
      continue;
    }

    KeywordType keywordType = KEYWORD_NONE;
    int keywordNext = p;
    if (scanKeyword(s, p, end, &keywordType, &keywordNext)) {
      int next = processKeyword(state, keywordType, p, keywordNext, end, waiting);
      if (next < 0) return -1;
      p = next;
      /* Keywords that are followed by a value expression (return, async)
       * must leave expectValue true so that a subsequent '{' is recognised
       * as an object literal (objectDepth) rather than a block. */
      expectValue = (keywordType == KEYWORD_RETURN || keywordType == KEYWORD_ASYNC);
      if (singleStatement) statementStarted = true;
      continue;
    }

    /* Operator kata `and` / `or` — ekuivalen `&&` / `||`. Dulu kata ini
     * jatuh ke processIdentifier sehingga parser berhenti di operand kiri
     * dan sisa ekspresi (termasuk perbandingan) dibuang diam-diam:
     * `a == b and c == d` menjadi `a == b`. Hanya di posisi infix (token
     * sebelumnya operand); di posisi value kata itu tetap identifier,
     * sehingga `{and: 1}` dan `obj.and` tidak berubah. Cek token sebelumnya
     * dipakai karena setelah `{`/`,`/`:` expectValue bisa false pada object
     * literal. */
    TokenType prevToken = last_token_type(state);
    bool afterOperand = prevToken == IDENTIFIER || prevToken == LITERAL_ID ||
                        prevToken == NUMBER || prevToken == DECIMAL ||
                        prevToken == BOOLEAN || prevToken == STRING || prevToken == HTML ||
                        prevToken == RPAREN || prevToken == RBLOCK ||
                        prevToken == RBRACKET || prevToken == RBRACE;
    if (afterOperand && (isalpha((unsigned char)c) || c == '_')) {
      int q = p;
      while (q < end && (isalnum((unsigned char)s[q]) || s[q] == '_'))
        q++;
      int len = q - p;
      const char *wordOp = NULL;
      TokenType wordType = UNKNOWN;
      if (len == 3 && !strncmp(s + p, "and", 3)) {
        wordOp = "&&";
        wordType = LOGICAL_AND;
      } else if (len == 2 && !strncmp(s + p, "or", 2)) {
        wordOp = "||";
        wordType = LOGICAL_OR;
      }
      if (wordOp) {
        addToken(state->tokens, createDataToken(wordOp, NULL, wordType, state->input->line, p));
        p = q;
        expectValue = true;
        if (singleStatement) statementStarted = true;
        continue;
      }
    }

    /* File tanpa pragma: literal HTML utuh tetap dibaca sebagai operator
     * '<', sehingga dulu statement seperti `println(<h1>Hi</h1>)` hilang
     * tanpa jejak (exit 0, tanpa output). Beri warning sekali — bukan
     * error — lalu lanjutkan sebagai perbandingan agar `a < b` tetap
     * berperilaku sama. */
    if (c == '<' && !htmlMode && expectValue && state->input->flags &&
        !state->input->flags->warnedUnsafeHtml) {
      int probe = p;
      if (scanHtmlLiteral(s, p, end, &probe)) {
        state->input->flags->warnedUnsafeHtml = true;
        const char *file = getSourceFilePath();
        fprintf(stderr,
                "%s:%d:%d: warning: HTML literal requires @unsafe:html at the top of the "
                "file; '<' is treated as comparison\n",
                file ? file : "<input>", line, row);
      }
    }

    /* Literal HTML mentah: <h1>Hello</h1> → satu token HTML berisi teks
     * apa adanya (tanpa interpolasi `{...}`). Hanya di file ber-pragma
     * @unsafe:html, jadi operator `<` biasa tidak berubah arti. Posisi
     * setelah operand tetap diperlakukan sebagai perbandingan.
     */
    if (c == '<' && htmlMode && (isalpha((unsigned char)s[p + 1]) || s[p + 1] == '/' ||
                                 s[p + 1] == '!')) {
      bool afterOperandHtml = last_token_type(state) == IDENTIFIER ||
                              last_token_type(state) == LITERAL_ID ||
                              last_token_type(state) == NUMBER ||
                              last_token_type(state) == DECIMAL ||
                              last_token_type(state) == STRING ||
                              last_token_type(state) == HTML ||
                              last_token_type(state) == RPAREN ||
                              last_token_type(state) == RBLOCK ||
                              last_token_type(state) == RBRACE;
      int htmlNext = p;
      if (!afterOperandHtml && processHtmlLiteral(state, p, end, &htmlNext)) {
        p = htmlNext;
        expectValue = false;
        if (singleStatement) statementStarted = true;
        continue;
      }
    }

    if (isquote(c)) {
      int next = p;
      if (processString(state, p, end, &next, waiting) < 0) {
        if (*waiting) {
          if (ctx) {
            ctx->brace = brace;
            ctx->bracket = bracket;
            ctx->paren = paren;
          }
          return p;
        }
        return -1;
      }
      p = next;
      expectValue = false;
      if (singleStatement) statementStarted = true;
      continue;
    }

    if (isdigit((unsigned char)c)) {
      int next = p;
      if (processNumber(state, p, end, &next, waiting) < 0) {
        if (*waiting) {
          if (ctx) {
            ctx->brace = brace;
            ctx->bracket = bracket;
            ctx->paren = paren;
          }
          return p;
        }
        return -1;
      }
      p = next;
      expectValue = false;
      if (singleStatement) statementStarted = true;
      continue;
    }

    if (isalpha((unsigned char)c) || c == '_') {
      int next = p;
      if (processIdentifier(state, p, end, expectValue, &next) < 0) return -1;
      p = next;
      expectValue = false;
      if (singleStatement) statementStarted = true;
      continue;
    }

    if (c == '@') {
      /* Marker method (design/new_class.txt poin 4/5): `@created` —
       * emit AT lalu identifier yang mengikutinya sebagai LITERAL_ID.
       * Grammar (@grammar_marker.c) yang menyusun NODE_MARKER. */
      addDelim(state->tokens, '@', NULL, state->input->line, p);
      int q = p + 1;
      while (q < end && (s[q] == ' ' || s[q] == '\t' || s[q] == '\r'))
        q++;
      int we = q;
      while (we < end && (isalnum((unsigned char)s[we]) || s[we] == '_'))
        we++;
      if (we == q) return -1; /* @ tanpa nama */
      char *name = substring(s, q, we);
      if (!name) return -1;
      addToken(state->tokens, createDataToken(name, NULL, LITERAL_ID, state->input->line, q));
      gcfree(name);
      p = we;
      expectValue = false;
      continue;
    }

    if (c == '#') {
      /* Hex color literal (design/next_print.txt Color print):
       * #abc / #aabbcc -> token NUMBER (hex 24-bit). Bukan komentar
       * lagi — komentar satu baris memakai //, blok memakai slash-star. */
      int q = p + 1;
      while (q < end && isxdigit((unsigned char)s[q]))
        q++;
      int ndigits = q - (p + 1);
      if (ndigits == 3 || ndigits == 6) {
        long long rgb = 0;
        for (int i = p + 1; i < q; i++) {
          char h = s[i];
          int v = (h >= '0' && h <= '9')   ? h - '0'
                  : (h >= 'a' && h <= 'f') ? h - 'a' + 10
                                           : h - 'A' + 10;
          rgb = (rgb << 4) | v;
        }
        if (ndigits == 3) {
          /* #rgb -> #rrggbb (sejajar CSS) */
          long long r = (rgb >> 8) & 0xF, g = (rgb >> 4) & 0xF, b = rgb & 0xF;
          rgb = (r << 20) | (r << 16) | (g << 12) | (g << 8) | (b << 4) | b;
        }
        char value[32];
        snprintf(value, sizeof(value), "%lld", rgb);
        addToken(state->tokens,
                 createDataToken(value, NULL, NUMBER, state->input->line, p));
        expectValue = false;
        p = q;
        continue;
      }
      /* # bukan diikuti hex valid: hard failure — token HASHTAG tidak
       * pernah sah di rupa (komentar = // atau blok slash-bintang), dan
       * parser
       * diam-diam menelan token asing bila statement lain sukses
       * (trailing `x = 1 # zz`, `1 + # 2`). Tolak di lexer agar error
       * muncul di SEMUA pipeline: file, -e, REPL, dan blok. */
      return -1;
    }

    int next = p;
    if (strchr("()[]{}:,;", c)) {
      /* processDelimiter() mutates expectValue as a side effect (e.g. for
       * '{' it always resets it to false), so the pre-delimiter value must
       * be captured first. It tells us whether this '{' opens in a "value
       * position" (after '=', '(', '[', ',', ':') — which is exactly when a
       * brace is an object literal rather than a struct/function/block
       * body. Relying only on "previous token == ASSIGN" (as before) missed
       * every other value position: array elements, call arguments, and
       * nested object values, causing the lexer to misread their ':' as a
       * type-annotation/single-statement colon instead of a property
       * separator, and fail outright on non-word values like strings. */
      bool wasExpectingValue = expectValue;
      bool destructurePattern = c == '{' && looksLikeObjectDestructure(s, p, end);
      if (processDelimiter(state, p, end, &next, &brace, &bracket, &paren, &expectValue) < 0)
        return -1;
      if (ctx) {
        ctx->brace = brace;
        ctx->bracket = bracket;
        ctx->paren = paren;
        /* Reset marker return-type setelah '{' body dimakan — marker
         * hanya hidup untuk `): Type {` (grammar_function membaca). */
        if (c == '{') state->input->flags->isReturnType = false;
        if (c == '{') {
          TokenType previous = state->tokens->length > 1
                                   ? state->tokens->data[state->tokens->length - 2].type
                                   : UNKNOWN;
          ctx->inStruct =
              (previous == IDENTIFIER && paren == 0 && !state->input->flags->isAssignment)
                  ? 1
                  : ctx->inStruct;
          /* objectDepth GUGUS: object literal { di dalam () / [] (call
           * args, array elemen) juga harus menyerap newline — tanpa ini
           * properti `a: 1` multiline dibaca sebagai ANNOTATION statement
           * terpisah (bug: `o.set({\n a: 1\n})` hilang). Juga set saat
           * `wasExpectingValue` (value position) apapun delimiter luar. */
          ctx->objectDepth =
              (previous == ASSIGN || wasExpectingValue || paren > 0 || bracket > 0 ||
               destructurePattern)
                  ? brace
                  : ctx->objectDepth;
          if (ctx->inStruct) state->input->flags->isStructDecl = true;
        } else if (c == ':') {
          /* A colon inside an object is a property separator, not a
             single-statement marker. */
          if (ctx->objectDepth <= 0 || brace < ctx->objectDepth) {
            /* Return-type annotation (design/rupa_types_const_void_bigint.txt
             * poin 3): `foo(): void { }` / `foo(): number { }` — colon
             * langsung setelah ')' tutup parameter BUKAN colon-body
             * satu statement. Tandai & lewati: token ':' tetap diemit
             * (processDelimiter di atas), tapi jangan aktifkan
             * singleStatement agar `void { }` tidak dibaca sebagai body. */
            TokenType prev = state->tokens->length > 0
                                 ? state->tokens->data[state->tokens->length - 1].type
                                 : UNKNOWN;
            if (prev == RPAREN && paren == 0) {
              state->input->flags->isReturnType = true;
            } else {
              ctx->colon = 1;
              singleStatement = true;
            }
          }
        } else if (c == '}') {
          if (ctx->objectDepth > 0 && brace < ctx->objectDepth)
            ctx->objectDepth = brace > 0 ? brace : 0;
          if (ctx->inStruct && brace == 0) ctx->inStruct = 0;
          if (brace == 0) {
            ctx->colon = 0;
            singleStatement = false;
          }
        }
      }
      if (singleStatement && c != ':') statementStarted = true;
      p = next;
      continue;
    }

    if (strchr("=?!+-*/%|&<>^~.", c)) {
      bool opWaiting = false;
      if (processOperator(state, p, end, &next, &opWaiting) < 0) {
        *waiting = opWaiting;
        if (opWaiting) return next;
        return -1;
      }
      p = next;
      /* Most operators start or continue an expression and therefore expect
       * a value. Postfix update operators are complete statements by
       * themselves: `i++` / `i--` must be allowed to end at NEWLINE. */
      TokenType op = last_token_type(state);
      expectValue = op != INCREMENT && op != DECREMENT;
      /* `export *` / `import *` (design/ie.txt): star setelah keyword
       * module melengkapi statement — bukan operator yang menunggu
       * operand, statement boleh berakhir di NEWLINE/EOF. */
      if (op == STAR && state->tokens->length >= 2 &&
          state->tokens->data[state->tokens->length - 2].type == KEYWORD &&
          (!strcmp(state->tokens->data[state->tokens->length - 2].value, "export") ||
           !strcmp(state->tokens->data[state->tokens->length - 2].value, "import")))
        expectValue = false;
      if (singleStatement) statementStarted = true;
      continue;
    }

    return -1;
  }

  if (ctx) {
    ctx->brace = brace;
    ctx->bracket = bracket;
    ctx->paren = paren;
    ctx->colon = singleStatement ? 1 : 0;
  }

  if (singleStatement) {
    if (!statementStarted || expectValue || brace || bracket || paren) {
      *waiting = true;
      return p;
    }
    if (ctx) ctx->colon = 0;
    *waiting = false;
    return p;
  }

  if (brace || bracket || paren || expectValue) {
    /* EOF dengan expectValue: bare `return` tanpa newline di akhir file
     * tetap statement sah (file mode). Kondisi lain (assignment/operator
     * yang masih menunggu value, delimiter terbuka) tetap waiting. */
    Token *tk = state->tokens;
    bool bareReturn = expectValue && !bracket && !paren && !state->isRepl && tk && tk->length > 0 &&
                      tk->data[tk->length - 1].type == KEYWORD &&
                      !strcmp(tk->data[tk->length - 1].value, "return");
    /* `export *` / `import *` (design/ie.txt): star adalah bagian sah
     * statement module — bukan operator yang menunggu operand. */
    bool modStar = expectValue && !bracket && !paren && tk && tk->length >= 2 &&
                   tk->data[tk->length - 1].type == STAR &&
                   tk->data[tk->length - 2].type == KEYWORD &&
                   (!strcmp(tk->data[tk->length - 2].value, "export") ||
                    !strcmp(tk->data[tk->length - 2].value, "import"));
    if (!bareReturn && !modStar) {
      *waiting = true;
      return p;
    }
  }

  *waiting = false;
  return p;
}
