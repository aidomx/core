#include <rupa.h>

/* CLI/bootstrap rupa memakai pola yang sama dengan satria
 * (design/bootstrap.md): tiga fase terpisah.
 *
 *   loaderParse : argv -> Loader. MURNI: tidak ada gcinit, tidak ada scan
 *                 stdlib, tidak ada mutasi environment.
 *   loaderApply : mutasi environment yang sudah diputuskan parser (arena GC
 *                 dan indeks stdlib).
 *   loaderRun   : consumer murni — hanya switch(ld->cmd) ke handler.
 *
 * Semua argumen sesudah command disimpan sebagai slice argv, sehingga fase
 * dispatch tidak pernah mem-parse argv lagi. */

#define LOADER_FMT_EXCLUDES 64

typedef enum {
  CMD_NONE = 0,
  CMD_REPL,        /* tanpa argumen: REPL interaktif */
  CMD_HELP,        /* help [topic] */
  CMD_EXEC,        /* -e <code> */
  CMD_PROFILE,     /* profile <args...> */
  CMD_FILE,        /* ast|ir|irexec|exec|semantic|stress|repl <file...> */
  CMD_TEST,        /* test <args...> */
  CMD_TEST_FLAGS,  /* -t, -lt: cluster diteruskan utuh ke testDispatch */
  CMD_LIST_L,      /* -l [category] */
  CMD_LIST,        /* list | list tests [category] */
  CMD_GO,          /* go <args...> */
  CMD_SPEC,        /* spec <args...> */
  CMD_FMT,         /* fmt [opsi...] */
  CMD_VERSION,     /* --version */
  CMD_MODULE,      /* install|add|update|delete|remove */
  CMD_RUN          /* autorun: rupa <file> ... (run() membaca argv penuh) */
} LoaderCommand;

typedef enum {
  FMT_HELP = 0,
  FMT_STDIN,
  FMT_LIST,
  FMT_SELECT,
  FMT_PATH,
  FMT_FILE
} FmtAction;

typedef struct {
  LoaderCommand cmd;
  const char *token; /* token command asli (diagnostik) */
  const char **args; /* slice argv milik caller */
  int argc;

  const char *exec_code;  /* CMD_EXEC; NULL = argumen kurang */
  bool exec_stdin;        /* CMD_EXEC `-e --`: baca kode dari stdin */
  const char *help_topic; /* CMD_HELP; NULL = help umum */

  /* CMD_FMT: hasil parsing opsi, bukan kerja. */
  FmtAction fmt_action;
  bool fmt_help; /* tampilkan showFmtHelp() lalu keluar dengan fmt_rc */
  int fmt_rc;
  const char *fmt_path;
  const char *fmt_select;
  const char *fmt_excludes[LOADER_FMT_EXCLUDES];
  int fmt_exclude_count;
} Loader;

/* ------------------------------ Fase 1: Parse ------------------------------ */

static bool loaderIsFileCommand(const char *s) {
  return strcmp(s, "ast") == 0 || strcmp(s, "ir") == 0 || strcmp(s, "irexec") == 0 ||
         strcmp(s, "exec") == 0 || strcmp(s, "semantic") == 0 || strcmp(s, "stress") == 0 ||
         strcmp(s, "repl") == 0;
}

static bool loaderIsModuleCommand(const char *s) {
  return strcmp(s, "install") == 0 || strcmp(s, "add") == 0 || strcmp(s, "update") == 0 ||
         strcmp(s, "delete") == 0 || strcmp(s, "remove") == 0;
}

static void loaderSetSlice(Loader *ld, LoaderCommand cmd, const char *token, const char *argv[],
                           int length, int start) {
  ld->cmd = cmd;
  ld->token = token;
  ld->args = argv + start;
  ld->argc = length - start;
}

/* Parse opsi fmt (composable: --list, --path, --select, --exclude boleh
 * dikombinasikan dalam urutan apa pun). Mengembalikan 0 bila argv valid,
 * 1 bila pemakaian salah (pesan sudah dicetak, sama seperti sebelumnya). */
