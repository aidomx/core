#ifndef RUPA_IR_EXECUTE_INTERNAL_H
#define RUPA_IR_EXECUTE_INTERNAL_H

#include <rupa.h>

/*
 * execute_internal.h — kontrak internal antar-unit mesin eksekusi IR
 * (rules.md: modular, jangan membengkak). execute.c dipecah menjadi:
 *
 *   execute_machine.c   — IRMachine: register temp, get/set, eval binary
 *   execute_call.c      — execCall (native/closure/IRFunction) + lookup
 *   execute_function.c  — execFunction (loop blok + handler instruksi)
 *   execute.c           — entry point modul (executeIR + varian error)
 *
 * Semua unit include <rupa.h> + header ini. Tidak ada state global
 * selain g_event_loop (execute.c, sudah extern di file asal).
 */

/* Mesin eksekusi IRModule — satu instance per frame panggilan. */
#define IR_BIND_CACHE_SIZE 64 /* power of two */

typedef struct IRBindCacheEntry {
  const char *canon;         /* nama kanonik yang di-cache */
  RuntimeBinding *binding;   /* binding di env frame (stabil selama versi) */
  unsigned long version;     /* env->version saat entri diisi */
} IRBindCacheEntry;

typedef struct IRMachine {
  IRModule *module;
  RuntimeEnv *env;
  Error *error;
  Node *astRef; /* pool AST untuk trampoline IR_INTERP */
  /* Register temp: hasil IRInstruction dengan result IR_VALUE_TEMP.
   * Tanpa flag stored — temp IR SSA-like selalu ditulis sebelum dibaca
   * di jalur normal; slot lama tidak pernah di-clear per instruksi. */
  RuntimeValue *vals;
  int valLen;
  int valCap;
  /* Cache binding variabel lokal FRAME (env milik mesin ini). Semua
   * variabel loop biasanya lahir di frame env; lookup env per operasi
   * (hash probe + parent walk) jadi deref pointer murni. Entri basi
   * otomatis ditolak lewat env->version (naik saat declare/unbind). */
  IRBindCacheEntry bindCache[IR_BIND_CACHE_SIZE];
  /* Flag halt: error fatal (FLOW_ERROR) menghentikan eksekusi. Frame
   * anak berbagi flag mesin root via haltLink agar nested call ikut
   * berhenti. */
  bool halt;
  bool *haltLink;
  /* Handler try aktif di frame ini (IR_TRY_START push, IR_TRY_CATCH pop).
   * errSize = ukuran daftar error sebelum body; error di atas ambang ini
   * dianggap error body dan dilompati ke catchBlock. */
#define IR_TRY_DEPTH_MAX 16
  int tryDepth;
  struct {
    IRBlock *catchBlock;
    int errSize;
  } tryStack[IR_TRY_DEPTH_MAX];
} IRMachine;

/* ==================== execute_machine.c ==================== */

void machineInit(IRMachine *m, IRModule *ir, RuntimeEnv *env, Error *error, Node *astRef);
void machineHalt(IRMachine *m);
bool machineHalted(const IRMachine *m);
void machineFree(IRMachine *m);
void machineReserve(IRMachine *m, uint32_t id);
RuntimeValue machineGet(IRMachine *m, IRValue *v);
void machineSet(IRMachine *m, IRValue *v, RuntimeValue value);
bool machineTruthy(IRMachine *m, IRValue *v);

/* Store non-const dengan cek const + tulis dalam satu lookup (loop panas:
 * sebelumnya semIsConstCanon lalu semSetCanon = dua lookup env per store).
 * Return false bila target binding const (pemanggil memancarkan ConstError). */
bool machineStoreChecked(IRMachine *m, IRValue *v, RuntimeValue value);

/* ===== Jalur cepat inline (loop panas) =====
 * Tiap instruksi IR memanggil machineGet/machineSet/machineHalted. Unit
 * terpisah = panggilan fungsi nyata per operand, dan itu mendominasi
 * loop (`for i = 0; i < n` ~9 instruksi/iterasi). Operand temp SSA
 * hampir selalu ada di register mesin, jadi cabang itu cukup dicek
 * inline; jalur nama (env) tetap jatuh ke fungsi penuh. */
