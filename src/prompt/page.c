#include <rupa.h>

/**
 * @brief Halaman otomatis untuk rute `_` — `app.get('/', _)`.
 *
 * Konvensi file (relatif cwd, sama dengan aturan import `@`):
 *
 *   "/"          → app/main.rp
 *   "/about"     → app/about.rp, fallback app/about/main.rp
 *   "/a/b"       → app/a/b.rp,   fallback app/a/b/main.rp
 *   "/card/:id"  → app/card.rp,  fallback app/card/main.rp
 *
 * Halaman dijalankan penuh (top-level statement + import), lalu `main`
 * dipanggil dengan (req, res) — param opsional, sama dengan handler:
 *
 *   main(req, res) {
 *     render(r.id.title, "Hello")
 *   }
 *
 * Param boleh dikosongkan (`main()`); `req` dan `res` tetap tersedia
 * sebagai binding halaman. `res.body`/`res.status` yang ditulis halaman
 * langsung terlihat oleh pemanggil (entry list object shared), jadi tidak
 * perlu `return`. Return string juga diterima sebagai body, dan expression
 * statement terakhir (`render(...)`) otomatis dipakai sebagai body — jadi
 * `main(): void { render(...) }` sah tanpa `res.body =`/`return`.
 *
 * File di-parse ulang tiap request — perilaku dev server: simpan file,
 * request berikutnya langsung memakai versi baru tanpa restart.
 */

/* ==================== resolver path ==================== */

/* Route → path file halaman. false bila tidak ada kandidat yang ada. */
static bool pageResolvePath(const char *route, char *out, size_t cap) {
  if (!route || route[0] != '/') return false;
  if (strstr(route, "..")) return false;

  /* Susun path relatif per segmen; segmen `:param` dilewati supaya
   * `/card/:id` memakai app/card.rp / app/card/main.rp. */
  char rel[512];
  size_t used = 0;
  rel[0] = '\0';
  const char *src = route;
  while (*src == '/') src++;
  while (*src) {
    const char *end = strchr(src, '/');
    size_t len = end ? (size_t)(end - src) : strlen(src);
    if (len > 0 && src[0] != ':') {
      if (used > 0) {
        if (used + 1 >= sizeof(rel)) return false;
        rel[used++] = '/';
      }
      if (used + len >= sizeof(rel)) return false;
      memcpy(rel + used, src, len);
      used += len;
      rel[used] = '\0';
    }
    if (!end) break;
    src = end + 1;
  }

  char candidates[2][PATH_MAX];
  int count = 0;
  if (rel[0] == '\0') {
    snprintf(candidates[count++], PATH_MAX, "app/main.rp");
  } else {
    snprintf(candidates[count++], PATH_MAX, "app/%s.rp", rel);
    snprintf(candidates[count++], PATH_MAX, "app/%s/main.rp", rel);
  }

  struct stat st;
  for (int i = 0; i < count; i++)
    if (stat(candidates[i], &st) == 0 && S_ISREG(st.st_mode)) {
      snprintf(out, cap, "%s", candidates[i]);
      return true;
    }
  return false;
}

/* ==================== panggil main(req, res) ==================== */

/* Body main diakhiri expression statement (`render(...)`) atau memang
 * berupa ekspresi (`main() => render(...)`)? Nilainya dipakai sebagai
 * body halaman, jadi `render(...)` cukup sebagai statement terakhir —
 * tidak perlu `res.body =` dan tidak bentrok dengan `main(): void`
 * (yang hanya melarang `return <nilai>`). */
static bool pageBodyEndsWithExpression(Node *node, int body) {
  if (!node || body < 0 || body >= node->length) return true;
  AstNode *b = &node->ast[body];
  if (b->type != NODE_BLOCK) return true;
  if (b->block.length <= 0) return false;
  AstNode *last = &node->ast[b->block.statements[b->block.length - 1]];
  /* Call statement diparse langsung sebagai NODE_CALL (tanpa wrapper
   * expression statement), sedangkan ekspresi lain dibungkus RETURN
   * dengan explicitReturn=false. Keduanya expression statement. */
  if (last->type == NODE_CALL) return true;
  return last->type == NODE_RETURN && !last->asReturn.explicitReturn &&
         last->asReturn.expression >= 0;
}