static int loaderParseFmt(Loader *ld, const char *argv[], int length, int start) {
  ld->cmd = CMD_FMT;
  ld->token = "fmt";
  ld->fmt_action = FMT_HELP;
  ld->fmt_rc = 0;

  if (start >= length) {
    ld->fmt_help = true;
    ld->fmt_rc = 1;
    return 0;
  }
  const char *sub = argv[start];
  if (strcmp(sub, "help") == 0 || strcmp(sub, "--help") == 0 || strcmp(sub, "-h") == 0) {
    ld->fmt_help = true;
    return 0;
  }
  if (strcmp(sub, "-") == 0) {
    ld->fmt_action = FMT_STDIN;
    return 0;
  }

  bool wantList = false;
  bool wantPath = false;
  const char *pathArg = NULL;
  const char *selectArg = NULL;
  int excludeCount = 0;
  bool badUsage = false;

  for (int j = start; j < length; j++) {
    const char *arg = argv[j];
    if (strcmp(arg, "--list") == 0) {
      wantList = true;
    } else if (strcmp(arg, "--path") == 0) {
      if (j + 1 >= length || argv[j + 1][0] == '-') {
        fprintf(stderr, "fmt: --path requires a path (e.g. syntax)\n");
        badUsage = true;
        break;
      }
      pathArg = argv[++j];
      wantPath = true;
    } else if (strcmp(arg, "--select") == 0) {
      if (j + 1 >= length || argv[j + 1][0] == '-') {
        fprintf(stderr, "fmt: --select requires indexes (e.g. 1,2,3)\n");
        badUsage = true;
        break;
      }
      selectArg = argv[++j];
    } else if (strcmp(arg, "--exclude") == 0) {
      if (j + 1 >= length || argv[j + 1][0] == '-') {
        fprintf(stderr, "fmt: --exclude requires a path\n");
        badUsage = true;
        break;
      }
      if (excludeCount < LOADER_FMT_EXCLUDES) ld->fmt_excludes[excludeCount++] = argv[++j];
    } else if (strncmp(arg, "--exclude=", 10) == 0) {
      if (excludeCount < LOADER_FMT_EXCLUDES) ld->fmt_excludes[excludeCount++] = arg + 10;
    } else if (arg[0] == '-') {
      fprintf(stderr, "fmt: unknown option '%s'\n", arg);
      badUsage = true;
      break;
    } else if (!pathArg) {
      pathArg = arg; /* kategori/path posisi tunggal, mis. "syntax" */
    } else {
      fprintf(stderr, "fmt: unexpected argument '%s'\n", arg);
      badUsage = true;
      break;
    }
  }

  if (badUsage) return 1;

  ld->fmt_path = pathArg;
  ld->fmt_select = selectArg;
  ld->fmt_exclude_count = excludeCount;
  if (wantList) {
    ld->fmt_action = FMT_LIST;
  } else if (selectArg) {
    ld->fmt_action = FMT_SELECT;
  } else if (pathArg && wantPath) {
    ld->fmt_action = FMT_PATH;
  } else if (pathArg) {
    ld->fmt_action = FMT_FILE;
  } else {
    ld->fmt_help = true;
    ld->fmt_rc = 1;
  }
  return 0;
}

