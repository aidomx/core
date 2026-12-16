#include <rupa.h>

int findLineStart(ReplState *repl) {
  if (!repl || !repl->buffer || !repl->editor)
    return 0;

  char *buf = repl->buffer->value;
  int pos = repl->editor->cursorPos;
  for (int i = pos - 1; i >= 0; i--) {
    if (buf[i] == '\n')
      return i + 1;
  }
  return 0;
}

int getCurrentIndent(ReplState *repl) {
  if (!repl || !repl->buffer)
    return 0;

  int indent = 0;
  char *buf = repl->buffer->value;
  int length = repl->buffer->length;
  int lineStart = findLineStart(repl);
  for (int i = lineStart; i < length; i++) {
    if (isspace(buf[i])) {
      indent++;
    }

    else if (istab(buf[i])) {
      indent += 4;
    }

    else
      break;
  }

  return indent;
}

int getOffsetIndent(ReplState *repl) {
  if (!repl || !repl->editor)
    return 0;

  int baseOffset = 0;
  int lineNums = 1;
  int n = repl->editor->lineNumber;
  while (n /= 10)
    lineNums++;

  baseOffset += lineNums + 1;
  if (repl->editor->indentLevel > 0) {
    baseOffset += repl->editor->indentLevel;
  }

  return baseOffset + repl->editor->cursorPos + 1;
}

/* Jumlah bracket yang masih terbuka dalam teks: `{}`, `[]`, dan `()`
 * (naif, sama seperti setIndent: bracket di string/komentar tidak
 * dikenali). */
static int braceDepthText(const char *s, int length) {
  int depth = 0;
  for (int i = 0; i < length; i++) {
    if (s[i] == '{' || s[i] == '[' || s[i] == '(')
      depth++;
    else if (s[i] == '}' || s[i] == ']' || s[i] == ')') {
      depth--;
      if (depth < 0)
        depth = 0;
    }
  }
  return depth;
}

/* updateIndent — hitung ulang indent baris yang SEDANG diketik dari
 * isi input terkumpul. Baris yang dimulai bracket penutup (`}`, `]`,
 * `)`) turun satu level, sehingga sejajar dengan pembukanya (0 spasi
 * untuk blok terluar), bukan tetap di indent aktif. Dipanggil tiap
 * refresh display, jadi mengetik/hapus bracket penutup langsung
 * memperbaiki indent. */
void updateIndent(ReplState *repl) {
  if (!repl || !repl->editor)
    return;

  int depth = 0;
  if (repl->state && repl->state->input && repl->state->input->content &&
      repl->state->input->length > 0)
    depth = braceDepthText(repl->state->input->content,
                           repl->state->input->length);

  /* Bracket di baris aktif TIDAK ikut dihitung: indent sebuah baris
   * ditentukan baris sebelumnya (seperti editor biasa), jadi baris
   * yang sedang diketik tidak bergeser saat `{`/`[`/`(` baru ditulis.
   * Pengecualian: bracket penutup di awal baris turun satu level. */
  if (repl->buffer && repl->buffer->length > 0) {
    const char *p = repl->buffer->value;
    int i = 0;
    while (i < repl->buffer->length && (p[i] == ' ' || p[i] == '\t'))
      i++;
    if (i < repl->buffer->length &&
        (p[i] == '}' || p[i] == ']' || p[i] == ')'))
      depth--;
  }

  if (depth < 0)
    depth = 0;
  repl->editor->indentLevel = depth;
}

void setIndent(ReplState *repl) {
  if (!repl || !repl->buffer || !repl->editor)
    return;

  Buffer *buf = repl->buffer;
  Editor *ed = repl->editor;

  char *ptr = buf->value;
  int length = buf->length;

  for (int i = 0; i < length; i++) {
    if (islparen(ptr[i]) || islblock(ptr[i])) {
      ed->indentLevel++;
    }

    else if (isrblock(ptr[i]) || isrparen(ptr[i])) {
      ed->indentLevel--;
      if (ed->indentLevel < 0)
        ed->indentLevel = 0;
    }
  }
}
