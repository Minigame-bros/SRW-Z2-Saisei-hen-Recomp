#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>

#include "psprecomp/config.h"
#include "psprecomp/cpu.h"
#include "psprecomp/dispatch.h"
#include "psprecomp/hle.h"
#include "psprecomp/iso_fs.h"
#include "psprecomp/mem.h"
#include "psprecomp/module.h"
#include "psprecomp/window.h"
#include "iso_setup.h"

// Defined in srwz2_register.c
extern void psp_recomp_register(void);
extern void psp_ge_dump_stats(FILE *out);
extern void psp_threadman_dump(FILE *out);
extern void psp_ctrl_stats(uint32_t *btn, uint64_t *reads);
extern void srwz2_mouse_init(void);

static const char *get_env_val(const char *name, char *buf, size_t buf_size);

static void normalize_slashes(char *path) {
  for (char *p = path; *p; p++) {
    if (*p == '\\') *p = '/';
  }
  size_t len = strlen(path);
  while (len > 1 && path[len - 1] == '/') {
    if (len == 3 && path[1] == ':') break;
    path[--len] = '\0';
  }
}

static void ensure_dir_recursive_host(const char *path) {
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "%s", path);
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/' || *p == '\\') {
      if (p - tmp == 2 && tmp[1] == ':') continue;
      char saved = *p;
      *p = '\0';
      CreateDirectoryA(tmp, NULL);
      *p = saved;
    }
  }
  CreateDirectoryA(tmp, NULL);
}

static void resolve_hybrid_savedata_root(const char *cli_save_dir,
                                         char *out_root, size_t cap,
                                         const char **out_source) {
  char env_buf[512];

  /* 1. CLI flag: --save-dir=<path> */
  if (cli_save_dir && cli_save_dir[0]) {
    snprintf(out_root, cap, "%s", cli_save_dir);
    normalize_slashes(out_root);
    *out_source = "CLI --save-dir";
    return;
  }

  /* 2. Environment variable: SRWZ2_SAVE_DIR */
  const char *env_dir = get_env_val("SRWZ2_SAVE_DIR", env_buf, sizeof(env_buf));
  if (env_dir && env_dir[0]) {
    snprintf(out_root, cap, "%s", env_dir);
    normalize_slashes(out_root);
    *out_source = "env SRWZ2_SAVE_DIR";
    return;
  }

  /* 3. Portable mode next to srwz2_pc.exe (save/ folder or portable.txt) */
  char exe_path[512];
  DWORD n = GetModuleFileNameA(NULL, exe_path, (DWORD)sizeof(exe_path));
  if (n > 0 && n < sizeof(exe_path)) {
    char *slash = strrchr(exe_path, '\\');
    if (!slash) slash = strrchr(exe_path, '/');
    if (slash) {
      *slash = '\0';
      char save_dir[512], marker[512];
      snprintf(save_dir, sizeof(save_dir), "%s\\save", exe_path);
      snprintf(marker, sizeof(marker), "%s\\portable.txt", exe_path);
      DWORD attr_dir = GetFileAttributesA(save_dir);
      DWORD attr_mk = GetFileAttributesA(marker);
      if ((attr_dir != INVALID_FILE_ATTRIBUTES &&
           (attr_dir & FILE_ATTRIBUTE_DIRECTORY)) ||
          attr_mk != INVALID_FILE_ATTRIBUTES) {
        snprintf(out_root, cap, "%s", save_dir);
        normalize_slashes(out_root);
        *out_source = "Portable (next to exe)";
        return;
      }
    }
  }

  /* 4. Windows default: %USERPROFILE%/Documents/My Games/SRW_Z2_Recomp */
  const char *user_prof = get_env_val("USERPROFILE", env_buf, sizeof(env_buf));
  if (user_prof && user_prof[0]) {
    snprintf(out_root, cap, "%s/Documents/My Games/SRW_Z2_Recomp", user_prof);
    normalize_slashes(out_root);
    *out_source = "Windows Documents (default)";
    return;
  }

  const char *appdata = get_env_val("APPDATA", env_buf, sizeof(env_buf));
  if (appdata && appdata[0]) {
    snprintf(out_root, cap, "%s/SRW_Z2_Recomp", appdata);
    normalize_slashes(out_root);
    *out_source = "Windows AppData (fallback)";
    return;
  }

  snprintf(out_root, cap, "save");
  *out_source = "local fallback";
}

