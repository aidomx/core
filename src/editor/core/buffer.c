#include <rupa.h>

Buffer *createBuffer(int capacity) {
  Buffer *buf = gcmall(sizeof(Buffer));
  buf->capacity = capacity;
  buf->length = 0;
  buf->value = gccalloc(capacity, sizeof(char));
  return buf;
}

/* bufferReserve — pastikan buffer muat `need` byte. Kapasitas digandakan
 * agar pertumbuhan source besar tetap O(n), dan dibatasi INT_MAX karena
 * length/capacity Buffer bertipe int. */
bool bufferReserve(Buffer *buffer, size_t need) {
  if (!buffer || need == 0)
    return false;
  if (buffer->value && need <= (size_t)buffer->capacity)
    return true;
  if (need > (size_t)INT_MAX)
    return false;

  size_t cap = buffer->value && buffer->capacity > 0 ? (size_t)buffer->capacity : 1;
  while (cap < need) {
    if (cap > (size_t)INT_MAX / 2) {
      cap = need;
      break;
    }
    cap *= 2;
  }

  char *grown = gcrealloc(buffer->value, cap);
  if (!grown)
    return false;

  buffer->value = grown;
  buffer->capacity = (int)cap;
  return true;
}

void insertChar(ReplState *repl, char c) {
  if (!repl)
    return;

  Buffer *buf = repl->buffer;
  Editor *ed = repl->editor;

  if (buf->length >= buf->capacity - 1)
    return;

  /*if (c == '\n') {*/

  /*int currentIndent = getCurrentIndent(repl);*/

  /*memmove(&buf->value[ed->cursorPos + 1], &buf->value[ed->cursorPos],*/
  /*buf->length - ed->cursorPos + 1);*/

  /*buf->value[ed->cursorPos] = c;*/
  /*buf->length++;*/
  /*buf->value[buf->length] = '\0';*/
  /*ed->cursorPos++;*/
  /*ed->cursorLine++;*/
  /*ed->cursorCol = 1;*/
  /*ed->indentLevel = currentIndent;*/

  /*if (ed->indentLevel > 0) {*/
  /*int spaces = ed->indentLevel * 2;*/
  /*for (int i = 0; i < spaces; i++) {*/
  /*if (buf->length >= buf->capacity - 1)*/
  /*break;*/

  /*memmove(&buf->value[ed->cursorPos + 1], &buf->value[ed->cursorPos],*/
  /*buf->length - ed->cursorPos + 1);*/

  /*buf->value[ed->cursorPos] = c;*/
  /*buf->length++;*/
  /*buf->value[buf->length] = '\0';*/
  /*ed->cursorPos++;*/
  /*ed->cursorLine++;*/
  /*ed->cursorCol++;*/
  /*}*/
  /*}*/
  /*}*/

  else {
    memmove(&buf->value[ed->cursorPos + 1], &buf->value[ed->cursorPos],
            buf->length - ed->cursorPos + 1);

    buf->value[ed->cursorPos] = c;
    buf->length++;
    buf->value[buf->length] = '\0';
    ed->cursorPos++;
    ed->cursorCol++;
  }

  refreshDisplay(repl);
}

void deleteChar(ReplState *repl) {
  if (!repl || !repl->buffer) return;

  Buffer *buf = repl->buffer;
  Editor *ed = repl->editor;

  /* Backspace at position 0 — try to restore previous line from stack */
  if (ed->cursorPos == 0) {
    if (editorPopLine(repl)) {
      refreshDisplay(repl);
    }
    return;
  }

  char deletedChar = buf->value[ed->cursorPos - 1];

  memmove(&buf->value[ed->cursorPos - 1], &buf->value[ed->cursorPos],
          buf->length - ed->cursorPos + 1);

  buf->length--;
  buf->value[buf->length] = '\0';
  ed->cursorPos--;
  ed->cursorCol--;

  if (deletedChar == '\n') {
    ed->cursorLine--;
    updateCursorLineInfo(repl);
  }

  refreshDisplay(repl);
}
