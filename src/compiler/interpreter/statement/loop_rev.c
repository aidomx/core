#include <rupa.h>

static bool evalRevCondition(long long value, long long bound, const char *op) {
  return !strcmp(op, ">") ? value > bound : value >= bound;
}

/*
 * interpretRevLoop — handles the `rev` range loop.
 *
 * `rev` always moves downward.  Only `>` and `>=` operators are accepted.
 * * Shorthand:
 *   i = 10; rev i  → i decrements first, run 9..0
 *
 * Explicit condition (identifier on left):
 *   i = 10; rev i > 0  → i decrements first, run 9..1
 *
 * Explicit condition (identifier on right):
 *   rev 10 > i  → i decrements first from 10, run 9..1
 */
InterpreterResult interpretRevLoop(Node *node, AstNode *ast, RuntimeEnv *env,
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
    /* Shorthand: `rev i` — use value as bound, start from bound. */
    name = identName(node, ast->loop.condition);
    if (name && semGet(env, name, &current) && current.type == VALUE_NUMBER) {
      bound = current.as.number;
      value = bound;
      preExisting = semFind(env, name) != NULL;
      semSet(env, name, valueNumber(value));
      range = true;
    }
  } else if (condition->type == NODE_BINARY) {
    op = condition->binary.op;
    /* Try identifier on left first: `rev i > 0`. */
    name = identName(node, condition->binary.left);
    if (name && rangeOperator(ast->loop.kind, op)) {
      InterpreterResult r =
          interpretNode(node, condition->binary.right, env, error);
      if (r.flow != FLOW_NORMAL)
        return r;
      if (r.value.type == VALUE_NUMBER) {
        bound = r.value.as.number;
        if (semGet(env, name, &current) && current.type == VALUE_NUMBER)
          value = current.as.number;
        else
          value = bound;
        preExisting = semFind(env, name) != NULL;
        range = true;
      }
    }
    /* Fallback: identifier on right: `rev 10 > i`.
     *
     * The literal on the left is the starting upper bound.  The operator
     * determines the floor: `>` → stop at 0 (exclusive), `>=` → stop at
     * -1 (inclusive of 0).  We set bound = 0 so evalRevCondition works
     * correctly, and start the counter at (left_value - 1). */
    if (!range) {
      name = identName(node, condition->binary.right);
      if (name && rangeOperator(ast->loop.kind, op)) {
        InterpreterResult r =
            interpretNode(node, condition->binary.left, env, error);
        if (r.flow != FLOW_NORMAL)
          return r;
        if (r.value.type == VALUE_NUMBER) {
          bound = 0;
          value = r.value.as.number;
          preExisting = semFind(env, name) != NULL;
          semSet(env, name, valueNumber(value));
          range = true;
        }
      }
    }
  }

  if (range) {
    /* Counter = variable user itu sendiri: kondisi dan decrement membaca
     * nilai variable saat itu, jadi body yang mengubah counter ikut
     * menentukan jumlah iterasi. Binding implisit di-unbind setelah loop
     * (print(i) => undefined). */
    semSet(env, name, valueNumber(value));
    for (;;) {
      if (semGet(env, name, &current) && current.type == VALUE_NUMBER)
        value = current.as.number;
      bool valid = op ? evalRevCondition(value, bound, op) : (value >= 0);
      if (!valid)
        break;

      InterpreterResult r = interpretNode(node, ast->loop.body, env, error);
      *last = r.value;

      if (r.flow == FLOW_RETURN || r.flow == FLOW_ERROR)
        return r;
      if (r.flow == FLOW_BREAK)
        break;

      /* Step: segmen ketiga header (`i -= 2`) GANTI decrement -1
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
      value--;
      semSet(env, name, valueNumber(value));
    }

    if (!preExisting)
      semUnsetLocal(env, name);
    return resultNormal(*last);
  }

  return resultNormal(valueNull());
}
