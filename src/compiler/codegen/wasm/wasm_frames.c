/* wasm_frames.c — konstanta, frame map, presence, global modul. */
#include "wasm_backend_internal.h"

/* ==================== Konstanta & frame map ==================== */

void constAdd(ConstList *cl, IRValue *v) {
  if (!v || v->kind != IR_VALUE_CONSTANT) return;
  for (size_t i = 0; i < cl->count; i++)
    if (cl->items[i].v == v) return;
  if (cl->count == cl->cap) {
    size_t next = cl->cap ? cl->cap * 2 : 16;
    Const *grown = realloc(cl->items, next * sizeof(*grown));
    if (!grown) return;
    cl->items = grown;
    cl->cap = next;
  }
  Const *c = &cl->items[cl->count++];
  memset(c, 0, sizeof(*c));
  c->v = v;
  if (v->data.constant.kind == IR_CONST_STRING) {
    RuntimeValue sv = valueStringLiteral(v->data.constant.as.string);
    const char *s = sv.as.string ? sv.as.string : "";
    c->len = (uint32_t)strlen(s);
    c->bytes = malloc(c->len + 1);
    if (c->bytes) {
      memcpy(c->bytes, s, c->len);
      c->bytes[c->len] = '\0';
    }
  }
}

void collectConstsValue(ConstList *cl, IRValue *v) {
  if (v && v->kind == IR_VALUE_CONSTANT) constAdd(cl, v);
}

void fmInit(FrameMap *m) { memset(m, 0, sizeof(*m)); }

void fmFree(FrameMap *m) {
  free(m->vars);
  free(m->pres);
  memset(m, 0, sizeof(*m));
}

int fmAddPres(FrameMap *m, const char *name, bool isParam) {
  if (!name) return -1;
  for (size_t i = 0; i < m->presCount; i++) {
    if (!strcmp(m->pres[i].name, name)) {
      if (isParam) m->pres[i].isParam = true;
      return (int)i;
    }
  }
  if (m->presCount == m->presCap) {
    size_t next = m->presCap ? m->presCap * 2 : 8;
    PresVar *grown = realloc(m->pres, next * sizeof(*grown));
    if (!grown) return -1;
    m->pres = grown;
    m->presCap = next;
  }
  int idx = (int)m->presCount++;
  m->pres[idx].name = name;
  m->pres[idx].isParam = isParam;
  return idx;
}

int fmPresIdx(FrameMap *m, const char *name) {
  if (!name) return -1;
  for (size_t i = 0; i < m->presCount; i++)
    if (!strcmp(m->pres[i].name, name)) return (int)i;
  return -1;
}

int fmIndexByName(FrameMap *m, const char *name) {
  if (!name) return -1;
  for (size_t i = 0; i < m->count; i++) {
    IRValue *v = m->vars[i].v;
    if (v && v->data.name && !strcmp(v->data.name, name)) return (int)i;
  }
  return -1;
}

int fmEnvIdx(FrameMap *m, IRValue *v) {
  if (!m || !v) return -1;
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->vars[i].envIdx;
  return -1;
}

IRValue *fmValueByName(FrameMap *m, const char *name) {
  if (!m || !name) return NULL;
  for (size_t i = 0; i < m->count; i++) {
    IRValue *v = m->vars[i].v;
    if (v && v->data.name && !strcmp(v->data.name, name)) return v;
  }
  return NULL;
}

uint32_t fmAdd(FrameMap *m, IRValue *v, bool isParam, bool *ok) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->vars[i].off;
  if (m->count == m->cap) {
    size_t next = m->cap ? m->cap * 2 : 16;
    Var *grown = realloc(m->vars, next * sizeof(*grown));
    if (!grown) {
      if (ok) *ok = false;
      return 0;
    }
    m->vars = grown;
    m->cap = next;
  }
  Var *slot = &m->vars[m->count];
  slot->v = v;
  slot->off = (uint32_t)(m->count * 16);
  slot->isParam = isParam;
  slot->envIdx = -1;
  slot->envGlobal = false;
  slot->forceGlobal = false;
  m->count++;
  if (v && v->data.name && v->kind != IR_VALUE_TEMP &&
      v->kind != IR_VALUE_CONSTANT && v->kind != IR_VALUE_FUNCTION)
    fmAddPres(m, v->data.name, isParam);
  return slot->off;
}

