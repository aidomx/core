#include <rupa.h>
#include "test_internal.h"

/* ================================================================
 * test_wasm.c — differential test backend WASM (`rupa test wasm`)
 *
 * Setiap file top-level di tests/wasm/ di-compile lewat
 * `--target wasm32` (Track B) dan, bila compiler Track A tersedia, `--target wasm32-c`
 * (Track A). Module .wasm dijalankan dengan wasmtime atau Node WASI; stdout
 * dan exit code dibandingkan dengan jalur interpreter (`run()`).
 *
 * `wasm: expect-fail` wajib gagal compile di kedua track.
 * `wasm: track-a-only` dilewati Track B dan diuji diferensial pada Track A.
 * ================================================================ */

static int wasmCaptureTo(const char *cmd, const char *outPath) {
  if (!cmd || !outPath) return 1;
  size_t need = strlen(cmd) + 3 + strlen(outPath) + 1;
  char *full = malloc(need);
  if (!full) return 1;
  snprintf(full, need, "%s > %s", cmd, outPath);
  int status = system(full);
  free(full);
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static char *wasmReadFile(const char *path) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return NULL;
  fseek(fp, 0, SEEK_END);
  long size = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (size < 0) {
    fclose(fp);
    return NULL;
  }
  char *buf = malloc((size_t)size + 1);
  if (!buf) {
    fclose(fp);
    return NULL;
  }
  size_t got = fread(buf, 1, (size_t)size, fp);
  fclose(fp);
  buf[got] = '\0';
  return buf;
}

/* Jalankan compiler WASM untuk satu file lewat jalur CLI yang sama. */
static int wasmCompile(const char *path, const char *target, const char *output) {
  const char *args[6] = {"rupa", path, "--target", target, "-o", output};
  return run(args, 6);
}

/* Jalankan module .wasm dengan wasmtime, tangkap stdout + exit code. */
static int wasmRunTime(const char *wasmPath, const char *outPath) {
  char cmd[2048];
  if (system("wasmtime --version > /dev/null 2>&1") == 0)
    snprintf(cmd, sizeof(cmd), "wasmtime run '%s'", wasmPath);
  else
    snprintf(cmd, sizeof(cmd), "node tests/wasm/run_wasm.mjs '%s'", wasmPath);
  return wasmCaptureTo(cmd, outPath);
}

static bool wasmHasMarker(const char *path, const char *marker) {
  char *src = wasmReadFile(path);
  if (!src) return false;
  bool hit = strstr(src, marker) != NULL;
  free(src);
  return hit;
}

static bool wasmTrackAAvailable(void) {
  const char *cc = getenv("RUPA_WASM_CC");
  return (cc && *cc) || system("clang --version > /dev/null 2>&1") == 0;
}

