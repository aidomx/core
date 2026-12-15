#include <rupa.h>

void clearToken(Token *token, int capacity) {
  if (!token)
    return;

  /* Token strings are GC-owned (gcstrdup) — never free() them here or the
   * allocator mismatches and the heap corrupts. GC reclaims them. */
  for (int i = 0; i < token->length; i++) {
    token->data[i].value = NULL;
    token->data[i].safetyType = NULL;
    token->data[i].line = 0;
    token->data[i].row = 0;
    token->data[i].type = 0;
  }

  token->capacity = capacity;
  token->length = 0;
}

Token *createToken(int capacity) {
  Token *token = gcmall(sizeof(Token));

  if (token == NULL) {
    perror("Memory allocation failed.");
    exit(EXIT_FAILURE);
  }

  token->data = gccalloc(capacity, sizeof(DataToken));
  token->capacity = capacity;
  token->length = 0;

  return token;
}

int setSafetyType(State *state, int start, int end) {
  if (!state || start >= end)
    return -1;

  Buffer *buf = state->buffer;
  char *input = buf->value;

  for (int i = start; i < end; i++) {
    if (iscolon(input[i])) {
      end = i;
    }
  }

  return end;
}

int createTokenId(State *state, int start, int end) {
  if (!state)
    return -1;

  Buffer *buf = state->buffer;
  Editor *ed = state->repl->editor;
  Token *tokens = state->tokens;

  int _end = setSafetyType(state, start, end);
  char *id = getTokenId(buf->value, start, _end);

  start = _end + 1;
  char *safetyType = substring(buf->value, start, end);

  DataToken data = {.line = ed->lineNumber,
                    .row = ed->cursorCol,
                    .safetyType = NULL,
                    .type = IDENTIFIER,
                    .value = gcstrdup(id)};

  gcfree(id);

  if (safetyType) {
    data.safetyType = gcstrdup(safetyType);
    gcfree(safetyType);
  }

  return addToken(tokens, data);
}

int addToken(Token *tokens, DataToken data) {
  if (!tokens)
    return -1;

  if (tokens->length >= tokens->capacity) {
    size_t newCapacity = tokens->capacity * 2;
    DataToken *old_data =
        gcrealloc(tokens->data, sizeof(DataToken) * newCapacity);

    if (!old_data) {
      perror("Relocation of data is failed.");
      return -2;
    }

    memset(&old_data[tokens->length], 0,
           (newCapacity - tokens->capacity) * sizeof(DataToken));
    tokens->data = old_data;
    tokens->capacity = newCapacity;
  }

  tokens->data[tokens->length] = data;
  tokens->length++;

  return 0;
}

DataToken createDataToken(const char *input, const char *safetyType, TokenType tokenType,
                          int line, int row) {
  DataToken data = {.line = line,
                    .row = row,
                    .safetyType = safetyType ? gcstrdup(safetyType) : NULL,
                    .type = tokenType,
                    /* input may legitimately be NULL/empty (e.g. an empty
                     * `//` comment); strdup(NULL) is UB and segfaults. */
                    .value = input ? gcstrdup(input) : NULL};

  return data;
}