int loaderParse(int length, const char *argv[], Loader *ld) {
  memset(ld, 0, sizeof(*ld));
  ld->cmd = CMD_NONE;

  if (length <= 1) {
    ld->cmd = CMD_REPL;
    return 0;
  }

  /* args[0] adalah nama program, mulai parsing dari argv[1]. */
  for (int i = 1; i < length; i++) {
    const char *a = argv[i];

    if (strcmp(a, "help") == 0 || strcmp(a, "--help") == 0) {
      /* help <topic> generik: topic = nama section di src/prompt/cmd.txt
       * (compiler, formatter, test, list, project, module, repl). */
      ld->cmd = CMD_HELP;
      ld->token = a;
      ld->help_topic = (i + 1 < length) ? argv[i + 1] : NULL;
      return 0;
    }

    /* `-` = baca program dari stdin (heredoc/pipe). Token setelahnya
     * menjadi argumen program (RUPA_ARGS) — dulu langsung diabaikan. */
    if (strcmp(a, "-") == 0) {
      loaderSetSlice(ld, CMD_EXEC, a, argv, length, i + 1);
      ld->exec_stdin = true;
      return 0;
    }

    if (strcmp(a, "-e") == 0) {
      ld->cmd = CMD_EXEC;
      ld->token = a;
      /* `-e --` = baca program dari stdin (heredoc/pipe); `-e <code>`
       * tetap inline. Tanpa `--`, argumen berikutnya adalah kode. */
      if (i + 1 < length && strcmp(argv[i + 1], "--") == 0) {
        /* Sisa token = argumen program, bukan error. */
        loaderSetSlice(ld, CMD_EXEC, a, argv, length, i + 2);
        ld->exec_stdin = true;
      } else {
        ld->exec_code = (i + 1 < length) ? argv[i + 1] : NULL;
      }
      return 0;
    }

    if (strcmp(a, "profile") == 0) {
      loaderSetSlice(ld, CMD_PROFILE, a, argv, length, i + 1);
      return 0;
    }

    if (loaderIsFileCommand(a)) {
      /* Bentuk bebas single/multi file — tidak terikat tests/. */
      loaderSetSlice(ld, CMD_FILE, a, argv, length, i);
      return 0;
    }

    if (strcmp(a, "test") == 0) {
      loaderSetSlice(ld, CMD_TEST, a, argv, length, i + 1);
      return 0;
    }

    if (strcmp(a, "-t") == 0 ||
        (a[0] == '-' && strspn(a + 1, "tl") == strlen(a + 1) && strspn(a + 1, "tl") > 0 &&
         strchr(a, 't'))) {
      /* Cluster shortcut test: -t, -lt — diteruskan utuh ke testDispatch. */
      loaderSetSlice(ld, CMD_TEST_FLAGS, a, argv, length, i);
      return 0;
    }

    if (strcmp(a, "-l") == 0) {
      loaderSetSlice(ld, CMD_LIST_L, a, argv, length, i);
      return 0;
    }

    if (strcmp(a, "list") == 0) {
      loaderSetSlice(ld, CMD_LIST, a, argv, length, i);
      return 0;
    }

    if (strcmp(a, "go") == 0) {
      loaderSetSlice(ld, CMD_GO, a, argv, length, i + 1);
      return 0;
    }

    if (strcmp(a, "spec") == 0) {
      loaderSetSlice(ld, CMD_SPEC, a, argv, length, i + 1);
      return 0;
    }

    if (strcmp(a, "fmt") == 0) return loaderParseFmt(ld, argv, length, i + 1);

    if (strcmp(a, "--version") == 0 || strcmp(a, "version") == 0) {
      ld->cmd = CMD_VERSION;
      ld->token = a;
      return 0;
    }

    if (loaderIsModuleCommand(a)) {
      loaderSetSlice(ld, CMD_MODULE, a, argv, length, i);
      return 0;
    }

    if (a[0] == '-') {
      /* -o adalah modifier untuk autorun; mode compile diputuskan di run()
       * setelah frontend menghasilkan IR. */
      if (strcmp(a, "-o") == 0 && i == 2) {
        if (i + 1 >= length) {
          fprintf(stderr, "rupa: -o requires an output file\n");
          return 1;
        }
        i++;
        continue;
      }

      /* Opsi tidak dikenal — jangan jatuh ke autorun (membaca file). */
      fprintf(stderr, "rupa: unknown option '%s' (lihat: rupa help)\n", a);
      return 1;
    }

    /* Token bukan command: autorun — run() membaca argv penuh. */
    loaderSetSlice(ld, CMD_RUN, a, argv, length, 0);
    return 0;
  }

  /* Hanya opsi (mis. `rupa -o out`): biarkan run() memutuskan. */
  if (ld->cmd == CMD_NONE) loaderSetSlice(ld, CMD_RUN, NULL, argv, length, 0);
  return 0;
}

/* ----------------------------- Fase 2: Apply ------------------------------ */

/* Mutasi environment dipisah dari parsing: parsing yang gagal tidak pernah
 * meninggalkan arena GC atau indeks stdlib setengah jadi. */
void loaderApply(void) {
  gcinit(100);
  stdlibLoaderInit(); /* Scan ~/.rupa/stdlib/ and ./stdlib/ */
}

/* ---------------------------- Fase 3: Dispatch ---------------------------- */

/* Runner file bebas (tidak terikat tests/): rupa ast|ir|irexec|exec|semantic|stress|repl <file.rp> */
static int runSingleFile(const char *cmd, const char *paths[], int length) {
  if (strcmp(cmd, "repl") == 0 && length < 1) {
    startRepl(true); /* rupa repl tanpa file = REPL interaktif */
    return 0;
  }
  if (length < 1) {
    fprintf(stderr, "rupa %s: file.rp diperlukan", cmd);
    if (strcmp(cmd, "exec") == 0 || strcmp(cmd, "semantic") == 0 || strcmp(cmd, "stress") == 0)
      fprintf(stderr, " (batch: rupa test %s)", cmd);
    fprintf(stderr, "\n");
    return 1;
  }
  if (strcmp(cmd, "ast") == 0) {
    testAst(paths, length);
  } else if (strcmp(cmd, "ir") == 0) {
    testIR(paths, length);
  } else if (strcmp(cmd, "irexec") == 0) {
    testIRExec(paths, length);
  } else if (strcmp(cmd, "exec") == 0 || strcmp(cmd, "semantic") == 0 ||
             strcmp(cmd, "stress") == 0) {
    testExec(paths, length);
  } else if (strcmp(cmd, "repl") == 0) {
    testRepl(paths, length);
  } else {
    return 1;
  }
  return 0;
}