uint32_t fmOff(FrameMap *m, IRValue *v) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->vars[i].off;
  return UINT32_MAX;
}

uint32_t fmLockOff(FrameMap *m, IRValue *v) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->lockBase + (uint32_t)(i * 4);
  return UINT32_MAX;
}

void collectFrameValue(FrameMap *m, IRValue *v, bool *ok) {
  if (!v) return;
  if (v->kind == IR_VALUE_CONSTANT || v->kind == IR_VALUE_FUNCTION ||
      v->kind == IR_VALUE_NONE)
    return;
  fmAdd(m, v, v->kind == IR_VALUE_PARAM, ok);
}

void collectFrameFunc(FrameMap *m, IRFunction *fn, bool *ok) {
  for (size_t p = 0; p < fn->param_count; p++)
    fmAdd(m, fn->params[p], true, ok);
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    for (IRInstruction *i = b->first; i; i = i->next) {
      collectFrameValue(m, i->result, ok);
      switch (i->op) {
      case IR_CONST: case IR_LOAD: case IR_NEG: case IR_NOT:
        collectFrameValue(m, i->data.unary.value, ok);
        break;
      case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
      case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
      case IR_AND: case IR_OR:
        collectFrameValue(m, i->data.binary.left, ok);
        collectFrameValue(m, i->data.binary.right, ok);
        break;
      case IR_STORE:
        if (i->data.store.target &&
            i->data.store.target->kind != IR_VALUE_FUNCTION)
          collectFrameValue(m, i->data.store.target, ok);
        collectFrameValue(m, i->data.store.value, ok);
        break;
      case IR_CALL:
        if (i->data.call.callee && i->data.call.callee->kind != IR_VALUE_FUNCTION &&
            i->data.call.callee->kind != IR_VALUE_GLOBAL &&
            i->data.call.callee->kind != IR_VALUE_LOCAL &&
            i->data.call.callee->kind != IR_VALUE_PARAM)
          collectFrameValue(m, i->data.call.callee, ok);
        if (i->data.call.count > m->maxCallArgs)
          m->maxCallArgs = (uint32_t)i->data.call.count;
        for (size_t k = 0; k < i->data.call.count; k++)
          collectFrameValue(m, i->data.call.args[k], ok);
        break;
      case IR_RETURN:
        collectFrameValue(m, i->data.return_value.value, ok);
        break;
      case IR_BRANCH:
        collectFrameValue(m, i->data.branch.condition, ok);
        break;
      case IR_CHECK:
        collectFrameValue(m, i->data.check.value, ok);
        break;
      case IR_MEMBER_GET:
        collectFrameValue(m, i->data.member_get.object, ok);
        break;
      case IR_MEMBER_SET:
        collectFrameValue(m, i->data.member_set.object, ok);
        collectFrameValue(m, i->data.member_set.value, ok);
        break;
      case IR_INDEX_GET:
        collectFrameValue(m, i->data.index_get.array, ok);
        collectFrameValue(m, i->data.index_get.index, ok);
        break;
      case IR_INDEX_SET:
        collectFrameValue(m, i->data.index_set.array, ok);
        collectFrameValue(m, i->data.index_set.index, ok);
        collectFrameValue(m, i->data.index_set.value, ok);
        break;
      case IR_ALLOC:
        collectFrameValue(m, i->data.alloc.count, ok);
        break;
      case IR_PROBE_ABSENT:
        if (i->data.probe.target && i->data.probe.target->data.name &&
            fmAddPres(m, i->data.probe.target->data.name, false) < 0)
          *ok = false;
        break;
      case IR_UNBIND:
        collectFrameValue(m, i->data.unbind.target, ok);
        if (i->data.unbind.target && i->data.unbind.target->data.name &&
            fmAddPres(m, i->data.unbind.target->data.name, false) < 0)
          *ok = false;
        collectFrameValue(m, i->data.unbind.condition, ok);
        break;
      case IR_CAST:
        collectFrameValue(m, i->data.cast.value, ok);
        break;
      default:
        break;
      }
    }
  }
}

