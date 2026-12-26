#include <rupa.h>
#include "execute_internal.h"

/* execute_function.c — eksekusi satu IRFunction: frame env baru, param
 * di-bind by name, loop blok mengikuti terminator, handler semua
 * instruksi IR. Unit hasil split execute.c:
 *   execute_machine.c   — core mesin (register temp, get/set)
 *   execute_call.c      — execCall + lookup fungsi
 *   execute.c           — entry point modul
 */

/* Tulis hasil operasi biner ke result. Untuk instruksi hasil fusi
 * optimize.c (checkedStore), target non-temp tetap lewat jalur store
 * penuh: cek const + ConstError di node assignment asal. */
static bool writeBinaryResult(IRMachine *frame, IRInstruction *i, RuntimeValue value) {
  if (!i->result) return true;
  if (!i->checkedStore) {
    machineSetFast(frame, i->result, value);
    return true;
  }
  if (machineStoreCheckedFast(frame, i->result, value)) return true;
  if (frame->error) {
    const char *name = i->result->data.name;
    static char message[256];
    snprintf(message, sizeof(message), "cannot reassign const variable '%s'",
             name ? name : "?");
    int line = 0, row = 0;
    if (i->storeNodeId >= 0 && i->storeNodeId < frame->astRef->length) {
      line = frame->astRef->ast[i->storeNodeId].line;
      row = frame->astRef->ast[i->storeNodeId].row;
    }
    addError(frame->error, (ErrorInfo){.code = "ConstError",
                                       .message = message,
                                       .line = line,
                                       .row = row,
                                       .type = ERR_TYPE_MISMATCH});
  }
  machineHalt(frame);
  return false;
}

/* Error di body try: pertahankan sementara agar IR_TRY_CATCH bisa mengikat
 * pesannya, bersihkan halt, arahkan eksekusi ke catch. IR_TRY_CATCH lalu
 * menghapus error tertangkap dari daftar. */
static bool frameTryRecover(IRMachine *frame, IRBlock **next) {
  if (!frame || !next || frame->tryDepth <= 0) return false;
  int top = frame->tryDepth - 1;
  frame->halt = false;
  if (frame->haltLink) *frame->haltLink = false;
  *next = frame->tryStack[top].catchBlock;
  return true;
}

/* Eksekusi satu IRFunction: frame env baru, param di-bind by name,
 * lalu jalan blok demi blok mengikuti terminator. */
