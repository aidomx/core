#include <rupa.h>

static bool evalForCondition(long long value, long long bound, const char *op) {
  return !strcmp(op, "<") ? value < bound : value <= bound;
}

/*
 * interpretForLoop — handles the `for` range loop.
 *
 * `for` always moves upward (counter starts at 0 or from the current value
 * for explicit conditions).  Only `<` and `<=` operators are accepted.
 *
 * Shorthand:
 *   i = 10; for i  → copy 10, i = 0, run 0..9
 *
 * Explicit condition (identifier on left):
 *   i = 0;  for i < 10  → uses current i, run until bound
 *
 * Explicit condition (identifier on right):
 *   for 10 < i  → uses 10 as bound, run 0..9
 */
InterpreterResult interpretForLoop(Node *node, AstNode *ast, RuntimeEnv *env,
                                   Error *error, RuntimeValue *last) {
  AstNode *condition = &node->ast[ast->loop.condition];
  const char *name = NULL;
  RuntimeValue current = valueNull();
  /* number 64-bit: counter loop long long. */
  long long bound = 0;
  long long value = 0;
  const char *op = NULL;
  bool range = false;
  /* Binding loop implisit (design loop): capture SEBELUM semSet pertama
   * yang men-set counter — semSet itu sendiri menciptakan binding. */
  bool preExisting = false;

  if (condition->type == NODE_IDENTIFIER ||
      condition->type == NODE_LITERAL_ID) {
    /* Shorthand: `for i` — use value as bound, start counter from 0. */
    name = identName(node, ast->loop.condition);
    if (name && semGet(env, name, &current) && current.type == VALUE_NUMBER) {
      bound = current.as.number;
      value = 0;
      preExisting = semFind(env, name) != NULL;
      semSet(env, name, valueNumber(value));
      range = true;
    }
  } else if (condition->type == NODE_BINARY) {
    op = condition->binary.op;
    /* Try identifier on left first: `for i < 10`. */
    name = identName(node, condition->binary.left);
    if (name && rangeOperator(ast->loop.kind, op)) {
      InterpreterResult r =
          interpretNode(node, condition->binary.right, env, error);
      if (r.flow != FLOW_NORMAL)
        return r;
      if (r.value.type == VALUE_NUMBER) {
        bound = r.value.as.number;
        if (semGet(env, name, &current) && current.type == VALUE_NUMBER)
          value = current.as.number == -1 ? bound : current.as.number;
        else
          value = 0;
        preExisting = semFind(env, name) != NULL;
        semSet(env, name, valueNumber(value));
        range = true;
      }
    }
    /* Fallback: identifier on right: `for 10 < i`. */
    if (!range) {
      name = identName(node, condition->binary.right);
      if (name && rangeOperator(ast->loop.kind, op)) {
        InterpreterResult r =
            interpretNode(node, condition->binary.left, env, error);
        if (r.flow != FLOW_NORMAL)
          return r;
        if (r.value.type == VALUE_NUMBER) {
          bound = r.value.as.number;
          if (semGet(env, name, &current) && current.type == VALUE_NUMBER)
            value = current.as.number;
          else
            value = 0;
          preExisting = semFind(env, name) != NULL;
          semSet(env, name, valueNumber(value));
          range = true;
        }
      }
    }
  }

  if (range) {
    /* Counter = variable user itu sendiri. Kondisi dan increment membaca
     * nilai variable saat itu, jadi body yang mengubah counter ikut
     * menentukan jumlah iterasi (`for i = 0; i < 5 { i += 2 }` = 2, 5).
     * Bila variable BELUM ada saat loop mulai, loop mendeklarasikannya
     * sendiri dan melepasnya lagi setelah loop (print(i) => undefined). */
    semSet(env, name, valueNumber(value));
    for (;;) {
      if (semGet(env, name, &current) && current.type == VALUE_NUMBER)
        value = current.as.number;
      bool valid = op ? evalForCondition(value, bound, op) : (value < bound);
      if (!valid)
        break;

      InterpreterResult r = interpretNode(node, ast->loop.body, env, error);
      *last = r.value;

      if (r.flow == FLOW_RETURN || r.flow == FLOW_ERROR)
        return r;
      if (r.flow == FLOW_BREAK)
        break;

      /* Step: segmen ketiga header (`i += 2`) GANTI increment +1
       * bawaan. Step membaca nilai counter saat itu. */
      if (ast->loop.step >= 0) {
        InterpreterResult s =
            interpretNode(node, ast->loop.step, env, error);
        if (s.flow == FLOW_RETURN || s.flow == FLOW_ERROR)
          return s;
        continue;
      }

      if (semGet(env, name, &current) && current.type == VALUE_NUMBER)
        value = current.as.number;
      value++;
      semSet(env, name, valueNumber(value));
    }

    /* Nilai akhir = nilai pertama yang gagal kondisi (mis. 5 untuk
     * `for i = 0; i < 5`), sama seperti variable biasa yang dinaikkan. */
    if (!preExisting)
      semUnsetLocal(env, name);
    return resultNormal(*last);
  }

  return resultNormal(valueNull());
}