static inline RuntimeValue machineGetFast(IRMachine *m, IRValue *v) {
  if (v && v->kind == IR_VALUE_TEMP) {
    if ((int)v->id < m->valLen) return m->vals[v->id];
    machineReserve(m, v->id);
    return valueNull();
  }
  /* Baca variabel lokal frame: cache binding langsung (tanpa panggilan
   * machineGet) — jalur `sum += i` melakukan ini beberapa kali/iterasi. */
  if (v && v->canon) {
    IRBindCacheEntry *e =
        &m->bindCache[(unsigned)(v->nameHash >> 2) & (IR_BIND_CACHE_SIZE - 1)];
    if (e->canon == v->canon && e->version == m->env->version && !e->binding->dead)
      return e->binding->value;
  }
  return machineGet(m, v);
}

static inline void machineSetFast(IRMachine *m, IRValue *v, RuntimeValue value) {
  if (v && v->kind == IR_VALUE_TEMP) {
    if ((int)v->id >= m->valLen) machineReserve(m, v->id);
    if ((int)v->id < m->valLen) m->vals[v->id] = value;
    return;
  }
  machineSet(m, v, value);
}

/* Cek halt per instruksi: deref pointer tanpa panggilan fungsi. */
static inline bool machineHaltedFast(IRMachine *m) {
  if (m->haltLink) return *m->haltLink;
  return m->halt;
}

/* Boolean cabang: number/boolean langsung, sisanya valueTruthy penuh. */
static inline bool machineTruthyFast(IRMachine *m, IRValue *v) {
  RuntimeValue value = machineGetFast(m, v);
  if (value.type == VALUE_BOOLEAN) return value.as.boolean;
  if (value.type == VALUE_NUMBER) return value.as.number != 0;
  return valueTruthy(value);
}

/* Operand number tanpa menyalin RuntimeValue utuh: temp register atau
 * binding frame yang sudah di-cache. Dipakai fast path IR_ADD/IR_LT —
 * `sum += i` mengevaluasi dua operand per iterasi. */
static inline bool machineGetNumberFast(IRMachine *m, IRValue *v, long long *out) {
  const RuntimeValue *value;
  if (v && v->kind == IR_VALUE_TEMP) {
    if ((int)v->id >= m->valLen) return false;
    value = &m->vals[v->id];
  } else if (v && v->canon) {
    IRBindCacheEntry *e =
        &m->bindCache[(unsigned)(v->nameHash >> 2) & (IR_BIND_CACHE_SIZE - 1)];
    if (e->canon != v->canon || e->version != m->env->version || e->binding->dead)
      return false;
    value = &e->binding->value;
  } else {
    return false;
  }
  if (value->type != VALUE_NUMBER) return false;
  *out = value->as.number;
  return true;
}

/* Store non-const jalur panas: cache binding frame = satu deref, tanpa
 * panggilan fungsi. Jalur lambat (binding belum di-cache / const check
 * penuh) jatuh ke machineStoreChecked. */
static inline bool machineStoreCheckedFast(IRMachine *m, IRValue *v, RuntimeValue value) {
  if (!v) return false;
  if (v->kind == IR_VALUE_TEMP) {
    machineSetFast(m, v, value);
    return true;
  }
  if (v->canon) {
    IRBindCacheEntry *e =
        &m->bindCache[(unsigned)(v->nameHash >> 2) & (IR_BIND_CACHE_SIZE - 1)];
    if (e->canon == v->canon && e->version == m->env->version) {
      if (e->binding->isConst) return false;
      e->binding->value = value;
      e->binding->dead = false;
      return true;
    }
  }
  return machineStoreChecked(m, v, value);
}

/* number 64-bit: number op number tetap number (integer, range 64) —
 * identik dengan numericResult di interpreter (expression/binary.c). */
RuntimeValue irNumericResult(RuntimeValue l, RuntimeValue r, double val);

/* Konversi opcode biner ke RuntimeValue dengan semantik interpretBinary:
 * dua number -> number, campuran -> decimal, string pada IR_ADD -> concat. */
RuntimeValue evalBinaryValue(IROpcode op, RuntimeValue l, RuntimeValue r);

/* ==================== execute_call.c ==================== */

/* Pencarian IRFunction by name di module. */
IRFunction *findFunction(IRModule *module, const char *name);

/* Nama parameter dari AST (sejajar paramName di function/call.c). */
const char *irParamName(Node *node, int id);

RuntimeValue execCall(IRMachine *m, IRValue *callee, IRValue **args, size_t count);

/* ==================== execute_function.c ==================== */

/* Eksekusi satu IRFunction: frame env baru, param di-bind by name,
 * lalu jalan blok demi blok mengikuti terminator. */
RuntimeValue execFunction(IRMachine *m, IRFunction *fn, RuntimeValue *args, int argc);

#endif /* RUPA_IR_EXECUTE_INTERNAL_H */
