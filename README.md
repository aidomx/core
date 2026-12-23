# core

`core` adalah compiler dan runtime inti bahasa Rupa. Library ini mencakup
lexer, parser, semantic analyzer, representasi IR, interpreter, backend
eksekusi IR, formatter, REPL, CLI bootstrap, serta pipeline proyek
`rupa go dev/build`.

Di workspace Rupa, `core` dibangun menjadi `librupa.a`/`librupa.so` dan binary
`bin/rupa`. `core` bergantung pada `bade` untuk modul native dan runtime,
serta `codegen` untuk backend codegen C dan WebAssembly.

## Struktur

```text
core/
├── include/rupa.h          # header publik untuk konsumer librupa
└── src/
    ├── bootstrap/loader.c  # parsing argv + dispatch CLI (rupa ...)
    ├── compiler/
    │   ├── lexer/          # tokenisasi + source location
    │   ├── parser/         # AST, grammar, factory node
    │   ├── semantic/       # analisis semantik + symbol table
    │   ├── interpreter/    # evaluator: nilai, fungsi, statement, modul
    │   └── ir/             # rewrite AST→IR, optimize, execute IR, debug
    ├── formatter/          # formatter source Rupa
    ├── prompt/             # perintah CLI, rupa go, serve, test runner
    ├── repl/               # REPL interaktif
    ├── editor/             # komponen editor terminal
    ├── runtime/            # context, garbage collector arena, IO
    ├── caches/             # cache pipeline/syntax
    ├── state/              # state input & flag
    ├── debug/              # utilitas debugging
    └── utils/              # helper string/misc
```

## Pipeline bahasa

1. **Lexer & parser** mengubah source `.rp` menjadi AST.
2. **Semantic analyzer** memeriksa symbol, scope, tipe, dan deklarasi modul.
3. **IR rewrite** (`compiler/ir/rewrite*.c`) menurunkan AST menjadi IR.
   Bagian yang belum diturunkan dapat memakai fallback interpreter lewat
   instruksi `IR_INTERP`.
4. **Optimizer** (`irOptimize`) melakukan peephole sederhana pada IR.
5. **Eksekusi** berjalan lewat interpreter IR (`executeIR`) atau jalur
   interpreter langsung. Backend native/WASM berada di proyek `codegen`.

Untuk target WASM, rewrite dapat mengaktifkan resolusi modul stdlib `rupa.*`
ke adapter `rupamod/<pkg>/wasm.rp` lewat `rewriteSetWasmStdlib()`; flag ini
thread-local agar aman dipakai bersamaan dengan server SSR di thread lain.

## API publik

Konsumer C cukup menyertakan `include/rupa.h`:

```c
#include <rupa.h>

int main(int argc, const char *argv[]) {
  return loader(argv, argc);
}
```

API utama yang tersedia antara lain:

- `loader(argv, argc)` — bootstrap/CLI Rupa
- `execute(code)` — evaluasi kode Rupa dari C
- `semCreateEnv`, `semSet`, `semGet`, `semMarkPub`, `semHasPub` — scope
- `valueNumber`, `valueString`, `valueObjectGet`, ... — manipulasi nilai
- `createIR`, `rewrite`, `executeIR`, `compileIR`, `debugIRModule` — IR
- `gcinit`, `gcclean`, `gcstrdup` — arena garbage collector

Contoh link mengikuti `include/rupa.h`:

```bash
cc -std=gnu11 -Iinclude main.c lib/librupa.a -lm -lpthread -lssl -lcrypto -o app
```

## Perintah CLI

```bash
rupa <file.rp>                 # jalankan file Rupa / compile CLI
rupa -e <code>                 # evaluasi kode inline
rupa -                         # baca program dari stdin
rupa test [kategori]           # jalankan test suite
rupa fmt <file.rp>             # format source
rupa ast <file.rp>             # tampilkan AST
rupa ir <file.rp>              # tampilkan IR
rupa irexec <file.rp>          # eksekusi lewat IR
rupa semantic <file.rp>        # cek semantik
rupa go [target]               # jalankan proyek .spec
rupa go dev | build            # mode development / build statis
rupa profile <file.rp>         # profil tahap runtime
rupa help [topik]              # bantuan CLI
```

## Build dan test

`core` dibangun melalui workspace root Rupa:

```bash
satria -w --dev   # build development
satria -w         # build + paket release
```

Dependensi sistem mengikuti `WsBuildfile` di root (`libssl`/`libcrypto`,
`libsqlite3`, `pthread`, `libm`). Setelah build, test dapat dijalankan dengan
binary root `bin/rupa`, misalnya:

```bash
./bin/rupa test
./bin/rupa test exec
./bin/rupa exec tests/execution/dom.rp
```

## Lisensi

Apache License 2.0 — lihat `LICENSE` di root repositori Rupa.