static int loaderDispatchFmt(const Loader *ld) {
  if (ld->fmt_help) {
    showFmtHelp();
    return ld->fmt_rc;
  }
  switch (ld->fmt_action) {
    case FMT_STDIN:
      return formatStdin();
    case FMT_LIST:
      return formatList(ld->fmt_path ? ld->fmt_path : "tests", true);
    case FMT_SELECT: {
      /* ld bertipe const: salin pointer exclude ke array lokal yang boleh
       * diteruskan sebagai `const char **`. */
      const char *excludes[LOADER_FMT_EXCLUDES];
      for (int i = 0; i < ld->fmt_exclude_count; i++) excludes[i] = ld->fmt_excludes[i];
      return formatSelect(ld->fmt_select, ld->fmt_path, excludes, ld->fmt_exclude_count);
    }
    case FMT_PATH:
      return formatList(ld->fmt_path, false);
    case FMT_FILE:
      return formatFile(ld->fmt_path);
    case FMT_HELP:
      break;
  }
  showFmtHelp();
  return 1;
}

static int loaderDispatchList(const Loader *ld) {
  const char **a = ld->args;

  if (ld->cmd == CMD_LIST_L) {
    /* -l = daftar modules; -l <category> = daftar file test kategori.
     * Options lain diteruskan sebagai argv mentah (testDispatch/stdlibManage
     * tetap pemilik parsing lanjutan). */
    if (ld->argc >= 2 && a[1][0] != '-') {
      const char *largs[] = {"-lt", a[1]};
      return testDispatch(largs, 2);
    }
    const char *largs[] = {"list"};
    return stdlibManage(largs, 1);
  }

  /* list = modules; list tests [category] = daftar file test. */
  if (ld->argc >= 2 && strcmp(a[1], "tests") == 0) {
    if (ld->argc >= 3) {
      const char *largs[] = {"-lt", a[2]};
      return testDispatch(largs, 2);
    }
    const char *largs[] = {"-lt"};
    return testDispatch(largs, 1);
  }
  return stdlibManage(a, ld->argc);
}

static int loaderRun(const Loader *ld) {
  switch (ld->cmd) {
    case CMD_NONE:
      break;

    case CMD_REPL:
      startRepl(true);
      return 0;

    case CMD_HELP:
      if (ld->help_topic) {
        if (!helpShowSection(ld->help_topic)) {
          fprintf(stderr, "help: unknown topic '%s'\n", ld->help_topic);
          help(false);
          return 1;
        }
      } else {
        help(false);
      }
      return 0;

    case CMD_EXEC:
      if (ld->exec_stdin) {
        runnerSetProgramArgs(ld->args, ld->argc);
        return executeStdin();
      }
      if (!ld->exec_code) {
        fprintf(stderr, "Error: -e requires a code argument.\n");
        return 0;
      }
      execute(ld->exec_code);
      return 0;

    case CMD_PROFILE:
      return profileRun(ld->args, ld->argc);

    case CMD_FILE:
      return runSingleFile(ld->token, ld->args + 1, ld->argc - 1);

    case CMD_TEST:
      return testDispatch(ld->args, ld->argc);

    case CMD_TEST_FLAGS:
      /* Cluster diteruskan utuh (termasuk flag), lihat loaderParse. */
      return testDispatch(ld->args, ld->argc);

    case CMD_LIST_L:
    case CMD_LIST:
      return loaderDispatchList(ld);

    case CMD_GO:
      return goCompile(ld->args, ld->argc);

    case CMD_SPEC:
      return specCommand(ld->args, ld->argc);

    case CMD_FMT:
      return loaderDispatchFmt(ld);

    case CMD_VERSION:
      version();
      return 0;

    case CMD_MODULE:
      return stdlibManage(ld->args, ld->argc);

    case CMD_RUN:
      return run(ld->args, ld->argc);
  }

  fprintf(stderr, "command is not found!\n");
  return 1;
}

int loader(const char *args[], int length) {
  Loader ld;
  int rc = loaderParse(length, args, &ld);
  if (rc != 0) return rc; /* usage error: environment belum disentuh */

  loaderApply();
  rc = loaderRun(&ld);
  gcclean();
  return rc;
}
