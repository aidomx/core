#include <rupa.h>

/*
 * interpretForInLoop — `for c in chars: ...`
 *
 * Iterable dievaluasi SEKALI (snapshot), lalu binding diisi nilai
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
  const char *name = ast->loop.iterName;
  InterpreterResult iter = interpretNode(node, ast->loop.condition, env, error);
  if (iter.flow != FLOW_NORMAL) return iter;

  if (iter.value.type != VALUE_ARRAY) {
    if (error)
      addError(error, (ErrorInfo){.code = "TypeError",
                                  .message = "for in expects an array",
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_TYPE_MISMATCH});
    return resultFlow(FLOW_ERROR, valueNull());
  }

  RuntimeValue array = iter.value;
  bool preExisting = name && semFind(env, name) != NULL;

  for (int i = 0; i < array.as.array.length; i++) {
    if (name) semSet(env, name, array.as.array.items[i]);
    InterpreterResult r = interpretNode(node, ast->loop.body, env, error);
    *last = r.value;

    if (r.flow == FLOW_RETURN || r.flow == FLOW_ERROR) return r;
    if (r.flow == FLOW_BREAK) break;
  }

  if (name && !preExisting) semUnsetLocal(env, name);
  return resultNormal(*last);
}