void collectConstsFunc(ConstList *cl, IRFunction *fn) {
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    for (IRInstruction *i = b->first; i; i = i->next) {
      collectConstsValue(cl, i->result);
      switch (i->op) {
      case IR_CONST: case IR_LOAD: case IR_NEG: case IR_NOT:
        collectConstsValue(cl, i->data.unary.value);
        break;
      case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
      case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
      case IR_AND: case IR_OR:
        collectConstsValue(cl, i->data.binary.left);
        collectConstsValue(cl, i->data.binary.right);
        break;
      case IR_STORE:
        collectConstsValue(cl, i->data.store.target);
        collectConstsValue(cl, i->data.store.value);
        break;
      case IR_CALL:
        if (i->data.call.callee && i->data.call.callee->kind != IR_VALUE_FUNCTION &&
            i->data.call.callee->kind != IR_VALUE_GLOBAL &&
            i->data.call.callee->kind != IR_VALUE_LOCAL &&
            i->data.call.callee->kind != IR_VALUE_PARAM)
          collectConstsValue(cl, i->data.call.callee);
        for (size_t k = 0; k < i->data.call.count; k++)
          collectConstsValue(cl, i->data.call.args[k]);
        break;
      case IR_RETURN:
        collectConstsValue(cl, i->data.return_value.value);
        break;
      case IR_BRANCH:
        collectConstsValue(cl, i->data.branch.condition);
        break;
      case IR_CHECK:
        collectConstsValue(cl, i->data.check.value);
        break;
      case IR_MEMBER_GET:
        collectConstsValue(cl, i->data.member_get.object);
        break;
      case IR_MEMBER_SET:
        collectConstsValue(cl, i->data.member_set.object);
        collectConstsValue(cl, i->data.member_set.value);
        break;
      case IR_INDEX_GET:
        collectConstsValue(cl, i->data.index_get.array);
        collectConstsValue(cl, i->data.index_get.index);
        break;
      case IR_INDEX_SET:
        collectConstsValue(cl, i->data.index_set.array);
        collectConstsValue(cl, i->data.index_set.index);
        collectConstsValue(cl, i->data.index_set.value);
        break;
      case IR_ALLOC:
        collectConstsValue(cl, i->data.alloc.count);
        break;
      case IR_PROBE_ABSENT:
        collectConstsValue(cl, i->data.probe.target);
        break;
      case IR_UNBIND:
        collectConstsValue(cl, i->data.unbind.target);
        collectConstsValue(cl, i->data.unbind.condition);
        break;
      case IR_CAST:
        collectConstsValue(cl, i->data.cast.value);
        break;
      case IR_STRSLOT_GET:
        collectConstsValue(cl, i->data.strslot_get.pointer);
        break;
      case IR_STRSLOT_SET:
        collectConstsValue(cl, i->data.strslot_set.pointer);
        collectConstsValue(cl, i->data.strslot_set.value);
        break;
      default:
        break;
      }
    }
  }
}

Const *constFind(ConstList *cl, IRValue *v) {
  for (size_t i = 0; i < cl->count; i++)
    if (cl->items[i].v == v) return &cl->items[i];
  return NULL;
}

/* ==================== Codegen ==================== */

void nlAdd(NameList *l, const char *name) {
  if (!l || !name || !name[0]) return;
  for (size_t i = 0; i < l->count; i++)
    if (!strcmp(l->items[i], name)) return;
  if (l->count == l->cap) {
    size_t next = l->cap ? l->cap * 2 : 16;
    const char **grown = realloc(l->items, next * sizeof(*grown));
    if (!grown) return;
    l->items = grown;
    l->cap = next;
  }
  l->items[l->count++] = name;
}

bool nlHas(const NameList *l, const char *name) {
  if (!l || !name) return false;
  for (size_t i = 0; i < l->count; i++)
    if (!strcmp(l->items[i], name)) return true;
  return false;
}

void addNamedValue(NameList *l, IRValue *v) {
  if (!v || !v->data.name) return;
  if (v->kind != IR_VALUE_LOCAL && v->kind != IR_VALUE_GLOBAL) return;
  nlAdd(l, v->data.name);
}