int testWasm(const char *paths[], int length) {
  if (!paths || length <= 0) {
    printf("No test files.\n");
    return 0;
  }

  bool haveWasmtime = system("wasmtime --version > /dev/null 2>&1") == 0;
  bool haveNode = system("node --version > /dev/null 2>&1") == 0;
  bool haveRuntime = haveWasmtime || haveNode;
  bool haveTrackA = wasmTrackAAvailable();
  if (!haveRuntime) {
    fprintf(stderr,
            "wasm test: butuh wasmtime atau Node.js untuk menjalankan WASM\n");
    return 1;
  }

  int passed = 0, failed = 0;
  printf("> WASM differential tests (Track B%s, %s)\n",
         haveTrackA ? " + Track A" : "", haveWasmtime ? "wasmtime" : "Node WASI");

  for (int i = 0; i < length; i++) {
    const char *path = paths[i];
    printf("\n--- %s ---\n", path);

    unsigned long h = 1469598103934665603ULL;
    for (const char *p = path; *p; p++)
      h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    char base[96];
    snprintf(base, sizeof(base), "/tmp/rupa_wasm_%lx", h);
    char wasmB[128], wasmC[128], outB[128], outC[128], interpOut[128];
    snprintf(wasmB, sizeof(wasmB), "%s.b.wasm", base);
    snprintf(wasmC, sizeof(wasmC), "%s.c.wasm", base);
    snprintf(outB, sizeof(outB), "%s.b.out", base);
    snprintf(outC, sizeof(outC), "%s.c.out", base);
    snprintf(interpOut, sizeof(interpOut), "%s.interp", base);

    if (wasmHasMarker(path, "wasm: expect-fail")) {
      int statusB = wasmCompile(path, "wasm32", wasmB);
      int statusC = 0;
      bool okB = statusB != 0 && access(wasmB, F_OK) != 0;
      bool okC = true;
      if (haveTrackA) {
        statusC = wasmCompile(path, "wasm32-c", wasmC);
        okC = statusC != 0 && access(wasmC, F_OK) != 0;
      }
      if (okB && okC) {
        printf("PASS | %s (ditolak jelas, tanpa output)\n", path);
        passed++;
      } else {
        printf("FAIL | %s (expect-fail tidak terpenuhi: B=%d C=%d"
               " fileB=%d fileC=%d)\n",
               path, statusB, statusC, access(wasmB, F_OK) == 0,
               access(wasmC, F_OK) == 0);
        failed++;
      }
      unlink(wasmB);
      unlink(wasmC);
      continue;
    }

    /* 1. Baseline interpreter (jalur `rupa file.rp`). */
    const char *runPaths[2] = {"rupa", path};
    int interpStatus = runnerCaptureStdoutTo(interpOut, runPaths, 2);
    char *interpText = wasmReadFile(interpOut);

    bool ok = interpText != NULL;
    if (!ok) {
      printf("FAIL | %s (interpreter tidak menghasilkan output)\n", path);
      failed++;
      free(interpText);
      unlink(interpOut);
      continue;
    }

    if (wasmHasMarker(path, "wasm: track-a-only")) {
      if (!haveTrackA) {
        printf("SKIP | %s (Track A compiler tidak ditemukan)\n", path);
        free(interpText);
        unlink(interpOut);
        continue;
      }
      int statusC = wasmCompile(path, "wasm32-c", wasmC);
      bool trackAOk = statusC == 0 && access(wasmC, F_OK) == 0;
      if (trackAOk) {
        int runC = wasmRunTime(wasmC, outC);
        char *textC = wasmReadFile(outC);
        trackAOk = textC && strcmp(textC, interpText) == 0 && runC == interpStatus;
        if (!trackAOk)
          printf("FAIL | %s (Track A berbeda: interpreter status=%d [%s], Track A status=%d [%s])\n",
                 path, interpStatus, interpText, runC, textC ? textC : "(null)");
        free(textC);
      } else {
        printf("FAIL | %s (Track A compile gagal, status=%d)\n", path, statusC);
      }
      if (trackAOk) { printf("PASS | %s (Track A-only)\n", path); passed++; }
      else failed++;
      unlink(wasmC); unlink(outC); free(interpText); unlink(interpOut);
      continue;
    }

    /* 2. Track B: compile + run + bandingkan stdout/exit code. */
    int statusB = wasmCompile(path, "wasm32", wasmB);
    if (statusB != 0 || access(wasmB, F_OK) != 0) {
      printf("FAIL | %s (Track B compile gagal, status=%d)\n", path, statusB);
      ok = false;
    } else {
      int runB = wasmRunTime(wasmB, outB);
      char *textB = wasmReadFile(outB);
      if (!textB || strcmp(textB, interpText) != 0 || runB != interpStatus) {
        printf("FAIL | %s (Track B berbeda dari interpreter)\n", path);
        printf("       interpreter status=%d [%s]\n", interpStatus, interpText);
        printf("       track B     status=%d [%s]\n", runB, textB ? textB : "(null)");
        ok = false;
      }
      free(textB);
    }
    unlink(wasmB);
    unlink(outB);

    /* 3. Track A (bila clang tersedia). */
    if (ok && haveTrackA) {
      int statusC = wasmCompile(path, "wasm32-c", wasmC);
      if (statusC != 0 || access(wasmC, F_OK) != 0) {
        printf("FAIL | %s (Track A compile gagal, status=%d)\n", path, statusC);
        ok = false;
      } else {
        int runC = wasmRunTime(wasmC, outC);
        char *textC = wasmReadFile(outC);
        if (!textC || strcmp(textC, interpText) != 0 || runC != interpStatus) {
          printf("FAIL | %s (Track A berbeda dari interpreter)\n", path);
          printf("       interpreter status=%d [%s]\n", interpStatus, interpText);
          printf("       track A     status=%d [%s]\n", runC, textC ? textC : "(null)");
          ok = false;
        }
        free(textC);
      }
      unlink(wasmC);
      unlink(outC);
    }

    if (ok) {
      printf("PASS | %s\n", path);
      passed++;
    } else {
      failed++;
    }
    free(interpText);
    unlink(interpOut);
  }

  printf("\n> WASM test summary\n");
  printf("Passed : %d\n", passed);
  printf("Failed : %d\n", failed);
  printf("Status : %s\n", failed == 0 ? "Success" : "Failed");
  return failed == 0 ? 0 : 1;
}
