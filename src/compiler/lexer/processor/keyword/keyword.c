#include <rupa.h>

static const char *keyword_name(KeywordType type) {
  switch (type) {
  case KEYWORD_VOID:
    return "void";
  case KEYWORD_IF:
    return "if";
  case KEYWORD_ELSEIF:
    return "else if";
  case KEYWORD_ELSE:
    return "else";
  case KEYWORD_FOR:
    return "for";
  case KEYWORD_REV:
    return "rev";
  case KEYWORD_WHILE:
    return "while";
  case KEYWORD_PRINT:
    return "print";
  case KEYWORD_IMPORT:
    return "import";
  case KEYWORD_EXPORT:
    return "export";
  case KEYWORD_EXTENDS:
    return "extends";
  case KEYWORD_NAMESPACE:
    return "namespace";
  case KEYWORD_PUB:
    return "pub";
  case KEYWORD_ENUM:
    return "enum";
  case KEYWORD_CONST:
    return "const";
  case KEYWORD_RETURN:
    return "return";
  case KEYWORD_BREAK:
    return "break";
  case KEYWORD_CONTINUE:
    return "continue";
  case KEYWORD_ASYNC:
    return "async";
  case KEYWORD_AWAIT:
    return "await";
  case KEYWORD_CASE:
    return "case";
  case KEYWORD_DEFAULT:
    return "default";
  case KEYWORD_TRY:
    return "try";
  case KEYWORD_CATCH:
    return "catch";
  case KEYWORD_YIELD:
    return "yield";
  default:
    return NULL;
  }
}

int processKeyword(State *state, KeywordType type, int start, int next, int end, bool *waiting) {
  if (!state || !state->input || !state->tokens || !waiting) return -1;

  const char *s = state->input->content;
  const char *name = keyword_name(type);
  if (!name) return -1;

  addToken(state->tokens, createDataToken((char *)name, NULL, KEYWORD, state->input->line, start));
  state->input->keyword->type = type;
  switch (type) {
  case KEYWORD_IF:
    state->input->flags->isBlockIf = true;
    break;
  case KEYWORD_ELSEIF:
    state->input->flags->isBlockElseIf = true;
    break;
  case KEYWORD_ELSE:
    state->input->flags->isBlockElse = true;
    break;
  case KEYWORD_FOR:
    state->input->flags->isFor = true;
    break;
  case KEYWORD_REV:
    state->input->flags->isRev = true;
    break;
  case KEYWORD_WHILE:
    state->input->flags->isWhile = true;
    break;
  case KEYWORD_PRINT:
    state->input->flags->isPrint = true;
    break;
  case KEYWORD_IMPORT:
    state->input->flags->isImport = true;
    break;
  case KEYWORD_EXPORT:
    state->input->flags->isExport = true;
    break;
  case KEYWORD_EXTENDS:
    state->input->flags->isExtends = true;
    break;
  case KEYWORD_RETURN:
    state->input->flags->isReturn = true;
    break;
  case KEYWORD_ASYNC:
    state->input->flags->isAsync = true;
    break;
  case KEYWORD_AWAIT:
    state->input->flags->isAwait = true;
    break;
  case KEYWORD_CASE:
    state->input->flags->isCase = true;
    break;
  case KEYWORD_ENUM:
    /* enum Nama { ... } — token KEYWORD cukup; validasi body di grammar. */
    break;
  case KEYWORD_CONST:
    /* const x: number = 1 — token KEYWORD cukup; grammar yang
     * menyusun NODE_ASSIGN dengan isConst. */
    state->input->flags->isConst = true;
    break;
  case KEYWORD_VOID:
    /* void muncul sebagai return-type annotation: `foo(): void { }`.
     * Token KEYWORD cukup — tidak perlu flag khusus. */
    break;
  case KEYWORD_BREAK:
  case KEYWORD_CONTINUE:
  case KEYWORD_TRY:
  case KEYWORD_CATCH:
  case KEYWORD_YIELD:
    break;
  default:
    break;
  }

  int p = next;
  while (p < end && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r'))
    p++;

  /* Statements which require a following construct wait at EOI. */
  if (p >= end || s[p] == '\n') {
    switch (type) {
    case KEYWORD_IF:
    case KEYWORD_ELSEIF:
    case KEYWORD_FOR:
    case KEYWORD_REV:
    case KEYWORD_WHILE:
    case KEYWORD_PRINT:
    case KEYWORD_RETURN:
    /* `return` di akhir body: konstruk berikutnya ({ }) menyusul di
     * baris lain — tunggu, jangan anggap statement selesai. */
    case KEYWORD_IMPORT:
    case KEYWORD_EXPORT:
    case KEYWORD_EXTENDS:
    case KEYWORD_ASYNC:
    case KEYWORD_AWAIT:
    case KEYWORD_CASE:
    case KEYWORD_TRY:
    case KEYWORD_CATCH:
      *waiting = true;
      return next;
    case KEYWORD_ELSE:
      /* `else` may be a complete branch header only when its block follows. */
      *waiting = true;
      return next;
    default:
      break;
    }
  }

  *waiting = false;
  return p;
}