void scanInstructionNames(IRInstruction *i, NameList *names,
                                 NameList *loopNames) {
  if (!i) return;
  addNamedValue(names, i->result);
  switch (i->op) {
  case IR_CONST: case IR_LOAD: case IR_NEG: case IR_NOT:
    addNamedValue(names, i->data.unary.value);
    break;
  case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
  case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
  case IR_AND: case IR_OR:
    addNamedValue(names, i->data.binary.left);
    addNamedValue(names, i->data.binary.right);
    break;
  case IR_STORE:
    addNamedValue(names, i->data.store.target);
    addNamedValue(names, i->data.store.value);
    break;
  case IR_CALL:
    addNamedValue(names, i->data.call.callee);
    for (size_t k = 0; k < i->data.call.count; k++)
      addNamedValue(names, i->data.call.args[k]);
    break;
  case IR_RETURN:
    addNamedValue(names, i->data.return_value.value);
    break;
  case IR_BRANCH:
    addNamedValue(names, i->data.branch.condition);
    break;
  case IR_CHECK:
    addNamedValue(names, i->data.check.value);
    break;
  case IR_MEMBER_GET:
    addNamedValue(names, i->data.member_get.object);
    break;
  case IR_MEMBER_SET:
    addNamedValue(names, i->data.member_set.object);
    addNamedValue(names, i->data.member_set.value);
    break;
  case IR_INDEX_GET:
    addNamedValue(names, i->data.index_get.array);
    addNamedValue(names, i->data.index_get.index);
    break;
  case IR_INDEX_SET:
    addNamedValue(names, i->data.index_set.array);
    addNamedValue(names, i->data.index_set.index);
    addNamedValue(names, i->data.index_set.value);
    break;
  case IR_ALLOC:
    addNamedValue(names, i->data.alloc.count);
    break;
  case IR_REALLOC:
    addNamedValue(names, i->data.realloc.pointer);
    addNamedValue(names, i->data.realloc.size);
    break;
  case IR_FREE:
    addNamedValue(names, i->data.free.pointer);
    break;
  case IR_STRSLOT_GET:
    addNamedValue(names, i->data.strslot_get.pointer);
    break;
  case IR_STRSLOT_SET:
    addNamedValue(names, i->data.strslot_set.pointer);
    addNamedValue(names, i->data.strslot_set.value);
    break;
  case IR_CAST:
    addNamedValue(names, i->data.cast.value);
    break;
  case IR_PROBE_ABSENT:
    addNamedValue(names, i->data.probe.target);
    if (loopNames && i->data.probe.target && i->data.probe.target->data.name)
      nlAdd(loopNames, i->data.probe.target->data.name);
    break;
  case IR_UNBIND:
    addNamedValue(names, i->data.unbind.target);
    if (loopNames && i->data.unbind.target && i->data.unbind.target->data.name)
      nlAdd(loopNames, i->data.unbind.target->data.name);
    addNamedValue(names, i->data.unbind.condition);
    break;
  case IR_MARK_PUB:
    addNamedValue(names, i->data.mark_pub.target);
    break;
  default:
    break;
  }
}

int globalOffsetOf(Cg *cg, const char *name) {
  if (!cg || !name) return -1;
  for (size_t i = 0; i < cg->globalCount; i++)
    if (!strcmp(cg->globals[i].name, name))
      return (int)cg->globals[i].off;
  return -1;
}

void globalAdd(Cg *cg, const char *name) {
  if (!cg || !name || globalOffsetOf(cg, name) >= 0) return;
  if (cg->globalCount == cg->globalCap) {
    size_t next = cg->globalCap ? cg->globalCap * 2 : 8;
    GlobalVar *grown = realloc(cg->globals, next * sizeof(*grown));
    if (!grown) return;
    cg->globals = grown;
    cg->globalCap = next;
  }
  GlobalVar *g = &cg->globals[cg->globalCount++];
  g->name = name;
  g->off = 0;
}

/* Top-level variable yang direferensikan fungsi lain menjadi sel global
 * modul; variabel loop (probe/unbind) tidak dijadikan global. */
void collectGlobals(Cg *cg) {
  IRFunction *entry = NULL;
  for (IRFunction *f = cg->ir->first_function; f; f = f->next)
    if (f->name && !strcmp(f->name, "__program")) { entry = f; break; }
  if (!entry) return;

  NameList top = {0}, used = {0}, loops = {0};
  for (IRFunction *f = cg->ir->first_function; f; f = f->next) {
    bool isEntry = (f == entry);
    for (IRBlock *b = f->first_block; b; b = b->next)
      for (IRInstruction *i = b->first; i; i = i->next)
        scanInstructionNames(i, isEntry ? &top : &used,
                             isEntry ? &loops : NULL);
  }
  for (size_t i = 0; i < top.count; i++)
    if (nlHas(&used, top.items[i]) && !nlHas(&loops, top.items[i]))
      globalAdd(cg, top.items[i]);
  free(top.items);
  free(used.items);
  free(loops.items);
}