#ifdef _WIN32
static void resolve_full_path_utf8(const char *in, char *out, size_t cap) {
  if (!in || !in[0]) {
    out[0] = '\0';
    return;
  }
  wchar_t win[1024], wfull[1024];
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in, -1, win, 1024);
  if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, in, -1, win, 1024);
  if (n > 0 && GetFullPathNameW(win, 1024, wfull, NULL) > 0) {
    WideCharToMultiByte(CP_UTF8, 0, wfull, -1, out, (int)cap, NULL, NULL);
    return;
  }
  snprintf(out, cap, "%s", in);
}

static void chdir_to_exe_dir(void) {
  wchar_t exe_w[1024];
  DWORD n = GetModuleFileNameW(NULL, exe_w, 1024);
  if (n > 0 && n < 1024) {
    wchar_t *slash = wcsrchr(exe_w, L'\\');
    if (slash) {
      *slash = L'\0';
      SetCurrentDirectoryW(exe_w);
    }
  }
}
#endif

static const char *get_env_val(const char *name, char *buf, size_t buf_size) {
  DWORD ret = GetEnvironmentVariableA(name, buf, (DWORD)buf_size);
  if (ret > 0 && ret < buf_size) {
    return buf;
  }
  return getenv(name);
}

static DWORD WINAPI WatchdogThread(LPVOID lpParam) {
  (void)lpParam;
  uint64_t last_calls = 0;
  int tick = 0;
  char env_buf[64];
  while (1) {
    Sleep(1000);
    tick++;
    uint64_t c = psp_dispatch_calls();
    uint32_t g_state = psp_read32(0x08DE0000 + 27580);
    uint16_t g_sub = psp_read16(0x08DE0000 + 27648);
    uint16_t g_sub2 = psp_read16(0x08DE0000 + 27654);
    uint32_t g_held = psp_read32(0x08DE0000 + 27604);
    uint32_t ctrl_btn = 0;
    uint64_t ctrl_reads = 0;
    psp_ctrl_stats(&ctrl_btn, &ctrl_reads);
    printf(
        "[WATCHDOG %ds] Calls: %llu (+%llu/s) | State=%u Sub=%u Sub2=%u Held=0x%08X Btn=0x%04X Ctrl=%llu | RA: 0x%08X | SP: 0x%08X | a0: "
        "0x%08X | v0: 0x%08X | VBlanks: %llu | FB: 0x%08X | I/O: %llu KB\n",
        tick, (unsigned long long)c, (unsigned long long)(c - last_calls),
        g_state, (unsigned)g_sub, (unsigned)g_sub2, g_held, ctrl_btn, (unsigned long long)ctrl_reads,
        psp_cpu.r[PSP_REG_RA], psp_cpu.r[PSP_REG_SP], psp_cpu.r[PSP_REG_A0],
        psp_cpu.r[PSP_REG_V0], (unsigned long long)psp_display_vblanks(),
        psp_display_framebuffer(),
        (unsigned long long)(psp_io_bytes_read() / 1024));
    /* Stack dump disabled to prevent blocking stdout */
    char auto_ss_buf[16];
    if (psp_display_framebuffer() != 0 &&
        get_env_val("SRWZ2_AUTO_SCREENSHOT", auto_ss_buf, sizeof(auto_ss_buf)) &&
        atoi(auto_ss_buf) > 0) {
      psp_display_capture("screenshot.ppm");
    }

    const char *max_sec_env =
        get_env_val("SRWZ2_MAX_SECONDS", env_buf, sizeof(env_buf));
    if (max_sec_env && atoi(max_sec_env) > 0 && tick >= atoi(max_sec_env)) {
      printf("[AUTO-EXIT] Reached SRWZ2_MAX_SECONDS=%d. Exiting cleanly.\n",
             atoi(max_sec_env));
      if (psp_display_framebuffer() != 0) {
        psp_display_capture("screenshot.ppm");
      }
      exit(0);
    }

    char menu_buf[64];
    const char *menu_test_env =
        get_env_val("SRWZ2_TEST_MENU", menu_buf, sizeof(menu_buf));
    if (menu_test_env && atoi(menu_test_env) > 0) {
      uint32_t game_state = psp_read32(0x08DE0000 + 27580);
      uint16_t title_sub = psp_read16(0x08DE0000 + 27648);
      printf("[TEST_MENU %ds] State=%u | TitleSub=%u\n", tick, game_state, (unsigned)title_sub);
      if (game_state == 7 || game_state == 10 || game_state == 4 || (game_state == 3 && tick >= 5)) {
        if (tick % 2 == 0) {
          printf("[TEST_MENU] Pulsing START/CIRCLE to enter Main Menu!\n");
          psp_ctrl_inject(0x0008 | 0x2000);
        } else {
          psp_ctrl_inject(0);
        }
      }
      char cap_name[64];
      snprintf(cap_name, sizeof(cap_name), "menu_s%u_%ds.ppm", game_state, tick);
      if (psp_display_framebuffer() != 0) {
        psp_display_capture(cap_name);
      }
    }

    char title_buf[64];
    const char *title_test_env =
        get_env_val("SRWZ2_TEST_TITLE", title_buf, sizeof(title_buf));
    if (title_test_env && atoi(title_test_env) > 0) {
      uint32_t game_state = psp_read32(0x08DE0000 + 27580);
      uint16_t title_sub = psp_read16(0x08DE0000 + 27648);
      int16_t idle_timer = (int16_t)psp_read16(0x08DE0000 + 27656);
      printf("[TEST_TITLE %ds] State=%u | TitleSub=%u | IdleTimer=%d\n", tick,
             game_state, (unsigned)title_sub, (int)idle_timer);

      // In State 7 or 10 (Title Screen: "press any button"):
      // Fast forward idle timer to 10 frames so Battle Demo launches
      // immediately!
      if (game_state == 7 || game_state == 10) {
        psp_ctrl_inject(0); // Ensure NO buttons pressed!
        if (idle_timer > 10) {
          printf("[TEST_TITLE] In Title Screen (State %u): setting idle timer "
                 "from %d to 10 to trigger Battle Demo!\n",
                 game_state, idle_timer);
          psp_write16(0x08DE0000 + 27656, 10);
        }
      } else if (game_state == 4 || (game_state == 3 && tick >= 25)) {
        if (tick % 2 == 0) {
          printf("[TEST_TITLE] In State %u (tick %ds): pulsing START/CIRCLE to "
                 "go to Title Screen!\n",
                 game_state, tick);
          psp_ctrl_inject(0x0008 | 0x2000);
        } else {
          psp_ctrl_inject(0);
        }
      } else if (game_state == 31 || game_state == 29) {
        // State 31: Battle Demo - do not auto-press CIRCLE so dialogue & pilot voices play naturally
        psp_ctrl_inject(0);
      } else {
        psp_ctrl_inject(0);
      }

      // During Battle Demo (State >= 26) or periodically, plus logo screens:
      if (game_state >= 26 || (tick >= 25 && tick % 2 == 0) || tick == 8 ||
          tick == 12 || tick == 16 || tick == 20) {
        char cap_name[64];
        snprintf(cap_name, sizeof(cap_name), "demo_s%u_%ds.ppm", game_state,
                 tick);
        if (psp_display_framebuffer() != 0) {
          psp_display_capture(cap_name);
          printf("[TEST_TITLE] Captured snapshot: %s (State=%u)\n", cap_name,
                 game_state);
        }
      }
    }

    char auto_buf[64];
    const char *auto_env =
        get_env_val("SRWZ2_AUTO_STAGE", auto_buf, sizeof(auto_buf));
    if (auto_env && atoi(auto_env) > 0) {
      uint64_t io_kb = psp_io_bytes_read() / 1024;
      static int auto_state = 0;
      static int state_timer = 0;

      uint32_t game_state = psp_read32(0x08DE0000 + 27580);
      if (auto_state == 0) {
        // Title Screen / Logos: pulse START | CIRCLE until we reach Main Menu (State 10)
        if (tick >= 5) {
          if (state_timer % 2 == 0) {
            printf("[AUTO] State 0 (gs=%u): Sending START/CIRCLE...\n", game_state);
            psp_ctrl_inject(0x0008 | 0x2000);
          } else {
            psp_ctrl_inject(0);
          }
          state_timer++;
          if (game_state == 10) {
            auto_state = 1;
            state_timer = 0;
            psp_ctrl_inject(0);
          }
        }
      } else if (auto_state == 1) {
        // Main Menu: pulse CIRCLE to select START (New Game)
        if (state_timer % 2 == 0) {
          printf("[AUTO] State 1 (gs=%u): Sending CIRCLE to select New Game...\n", game_state);
          psp_ctrl_inject(0x2000);
        } else {
          psp_ctrl_inject(0);
        }
        state_timer++;
        if (game_state == 24 || (io_kb > 2500 && state_timer > 4)) {
          auto_state = 2;
          state_timer = 0;
          psp_ctrl_inject(0);
        }
      } else if (auto_state == 2) {
        // Save Prompt: pulse CIRCLE to confirm "No save data / Start
        // anyway"
        if (state_timer % 2 == 0) {
          printf("[AUTO] State 2: Sending CIRCLE to pass Save prompt...\n");
          psp_ctrl_inject(0x2000);
        } else {
          psp_ctrl_inject(0);
        }
        state_timer++;
        // Character creation finishes loading when game_state == 24
        if (game_state == 24) {
          auto_state = 3;
          state_timer = 0;
          psp_ctrl_inject(0);
        }
      } else if (auto_state == 3) {
        // Character Creation -> Squad Name -> Stage 1 (per Chi dan.jpg, 60ms taps):
        // Wait for fade-in first! t=5: UP (Name -> Okay), t=7: CIRCLE (Okay -> Squad Name)
        // t=10: START (jump to Ok in Squad Name), t=12: CIRCLE (confirm Ok -> Stage)
        if (state_timer == 5) {
          printf("[AUTO] State 3 (gs=%u vb=%llu): Tap UP (Name -> Okay)...\n", game_state, (unsigned long long)psp_display_vblanks());
          psp_ctrl_inject(0x0010); Sleep(60); psp_ctrl_inject(0);
        } else if (state_timer == 7 || state_timer == 12) {
          printf("[AUTO] State 3 (gs=%u vb=%llu): Tap CIRCLE...\n", game_state, (unsigned long long)psp_display_vblanks());
          psp_ctrl_inject(0x2000); Sleep(60); psp_ctrl_inject(0);
        } else if (state_timer == 10) {
          printf("[AUTO] State 3 (gs=%u vb=%llu): Tap START (Ok in Squad)...\n", game_state, (unsigned long long)psp_display_vblanks());
          psp_ctrl_inject(0x0008); Sleep(60); psp_ctrl_inject(0);
        } else {
          psp_ctrl_inject(0);
        }
        state_timer++;
        if (state_timer >= 14) {
          auto_state = 4;
          state_timer = 0;
          psp_ctrl_inject(0);
        }
      } else if (auto_state == 4) {
        if (game_state == 31) {
          // Battle Demo: stop auto-skipping so dialogue & pilot voices play naturally
          psp_ctrl_inject(0);
        } else {
          // Stage / Dialogue: alternate 60ms taps of START+R (skip dialogue) and CIRCLE
          if (state_timer % 2 == 0) {
            printf("[AUTO] State 4 (gs=%u vb=%llu): Tap Skip (START+R)...\n", game_state, (unsigned long long)psp_display_vblanks());
            psp_ctrl_inject(0x0008 | 0x0200); Sleep(60); psp_ctrl_inject(0);
          } else {
            printf("[AUTO] State 4 (gs=%u vb=%llu): Tap CIRCLE...\n", game_state, (unsigned long long)psp_display_vblanks());
            psp_ctrl_inject(0x2000); Sleep(60); psp_ctrl_inject(0);
          }
          state_timer++;
        }
      }
    }

    if (tick % 3 == 0) {
      psp_hle_dump_counts(stdout, 6);
      psp_ge_dump_stats(stdout);
      psp_threadman_dump(stdout);
    }
    last_calls = c;
  }
  return 0;
}

