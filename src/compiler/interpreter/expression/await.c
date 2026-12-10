#include <rupa.h>
#include <time.h>

/* Await: menunggu nilai promise lalu mengembalikan DATA-nya.
 *
 * `promise` di Rupa dievaluasi eager: fungsi `: promise` sudah selesai
 * saat call kembali, jadi await tidak memblokir apa pun — ia hanya
 * membuka handle `{status, data, error}` menjadi nilai hasil.
 *
 * Bentuk opsi `(await expr){loader, timeout}` menjalankan loader pada
 * fase AWAIT dan fase akhir (SUCCESS/ERROR), sejajar `async ... ->
 * {loader, timeout}`. Loader boleh identifier atau deklarasi inline.
 * Nilai non-handle (mis. `await 5`) dikembalikan apa adanya.
 */

static long awaitNowMs(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static bool isAsyncHandle(RuntimeValue v, RuntimeValue *status, RuntimeValue *data,
                          RuntimeValue *err) {
  if (v.type != VALUE_OBJECT) return false;
  if (!valueObjectGet(v, "status", status) || status->type != VALUE_STRING) return false;
  if (!valueObjectGet(v, "data", data)) return false;
  return valueObjectGet(v, "error", err);
}

/* Hasil yang dipilih loader lewat `resolve(...)` / `reject(...)`.
 * Loader menerima dua parameter (posisional): resolve lalu reject. */
typedef struct AwaitOutcome {
  bool resolved;
  bool rejected;
  RuntimeValue value;
} AwaitOutcome;

/* Konteks loader yang sedang jalan. Interpreter single-thread dan
 * resolve/reject hanya hidup selama body loader, jadi satu pointer + simpan
 * pointer sebelumnya (await bersarang) cukup. NULL = panggilan fase AWAIT:
 * resolve/reject diabaikan karena hasil belum final. */
static AwaitOutcome *g_awaitOutcome = NULL;

static InterpreterResult awaitResolveNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                            Error *error) {
  (void)env;
  (void)error;
  if (g_awaitOutcome) {
    g_awaitOutcome->resolved = true;
    g_awaitOutcome->rejected = false;
    g_awaitOutcome->value = argc > 0 ? argv[0] : valueNull();
  }
  return resultNormal(valueNull());
}

static InterpreterResult awaitRejectNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                           Error *error) {
  (void)env;
  (void)error;
  if (g_awaitOutcome) {
    g_awaitOutcome->rejected = true;
    g_awaitOutcome->resolved = false;
    g_awaitOutcome->value = argc > 0 ? argv[0] : valueNull();
  }
  return resultNormal(valueNull());
}

static const char *awaitParamName(Node *node, int id) {
  if (!node || id < 0 || id >= node->length) return NULL;
  AstNode *ast = &node->ast[id];
  if (ast->type == NODE_IDENTIFIER) return ast->identifier.name;
  if (ast->type == NODE_LITERAL_ID) return ast->string.value;
  return NULL;
}

/* Panggil loader dengan `this = handle`. loaderNode: IDENTIFIER
 * (referensi fungsi yang sudah ada) atau NODE_FUNCTION_DECL (inline,
 * yang ikut diinterpretNode agar binding-nya dibuat).
 *
 * Loader dipanggil langsung dengan frame sendiri supaya dua parameter
 * pertamanya bisa diikat ke `resolve`/`reject` (fungsi native). outcome
 * NULL = fase AWAIT: resolve/reject no-op. */
static void awaitCallLoader(Node *node, int loaderNode, RuntimeEnv *env, Error *error,
                            RuntimeValue handle, AwaitOutcome *outcome) {
  if (!node || loaderNode < 0 || loaderNode >= node->length) return;

  int nameId = loaderNode;
  AstNode *ln = &node->ast[loaderNode];
  if (ln->type == NODE_FUNCTION_DECL) {
    interpretNode(node, loaderNode, env, error);
    nameId = ln->function.name;
  }

  const char *name = awaitParamName(node, nameId);
  RuntimeValue fnValue = valueNull();
  if (name && semGet(env, name, &fnValue) && fnValue.type == VALUE_FUNCTION &&
      fnValue.as.function) {
    RuntimeFunction *fn = fnValue.as.function;
    RuntimeEnv *local = semCreateEnv(fn->closure ? fn->closure : env);
    if (!local) return;
    semSet(local, "this", handle);
    for (int i = 0; i < fn->paramLength; i++) {
      const char *pn = awaitParamName(fn->node, fn->params[i]);
      if (!pn) continue;
      if (i == 0)
        semSet(local, pn, valueNativeFunction("resolve", awaitResolveNative, 1));
      else if (i == 1)
        semSet(local, pn, valueNativeFunction("reject", awaitRejectNative, 1));
      else
        semSet(local, pn, valueNull());
    }

    AwaitOutcome *prev = g_awaitOutcome;
    g_awaitOutcome = outcome;
    interpretNode(fn->node, fn->body, local, error);
    g_awaitOutcome = prev;
    return;
  }

  semSet(env, "this", handle);
  int callId = createCall(node, nameId, NULL, 0);
  if (callId >= 0) interpretNode(node, callId, env, error);
}

InterpreterResult interpretAwait(Node *node, AstNode *ast, RuntimeEnv *env, Error *error) {
  if (!node || !ast || ast->type != NODE_AWAIT) return resultNormal(valueNull());

  int timeoutMs = -1;
  if (ast->await.timeout >= 0) {
    InterpreterResult tv = interpretNode(node, ast->await.timeout, env, error);
    if (tv.flow != FLOW_NORMAL) return tv;
    if (tv.value.type == VALUE_NUMBER)
      timeoutMs = (int)tv.value.as.number;
    else if (tv.value.type == VALUE_DECIMAL)
      timeoutMs = (int)tv.value.as.decimal;
  }

  bool hasLoader = ast->await.loader >= 0;
  if (hasLoader)
    awaitCallLoader(node, ast->await.loader, env, error,
                    valueAsyncHandle("AWAIT", valueNull(), valueNull()), NULL);

  long start = awaitNowMs();
  InterpreterResult inner = interpretNode(node, ast->await.expression, env, error);
  long elapsed = awaitNowMs() - start;
  if (inner.flow == FLOW_ERROR) return inner;

  RuntimeValue status, data, err;
  bool handle = isAsyncHandle(inner.value, &status, &data, &err);

  RuntimeValue out;
  RuntimeValue finalHandle;

  if (timeoutMs > 0 && elapsed >= timeoutMs) {
    finalHandle = valueAsyncHandle("ERROR", valueNull(), valueString("Request timed out"));
    out = valueString("Request timed out");
  } else if (handle) {
    finalHandle = inner.value;
    if (!strcmp(status.as.string, "ERROR"))
      out = err;
    else
      out = data;
  } else {
    finalHandle = valueAsyncHandle("SUCCESS", inner.value, valueNull());
    out = inner.value;
  }

  /* Fase akhir: loader boleh memilih hasil lewat resolve/reject. */
  AwaitOutcome outcome = {.resolved = false, .rejected = false, .value = valueNull()};
  if (hasLoader) awaitCallLoader(node, ast->await.loader, env, error, finalHandle, &outcome);

  if (outcome.rejected) {
    out = outcome.value;
  } else if (outcome.resolved) {
    out = outcome.value;
  }

  return resultNormal(out);
}
