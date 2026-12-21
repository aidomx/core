#include <rupa.h>

/*
 * interpretForInLoop — `for c in chars`, `for k, v of chars`, dan
 * `rev k, v of chars`.
 *
 * Iterable dievaluasi SEKALI (snapshot), lalu binding diisi indeks/nilai
 * elemen per iterasi. Sama seperti range loop:
 *   - binding yang belum ada = milik loop, dilepas setelah loop;
 *   - binding yang sudah ada tetap hidup dengan nilai iterasi terakhir.
 * `break` / `continue` mengikuti alur loop biasa.
 *
 * Iterable saat ini hanya array; tipe lain = TypeError (backend IR
 * memakai index_get yang juga hanya mendukung array).
 */
InterpreterResult interpretForInLoop(Node *node, AstNode *ast, RuntimeEnv *env,
                                     Error *error, RuntimeValue *last) {
  const char *valueName = ast->loop.iterName;
  const char *indexName = ast->loop.iterIndexName;
  bool reverse = ast->loop.kind && !strcmp(ast->loop.kind, "forinrev");

  InterpreterResult iter = interpretNode(node, ast->loop.condition, env, error);
  if (iter.flow != FLOW_NORMAL) return iter;

  if (iter.value.type != VALUE_ARRAY) {
    if (error)
      addError(error, (ErrorInfo){.code = "TypeError",
                                  .message = "for in/of expects an array",
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_TYPE_MISMATCH});
    return resultFlow(FLOW_ERROR, valueNull());
  }

  RuntimeValue array = iter.value;
  bool valuePreExisting = valueName && semFind(env, valueName) != NULL;
  bool indexPreExisting = indexName && semFind(env, indexName) != NULL;
  int length = array.as.array.length;

  for (int step = 0; step < length; step++) {
    int i = reverse ? length - 1 - step : step;
    if (indexName) semSet(env, indexName, valueNumber(i));
    if (valueName) semSet(env, valueName, array.as.array.items[i]);

    InterpreterResult r = interpretNode(node, ast->loop.body, env, error);
    *last = r.value;

    if (r.flow == FLOW_RETURN || r.flow == FLOW_ERROR) return r;
    if (r.flow == FLOW_BREAK) break;
  }

  if (indexName && !indexPreExisting) semUnsetLocal(env, indexName);
  if (valueName && !valuePreExisting) semUnsetLocal(env, valueName);
  return resultNormal(*last);
}