static void on_budget_exceeded(void) {
  printf("\n[WATCHDOG] Execution budget reached. Processed %llu calls.\n",
         (unsigned long long)psp_dispatch_calls());
}

int main(int argc, char **argv) {
#ifdef _WIN32
  timeBeginPeriod(1);
#endif

  char cli_iso[512] = "";
  char cli_eboot[512] = "";
  char cli_disc_root[512] = "";
  char cli_save_buf[512] = "";
  const char *cli_save_dir = NULL;
  int force_setup = 0;
  int debug_logs = 0;
  int enable_watchdog = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--auto-stage") == 0) {
      _putenv("SRWZ2_AUTO_STAGE=1");
      enable_watchdog = 1;
    } else if (strcmp(argv[i], "--debug") == 0 || strcmp(argv[i], "--debug-logs") == 0) {
      debug_logs = 1;
      enable_watchdog = 1;
      _putenv("SRWZ2_DEBUG_LOGS=1");
    } else if (strcmp(argv[i], "--watchdog") == 0) {
      enable_watchdog = 1;
    } else if (strcmp(argv[i], "--setup") == 0) {
      force_setup = 1;
    } else if (strncmp(argv[i], "--iso=", 6) == 0) {
      snprintf(cli_iso, sizeof cli_iso, "%s", argv[i] + 6);
    } else if (strcmp(argv[i], "--iso") == 0 && i + 1 < argc) {
      snprintf(cli_iso, sizeof cli_iso, "%s", argv[++i]);
    } else if (strncmp(argv[i], "--eboot=", 8) == 0) {
      snprintf(cli_eboot, sizeof cli_eboot, "%s", argv[i] + 8);
    } else if (strcmp(argv[i], "--eboot") == 0 && i + 1 < argc) {
      snprintf(cli_eboot, sizeof cli_eboot, "%s", argv[++i]);
    } else if (strncmp(argv[i], "--disc-root=", 12) == 0) {
      snprintf(cli_disc_root, sizeof cli_disc_root, "%s", argv[i] + 12);
    } else if (strcmp(argv[i], "--disc-root") == 0 && i + 1 < argc) {
      snprintf(cli_disc_root, sizeof cli_disc_root, "%s", argv[++i]);
    } else if (strncmp(argv[i], "--save-dir=", 11) == 0) {
      snprintf(cli_save_buf, sizeof cli_save_buf, "%s", argv[i] + 11);
      cli_save_dir = cli_save_buf;
    } else if (strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) {
      snprintf(cli_save_buf, sizeof cli_save_buf, "%s", argv[++i]);
      cli_save_dir = cli_save_buf;
    } else if (strncmp(argv[i], "--capture-tbg", 13) == 0) {
      extern void psp_sandbox_start_tbg_capture(int start_id, int end_id);
      int s = 0, e = 202;
      if (argv[i][13] == '=') {
        sscanf(argv[i] + 14, "%d,%d", &s, &e);
      }
      psp_sandbox_start_tbg_capture(s, e);
    } else if (argv[i][0] != '-') {
      size_t alen = strlen(argv[i]);
      if (alen >= 4 && _stricmp(argv[i] + alen - 4, ".iso") == 0) {
        snprintf(cli_iso, sizeof cli_iso, "%s", argv[i]);
      } else {
        snprintf(cli_eboot, sizeof cli_eboot, "%s", argv[i]);
      }
    }
  }

