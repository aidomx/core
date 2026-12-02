#include <rupa.h>

/* Class grammar (design/new_class.txt): class TANPA keyword. Bentuk
 * `Name: Type { ... }` — penanda class adalah `: Type` (TypeNode yang
 * harus sudah dideklarasikan, mis. MonsterType) — dibedakan dari
 * annotation deklarasi variable oleh block body `{ ... }`, bukan
 * `= value`.
 *
 * Dua prefix opsional sekarang diterima:
 *   `pub Name: Type {}`         → deklarasi publik (export surface)
 *   `class Name: Type {}`       → keyword `class` eksplisit
 *   `pub class Name: Type {}`   → keduanya
 * Bentuk tanpa prefix tetap default dan sama sahnya. Keyword `class`
 * bersifat kontekstual (bukan token KEYWORD) supaya identifier bernama
 * `class` di posisi lain tidak berubah arti.
 *
 * Internal instantiation (langkah 2b): `c = Counter({value: 1})` —
 * nama class dipakai sebagai call dengan args. Args diteruskan ke
 * construct(args) otomatis (sifat optional: tanpa args construct
 * tetap dipanggil saat deklarasi). Parser menghasilkan NODE_CALL
 * biasa; dispatch runtime yang membedakan (nama = class terdaftar).
 *
 * Bentuk ini sampai grammar sebagai SATU token IDENTIFIER/LITERAL_ID
 * dengan .safetyType (lexer normalizer: "Name: Type" collapse; lihat
 * createTokenId di lexer/factory.c) diikuti LBRACE. grammarParseStruct
 * (IDENTIFIER + LBRACE langsung) tidak akan cocok karena token pertama
 * bukan identifier polos; unit ini intercept SEBELUM grammarParseStruct
 * di grammar.c. */
int grammarParseClass(Request *r, int a, int b, int limit, int *pos) {
  (void)b;
  Token *t = r->tokens;

  int i = a;
  bool isPub = false;
  bool hasKeyword = false;

  /* `pub` (design fn): deklarasi publik — ikut export surface module. */
  if (i < limit && t->data[i].type == KEYWORD && t->data[i].value &&
      !strcmp(t->data[i].value, "pub")) {
    isPub = true;
    i++;
  }

  /* `class` opsional: contextual identifier, hanya di posisi ini. */
  if (i < limit && !t->data[i].safetyType && t->data[i].value &&
      (t->data[i].type == IDENTIFIER || t->data[i].type == LITERAL_ID) &&
      !strcmp(t->data[i].value, "class")) {
    hasKeyword = true;
    i++;
  }

  if (i >= limit)
    return GRAMMAR_NO_MATCH;

  if (t->data[i].type != IDENTIFIER && t->data[i].type != LITERAL_ID)
    return GRAMMAR_NO_MATCH;

  /* `class Name {}` — keyword eksplisit boleh tanpa `: Type`/extends
   * (class kosong, orientasi presentation). Tanpa keyword bentuk ini
   * tetap struct dan tidak diambil alih. */
  if (hasKeyword && i + 1 < limit && t->data[i + 1].type == LBRACE &&
      !t->data[i].safetyType) {
    int close = grammarMatchClose(t, i + 1, limit, LBRACE, RBRACE);
    if (close < 0)
      return GRAMMAR_NO_MATCH;
    int name = parseAtom(r, &t->data[i]);
    int body = grammarParseBlock(r, i + 1, close);
    *pos = close + 1;
    return createClassDeclFull(r->node, name, -1, body, -1, isPub, true);
  }

  /* `main extends Monster {}` (design/new_class.txt): extends otomatis
   * menandai class — orientasi presentation, bukan derivation. Token:
   * IDENTIFIER KEYWORD(extends) IDENTIFIER LBRACE. Validitas parent
   * dicek saat runtime (classBuildInstance), bukan parsing. */
  if (i + 3 < limit && t->data[i + 1].type == KEYWORD && t->data[i + 1].value &&
      !strcmp(t->data[i + 1].value, "extends") &&
      (t->data[i + 2].type == IDENTIFIER || t->data[i + 2].type == LITERAL_ID) &&
      t->data[i + 3].type == LBRACE) {
    int close = grammarMatchClose(t, i + 3, limit, LBRACE, RBRACE);
    if (close < 0)
      return GRAMMAR_NO_MATCH;
    int name = parseAtom(r, &t->data[i]);
    int body = grammarParseBlock(r, i + 3, close);
    int parent = createTypeNode(r->node, t->data[i + 2].value);
    *pos = close + 1;
    return createClassDeclFull(r->node, name, -1, body, parent, isPub, hasKeyword);
  }

  /* Varian collapse lexer (defensive): safetyType "<name> extends <parent>". */
  if (t->data[i].safetyType && strstr(t->data[i].safetyType, "extends ")) {
    if (i + 1 >= limit || t->data[i + 1].type != LBRACE)
      return GRAMMAR_NO_MATCH;
    int close = grammarMatchClose(t, i + 1, limit, LBRACE, RBRACE);
    if (close < 0)
      return GRAMMAR_NO_MATCH;

    /* safetyType = "<name> extends <parent>". */
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", t->data[i].safetyType);
    char *sp = strstr(buf, " extends ");
    if (!sp)
      return GRAMMAR_NO_MATCH;
    *sp = 0;
    const char *cname = buf;
    const char *pname = sp + strlen(" extends ");
    /* Buang postfix array type jika ada (defensive). */
    char *brk = strchr(pname, '[');
    if (brk) *brk = 0;
    if (!*cname || !*pname)
      return GRAMMAR_NO_MATCH;

    /* Catatan: validitas parent TIDAK bisa dicek saat parsing —
     * registry class terisi saat runtime (interpretClass). Pencocokan
     * induk dilakukan di classBuildInstance (analyzerClassParent). */

    int name = parseAtom(r, &t->data[i]);
    int body = grammarParseBlock(r, i + 1, close);
    int parent = createTypeNode(r->node, pname);
    /* Class extends TANPA `: Type` — type = -1 (orientasi induk cukup). */
    *pos = close + 1;
    return createClassDeclFull(r->node, name, -1, body, parent, isPub, hasKeyword);
  }

  if (!t->data[i].safetyType || !*t->data[i].safetyType)
    return GRAMMAR_NO_MATCH;

  /* Body wajib block `{ ... }` — tanpa itu ini annotation variable
   * biasa (`x: number = 1`), biarkan grammar lain menangani. */
  if (i + 1 >= limit || t->data[i + 1].type != LBRACE)
    return GRAMMAR_NO_MATCH;

  int close = grammarMatchClose(t, i + 1, limit, LBRACE, RBRACE);
  if (close < 0)
    return GRAMMAR_NO_MATCH;

  int name = parseAtom(r, &t->data[i]);
  int type = createTypeNode(r->node, t->data[i].safetyType);
  int body = grammarParseBlock(r, i + 1, close);
  *pos = close + 1;
  return createClassDeclFull(r->node, name, type, body, -1, isPub, hasKeyword);
}