RuntimeValue execFunction(IRMachine *m, IRFunction *fn, RuntimeValue *args, int argc) {
  RuntimeEnv *local = semCreateEnv(m->env);
  if (!local) return valueNull();

  IRMachine frame;
  machineInit(&frame, m->module, local, m->error, m->astRef);
  frame.tryDepth = 0;
  /* Berbagi halt flag dengan mesin root agar nested call ikut berhenti. */
  frame.haltLink = m->haltLink ? m->haltLink : &m->halt;

  int bound = argc < (int)fn->param_count ? argc : (int)fn->param_count;
  for (int i = 0; i < (int)fn->param_count; i++) {
    IRValue *param = fn->params[i];
    if (!param || !param->data.name) continue;
    RuntimeValue value = i < bound ? args[i] : valueNull();
    bool isConst = fn->param_const && fn->param_const[i];
    if (param->canon) {
      if (isConst)
        semSetConstCanon(local, param->canon, param->nameHash, value);
      else
        semSetCanon(local, param->canon, param->nameHash, value);
    } else if (isConst) {
      semSetConst(local, param->data.name, value);
    } else {
      semSet(local, param->data.name, value);
    }
  }

  IRBlock *block = fn->first_block;
  while (block) {
    /* Error fatal menghentikan eksekusi: cek per-blok (bukan
     * per-instruksi). Cabang halt di handler tetap break keluar; satu
     * instruksi sisa setelah fatal tidak mengubah hasil (nilai sudah
     * error dan mesin langsung bailing out). */
    if (machineHaltedFast(&frame)) break;
    IRBlock *next = NULL;

    for (IRInstruction *i = block->first; i; i = i->next) {
      /* Halt fatal (TypeError/MemoryError/ConstError dari call/sebelumnya)
       * menghentikan sisa instruksi blok — tanpa ini nilai hasil call yang
       * gagal kontrak tetap mengalir ke instruksi berikutnya. */
      if (machineHaltedFast(&frame)) break;
      switch (i->op) {
      case IR_CONST:
      case IR_LOAD:
        if (i->result) machineSetFast(&frame, i->result, machineGetFast(&frame, i->data.unary.value));
        break;
      case IR_STORE:
        if (i->data.store.target && i->data.store.target->kind == IR_VALUE_FUNCTION) {
          /* Deklarasi fungsi: slot IR_VALUE_FUNCTION = bind fungsi AST
           * ke env sebagai VALUE_FUNCTION (closure AST) — sejajar
           * interpretFunction. Dipakai trampoline interpretNode
           * (callLoader/callHandler async, callback) via semGet. */
          const char *fname = i->data.store.target->data.name;
          for (int ni = 0; ni < m->astRef->length; ni++) {
            AstNode *an = &m->astRef->ast[ni];
            if (an->type != NODE_FUNCTION_DECL) continue;
            const char *dn = NULL;
            if (an->function.name >= 0 && an->function.name < m->astRef->length) {
              AstNode *nn = &m->astRef->ast[an->function.name];
              if (nn->type == NODE_IDENTIFIER) dn = nn->identifier.name;
            }
            if (!dn || strcmp(dn, fname) != 0) continue;
            RuntimeFunction *rf = gccalloc(1, sizeof(*rf));
            if (!rf) break;
            rf->node = m->astRef;
            rf->name = an->function.name;
            rf->params = an->function.params;
            rf->paramConst = an->function.paramConst;
            rf->paramLength = an->function.paramLength;
            rf->body = an->function.body;
            rf->returnType = an->function.returnType;
            rf->hasYield = an->function.hasYield;
            rf->closure = frame.env;
            machineSetFast(&frame, i->data.store.target, valueFunction(rf));
            break;
          }
          break;
        }
        /* Const slot (binding-level, bukan nilai): deklarasi const
         * (store ber-flag) selalu menulis + mengunci slot — re-init di
         * setiap iterasi loop / call. Store biasa ke slot terkunci
         * ditolak di sini, sebelum tulis terjadi. Lokasi error = node
         * assignment asal store (payload nodeId). */
        {
          IRValue *target = i->data.store.target;
          const char *name = (target && target->kind != IR_VALUE_TEMP) ? target->data.name : NULL;
          const char *canon = (target && target->kind != IR_VALUE_TEMP) ? target->canon : NULL;
          RuntimeValue value = machineGetFast(&frame, i->data.store.value);
          bool writeOk;
          if (i->data.store.isConst) {
            if (canon)
              semSetConstCanon(frame.env, canon, target->nameHash, value);
            else
              semSetConst(frame.env, name, value);
            writeOk = true;
          } else {
            /* Cek const + tulis dalam satu lookup (cache binding frame);
             * jalur lambat tetap semIsConst penuh. */
            writeOk = machineStoreCheckedFast(&frame, target, value);
          }
          if (!writeOk) {
            if (frame.error) {
              static char message[256];
              snprintf(message, sizeof(message), "cannot reassign const variable '%s'",
                       name ? name : "?");
              int line = 0, row = 0;
              if (i->data.store.nodeId >= 0 && i->data.store.nodeId < m->astRef->length) {
                line = m->astRef->ast[i->data.store.nodeId].line;
                row = m->astRef->ast[i->data.store.nodeId].row;
              }
              addError(frame.error, (ErrorInfo){.code = "ConstError",
                                                .message = message,
                                                .line = line,
                                                .row = row,
                                                .type = ERR_TYPE_MISMATCH});
            }
            if (frameTryRecover(&frame, &next)) break;
            machineHalt(&frame);
            machineFree(&frame);
            return valueNull();
          }
        }
        break;
      case IR_ADD:
      case IR_LT:
        /* Fast path integer (loop panas): dua operand number dihitung
         * langsung di domain integer — tanpa salin RuntimeValue dan
         * tanpa konversi double + floor. Jalur lambat (decimal/
         * campuran/concat) jatuh ke evalBinary. */
        if (i->result) {
          RuntimeValue out;
          long long ln, rn;
          if (machineGetNumberFast(&frame, i->data.binary.left, &ln) &&
              machineGetNumberFast(&frame, i->data.binary.right, &rn)) {
            out = i->op == IR_ADD ? valueNumber(ln + rn) : valueBoolean(ln < rn);
          } else {
            RuntimeValue l = machineGetFast(&frame, i->data.binary.left);
            RuntimeValue r = machineGetFast(&frame, i->data.binary.right);
            if (l.type == VALUE_NUMBER && r.type == VALUE_NUMBER)
              out = i->op == IR_ADD ? valueNumber(l.as.number + r.as.number)
                                    : valueBoolean(l.as.number < r.as.number);
            else
              out = evalBinaryValue(i->op, l, r);
          }
          if (!writeBinaryResult(&frame, i, out)) {
            if (frameTryRecover(&frame, &next)) break;
            machineFree(&frame);
            return valueNull();
          }
        }
        break;
      case IR_SUB:
      case IR_MUL:
      case IR_DIV:
      case IR_MOD:
      case IR_EQ:
      case IR_NE:
      case IR_LE:
      case IR_GT:
      case IR_GE:
        if (i->result) {
          RuntimeValue out = evalBinaryValue(i->op, machineGetFast(&frame, i->data.binary.left),
                                             machineGetFast(&frame, i->data.binary.right));
          if (!writeBinaryResult(&frame, i, out)) {
            if (frameTryRecover(&frame, &next)) break;
            machineFree(&frame);
            return valueNull();
          }
        }
        break;
      case IR_NEG: {
        RuntimeValue v = machineGetFast(&frame, i->data.unary.value);
        if (v.type == VALUE_NUMBER)
          v = valueNumber(-v.as.number);
        else if (v.type == VALUE_DECIMAL)
          v = valueDecimal(-v.as.decimal);
        if (i->result) machineSetFast(&frame, i->result, v);
        break;
      }
      case IR_NOT:
        if (i->result)
          machineSetFast(&frame, i->result,
                     valueBoolean(!valueTruthy(machineGetFast(&frame, i->data.unary.value))));
        break;
      case IR_MEMBER_GET: {
        RuntimeValue obj = machineGetFast(&frame, i->data.member_get.object);
        RuntimeValue out = valueNull();
        const char *key = i->data.member_get.member;
        if (obj.type == VALUE_OBJECT) {
          if (valueObjectGet(obj, key, &out)) {
            /* Member private (metadata `_private`, design namespace/fn):
             * nilai null di surface + nama tercatat di _private → akses
             * luar = PrivateError, bukan null senyap. Selaras interpreter
             * (interpretMember). */
            if (out.type == VALUE_NULL && key && frame.error) {
              RuntimeValue priv;
              if (valueObjectGet(obj, "_private", &priv) && priv.type == VALUE_OBJECT) {
                RuntimeValue found;
                if (valueObjectGet(priv, key, &found)) {
                  static char msgPriv[256];
                  snprintf(msgPriv, sizeof(msgPriv),
                           "'%s' is private and cannot be accessed from outside", key);
                  addError(frame.error, (ErrorInfo){.code = "PrivateError",
                                                    .message = msgPriv,
                                                    .line = 0,
                                                    .row = 0,
                                                    .type = ERR_UNDEFINED_VAR});
                  if (frameTryRecover(&frame, &next)) break;
                  machineHalt(&frame);
                  machineFree(&frame);
                  return valueNull();
                }
              }
            }
            /* member ditemukan */
          } else {
            /* Handle file: f.read / f.readLine / f.seek / f.write /
             * f.close — method fsbase terikat receiver. */
            if (fsIsFileHandle(obj) && key) {
              NativeFn mf = fsFileMethodFn(key);
              if (mf) {
                out = valueNativeFunction(key, mf, 2);
                out.as.nativeFunc->hasReceiver = true;
                out.as.nativeFunc->receiver = gcmall(sizeof(RuntimeValue));
                if (out.as.nativeFunc->receiver)
                  *out.as.nativeFunc->receiver = obj;
              }
            }
            /* Enum object (marker "__enum" = nama enum, dari
             * interpretEnum): member tak dikenal = error eksplisit,
             * bukan null senyap (biasanya typo casing). Object biasa
             * tetap mengembalikan null tanpa error. */
            RuntimeValue marker = valueNull();
            if (frame.error && key && strcmp(key, "__enum") != 0 &&
                valueObjectGet(obj, "__enum", &marker) && marker.type == VALUE_STRING) {
              static char message[256];
              snprintf(message, sizeof(message), "'%s' is not a member of enum '%s'", key,
                       marker.as.string ? marker.as.string : "?");
              addError(frame.error, (ErrorInfo){.code = "EnumError",
                                                .message = message,
                                                .line = 0,
                                                .row = 0,
                                                .type = ERR_UNDEFINED_VAR});
              /* Member enum tidak ada = fatal: berhenti eksekusi,
               * selaras IR_CHECK (error sudah ditambahkan). */
              if (frameTryRecover(&frame, &next)) break;
              machineHalt(&frame);
              machineFree(&frame);
              return valueNull();
            }
          }
        } else if (obj.type == VALUE_ARRAY && key && !strcmp(key, "length"))
          out = valueNumber(obj.as.array.length);
        else if (obj.type == VALUE_STRING && key && !strcmp(key, "length"))
          out = valueNumber(obj.as.string ? (int)strlen(obj.as.string) : 0);
        else if (obj.type == VALUE_PTR) {
          /* Struct handle ptr (C3): field access via layout offset.
           * Registry v3 menyimpan nama struct-nya. Handle non-struct
           * (pin tanpa type) tetap ditolak seperti sebelumnya. */
          bool fatal = false;
          RuntimeValue fieldOut = valueNull();
          if (obj.as.ptr && memoryMemberGet(obj.as.ptr, key, &fieldOut, frame.error, &fatal)) {
            out = fieldOut;
          } else if (!fatal && obj.as.ptr && !gcregtype(obj.as.ptr) && frame.error) {
            /* pin() sengaja mengembalikan handle opaque tanpa operasi
             * pointer di fase ini (lihat design/pointer.txt, keputusan #3:
             * "POINTER SYNTAX — DITUNDA"). Tanpa cabang ini, field access
             * pada handle pin diam-diam jatuh ke valueNull() di bawah,
             * kelihatan seperti nilainya "hilang" alih-alih ditolak. */
            static char message[256];
            snprintf(message, sizeof(message),
                     "cannot access property '%s' on a pin handle — pointer dereference is not "
                     "implemented yet",
                     key ? key : "?");
            addError(frame.error, (ErrorInfo){.code = "TypeError",
                                              .message = message,
                                              .line = 0,
                                              .row = 0,
                                              .type = ERR_TYPE_MISMATCH});
          }
        } else if (frame.error && key) {
          static char message[256];
          snprintf(message, sizeof(message), "cannot access property '%s' on value of type '%s'",
                   key, valueTypeName(obj.type));
          addError(frame.error, (ErrorInfo){.code = "TypeError",
                                            .message = message,
                                            .line = 0,
                                            .row = 0,
                                            .type = ERR_TYPE_MISMATCH});
        }
        if (i->result) machineSetFast(&frame, i->result, out);
        break;
      }
      case IR_MEMBER_SET: {
        RuntimeValue obj = machineGetFast(&frame, i->data.member_set.object);
        RuntimeValue val = machineGetFast(&frame, i->data.member_set.value);
        if (obj.type == VALUE_OBJECT) {
          /* Instance new Object() (design/object.txt): strict layout
           * check + two-way sync ke ref via objectMemberWrite. */
          if (objectIsInstance(obj) && i->data.member_set.member) {
            if (!objectMemberWrite(obj, i->data.member_set.member, val, frame.env, frame.error)) {
              if (frameTryRecover(&frame, &next)) break;
              machineHalt(&frame);
              machineFree(&frame);
              return valueNull();
            }
            if (i->result) machineSetFast(&frame, i->result, val);
            break;
          }
          /* Enum object bersifat konstanta — tulis member ditolak. */
          RuntimeValue marker = valueNull();
          if (frame.error && valueObjectGet(obj, "__enum", &marker) &&
              marker.type == VALUE_STRING) {
            static char message[256];
            snprintf(message, sizeof(message),
                     "cannot assign member '%s' on enum '%s' — enum members are constants",
                     i->data.member_set.member ? i->data.member_set.member : "?",
                     marker.as.string ? marker.as.string : "?");
            addError(frame.error, (ErrorInfo){.code = "EnumError",
                                              .message = message,
                                              .line = 0,
                                              .row = 0,
                                              .type = ERR_TYPE_MISMATCH});
            if (frameTryRecover(&frame, &next)) break;
            machineHalt(&frame);
            machineFree(&frame);
            return valueNull();
          } else {
            valueObjectSet(&obj, i->data.member_set.member, val);
          }
        } else if (obj.type == VALUE_PTR) {
          /* Struct handle ptr (C3): field write via layout offset.
           * Handle non-struct (pin) tetap ditolak eksplisit. */
          bool fatal = false;
          if (obj.as.ptr &&
              memoryMemberSet(obj.as.ptr, i->data.member_set.member, val, frame.error, &fatal)) {
            if (fatal) machineHalt(&frame);
          } else if (fatal) {
            machineHalt(&frame);
          } else if (frame.error) {
            /* pin() belum mendukung dereference — tolak eksplisit. */
            static char message[256];
            snprintf(message, sizeof(message),
                     "cannot assign property '%s' on a pin handle — pointer dereference is not "
                     "implemented yet",
                     i->data.member_set.member ? i->data.member_set.member : "?");
            addError(frame.error, (ErrorInfo){.code = "TypeError",
                                              .message = message,
                                              .line = 0,
                                              .row = 0,
                                              .type = ERR_TYPE_MISMATCH});
          }
        } else if (frame.error) {
          static char message[256];
          snprintf(message, sizeof(message), "cannot assign property '%s' on value of type '%s'",
                   i->data.member_set.member ? i->data.member_set.member : "?",
                   valueTypeName(obj.type));
          addError(frame.error, (ErrorInfo){.code = "TypeError",
                                            .message = message,
                                            .line = 0,
                                            .row = 0,
                                            .type = ERR_TYPE_MISMATCH});
        }
        machineSetFast(&frame, i->data.member_set.object, obj);
        break;
      }
      case IR_STRSLOT_GET: {
        /* Read-through string slot (design/str_memory.txt). */
        RuntimeValue ptr = machineGetFast(&frame, i->data.strslot_get.pointer);
        RuntimeValue out = valueNull();
        if (ptr.type == VALUE_PTR && ptr.as.ptr)
          memoryStringSlotRead(ptr.as.ptr, &out, frame.error);
        else out = ptr; /* bukan handle (mis. string biasa) — lewarkan apa adanya */
        if (i->result) machineSetFast(&frame, i->result, out);
        break;
      }
      case IR_STRSLOT_SET: {
        /* Write-through string slot: string biasa -> gcstrdup; ptr tanpa
         * tipe (dupl) -> pointer pindah ke slot. Gagal tulis (handle
         * bukan string slot / RHS ptr typed lain) BUKAN error —
         * irStore berikutnya di jalur normal melakukan rebind. */
        RuntimeValue ptr = machineGetFast(&frame, i->data.strslot_set.pointer);
        RuntimeValue val = machineGetFast(&frame, i->data.strslot_set.value);
        bool wrote = ptr.type == VALUE_PTR && ptr.as.ptr &&
                     memoryStringSlotWrite("", ptr.as.ptr, val, frame.error);
        /* Bukan handle string / RHS handle bertipe lain: rebind variabel
         * ke nilai baru (komentar kontrak di atas). */
        if (!wrote)
          machineSetFast(&frame, i->data.strslot_set.pointer, val);
        break;
      }
      case IR_PROBE_ABSENT: {
        /* "Nama BELUM ter-bind di env?" — probe sebelum loop untuk
         * menentukan apakah binding loop implisit (design loop). */
        IRValue *t = i->data.probe.target;
        bool absent = true;
        if (t && t->data.name) {
          RuntimeValue probe;
          absent = !semGet(frame.env, t->data.name, &probe);
        }
        if (i->result)
          machineSetFast(&frame, i->result, valueBoolean(absent));
        break;
      }
      case IR_UNBIND: {
        /* Lepas binding variabel (design loop): binding loop implisit
         * di-unbind setelah loop — pembacaan nama kembali undefined.
         * Bersyarat bila condition ada (hasil probe awal loop). */
        IRValue *t = i->data.unbind.target;
        bool doUnbind = true;
        if (i->data.unbind.condition)
          doUnbind = machineTruthyFast(&frame, i->data.unbind.condition);
        if (doUnbind && t && t->data.name)
          semUnsetLocal(frame.env, t->data.name);
        break;
      }
      case IR_MARK_PUB: {
        /* Tandai binding `pub` (design fn/namespace): export surface. */
        IRValue *t = i->data.mark_pub.target;
        if (t && t->data.name)
          semMarkPub(frame.env, t->data.name);
        break;
      }
      case IR_INDEX_GET: {
        RuntimeValue arr = machineGetFast(&frame, i->data.index_get.array);
        RuntimeValue idx = machineGetFast(&frame, i->data.index_get.index);
        RuntimeValue out = valueNull();
        if (arr.type == VALUE_ARRAY && idx.type == VALUE_NUMBER) {
          int n = (int)idx.as.number;
          if (n >= 0 && n < arr.as.array.length) out = arr.as.array.items[n];
        } else if (arr.type == VALUE_OBJECT && idx.type == VALUE_STRING && idx.as.string) {
          /* obj["kunci"] — key quoted/tidak harus identifier. */
          if (!valueObjectGet(arr, idx.as.string, &out)) out = valueNull();
        } else if (arr.type == VALUE_PTR) {
          /* Handle new T() — baca elemen via registry v2 (memory.c). */
          bool fatal = false;
          out = memoryPtrGet(arr, idx, frame.error, &fatal);
          if (fatal) machineHalt(&frame);
        }
        if (i->result) machineSetFast(&frame, i->result, out);
        break;
      }
      case IR_INDEX_SET: {
        RuntimeValue arr = machineGetFast(&frame, i->data.index_set.array);
        RuntimeValue idx = machineGetFast(&frame, i->data.index_set.index);
        RuntimeValue val = machineGetFast(&frame, i->data.index_set.value);
        if (arr.type == VALUE_PTR) {
          /* Handle new T() — tulis elemen via registry v2 (memory.c). */
          bool fatal = false;
          memoryPtrSet(arr, idx, val, frame.error, &fatal);
          if (fatal) machineHalt(&frame);
          break;
        }
        if (arr.type == VALUE_OBJECT && idx.type == VALUE_STRING && idx.as.string) {
          valueObjectSet(&arr, idx.as.string, val);
          /* Object kosong mendapat anchor di salinan lokal — tulis balik
           * ke operand agar key baru terlihat di pemiliknya. */
          machineSetFast(&frame, i->data.index_set.array, arr);
          break;
        }
        if (arr.type == VALUE_ARRAY && idx.type == VALUE_NUMBER) {
          int n = (int)idx.as.number;
          if (n >= 0 && n < arr.as.array.length)
            arr.as.array.items[n] = val;
          else if (n == arr.as.array.length) {
            /* Auto-grow sejajar interpretMemberAssign. */
            int newLen = n + 1;
            RuntimeValue *items =
                gcrealloc(arr.as.array.items, sizeof(RuntimeValue) * (size_t)newLen);
            if (items) {
              items[newLen - 1] = val;
              arr.as.array.items = items;
              arr.as.array.length = newLen;
            }
          }
          machineSetFast(&frame, i->data.index_set.array, arr);
        }
        break;
      }
      case IR_ALLOC: {
        /* Buat VALUE_ARRAY / VALUE_OBJECT di register hasil.
         * count = panjang array awal; zeroed = object kosong. */
        RuntimeValue v = valueNull();
        if (i->data.alloc.type && i->data.alloc.type->kind == IR_TYPE_ARRAY) {
          int n = 0;
          if (i->data.alloc.count) {
            RuntimeValue c = machineGetFast(&frame, i->data.alloc.count);
            if (c.type == VALUE_NUMBER) n = (int)c.as.number;
          }
          v.type = VALUE_ARRAY;
          v.as.array.length = n;
          /* Buffer dari GC heap — array kosong cukup NULL (jangan
           * alloc-then-free: mismatch allocator memicu double free). */
          v.as.array.items = n > 0 ? gccalloc((size_t)n, sizeof(RuntimeValue)) : NULL;
        } else if (i->data.alloc.type && i->data.alloc.type->kind == IR_TYPE_OBJECT) {
          v = valueObject(NULL);
        }
        if (i->result) machineSetFast(&frame, i->result, v);
        break;
      }
      case IR_CALL:
        if (i->result)
          machineSetFast(&frame, i->result,
                     execCall(&frame, i->data.call.callee, i->data.call.args, i->data.call.count));
        else
          execCall(&frame, i->data.call.callee, i->data.call.args, i->data.call.count);
        break;
      case IR_INTERP: {
        /* Trampoline: node yang butuh runtime penuh (NODE_MOD import/
         * export/namespace) dievaluasi lewat interpreter dispatch.
         * Payload call.count = AST node id. */
        InterpreterResult r =
            interpretNode(m->astRef, (int)i->data.call.count, frame.env, m->error);
        if (i->result) machineSetFast(&frame, i->result, r.value);
        /* FLOW_ERROR (type check gagal) menghentikan fungsi ini. */
        if (r.flow == FLOW_ERROR) {
          if (frameTryRecover(&frame, &next)) break;
          machineHalt(&frame);
          machineFree(&frame);
          return valueNull();
        }
        break;
      }
      case IR_CHECK: {
        /* Semantic check struct-first: validasi value terhadap tipe
         * (scalar/struct/array-of-struct) via analyzer registry.
         * Handle VALUE_PTR: view type check via registry v3 (gcregtype)
         * — scalar check tidak berlaku.
         * Lokasi error: node value sisi kanan (presisi baris:kolom). */
        RuntimeValue v = machineGetFast(&frame, i->data.check.value);
        if (i->data.check.nodeId >= 0 && i->data.check.nodeId < m->astRef->length) {
          AstNode *vn = &m->astRef->ast[i->data.check.nodeId];
          setRuntimeErrorLocation(vn->line, vn->row);
        }
        /* Param opsional: argumen yang tidak diberikan diikat ke null dan
         * tidak divalidasi terhadap anotasi. Nama tipe tak dikenal tetap
         * ditolak. */
        if (!i->data.check.funcName && i->data.check.value &&
            i->data.check.value->kind == IR_VALUE_PARAM) {
          int paramIndex = -1;
          for (int p = 0; p < (int)fn->param_count; p++)
            if (fn->params[p] == i->data.check.value) {
              paramIndex = p;
              break;
            }
          if (paramIndex >= argc && analyzerIsKnownType(i->data.check.type)) {
            break;
          }
        }
        if (i->data.check.funcName) {
          /* Return-type contract: pesan error presisi dengan nama fungsi
           * (analyzerCheckReturnType). */
          if (!analyzerCheckReturnType(i->data.check.funcName, i->data.check.type, v, m->error)) {
            if (frameTryRecover(&frame, &next)) break;
            machineHalt(&frame);
            machineFree(&frame);
            return valueNull();
          }
        } else if (v.type == VALUE_PTR) {
          if (!memoryHandleTypeCheck(v, i->data.check.type, m->error)) {
            if (frameTryRecover(&frame, &next)) break;
            machineHalt(&frame);
            machineFree(&frame);
            return valueNull();
          }
        } else if (!analyzerCheckType(i->data.check.type, v, m->error)) {
          if (frameTryRecover(&frame, &next)) break;
          machineHalt(&frame);
          machineFree(&frame);
          return valueNull(); /* bailing out — error sudah ditambahkan */
        }
        /* Instance new Object() lolos kontrak struct (design/object.txt):
         * stamp __type — set/update/delete strict terhadap layout.
         * Append ke tail shared object: terlihat di binding tujuan. */
        if (v.type == VALUE_OBJECT && objectIsInstance(v) && analyzerFindStruct(i->data.check.type))
          valueObjectSet(&v, "__type", valueString(i->data.check.type));
        break;
      }
      case IR_AWAIT: {
        RuntimeValue v = machineGetFast(&frame, i->data.unary.value);
        RuntimeValue out = v;
        if (v.type == VALUE_OBJECT) {
          RuntimeValue st = valueNull();
          if (valueObjectGet(v, "status", &st) && st.type == VALUE_STRING && st.as.string) {
            if (!strcmp(st.as.string, "ERROR")) {
              out = valueNull();
              valueObjectGet(v, "error", &out);
            } else if (!strcmp(st.as.string, "SUCCESS") || !strcmp(st.as.string, "AWAIT")) {
              out = valueNull();
              valueObjectGet(v, "data", &out);
            }
          }
        }
        if (i->result) machineSetFast(&frame, i->result, out);
        break;
      }
      case IR_TRY_START:
        /* Catat snapshot daftar error + blok catch tujuan. */
        if (frame.tryDepth < IR_TRY_DEPTH_MAX) {
          frame.tryStack[frame.tryDepth].catchBlock = i->data.try_start.target;
          frame.tryStack[frame.tryDepth].errSize = frame.error ? frame.error->size : 0;
          frame.tryDepth++;
        }
        break;
      case IR_TRY_END:
        break;
      case IR_TRY_CATCH: {
        /* Pesan error body (bila ada) menjadi nilai variabel catch;
         * error itu dipotong dari daftar agar tidak dilaporkan lagi. */
        const char *message = "Error";
        if (frame.tryDepth > 0) {
          int top = frame.tryDepth - 1;
          if (frame.error && frame.error->size > frame.tryStack[top].errSize) {
            ErrorInfo *info = &frame.error->info[frame.tryStack[top].errSize];
            if (info->message)
              message = info->message;
            else if (info->code)
              message = info->code;
            frame.error->size = frame.tryStack[top].errSize;
          }
          frame.tryDepth--;
        }
        if (i->data.try_catch.name)
          semSet(frame.env, i->data.try_catch.name, valueString(message));
        break;
      }
      case IR_RETURN: {
        RuntimeValue ret = machineGetFast(&frame, i->data.return_value.value);
        /* void enforcement (sejajar interpretCall interpreter):
         * `foo(): void { return v }` dengan v non-null = TypeError fatal. */
        if (fn->return_type && fn->return_type->name && !strcmp(fn->return_type->name, "void") &&
            ret.type != VALUE_NULL) {
          if (frame.error) {
            static char message[256];
            snprintf(message, sizeof(message), "function '%s' is void and cannot return a value",
                     fn->name ? fn->name : "?");
            addError(frame.error, (ErrorInfo){.code = "TypeError",
                                              .message = message,
                                              .line = 0,
                                              .row = 0,
                                              .type = ERR_TYPE_MISMATCH});
          }
          machineHalt(&frame);
        }

        machineFree(&frame);
        /* `: promise` — hasil fungsi async dibungkus handle, sejajar
         * jalur interpreter (promise eager). */
        if (fn->return_type && fn->return_type->name &&
            !strcmp(fn->return_type->name, "promise"))
          return valueAsyncHandle("SUCCESS", ret, valueNull());
        return ret;
      }
      case IR_JUMP:
        next = i->data.jump.target;
        break;
      case IR_BRANCH:
        next = machineTruthyFast(&frame, i->data.branch.condition) ? i->data.branch.then_block
                                                               : i->data.branch.else_block;
        break;
      default:
        break;
      }

      /* Error di dalam body try (termasuk berasal dari callee atau
       * instruksi yang menambah error tanpa halt): lompat ke blok catch. */
      if (!next && frame.tryDepth > 0 &&
          ((frame.error && frame.error->size > frame.tryStack[frame.tryDepth - 1].errSize) ||
           machineHaltedFast(&frame)))
        frameTryRecover(&frame, &next);

      if (next) break; /* terminator mengakhiri blok */
    }

    if (!next) break; /* blok berakhir tanpa terminator */
    block = next;
  }

  machineFree(&frame);
  if (fn->return_type && fn->return_type->name &&
      !strcmp(fn->return_type->name, "promise"))
    return valueAsyncHandle("SUCCESS", valueNull(), valueNull());
  return valueNull();
}