#ifdef _WIN32
  /* Resolve any relative CLI paths before anchoring CWD to the exe directory */
  if (cli_iso[0])       resolve_full_path_utf8(cli_iso, cli_iso, sizeof cli_iso);
  if (cli_eboot[0])     resolve_full_path_utf8(cli_eboot, cli_eboot, sizeof cli_eboot);
  if (cli_disc_root[0]) resolve_full_path_utf8(cli_disc_root, cli_disc_root, sizeof cli_disc_root);
  if (cli_save_buf[0]) {
    resolve_full_path_utf8(cli_save_buf, cli_save_buf, sizeof cli_save_buf);
    cli_save_dir = cli_save_buf;
  }
  chdir_to_exe_dir();
#endif

  psp_config_load("srwz2_pc.ini");
  psp_pc_config *cfg = psp_config_get();
  int is_vi = (cfg->ui_lang[0] && _stricmp(cfg->ui_lang, "vi") == 0);

  srwz2_iso_result iso_res;
  memset(&iso_res, 0, sizeof iso_res);
  int use_disc_root_dev = (cli_disc_root[0] != '\0');

  if (!use_disc_root_dev) {
    const char *eff_iso = cli_iso[0] ? cli_iso : cfg->iso_path;
    const char *eff_eboot = cli_eboot[0] ? cli_eboot : cfg->eboot_path;
    char status_msg[1024];
    int ok = (!force_setup && eff_iso && eff_iso[0])
                 ? srwz2_validate_iso(eff_iso, eff_eboot, &iso_res, status_msg, sizeof status_msg)
                 : -1;
    if (ok != 0) {
      if (srwz2_run_setup_wizard(eff_iso, eff_eboot, is_vi, &iso_res) != 0) {
        return 0;
      }
    }
  } else {
    fprintf(stderr,
            "[DEV/MOD] Using extracted disc directory (use at your own risk): %s\n",
            cli_disc_root);
  }

  {
    const char *dbg = getenv("SRWZ2_DEBUG_LOGS");
    if (dbg && dbg[0] && dbg[0] != '0') {
      debug_logs = 1;
      enable_watchdog = 1;
    }
    if (getenv("SRWZ2_WATCHDOG") || getenv("SRWZ2_AUTO_STAGE") ||
        getenv("SRWZ2_TEST_MENU") || getenv("SRWZ2_TEST_TITLE") ||
        getenv("SRWZ2_MAX_SECONDS") || getenv("SRWZ2_AUTO_SCREENSHOT")) {
      enable_watchdog = 1;
    }
  }

  if (debug_logs || enable_watchdog) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
  }

  if (enable_watchdog) {
    CreateThread(NULL, 0, WatchdogThread, NULL, 0, NULL);
  }

  printf("================================================================="
         "===="
         "=\n");
  printf("      SUPER ROBOT WARS Z2 - NATIVE WINDOWS STATIC RECOMPILATION  "
         "    "
         " \n");
  printf("================================================================="
         "===="
         "=\n\n");

  if (debug_logs) {
    _putenv("PSPRECOMP_TRACE_IO=1");
    _putenv("PSPRECOMP_TRACE_SCHED=1");
  }

  printf("[1/6] Initializing PSP Guest Memory (32MB RAM + VRAM + "
         "Scratchpad)...\n");
  if (psp_mem_init() != 0) {
    fprintf(stderr, "Error: Failed to allocate guest memory.\n");
    return 1;
  }

  printf("[2/6] Resetting Allegrex CPU State...\n");
  psp_cpu_reset();

  printf("[3/6] Initializing HLE Firmware Modules & I/O Mapping...\n");
  psp_hle_init();
  if (use_disc_root_dev) {
    psp_io_set_disc_root(cli_disc_root);
  } else {
    psp_io_set_disc_iso(iso_res.iso_path);
  }
  {
    char save_root[512];
    const char *save_src = "";
    resolve_hybrid_savedata_root(cli_save_dir, save_root, sizeof(save_root),
                                 &save_src);
    char sd_dir[600];
    snprintf(sd_dir, sizeof(sd_dir), "%s/PSP/SAVEDATA", save_root);
    ensure_dir_recursive_host(sd_dir);
    psp_io_set_ms_root(save_root);
    psp_io_set_savedata_root(save_root);
    printf("[IO] Save root: %s/PSP/SAVEDATA (%s)\n", save_root, save_src);
  }

  printf("[4/6] Registering 36,118 Recompiled C Functions to Dispatch "
         "Table...\n");
  psp_recomp_register();
  printf("      Registration completed successfully!\n");

  srwz2_mouse_init();
  printf("[5/6] Opening Native Windows Game Window (Keyboard, Mouse & Controller "
         "enabled)...\n");
  if (psp_window_start(
          "Super Robot Wars Z2 SAISEI-HEN - Native PC (Static Recomp)", 2) !=
      0) {
    printf("      Warning: Window creation skipped or unavailable.\n");
  } else {
    printf("      Game Window active!\n");
  }

  psp_module m;
  if (use_disc_root_dev) {
    const char *elf_path = cli_eboot[0] ? cli_eboot : cfg->eboot_path;
    printf("[6/6] Loading ELF Module (dev/mod): %s\n", elf_path);
    if (!elf_path[0] || psp_module_load(elf_path, 0x01800000u, &m) != 0) {
      fprintf(stderr, "Error: Failed to load module '%s'\n", elf_path);
      psp_mem_free();
      return 1;
    }
  } else {
    printf("[6/6] Loading Verified ELF Module from %s (SHA-1: %s)\n",
           iso_res.eboot_from_iso ? "ISO" : iso_res.eboot_path,
           iso_res.sha1_hex);
    if (psp_module_load_mem(iso_res.elf_buf, iso_res.elf_size, 0x01800000u, &m) != 0) {
      fprintf(stderr, "Error: Failed to load ELF module into guest RAM\n");
      srwz2_iso_result_free(&iso_res);
      psp_mem_free();
      return 1;
    }
    srwz2_iso_result_free(&iso_res);
  }

  printf("      Base Address: 0x%08X\n", m.base);
  printf("      Entry Point:  0x%08X\n", m.entry);
  printf("      Global Ptr:   0x%08X\n", m.gp);
  printf("      Constructors: 0x%08X (%d entries)\n", m.ctors, m.nctors);

  printf("\n>>> Calling module_start(0x%08X) on Native Windows Thread <<<\n\n",
         m.entry);
  uint32_t result = psp_module_start(&m);

  printf("\n[START] module_start returned: 0x%08X (Total dispatch calls: "
         "%llu)\n",
         result, (unsigned long long)psp_dispatch_calls());

  // Main loop: cooperatively yield the CPU baton so guest threads execute
  int sec = 0;
  uint64_t last_calls = 0;
  int yield_count = 0;
  while (!psp_window_closed()) {
    psp_threadman_yield();
    if (debug_logs) {
      yield_count++;
      if (yield_count >= 100) {
        yield_count = 0;
        sec++;
        uint64_t c = psp_dispatch_calls();
        printf("[Status %ds] Dispatch: %llu (+%llu/s) | VBlanks: %llu | I/O: "
               "%llu KB | FB: 0x%08X\n",
               sec, (unsigned long long)c, (unsigned long long)(c - last_calls),
               (unsigned long long)psp_display_vblanks(),
               (unsigned long long)(psp_io_bytes_read() / 1024),
               psp_display_framebuffer());
        last_calls = c;
        if (sec % 3 == 0) {
          psp_hle_dump_counts(stdout, 8);
          psp_ge_dump_stats(stdout);
        }
      }
    }
  }

#ifdef _WIN32
  timeEndPeriod(1);
#endif
  psp_mem_free();
  return 0;
}
