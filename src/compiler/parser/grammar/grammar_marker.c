#include <rupa.h>

/* Method marker grammar (design/new_class.txt poin 4/5): `@created` —
 * lexer mengemit AT + LITERAL_ID; unit ini menyusun NODE_MARKER yang
 * membungkus statement sesudahnya (method decl) sebagai value.
 *
 *   @created
 *   create(m: MonsterType) { ... }
 *
 * Marker dengan target memakai `:` — dipakai binding event view:
 *
 *   @onclick:abc
 *   handleClick(e: Event) { ... }
 *
 * Nama marker disimpan sebagai satu string `onclick:abc`, jadi consumer
 * (event registry) tetap melihat satu nama marker.
 *
 * Marker TIDAK berdiri sendiri sebagai statement eksekusi: consumer
 * (classBuildInstance dsb.) membaca NODE_MARKER di body class dan
 * mengaitkan marker ke method yang di-wrap. */

int grammarParseMarker(Request *r, int a, int b, int limit, int *pos) {
  (void)b;
  Token *t = r->tokens;

  if (t->data[a].type != AT)
    return GRAMMAR_NO_MATCH;
  if (a + 1 >= limit || t->data[a + 1].type != LITERAL_ID)
    return GRAMMAR_NO_MATCH;

  int name = parseAtom(r, &t->data[a + 1]);
  int after = a + 2;

  /* `:target` opsional. `@onclick:abc` → marker "onclick:abc". */
  int colon = after;
  while (colon < limit && grammarIsWhitespace(t, colon))
    colon++;
  if (colon < limit && t->data[colon].type == COLON) {
    int target = colon + 1;
    while (target < limit && grammarIsWhitespace(t, target))
      target++;
    if (target < limit && (t->data[target].type == IDENTIFIER ||
                           t->data[target].type == LITERAL_ID)) {
      const char *base = t->data[a + 1].value;
      const char *suffix = t->data[target].value;
      size_t size = strlen(base) + strlen(suffix) + 2;
      char *combined = malloc(size);
      if (!combined) return -1;
      snprintf(combined, size, "%s:%s", base, suffix);
      name = createString(r->node, combined, NODE_LITERAL_ID);
      free(combined);
      after = target + 1;
    }
  }

  /* Statement yang di-mark: baris berikutnya (method decl). */
  int p = after;
  while (p < limit && grammarIsWhitespace(t, p))
    p++;
  int value = -1;
  if (p < limit) {
    int mpos = p;
    int m = grammarParseStatement(r, &mpos, limit);
    if (m != GRAMMAR_NO_MATCH && m >= 0) {
      value = m;
      p = mpos; /* maju MELEWATI statement yang di-mark. */
    } else {
      p = after;
    }
  }

  *pos = p;
  return createMarker(r->node, name, value);
}