static RuntimeValue pageCallEntry(RuntimeValue fn, RuntimeValue self,
                                  RuntimeValue req, RuntimeValue res,
                                  Error *error) {
  if (fn.type != VALUE_FUNCTION || !fn.as.function) return valueNull();
  RuntimeFunction *function = fn.as.function;

  RuntimeEnv *local = semCreateEnv(function->closure);
  if (!local) return valueNull();

  /* class main: construct() dipanggil dengan `this` = instance. */
  if (self.type == VALUE_OBJECT) semSet(local, "this", self);

  int argc = function->paramLength < 2 ? function->paramLength : 2;
  for (int i = 0; i < argc; i++) {
    int id = function->params[i];
    const char *name = NULL;
    if (id >= 0 && id < function->node->length) {
      AstNode *ast = &function->node->ast[id];
      if (ast->type == NODE_IDENTIFIER)
        name = ast->identifier.name;
      else if (ast->type == NODE_LITERAL_ID)
        name = ast->string.value;
      else if (ast->type == NODE_ANNOTATION && ast->annotation.name >= 0 &&
               ast->annotation.name < function->node->length &&
               function->node->ast[ast->annotation.name].type == NODE_IDENTIFIER)
        name = function->node->ast[ast->annotation.name].identifier.name;
    }
    if (name) semSet(local, name, i == 0 ? req : res);
  }

  InterpreterResult result = interpretNode(function->node, function->body, local, error);
  if (result.flow == FLOW_RETURN) return result.value;
  if (result.flow == FLOW_NORMAL && pageBodyEndsWithExpression(function->node, function->body))
    return result.value;
  return valueNull();
}

/* ==================== eksekusi halaman ==================== */

bool pageRun(const char *route, RuntimeValue req, RuntimeValue res, Error *error) {
  char path[PATH_MAX];
  if (!pageResolvePath(route, path, sizeof(path))) return false;

  Error *local_error = error ? error : createError(10);
  bool own_error = error == NULL;

  State *state = createGlobalState(1, false);
  if (!state || !state->buffer) {
    if (own_error) local_error = NULL;
    return false;
  }
  clearReplState(state->repl);
  clearInput(state->input);
  clearStateToken(state->tokens);
  clearStateContext(state->context);
  state->size = 0;
  analyzerReset();

  Buffer *buffer = state->buffer;
  if (!readfile(path, buffer)) {
    if (own_error) local_error = NULL;
    return false;
  }
  setSourceFilePath(path);
  addToHistory(state);
  addToInput(state);
  lexer(state);

  Flags *flags = state->input->flags;
  Token *tokens = state->tokens;
  if (!tokens || tokens->length == 0 || (flags && flags->isWaiting)) {
    printErrors(state->error);
    if (own_error) local_error = NULL;
    return false;
  }

  Request request = createRequestWithError(tokens, 10, state->error);
  Node *node = processGenerate(&request);
  if (!node || node->length <= 0 || !hasAstDeclarations(tokens)) {
    printErrors(state->error);
    if (own_error) local_error = NULL;
    return false;
  }

  int root = -1;
  for (int j = 0; j < node->length; j++)
    if (node->ast[j].type == NODE_PROGRAM) {
      root = j;
      break;
    }
  if (root < 0) {
    if (own_error) local_error = NULL;
    return false;
  }

  RuntimeEnv *env = semCreateEnv(NULL);
  if (!env) {
    if (own_error) local_error = NULL;
    return false;
  }
  stdlibInit(env);
  builtinsInit(env);
  testHelperInit(env);
  /* Binding halaman: `main()` tanpa param tetap bisa memakai req/res. */
  semSet(env, "req", req);
  semSet(env, "res", res);

  InterpreterResult top = interpretNode(node, root, env, local_error);
  if (top.flow == FLOW_ERROR || (local_error && local_error->size > 0)) {
    printErrors(local_error);
    if (local_error) local_error->size = 0;
    if (own_error) local_error = NULL;
    return true; /* halaman ada tetapi error — 500 ditangani pemanggil */
  }

  RuntimeValue main_val = valueNull();
  if (semGet(env, "main", &main_val)) {
    RuntimeValue returned = valueNull();
    bool has_entry = false;

    if (main_val.type == VALUE_FUNCTION && main_val.as.function) {
      returned = pageCallEntry(main_val, valueNull(), req, res, local_error);
      has_entry = true;
    } else if (main_val.type == VALUE_OBJECT) {
      /* class main: construct() adalah entry point, setara function main. */
      RuntimeValue ctor = valueNull();
      if (valueObjectGet(main_val, "construct", &ctor) &&
          ctor.type == VALUE_FUNCTION && ctor.as.function) {
        returned = pageCallEntry(ctor, main_val, req, res, local_error);
        has_entry = true;
      }
    }

    if (has_entry) {
      if (local_error && local_error->size > 0) {
        printErrors(local_error);
        local_error->size = 0;
      }
      /* Return string = body (kalau halaman tidak menulis res.body). */
      if (returned.type == VALUE_STRING && returned.as.string && returned.as.string[0]) {
        RuntimeValue current = valueNull();
        bool has_body = valueObjectGet(res, "body", &current) &&
                        current.type == VALUE_STRING && current.as.string &&
                        current.as.string[0];
        if (!has_body) valueObjectSet(&res, "body", valueString(returned.as.string));
      }
    }
  }

  if (own_error) local_error = NULL;
  return true;
}
