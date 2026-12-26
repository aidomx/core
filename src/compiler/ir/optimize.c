#include <rupa.h>

/* ============================================================
 * optimize.c — peephole IR setelah rewrite.
 *
 * Pola panas `x op= y` (dan step loop `i = i + 1`) diturunkan builder
 * menjadi dua instruksi:
 *
 *   add   t15 <- sum, i
 *   store sum <- t15
 *
 * Instruksi store itu murni memindahkan temp hasil ke target: satu
 * dispatch + satu salinan RuntimeValue per iterasi. Pass ini menulis
 * hasil biner langsung ke target store dan membuang store tersebut,
 * selama temp hasil hanya dipakai oleh store itu (SSA-like single use).
 *
 * Cek const tidak hilang: untuk target non-temp instruksi diberi flag
 * checkedStore sehingga mesin memakai machineStoreCheckedFast (jalur
 * yang sama dengan IR_STORE) dan tetap melaporkan ConstError di node
 * assignment asal (storeNodeId).
 * ============================================================ */

/* Opcode biner yang handler-nya sudah menulis lewat machineSetFast —
 * hanya opcode inilah yang boleh di-fuse. */
static bool fusableBinary(IROpcode op) {
  switch (op) {
  case IR_ADD:
  case IR_SUB:
  case IR_MUL:
  case IR_DIV:
  case IR_MOD:
  case IR_EQ:
  case IR_NE:
  case IR_LT:
  case IR_LE:
  case IR_GT:
  case IR_GE:
    return true;
  default:
    return false;
  }
}

/* Apakah instruksi memakai `v` sebagai operand (bukan sebagai result)? */
static bool usesValue(IRInstruction *i, IRValue *v) {
  if (!i || !v) return false;
  switch (i->op) {
  case IR_CONST:
  case IR_LOAD:
  case IR_NEG:
  case IR_NOT:
    return i->data.unary.value == v;
  case IR_ADD:
  case IR_SUB:
  case IR_MUL:
  case IR_DIV:
  case IR_MOD:
  case IR_EQ:
  case IR_NE:
  case IR_LT:
  case IR_LE:
  case IR_GT:
  case IR_GE:
  case IR_AND:
  case IR_OR:
    return i->data.binary.left == v || i->data.binary.right == v;
  case IR_STORE:
    return i->data.store.value == v || i->data.store.target == v;
  case IR_MEMBER_GET:
    return i->data.member_get.object == v;
  case IR_MEMBER_SET:
    return i->data.member_set.object == v || i->data.member_set.value == v;
  case IR_INDEX_GET:
    return i->data.index_get.array == v || i->data.index_get.index == v;
  case IR_INDEX_SET:
    return i->data.index_set.array == v || i->data.index_set.index == v ||
           i->data.index_set.value == v;
  case IR_CALL:
    if (i->data.call.callee == v) return true;
    for (size_t k = 0; k < i->data.call.count; k++)
      if (i->data.call.args[k] == v) return true;
    return false;
  case IR_RETURN:
    return i->data.return_value.value == v;
  case IR_INTERP:
    return false; /* payload = node id, bukan IRValue */
  case IR_CHECK:
    return i->data.check.value == v;
  case IR_BRANCH:
    return i->data.branch.condition == v;
  case IR_ALLOC:
    return i->data.alloc.count == v;
  case IR_REALLOC:
    return i->data.realloc.pointer == v || i->data.realloc.size == v;
  case IR_FREE:
    return i->data.free.pointer == v;
  case IR_STRSLOT_GET:
    return i->data.strslot_get.pointer == v;
  case IR_STRSLOT_SET:
    return i->data.strslot_set.pointer == v || i->data.strslot_set.value == v;
  case IR_CAST:
    return i->data.cast.value == v;
  case IR_AWAIT:
    return i->data.unary.value == v;
  case IR_PROBE_ABSENT:
    return i->data.probe.target == v;
  case IR_UNBIND:
    return i->data.unbind.target == v || i->data.unbind.condition == v;
  case IR_MARK_PUB:
    return i->data.mark_pub.target == v;
  default:
    return false;
  }
}

/* Jumlah pemakaian temp di seluruh fungsi. */
static int valueUseCount(IRFunction *fn, IRValue *v) {
  int uses = 0;
  for (IRBlock *b = fn->first_block; b; b = b->next)
    for (IRInstruction *i = b->first; i; i = i->next)
      if (usesValue(i, v)) {
        uses++;
        if (uses > 1) return uses;
      }
  return uses;
}

static void optimizeFunction(IRFunction *fn) {
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    IRInstruction *prev = NULL;
    IRInstruction *i = b->first;
    while (i) {
      IRInstruction *next = i->next;
      if (next && next->op == IR_STORE && !next->data.store.isConst &&
          fusableBinary(i->op) && i->result &&
          i->result->kind == IR_VALUE_TEMP &&
          next->data.store.value == i->result &&
          valueUseCount(fn, i->result) == 1) {
        IRValue *target = next->data.store.target;
        i->checkedStore = target && target->kind != IR_VALUE_TEMP;
        i->storeNodeId = next->data.store.nodeId;
        i->result = target;
        /* Buang IR_STORE: hasil biner sudah ditulis ke target-nya. */
        i->next = next->next;
        if (b->last == next) b->last = i;
        next = i->next;
      }
      prev = i;
      i = next;
    }
    (void)prev;
  }
}

void irOptimize(IRModule *module) {
  if (!module) return;
  for (IRFunction *fn = module->first_function; fn; fn = fn->next)
    optimizeFunction(fn);
}
