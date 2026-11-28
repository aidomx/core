#include <rupa.h>

static int findNewStart(History *h, int start, int end) {
  if (!h) return 0;

  int currentStart = start;
  for (int i = start; i < end; i++) {
    if (i < h->size - 1 && h->entries[i + 1]) currentStart = i + 1;
  }

  return currentStart;
}

/* inputReserve — pastikan content muat `need` byte (termasuk NUL).
 * contentCapacity tidak direset oleh clearInput agar state yang dipakai
 * ulang tidak mengalokasikan ulang dari nol. */
bool inputReserve(Input *input, size_t need) {
  if (!input || need == 0)
    return false;
  if (input->content && need <= (size_t)input->contentCapacity)
    return true;
  if (need > (size_t)INT_MAX)
    return false;

  size_t cap = input->content && input->contentCapacity > 0
                   ? (size_t)input->contentCapacity
                   : (size_t)MAX_BUFFER_SIZE;
  while (cap < need) {
    if (cap > (size_t)INT_MAX / 2) {
      cap = need;
      break;
    }
    cap *= 2;
  }

  char *grown = gcrealloc(input->content, cap);
  if (!grown)
    return false;

  input->content = grown;
  input->contentCapacity = (int)cap;
  return true;
}

Input *addToInput(State *state) {
  if (!state) return NULL;

  History *h = state->history;
  Input *input = state->input;

  // re-start by newline
  int start = findNewStart(h, 0, state->size);
  for (int i = start; i < state->size; i++) {
    char *buffer = h->entries[i];
    size_t len = strlen(buffer);

    if (!inputReserve(input, (size_t)input->length + len + 2)) {
      fprintf(stderr, "Input is too large.\n");
      return NULL;
    }

    memcpy(input->content + input->length, buffer, len);
    input->length += len;

    // add newline
    if (input->length > 0 && input->content[input->length - 1] != '\n')
      input->content[input->length++] = '\n';
  }

  // endof string
  if (input->length == 0) return NULL;
  input->content[input->length] = '\0';

  return input;
}

void processInput(State *state) {
  if (!state) return;

  if (state->isRepl) printf("\n");
  ReplState *repl = state->repl;
  Buffer *buffer = repl->buffer;

  if (buffer->length == 0 || isblank(*buffer->value)) return;

  if (strcmp(buffer->value, ".help") == 0) {
    help(true);
    return;
  }

  if (strcmp(buffer->value, ".clear") == 0) {
    clearScreen();
    welcomeMessage();
    repl->editor->lineNumber = 0;
    /*clearInput(state->input);*/
    /*clearReplState(repl);*/
    /*clearStateToken(state->tokens);*/
    return;
  }

  if (strcmp(buffer->value, ".exit") == 0) {
    state->isRepl = false;
    clearInput(state->input);
    clearReplState(repl);
    clearStateToken(state->tokens);
    return;
  }

  if (buffer->value[0] == '.') return;

  setIndent(repl);
  // Jika gagal menyimpan pada history hentikan
  if (!addToHistory(state)) return;
  // Hentikan jika transfer history pada input besar
  // mengalami kegagalan saat proses transmisi
  if (!addToInput(state)) return;

  lexer(state);

  Flags *flags = state->input->flags;
  Token *tokens = state->tokens;

  if (!flags->isWaiting && (tokens && tokens->length > 0)) {
    generateAst(tokens);
    /* Statement complete — clear tokens so next line starts fresh.
     * Safe for both REPL multiline and file mode: file calls
     * processInput once with the whole program, REPL calls it
     * per-line. */
    clearStateToken(state->tokens);
  }

  /* LexerError (token tak sah, mis. `#` non-hex) = fatal di jalur
   * -e/REPL juga. Cek SETELAH blok atas: lexer yang gagal me-rollback
   * tokens jadi kosong sehingga blok terlewati — tanpa ini error
   * ditelan dan exit diam-diam sukses. Print + reset size = pola
   * repl_input.c agar error tak ter-reprint stale antar baris. */
  if (state->error && state->error->size > 0) {
    printErrors(state->error);
    state->error->size = 0;
  }

  resetFlags(flags);
}
