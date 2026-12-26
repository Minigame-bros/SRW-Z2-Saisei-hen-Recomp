/* psprecomp — the smaller firmware libraries.
 *
 * Kernel_Library, UtilsForUser, StdioForUser, sceSuspendForUser,
 * LoadExecForUser, ModuleMgrForUser, sceCtrl and sceAudio. Individually small,
 * but collectively they are what a game's C runtime needs before main() gets
 * anywhere -- newlib's reentrancy setup alone wants interrupt masking, a
 * clock, and the standard file descriptors.
 */

#include "psprecomp/hle.h"
#include "psprecomp/config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- Kernel_Library ------------------------------------------------------
 * Interrupt masking. The mask belongs to the *thread* that opened the critical
 * section, not to the machine: with several guest threads on one CPU, a global
 * flag would let one thread's suspend silence interrupts inside another
 * thread's unrelated bracket. The scheduler owns that state, because it is
 * also what decides whether an interrupt may be delivered at a park. */

static void hle_CpuSuspendIntr(void) {
  psp_ret(
      (uint32_t)psp_threadman_intr_suspend()); /* the cookie resume expects */
}

static void hle_CpuResumeIntr(void) {
  psp_threadman_intr_resume(psp_arg(0));
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_KernelMemset(void) {
  uint32_t dst = psp_arg(0);
  uint32_t c = psp_arg(1) & 0xFF;
  uint32_t n = psp_arg(2);
  for (uint32_t i = 0; i < n; i++)
    psp_write8(dst + i, (uint8_t)c);
  psp_ret(dst);
}

static void hle_KernelMemcpy(void) {
  uint32_t dst = psp_arg(0);
  uint32_t src = psp_arg(1);
  uint32_t n = psp_arg(2);
  for (uint32_t i = 0; i < n; i++)
    psp_write8(dst + i, psp_read8(src + i));
  psp_ret(dst);
}

/* ---- UtilsForUser -------------------------------------------------------- */

/* Cache maintenance. There is no cache to write back -- the recompiled code
 * and the GE share one flat backing store -- so these are genuinely no-ops
 * rather than unimplemented. */
static void hle_CacheOp(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_LibcTime(void) {
  time_t t = time(NULL);
  uint32_t out = psp_arg(0);
  if (out)
    psp_write32(out, (uint32_t)t);
  psp_ret((uint32_t)t);
}

static void hle_LibcClock(void) {
  /* Microseconds since start. A game that uses this for frame pacing needs
   * it to advance, so it is derived from the host clock rather than being a
   * constant -- a frozen clock makes a game either spin or run at infinite
   * speed, both of which look like a hang. */
  psp_ret((uint32_t)((uint64_t)clock() * 1000000ull / CLOCKS_PER_SEC));
}

static void hle_LibcGettimeofday(void) {
  uint32_t tv = psp_arg(0);
  if (tv) {
    time_t t = time(NULL);
    psp_write32(tv, (uint32_t)t);
    psp_write32(tv + 4, 0);
  }
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_RtcGetAccumulativeTime(void) {
  /* PSP SDK: u64 sceRtcGetAccumulativeTime(void) -- takes NO arguments!
   * Writing to $a0 corrupts whatever guest pointer happened to be left in $a0
   * (e.g. SRW Z2's SoundQueue at 0x0923F7C0 when entering/exiting SoundTest). */
  uint64_t t = psp_threadman_vtime_us();
  psp_cpu.r[PSP_REG_V0] = (uint32_t)t;
  psp_cpu.r[PSP_REG_V1] = (uint32_t)(t >> 32);
}

static void hle_RtcTickAddTicks(void) {
  uint32_t dst = psp_arg(0);
  uint32_t src = psp_arg(1);
  uint64_t ticks = (uint64_t)psp_arg(2) | ((uint64_t)psp_arg(3) << 32);
  uint64_t src_val = 0;
  if (src) {
    src_val = (uint64_t)psp_read32(src) | ((uint64_t)psp_read32(src + 4) << 32);
  }
  uint64_t res = src_val + ticks;
  if (dst) {
    psp_write32(dst, (uint32_t)res);
    psp_write32(dst + 4, (uint32_t)(res >> 32));
  }
  psp_ret(0);
}

/* General-purpose I/O pins, wired to the debug board. Nothing is connected. */
static void hle_GetGPI(void) { psp_ret(0); }

/* ---- StdioForUser -------------------------------------------------------- */
/* These return the file descriptors, which sceIoWrite then recognises. */
static void hle_Stdin(void) { psp_ret(0); }
static void hle_Stdout(void) { psp_ret(1); }
static void hle_Stderr(void) { psp_ret(2); }

/* ---- sceSuspendForUser --------------------------------------------------- */
/* Power management around suspend. Nothing suspends here. */
static void hle_ok(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

/* ---- LoadExecForUser ----------------------------------------------------- */

static int g_exit_requested;
int psp_exit_requested(void) { return g_exit_requested; }

static void hle_ExitGame(void) {
  /* A game calling this is finished. Recording it rather than terminating
   * the process lets the host report what happened and dump its counters. */
  g_exit_requested = 1;
  fprintf(stderr, "psprecomp: the game called sceKernelExitGame\n");
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_RegisterExitCallback(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

/* ---- sceUmdUser ---------------------------------------------------------- */
#define PSP_UMD_NOT_PRESENT 0x01
#define PSP_UMD_PRESENT 0x02
#define PSP_UMD_CHANGED 0x04
#define PSP_UMD_NOT_READY 0x08
#define PSP_UMD_READY 0x10
#define PSP_UMD_READABLE 0x20

static void hle_UmdCheckMedium(void) {
  psp_ret(1); /* 1 = medium present in drive */
}

static void hle_UmdActivate(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_UmdWaitDriveStat(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_UmdGetDriveStat(void) {
  psp_ret(PSP_UMD_READY | PSP_UMD_READABLE | PSP_UMD_PRESENT);
}

static void hle_UmdRegisterUMDCallBack(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_ImposeSetLanguageMode(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_SetCompilerVersion(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static int g_dialog_status = 0;

static void hle_UtilityDialogInitStart(void) {
  uint32_t param = psp_arg(0);
  if (param) {
    psp_write32(param + 28, 0); /* base.result */
  }
  g_dialog_status = 3; /* PSP_UTILITY_DIALOG_QUIT */
  psp_ret(0);
}

static void hle_UtilityDialogGetStatus(void) { psp_ret(g_dialog_status); }

static void hle_UtilityDialogShutdownStart(void) {
  g_dialog_status = 0; /* PSP_UTILITY_DIALOG_NONE */
  psp_ret(0);
}

static void hle_VolatileMemLock(void) {
  uint32_t p_addr = psp_arg(1);
  uint32_t p_size = psp_arg(2);
  if (p_addr)
    psp_write32(p_addr, 0x08400000u);
  if (p_size)
    psp_write32(p_size, 0x00400000u);
  psp_ret(0);
}

/* ---- ModuleMgrForUser ---------------------------------------------------- */
/* A game-sharing microgame is self-contained and does not load further
 * modules, so these report a plausible identity rather than doing anything.
 * A title that genuinely loads PRXs at run time will need real ones. */
/* These report the id of the one loaded module.
 *
 * A previous note here recorded the opposite -- that returning an id was a
 * "plausible lie" and an error was the truthful answer -- on the strength of a
 * test showing byte-identical output either way. **That test was run while
 * `jal` never assigned `$ra`**, so every non-leaf function in the program was
 * returning through a stale register. A falsification obtained under broken
 * codegen is not a falsification.
 *
 * Re-run after that fix, the two answers differ clearly: returning an id makes
 * the game's own "libc:_getmodreent: no reent structure" diagnostic disappear
 * and drops bad memory accesses from 3 to 0.
 *
 * And an id is the *truthful* answer. The question is "which module owns this
 * address", a self-contained microgame is exactly one module, and the host has
 * loaded it. Reporting 1 states that; reporting UNKNOWN_MODULE denies a module
 * that demonstrably exists. */
#define SCE_KERNEL_ERROR_UNKNOWN_MODULE 0x80020139u
#define PSP_MAIN_MODULE_ID 1u

static void hle_GetModuleId(void) { psp_ret(PSP_MAIN_MODULE_ID); }
static void hle_GetModuleIdByAddress(void) { psp_ret(PSP_MAIN_MODULE_ID); }
static void hle_ModuleOk(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

/* ---- sceCtrl ------------------------------------------------------------- */

static uint32_t g_physical_buttons;
static uint32_t g_buttons;
static volatile uint32_t g_injected_buttons;
static uint8_t g_analog_x = 128, g_analog_y = 128;
static uint32_t g_ctrl_frame;
static volatile uint64_t g_ctrl_reads;
static void (*g_ctrl_guest_hook)(void) = NULL;

void psp_ctrl_set_guest_hook(void (*fn)(void)) { g_ctrl_guest_hook = fn; }

void psp_ctrl_stats(uint32_t *btn, uint64_t *reads) {
  if (btn)
    *btn = g_buttons;
  if (reads)
    *reads = g_ctrl_reads;
}

void psp_ctrl_set(uint32_t buttons, uint8_t ax, uint8_t ay) {
  static uint32_t s_last_btn = 0;
  static int s_trace_ctrl = -1;
  if (s_trace_ctrl < 0) {
    const char *e1 = getenv("SRWZ2_DEBUG_LOGS");
    const char *e2 = getenv("PSPRECOMP_TRACE_CTRL");
    s_trace_ctrl = ((e1 && e1[0] && e1[0] != '0') || (e2 && e2[0] && e2[0] != '0')) ? 1 : 0;
  }
  g_physical_buttons = buttons;
  g_buttons = g_physical_buttons | g_injected_buttons;
  g_analog_x = ax;
  g_analog_y = ay;
  if (s_trace_ctrl && g_buttons != s_last_btn) {
    s_last_btn = g_buttons;
    fprintf(stderr, "[CTRL-SET] btn=0x%04X reads=%llu\n", g_buttons,
            (unsigned long long)g_ctrl_reads);
  }
}

void psp_ctrl_inject(uint32_t buttons) {
  g_injected_buttons = buttons;
  g_buttons = g_physical_buttons | g_injected_buttons;
}

uint32_t psp_ctrl_get_injected(void) { return g_injected_buttons; }

static void hle_CtrlSet(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

/* SceCtrlData: u32 timestamp, u32 buttons, u8 lx, u8 ly, then padding to 16. */
static void hle_ReadBufferPositive(void) {
  g_ctrl_reads++;
  uint32_t buf = psp_arg(0), count = psp_arg(1);
  if (!count)
    count = 1;
  uint32_t cur_btn = g_buttons | g_injected_buttons;

  // Fast-advance test hook when SRWZ2_TEST_TITLE=1
  static int s_demo_test_enabled = -1;
  if (s_demo_test_enabled < 0) {
    const char *e = getenv("SRWZ2_TEST_TITLE");
    s_demo_test_enabled = (e && atoi(e) > 0) ? 1 : 0;
  }
  if (s_demo_test_enabled) {
    uint32_t state = psp_read32(0x08DE0000 + 27580);
    static int s_demo_triggered = 0;
    if (state == 4) {
      // State 4 (Logo / wait): pulse START/CIRCLE to advance to Title
      cur_btn |= (0x0008 | 0x2000);
    } else if (state == 7) {
      // State 7 (Title): suppress all buttons and transition to State 29
      // (Battle Demo entry)
      cur_btn = 0;
      psp_write32(0x08DE0000 + 27608, 0);
      if (!s_demo_triggered) {
        s_demo_triggered = 1;
        psp_write32(0x08DE0000 + 27580, 29);
      }
    } else if (state >= 26) {
      cur_btn = 0;
      psp_write32(0x08DE0000 + 27608, 0);
    }
  }

  for (uint32_t i = 0; i < count; i++) {
    uint32_t at = buf + i * 16;
    psp_write32(at, g_ctrl_frame++);
    psp_write32(at + 4, cur_btn);
    psp_write8(at + 8, g_analog_x);
    psp_write8(at + 9, g_analog_y);
    for (int k = 10; k < 16; k++)
      psp_write8(at + (uint32_t)k, 0);
  }
  if (g_ctrl_guest_hook) {
    g_ctrl_guest_hook();
  }
  psp_ret(count);
}

/* ---- sceAudio ------------------------------------------------------------ */

#define AUDIO_CHANNELS 8
#define AUDIO_RING_SAMPLES 16384 /* ~371 ms at 44.1 kHz, power of 2 */
#define AUDIO_RING_MASK (AUDIO_RING_SAMPLES - 1)

typedef struct {
  int16_t l;
  int16_t r;
} audio_sample;

typedef struct {
  int reserved;
  uint32_t samples;
  uint32_t format;
  int32_t vol_l;
  int32_t vol_r;
  audio_sample ring[AUDIO_RING_SAMPLES];
  uint32_t write_pos;
  uint32_t read_pos;
  int prebuffered; /* 1 if ready to mix, 0 if gathering initial pre-buffer */
  int16_t last_l;  /* for smooth decay concealment on underrun */
  int16_t last_r;
} audio_ch;

static audio_ch g_audio[AUDIO_CHANNELS];
static uint64_t g_audio_blocks;

uint64_t psp_audio_blocks(void) { return g_audio_blocks; }

static inline int16_t clamp16(int32_t v) {
  if (v > 32767)
    return 32767;
  if (v < -32768)
    return -32768;
  return (int16_t)v;
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>

#define MIX_CHUNK_SAMPLES 512 /* 11.61 ms per audio buffer chunk */
#define WAVE_BUFS 8           /* 8 chunks = 92.8 ms total hardware latency */

static HWAVEOUT g_hWaveOut = NULL;
static WAVEHDR g_wave_hdrs[WAVE_BUFS];
static int16_t *g_wave_data[WAVE_BUFS];
static HANDLE g_hAudioWakeEvent = NULL;
static HANDLE g_hAudioMixerThread = NULL;
static volatile LONG g_audio_running = 0;
static CRITICAL_SECTION g_audio_cs;
static int g_audio_cs_inited = 0;
static int misc_verbose_logs(void) {
  static int s_on = -1;
  if (s_on < 0) {
    const char *e1 = getenv("SRWZ2_DEBUG_LOGS");
    const char *e2 = getenv("SRWZ2_WATCHDOG");
    s_on = ((e1 && e1[0] && e1[0] != '0') || (e2 && e2[0] && e2[0] != '0')) ? 1 : 0;
  }
  return s_on;
}

static int g_wave_inited = 0;

static FILE *g_audio_dump_f = NULL;
static uint32_t g_audio_dump_bytes = 0;

static void psp_audio_host_cleanup(void) {
  if (g_audio_running) {
    g_audio_running = 0;
    if (g_hAudioWakeEvent)
      SetEvent(g_hAudioWakeEvent);
    if (g_hAudioMixerThread) {
      WaitForSingleObject(g_hAudioMixerThread, 1000);
      CloseHandle(g_hAudioMixerThread);
      g_hAudioMixerThread = NULL;
    }
  }
  if (g_hWaveOut) {
    waveOutReset(g_hWaveOut);
    for (int i = 0; i < WAVE_BUFS; i++) {
      if (g_wave_hdrs[i].dwFlags & WHDR_PREPARED) {
        waveOutUnprepareHeader(g_hWaveOut, &g_wave_hdrs[i], sizeof(WAVEHDR));
      }
      free(g_wave_data[i]);
      g_wave_data[i] = NULL;
    }
    waveOutClose(g_hWaveOut);
    g_hWaveOut = NULL;
  }
  if (g_hAudioWakeEvent) {
    CloseHandle(g_hAudioWakeEvent);
    g_hAudioWakeEvent = NULL;
  }
  if (g_audio_dump_f) {
    uint8_t hdr[44];
    memcpy(hdr, "RIFF", 4);
    uint32_t file_size = g_audio_dump_bytes + 36;
    memcpy(hdr + 4, &file_size, 4);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    uint32_t subchunk1 = 16;
    uint16_t audio_fmt = 1;
    uint16_t num_ch = 2;
    uint32_t s_rate = 44100;
    uint32_t b_rate = 44100 * 4;
    uint16_t b_align = 4;
    uint16_t bps = 16;
    memcpy(hdr + 16, &subchunk1, 4);
    memcpy(hdr + 20, &audio_fmt, 2);
    memcpy(hdr + 22, &num_ch, 2);
    memcpy(hdr + 24, &s_rate, 4);
    memcpy(hdr + 28, &b_rate, 4);
    memcpy(hdr + 32, &b_align, 2);
    memcpy(hdr + 34, &bps, 2);
    memcpy(hdr + 36, "data", 4);
    memcpy(hdr + 40, &g_audio_dump_bytes, 4);

    fseek(g_audio_dump_f, 0, SEEK_SET);
    fwrite(hdr, 1, 44, g_audio_dump_f);
    fclose(g_audio_dump_f);
    g_audio_dump_f = NULL;
    fprintf(stderr,
            "audio: Captured %u bytes of mixed audio to debug_audio.wav\n",
            g_audio_dump_bytes);
  }
  if (g_audio_cs_inited) {
    DeleteCriticalSection(&g_audio_cs);
    g_audio_cs_inited = 0;
  }
}

static DWORD WINAPI psp_audio_mixer_thread(LPVOID lpParam) {
  (void)lpParam;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  int cur_buf = 0;

  while (g_audio_running) {
    WaitForSingleObject(g_hAudioWakeEvent, 10);
    if (!g_audio_running)
      break;

    while (g_audio_running) {
      WAVEHDR *hdr = &g_wave_hdrs[cur_buf];
      if (!(hdr->dwFlags & WHDR_DONE)) {
        break;
      }

      waveOutUnprepareHeader(g_hWaveOut, hdr, sizeof(WAVEHDR));

      int16_t *dst = g_wave_data[cur_buf];
      EnterCriticalSection(&g_audio_cs);

      const psp_pc_config *acfg = psp_config_get();
      const float master_gain = acfg->muted ? 0.0f : acfg->master_vol;
      const int apply_master = (master_gain < 0.999f);

      for (int s = 0; s < MIX_CHUNK_SAMPLES; s++) {
        int32_t mix_l = 0;
        int32_t mix_r = 0;

        for (int ch = 0; ch < AUDIO_CHANNELS; ch++) {
          if (!g_audio[ch].reserved)
            continue;

          /* Wait until channel has built its initial jitter buffer */
          if (!g_audio[ch].prebuffered) {
            continue;
          }

          if (g_audio[ch].read_pos != g_audio[ch].write_pos) {
            uint32_t r = g_audio[ch].read_pos & AUDIO_RING_MASK;
            int16_t sl = g_audio[ch].ring[r].l;
            int16_t sr = g_audio[ch].ring[r].r;
            mix_l += sl;
            mix_r += sr;
            g_audio[ch].last_l = sl;
            g_audio[ch].last_r = sr;
            g_audio[ch].read_pos++;
          } else {
            /* Underrun on this channel: smooth decay instead of sudden drop to 0.
             * DO NOT reset prebuffered to 0 here; as soon as new samples arrive,
             * immediately play them without forcing multi-chunk silence gaps. */
            g_audio[ch].last_l =
                (int16_t)((int32_t)g_audio[ch].last_l * 90 / 100);
            g_audio[ch].last_r =
                (int16_t)((int32_t)g_audio[ch].last_r * 90 / 100);
            mix_l += g_audio[ch].last_l;
            mix_r += g_audio[ch].last_r;
          }
        }

        if (apply_master) {
          mix_l = (int32_t)((float)mix_l * master_gain);
          mix_r = (int32_t)((float)mix_r * master_gain);
        }
        dst[s * 2] = clamp16(mix_l);
        dst[s * 2 + 1] = clamp16(mix_r);
      }

      LeaveCriticalSection(&g_audio_cs);

      if (g_audio_dump_f) {
        fwrite(dst, sizeof(int16_t) * 2, MIX_CHUNK_SAMPLES, g_audio_dump_f);
        g_audio_dump_bytes += MIX_CHUNK_SAMPLES * 4;
      }

      hdr->dwFlags = 0;
      waveOutPrepareHeader(g_hWaveOut, hdr, sizeof(WAVEHDR));
      waveOutWrite(g_hWaveOut, hdr, sizeof(WAVEHDR));

      cur_buf = (cur_buf + 1) % WAVE_BUFS;
    }
  }
  return 0;
}

static void psp_audio_host_init(void) {
  if (g_wave_inited)
    return;
  g_wave_inited = 1;

  if (!g_audio_cs_inited) {
    InitializeCriticalSection(&g_audio_cs);
    g_audio_cs_inited = 1;
  }

  g_hAudioWakeEvent = CreateEvent(NULL, FALSE, FALSE, NULL);

  WAVEFORMATEX wfx;
  memset(&wfx, 0, sizeof(wfx));
  wfx.wFormatTag = WAVE_FORMAT_PCM;
  wfx.nChannels = 2;
  wfx.nSamplesPerSec = 44100;
  wfx.wBitsPerSample = 16;
  wfx.nBlockAlign = 4;
  wfx.nAvgBytesPerSec = 44100 * 4;
  wfx.cbSize = 0;

  MMRESULT res = waveOutOpen(&g_hWaveOut, WAVE_MAPPER, &wfx,
                             (DWORD_PTR)g_hAudioWakeEvent, 0, CALLBACK_EVENT);
  if (res != MMSYSERR_NOERROR) {
    fprintf(stderr, "audio: Failed to open waveOut device (code %u)\n", res);
    g_hWaveOut = NULL;
    return;
  }

  for (int i = 0; i < WAVE_BUFS; i++) {
    g_wave_data[i] = (int16_t *)calloc(MIX_CHUNK_SAMPLES * 2, sizeof(int16_t));
    memset(&g_wave_hdrs[i], 0, sizeof(WAVEHDR));
    g_wave_hdrs[i].lpData = (LPSTR)g_wave_data[i];
    g_wave_hdrs[i].dwBufferLength = MIX_CHUNK_SAMPLES * 4;
    waveOutPrepareHeader(g_hWaveOut, &g_wave_hdrs[i], sizeof(WAVEHDR));
    waveOutWrite(g_hWaveOut, &g_wave_hdrs[i], sizeof(WAVEHDR));
  }

  {
    const char *dump_env = getenv("PSPRECOMP_DUMP_AUDIO");
    if (dump_env && dump_env[0] && dump_env[0] != '0') {
      g_audio_dump_f = fopen("debug_audio.wav", "wb");
    }
  }
  if (g_audio_dump_f) {
    uint8_t hdr[44];
    memcpy(hdr, "RIFF", 4);
    uint32_t file_size = 0x7FFFFFFF;
    memcpy(hdr + 4, &file_size, 4);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    uint32_t subchunk1 = 16;
    uint16_t audio_fmt = 1;
    uint16_t num_ch = 2;
    uint32_t s_rate = 44100;
    uint32_t b_rate = 44100 * 4;
    uint16_t b_align = 4;
    uint16_t bps = 16;
    memcpy(hdr + 16, &subchunk1, 4);
    memcpy(hdr + 20, &audio_fmt, 2);
    memcpy(hdr + 22, &num_ch, 2);
    memcpy(hdr + 24, &s_rate, 4);
    memcpy(hdr + 28, &b_rate, 4);
    memcpy(hdr + 32, &b_align, 2);
    memcpy(hdr + 34, &bps, 2);
    memcpy(hdr + 36, "data", 4);
    uint32_t data_sz = 0x7FFFFFFF - 36;
    memcpy(hdr + 40, &data_sz, 4);
    fwrite(hdr, 1, 44, g_audio_dump_f);
    fflush(g_audio_dump_f);
    g_audio_dump_bytes = 0;
  }

  g_audio_running = 1;
  g_hAudioMixerThread =
      CreateThread(NULL, 0, psp_audio_mixer_thread, NULL, 0, NULL);

  atexit(psp_audio_host_cleanup);
  if (misc_verbose_logs()) {
    fprintf(stderr,
            "audio: Windows multi-channel Software Audio Mixer initialized "
            "(44.1kHz Stereo 16-bit, %d buffers of %d samples)\n",
            WAVE_BUFS, MIX_CHUNK_SAMPLES);
  }
}

static void psp_audio_host_write(uint32_t ch, const int16_t *src_pcm,
                                 uint32_t samples, int32_t lvol, int32_t rvol) {
  if (ch >= AUDIO_CHANNELS || !src_pcm || samples == 0)
    return;
  if (!g_wave_inited)
    psp_audio_host_init();
  if (!g_hWaveOut)
    return;

  if (lvol < 0)
    lvol = 0;
  if (rvol < 0)
    rvol = 0;
  if (lvol > 0x8000)
    lvol = 0x8000;
  if (rvol > 0x8000)
    rvol = 0x8000;

  /* Pacing: keep buffer within elastic bounds (~46.4 ms cushion) */
  uint32_t max_buffered = 2048;
  if (max_buffered > AUDIO_RING_SAMPLES - 2048)
    max_buffered = AUDIO_RING_SAMPLES - 2048;

  int spins = 0;
  while (g_audio[ch].reserved && spins++ < 50) {
    EnterCriticalSection(&g_audio_cs);
    uint32_t buffered = g_audio[ch].write_pos - g_audio[ch].read_pos;
    LeaveCriticalSection(&g_audio_cs);
    if (buffered <= max_buffered)
      break;
    Sleep(1);
    psp_threadman_yield();
  }

  EnterCriticalSection(&g_audio_cs);
  uint32_t w = g_audio[ch].write_pos;
  for (uint32_t i = 0; i < samples; i++) {
    int32_t sl = (int32_t)src_pcm[i * 2];
    int32_t sr = (int32_t)src_pcm[i * 2 + 1];
    if (lvol < 0x8000)
      sl = (sl * lvol) >> 15;
    if (rvol < 0x8000)
      sr = (sr * rvol) >> 15;
    uint32_t idx = w & AUDIO_RING_MASK;
    g_audio[ch].ring[idx].l = clamp16(sl);
    g_audio[ch].ring[idx].r = clamp16(sr);
    w++;
  }
  g_audio[ch].write_pos = w;

  /* Check if channel has accumulated enough initial pre-buffer to start output */
  if (!g_audio[ch].prebuffered) {
    uint32_t cur_buffered = w - g_audio[ch].read_pos;
    if (cur_buffered >= 1024) {
      g_audio[ch].prebuffered = 1;
    }
  }
  LeaveCriticalSection(&g_audio_cs);
}
#else
static void psp_audio_host_write(uint32_t ch, const int16_t *src_pcm,
                                 uint32_t samples, int32_t lvol, int32_t rvol) {
  (void)ch;
  (void)src_pcm;
  (void)samples;
  (void)lvol;
  (void)rvol;
}
#endif

static void hle_ChReserve(void) {
  if (getenv("PSPRECOMP_TRACE_SAS"))
    fprintf(stderr, "audio: ChReserve ch %d samples %u format %u\n",
            (int)psp_arg(0), psp_arg(1), psp_arg(2));
  /* (channel, samplecount, format) -- channel -1 means "any". */
  int32_t ch = (int32_t)psp_arg(0);
  if (ch < 0) {
    for (int i = 0; i < AUDIO_CHANNELS; i++)
      if (!g_audio[i].reserved) {
        ch = i;
        break;
      }
  }
  if (ch < 0 || ch >= AUDIO_CHANNELS) {
    psp_ret(0x80000001);
    return;
  }
#ifdef _WIN32
  if (!g_wave_inited)
    psp_audio_host_init();
  if (g_audio_cs_inited)
    EnterCriticalSection(&g_audio_cs);
#endif
  g_audio[ch].reserved = 1;
  g_audio[ch].samples = psp_arg(1);
  g_audio[ch].format = psp_arg(2);
  g_audio[ch].vol_l = 0x8000;
  g_audio[ch].vol_r = 0x8000;
  g_audio[ch].write_pos = 0;
  g_audio[ch].read_pos = 0;
  g_audio[ch].prebuffered = 0;
  g_audio[ch].last_l = 0;
  g_audio[ch].last_r = 0;
#ifdef _WIN32
  if (g_audio_cs_inited)
    LeaveCriticalSection(&g_audio_cs);
#endif
  psp_ret((uint32_t)ch);
}

static void hle_ChRelease(void) {
  int32_t ch = (int32_t)psp_arg(0);
  if (ch < 0 || ch >= AUDIO_CHANNELS) {
    psp_ret(0x80000001);
    return;
  }
#ifdef _WIN32
  if (g_audio_cs_inited)
    EnterCriticalSection(&g_audio_cs);
#endif
  g_audio[ch].reserved = 0;
  g_audio[ch].write_pos = 0;
  g_audio[ch].read_pos = 0;
  g_audio[ch].prebuffered = 0;
  g_audio[ch].last_l = 0;
  g_audio[ch].last_r = 0;
#ifdef _WIN32
  if (g_audio_cs_inited)
    LeaveCriticalSection(&g_audio_cs);
#endif
  psp_ret(SCE_KERNEL_ERROR_OK);
}

/* Nothing consumes the samples; the block count is what tells you audio is
 * flowing. */
static void hle_Output(void) {
  g_audio_blocks++;
  psp_ret(psp_arg(0) < AUDIO_CHANNELS ? g_audio[psp_arg(0)].samples : 0);
}

static void hle_OutputBlocking(void) {
  uint32_t ch = psp_arg(0);
  uint32_t vol = psp_arg(1);
  uint32_t buf = psp_arg(2);
  uint32_t samples = ch < AUDIO_CHANNELS ? g_audio[ch].samples : 0;
  if (ch < AUDIO_CHANNELS && buf && samples > 0) {
    const int16_t *pcm = (const int16_t *)psp_mem_ptr(buf, samples * 4);
    if (pcm) {
      int32_t v = (int32_t)vol;
      psp_audio_host_write(ch, pcm, samples, v, v);
    }
  }
  hle_Output();
  psp_ret(samples);
}

static int trace_audio_ch_enabled(void) {
  static int s_on = -1;
  if (s_on < 0) {
    const char *e = getenv("PSPRECOMP_TRACE_AUDIO_CH");
    s_on = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return s_on;
}

static void hle_OutputPannedBlocking(void) {
  uint32_t ch = psp_arg(0);
  uint32_t lvol = psp_arg(1);
  uint32_t rvol = psp_arg(2);
  uint32_t buf = psp_arg(3);
  uint32_t samples = ch < AUDIO_CHANNELS ? g_audio[ch].samples : 0;
  if (ch < AUDIO_CHANNELS && buf && samples > 0) {
    const int16_t *pcm = (const int16_t *)psp_mem_ptr(buf, samples * 4);
    if (pcm) {
      if (trace_audio_ch_enabled()) {
        static uint32_t s_cnt[AUDIO_CHANNELS];
        if (s_cnt[ch] < 8 || (s_cnt[ch] % 200 == 0)) {
          int peak = 0;
          for (uint32_t k = 0; k < samples * 2; k++) {
            int v = pcm[k] < 0 ? -pcm[k] : pcm[k];
            if (v > peak) peak = v;
          }
          fprintf(stderr, "audio [OUT] ch=%u #%u samples=%u lvol=0x%X rvol=0x%X peak=%d\n",
                  ch, s_cnt[ch], samples, lvol, rvol, peak);
        }
        s_cnt[ch]++;
      }
      psp_audio_host_write(ch, pcm, samples, (int32_t)lvol, (int32_t)rvol);
    }
  }
  hle_Output();
  psp_ret(samples);
}

static void hle_OutputPanned(void) {
  uint32_t ch = psp_arg(0);
  uint32_t lvol = psp_arg(1);
  uint32_t rvol = psp_arg(2);
  uint32_t buf = psp_arg(3);
  uint32_t samples = ch < AUDIO_CHANNELS ? g_audio[ch].samples : 0;
  if (ch < AUDIO_CHANNELS && buf && samples > 0) {
    const int16_t *pcm = (const int16_t *)psp_mem_ptr(buf, samples * 4);
    if (pcm) {
      psp_audio_host_write(ch, pcm, samples, (int32_t)lvol, (int32_t)rvol);
    }
  }
  hle_Output();
  psp_ret(samples);
}

static void hle_ChangeChannelVolume(void) {
  uint32_t ch = psp_arg(0);
  if (ch >= AUDIO_CHANNELS) {
    psp_ret(0x80260003);
    return;
  }
  if (trace_audio_ch_enabled()) {
    fprintf(stderr, "audio [VOL] ch=%u lvol=0x%X rvol=0x%X\n", ch, psp_arg(1),
            psp_arg(2));
  }
#ifdef _WIN32
  if (g_audio_cs_inited)
    EnterCriticalSection(&g_audio_cs);
#endif
  g_audio[ch].vol_l = (int32_t)psp_arg(1);
  g_audio[ch].vol_r = (int32_t)psp_arg(2);
#ifdef _WIN32
  if (g_audio_cs_inited)
    LeaveCriticalSection(&g_audio_cs);
#endif
  psp_ret(SCE_KERNEL_ERROR_OK);
}

/* The sample count a channel outputs per call. It is set at reserve time and
 * changed here; ignoring the change left WTF's channel at its reserved length,
 * so each blocking output waited for 4,096 samples while the game mixed 256,
 * and its audio ran 16 times slow. */
static void hle_SetChannelDataLen(void) {
  uint32_t ch = psp_arg(0);
  if (ch >= AUDIO_CHANNELS) {
    psp_ret(0x80260003);
    return;
  } /* invalid channel */
  g_audio[ch].samples = psp_arg(1);
  if (getenv("PSPRECOMP_TRACE_SAS"))
    fprintf(stderr, "audio: SetChannelDataLen ch %u samples %u\n", ch,
            psp_arg(1));
  psp_ret(SCE_KERNEL_ERROR_OK);
}

/* Zero remaining means "ready for more", so a game's audio loop keeps going. */
static void hle_GetChannelRestLength(void) { psp_ret(0); }

/* ---- sceAtrac3plus ------------------------------------------------------- */

#include "atrac3plus_dec.h"
#include "atrac_bgm_table.h"

#define MAX_ATRAC_STREAMS 4

typedef struct {
  int active;
  uint32_t track_id;
  FILE *file;
  long data_offset;
  uint8_t *at3_data;
  uint32_t at3_size;
  uint16_t block_align;
  uint32_t frame_idx;
  uint32_t delay_samples;
  void *at3_ctx;
  uint32_t total_samples;
  uint8_t channels;
  uint8_t has_loop;
  uint32_t loop_start_sample;
  uint32_t loop_end_sample;
  uint32_t cur_sample;
  int loop_num; /* -1 = infinite, 0 = no loop, >0 = count */
  int end_flag;
} AtracStream;

static void atrac_stream_free(AtracStream *s) {
  if (s->file) {
    fclose(s->file);
    s->file = NULL;
  }
  if (s->at3_data) {
    free(s->at3_data);
    s->at3_data = NULL;
  }
  if (s->at3_ctx) {
    psp_at3p_destroy(s->at3_ctx);
    s->at3_ctx = NULL;
  }
  s->active = 0;
}

static uint16_t at3_rd16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t at3_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

/* Parse a PSP RIFF/WAVE ATRAC3+ buffer directly from guest RAM.
 * Returns 1 on success (native decoder initialized), 0 if not a full AT3+ buffer. */
static int atrac_init_native_from_guest(uint32_t guest_buf, uint32_t guest_size,
                                        AtracStream *s) {
  if (!guest_buf || guest_size < 64)
    return 0;

  uint8_t *raw = (uint8_t *)malloc(guest_size);
  if (!raw)
    return 0;
  const void *direct = psp_mem_ptr(guest_buf, guest_size);
  if (direct) {
    memcpy(raw, direct, guest_size);
  } else {
    for (uint32_t i = 0; i < guest_size; i++)
      raw[i] = psp_read8(guest_buf + i);
  }

  if (memcmp(raw, "RIFF", 4) != 0 || memcmp(raw + 8, "WAVE", 4) != 0) {
    free(raw);
    return 0;
  }

  uint16_t channels = 0;
  uint16_t block_align = 0;
  uint32_t total_samples = 0;
  uint32_t delay_samples = 0;
  uint8_t has_loop = 0;
  uint32_t loop_start = 0, loop_end = 0;
  uint32_t data_off = 0, data_len = 0;

  uint32_t pos = 12;
  while (pos + 8 <= guest_size) {
    const uint8_t *ch = raw + pos;
    uint32_t clen = at3_rd32(ch + 4);
    uint32_t cbody = pos + 8;
    if (cbody > guest_size)
      break;
    uint32_t avail = guest_size - cbody;
    uint32_t use_len = clen < avail ? clen : avail;

    if (memcmp(ch, "fmt ", 4) == 0 && use_len >= 16) {
      channels = at3_rd16(raw + cbody + 2);
      block_align = at3_rd16(raw + cbody + 12);
    } else if (memcmp(ch, "fact", 4) == 0 && use_len >= 4) {
      total_samples = at3_rd32(raw + cbody + 0);
      if (use_len >= 8)
        delay_samples = at3_rd32(raw + cbody + 4);
    } else if (memcmp(ch, "smpl", 4) == 0 && use_len >= 60) {
      uint32_t nloops = at3_rd32(raw + cbody + 28);
      if (nloops > 0) {
        loop_start = at3_rd32(raw + cbody + 36 + 8);
        loop_end = at3_rd32(raw + cbody + 36 + 12);
        if (loop_end > loop_start)
          has_loop = 1;
      }
    } else if (memcmp(ch, "data", 4) == 0) {
      data_off = cbody;
      data_len = use_len;
      break;
    }
    pos = cbody + ((clen + 1u) & ~1u);
  }

  if (!data_off || data_len < block_align || block_align == 0 ||
      (channels != 1 && channels != 2)) {
    free(raw);
    return 0;
  }

  uint8_t *at3_copy = (uint8_t *)malloc(data_len);
  if (!at3_copy) {
    free(raw);
    return 0;
  }
  memcpy(at3_copy, raw + data_off, data_len);
  free(raw);

  void *ctx = psp_at3p_create();
  if (!ctx) {
    free(at3_copy);
    return 0;
  }

  uint32_t nframes = data_len / block_align;
  if (total_samples == 0) {
    total_samples = nframes * 2048u;
  }

  s->active = 1;
  s->at3_data = at3_copy;
  s->at3_size = data_len;
  s->block_align = block_align;
  s->frame_idx = 0;
  s->delay_samples = delay_samples;
  s->at3_ctx = ctx;
  s->channels = (uint8_t)channels;
  s->total_samples = total_samples;
  s->has_loop = has_loop;
  s->loop_start_sample = loop_start;
  s->loop_end_sample = loop_end;
  s->cur_sample = 0;
  s->end_flag = 0;
  return 1;
}

static AtracStream g_atrac[MAX_ATRAC_STREAMS];
static CRITICAL_SECTION g_atrac_cs;
static int g_atrac_cs_inited = 0;

static void atrac_lock(void) {
  if (!g_atrac_cs_inited) {
    InitializeCriticalSection(&g_atrac_cs);
    g_atrac_cs_inited = 1;
  }
  EnterCriticalSection(&g_atrac_cs);
}

static void atrac_unlock(void) { LeaveCriticalSection(&g_atrac_cs); }

static long find_wav_data_offset(FILE *f) {
  char riff[12];
  if (fread(riff, 1, 12, f) != 12)
    return -1;
  if (memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0)
    return -1;
  while (!feof(f)) {
    char chunk_id[4];
    uint32_t chunk_len = 0;
    if (fread(chunk_id, 1, 4, f) != 4)
      break;
    if (fread(&chunk_len, 1, 4, f) != 4)
      break;
    if (memcmp(chunk_id, "data", 4) == 0) {
      return ftell(f);
    }
    fseek(f, (chunk_len + 1) & ~1, SEEK_CUR);
  }
  return -1;
}

static FILE *open_audio_rel(const char *rel_path) {
  char path[512];
  snprintf(path, sizeof(path), "extracted_assets/audio/%s", rel_path);
  FILE *f = fopen(path, "rb");
  if (f)
    return f;
  snprintf(path, sizeof(path), "../extracted_assets/audio/%s", rel_path);
  f = fopen(path, "rb");
  if (f)
    return f;
  snprintf(path, sizeof(path), "../../extracted_assets/audio/%s", rel_path);
  return fopen(path, "rb");
}

static FILE *open_bgm_wav(const char *filename) {
  char rel[256];
  snprintf(rel, sizeof(rel), "BGM_WAV/%s", filename);
  return open_audio_rel(rel);
}

typedef struct {
  uint32_t riff_size;
  uint32_t total_samples;
  uint64_t hash64;
  uint32_t file_num;
  uint16_t part;
  uint16_t reserved;
} VoiceIndexEntry;

static VoiceIndexEntry *g_voice_index = NULL;
static uint32_t g_voice_index_count = 0;
static int g_voice_index_loaded = 0;

static void ensure_voice_index_loaded(void) {
  if (g_voice_index_loaded)
    return;
  g_voice_index_loaded = 1;
  FILE *f = open_audio_rel("voice_index.bin");
  if (!f)
    return;
  uint32_t magic = 0, count = 0;
  if (fread(&magic, 4, 1, f) == 1 && fread(&count, 4, 1, f) == 1 &&
      magic == 0x31584956u && count > 0 && count < 100000u) {
    VoiceIndexEntry *buf =
        (VoiceIndexEntry *)malloc((size_t)count * sizeof(VoiceIndexEntry));
    if (buf && fread(buf, sizeof(VoiceIndexEntry), count, f) == count) {
      g_voice_index = buf;
      g_voice_index_count = count;
      fprintf(stderr, "atrac: Loaded voice_index.bin (%u voices)\n", count);
    } else {
      free(buf);
    }
  }
  fclose(f);
}

static uint64_t voice_fnv1a_64(const uint8_t *data, size_t len) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; i++) {
    h ^= data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static int cmp_voice_entry(const void *key, const void *elem) {
  const VoiceIndexEntry *k = (const VoiceIndexEntry *)key;
  const VoiceIndexEntry *e = (const VoiceIndexEntry *)elem;
  if (k->riff_size < e->riff_size)
    return -1;
  if (k->riff_size > e->riff_size)
    return 1;
  if (k->hash64 < e->hash64)
    return -1;
  if (k->hash64 > e->hash64)
    return 1;
  return 0;
}

static const VoiceIndexEntry *find_voice_entry(uint32_t buf, uint32_t size,
                                               uint32_t riff_size) {
  ensure_voice_index_loaded();
  if (!g_voice_index || g_voice_index_count == 0 || !buf || size < 128)
    return NULL;
  uint8_t hdr[128];
  for (uint32_t i = 0; i < 128; i++) {
    hdr[i] = psp_read8(buf + i);
  }
  VoiceIndexEntry key;
  key.riff_size = riff_size;
  key.hash64 = voice_fnv1a_64(hdr, 128);
  return (const VoiceIndexEntry *)bsearch(&key, g_voice_index,
                                          g_voice_index_count,
                                          sizeof(VoiceIndexEntry),
                                          cmp_voice_entry);
}

static const AtracBgmEntry *find_bgm_entry(uint32_t riff_size, uint8_t byte80) {
  for (size_t i = 0; i < ATRAC_BGM_TABLE_COUNT; i++) {
    if (g_atrac_bgm_table[i].riff_size == riff_size) {
      if (g_atrac_bgm_table[i].byte80 == byte80) {
        return &g_atrac_bgm_table[i];
      }
    }
  }
  for (size_t i = 0; i < ATRAC_BGM_TABLE_COUNT; i++) {
    if (g_atrac_bgm_table[i].riff_size == riff_size) {
      return &g_atrac_bgm_table[i];
    }
  }
  return NULL;
}

static void hle_AtracSetDataAndGetID(void) {
  uint32_t buf = psp_arg(0);
  uint32_t size = psp_arg(1);
  uint32_t magic = buf ? psp_read32(buf) : 0;
  uint32_t riff_size = buf ? psp_read32(buf + 4) : 0;
  uint8_t byte80 = (buf && size > 80) ? psp_read8(buf + 80) : 0;

  atrac_lock();
  int stream_id = -1;
  for (int i = 0; i < MAX_ATRAC_STREAMS; i++) {
    if (!g_atrac[i].active) {
      stream_id = i;
      break;
    }
  }
  if (stream_id < 0) {
    stream_id = 0;
  }
  AtracStream *s = &g_atrac[stream_id];
  atrac_stream_free(s);
  memset(s, 0, sizeof(*s));
  s->loop_num = -1;

  /* 1. Native in-memory ATRAC3+ decoding directly from guest RAM (no external WAVs needed!) */
  if (atrac_init_native_from_guest(buf, size, s)) {
    const AtracBgmEntry *entry = find_bgm_entry(riff_size, byte80);
    if (entry) {
      s->track_id = entry->id;
      if (entry->has_loop && !s->has_loop) {
        s->has_loop = 1;
        s->loop_start_sample = entry->loop_start_sample;
        s->loop_end_sample = entry->loop_end_sample;
      }
      if (entry->total_samples > 0) {
        s->total_samples = entry->total_samples;
      }
    } else if (s->channels == 1) {
      s->loop_num = 0; /* Mono voice clips do not loop */
    }
    if (misc_verbose_logs()) {
      fprintf(stderr,
              "audio [AT3+ NATIVE]: stream=%d ch=%u block=%u bytes=%u samples=%u loop=%d [%u..%u]\n",
              stream_id, s->channels, s->block_align, s->at3_size,
              s->total_samples, s->has_loop, s->loop_start_sample,
              s->loop_end_sample);
    }
    atrac_unlock();
    psp_ret(stream_id);
    return;
  }

  /* 2. Fallback: external WAV lookup or timed silent stream */
  const AtracBgmEntry *entry = find_bgm_entry(riff_size, byte80);
  const VoiceIndexEntry *ventry =
      entry ? NULL : find_voice_entry(buf, size, riff_size);
  if (entry) {
    s->active = 1;
    s->track_id = entry->id;
    s->file = NULL;
    s->data_offset = 0;
    s->total_samples = entry->total_samples;
    s->channels = 2;
    s->has_loop = entry->has_loop;
    s->loop_start_sample = entry->loop_start_sample;
    s->loop_end_sample = entry->loop_end_sample;
    s->cur_sample = 0;
    s->end_flag = 0;

    FILE *f = open_bgm_wav(entry->wav_file);
    if (f) {
      long data_off = find_wav_data_offset(f);
      if (data_off >= 0) {
        s->file = f;
        s->data_offset = data_off;
        fseek(f, data_off, SEEK_SET);
        if (misc_verbose_logs()) {
          fprintf(stderr,
                  "audio [BGM]: >>> PLAYING BGM_%03d (%s) | samples: %u | loop: "
                  "%d [%u..%u] <<<\n",
                  entry->id, entry->wav_file, entry->total_samples,
                  entry->has_loop, entry->loop_start_sample,
                  entry->loop_end_sample);
        }
      } else {
        fclose(f);
        fprintf(stderr, "atrac: Failed to parse WAV header for %s\n",
                entry->wav_file);
      }
    } else if (misc_verbose_logs()) {
      fprintf(stderr, "atrac: WAV %s not found -> silent timed stream (%u samples)\n",
              entry->wav_file, entry->total_samples);
    }
  } else if (ventry) {
    s->active = 1;
    s->track_id = ventry->file_num;
    s->file = NULL;
    s->data_offset = 0;
    s->total_samples = ventry->total_samples;
    s->channels = 1;
    s->has_loop = 0;
    s->loop_start_sample = 0;
    s->loop_end_sample = 0;
    s->loop_num = 0;
    s->cur_sample = 0;
    s->end_flag = 0;

    char vrel[128];
    snprintf(vrel, sizeof(vrel), "VOICE_WAV/PART_%02u/VOICE_%05u.wav",
             ventry->part, ventry->file_num);
    FILE *f = open_audio_rel(vrel);
    if (f) {
      long data_off = find_wav_data_offset(f);
      if (data_off >= 0) {
        s->file = f;
        s->data_offset = data_off;
        fseek(f, data_off, SEEK_SET);
        if (misc_verbose_logs()) {
          fprintf(stderr,
                  "audio [VOICE]: >>> PLAYING VOICE_%05u (PART_%02u) | samples: "
                  "%u <<<\n",
                  ventry->file_num, ventry->part, ventry->total_samples);
        }
      } else {
        fclose(f);
        fprintf(stderr, "atrac: Failed to parse WAV header for %s\n", vrel);
      }
    } else if (misc_verbose_logs()) {
      fprintf(stderr, "atrac: WAV %s not found -> silent timed stream (%u samples)\n",
              vrel, ventry->total_samples);
    }
  } else {
    s->active = 1;
    s->track_id = 0;
    s->file = NULL;
    s->data_offset = 0;
    s->has_loop = 0;
    s->loop_num = 0;
    s->total_samples = 2048u * 8u;
    s->cur_sample = 0;
    s->end_flag = 0;
    if (misc_verbose_logs()) {
      fprintf(stderr,
              "atrac: Unknown track riff_size=%u byte80=0x%02X -> dummy stream "
              "id=%d (%u samples)\n",
              riff_size, byte80, stream_id, s->total_samples);
    }
  }
  atrac_unlock();

  psp_ret(stream_id);
}

static void hle_AtracSetLoopNum(void) {
  int id = (int)psp_arg(0);
  int loop = (int)psp_arg(1);
  atrac_lock();
  if (id >= 0 && id < MAX_ATRAC_STREAMS && g_atrac[id].active) {
    g_atrac[id].loop_num = loop;
    if (misc_verbose_logs()) {
      fprintf(stderr, "audio [BGM]: SetLoopNum id=%d loop=%d\n", id, loop);
    }
  }
  atrac_unlock();
  psp_ret(0);
}

static void hle_AtracReleaseAtracID(void) {
  int id = (int)psp_arg(0);
  atrac_lock();
  if (id >= 0 && id < MAX_ATRAC_STREAMS && g_atrac[id].active) {
    atrac_stream_free(&g_atrac[id]);
    if (misc_verbose_logs()) {
      fprintf(stderr, "audio [BGM]: Released stream id=%d\n", id);
    }
  }
  atrac_unlock();
  psp_ret(0);
}

static void hle_AtracDecodeData(void) {
  /* (int atracID, uint16_t *outSamples, int *outNumSamples, int *outEndFlag,
   * int *outRemainFrame) */
  uint32_t atracID = psp_arg(0);
  uint32_t outSamples = psp_arg(1);
  uint32_t outNumSamples = psp_arg(2);
  uint32_t outEndFlag = psp_arg(3);
  uint32_t outRemainFrame = psp_arg(4);

  atrac_lock();
  AtracStream *s = (atracID < MAX_ATRAC_STREAMS && g_atrac[atracID].active)
                       ? &g_atrac[atracID]
                       : NULL;

  uint8_t pcm_buf[8192];
  memset(pcm_buf, 0, sizeof(pcm_buf));
  int end_flag = 1;
  uint32_t remain_frames = 0;
  uint32_t samples_read = 0;

  if (s && s->at3_ctx && s->at3_data && s->block_align > 0) {
    end_flag = 0;
    const uint32_t req_samples = 2048;
    uint32_t end_sample = (s->has_loop && s->loop_end_sample > 0)
                              ? s->loop_end_sample
                              : s->total_samples;
    uint32_t total_frames = s->at3_size / s->block_align;

    if (s->cur_sample >= end_sample || s->frame_idx >= total_frames) {
      if (s->loop_num != 0 && s->has_loop && total_frames > 0) {
        if (s->loop_num > 0)
          s->loop_num--;
        s->cur_sample = s->loop_start_sample;
        s->frame_idx = (s->loop_start_sample + s->delay_samples) / req_samples;
        if (s->frame_idx >= total_frames)
          s->frame_idx = 0;
      } else {
        end_flag = 1;
      }
    }

    if (!end_flag && s->frame_idx < total_frames) {
      int ch_out = 0;
      const int16_t *pcm = NULL;
      const uint8_t *frame_ptr =
          s->at3_data + (size_t)s->frame_idx * s->block_align;
      if (psp_at3p_decode(s->at3_ctx, frame_ptr, (int)s->block_align, &ch_out,
                          &pcm) == 0 &&
          pcm) {
        int16_t *dst_stereo = (int16_t *)pcm_buf;
        if (ch_out == 1) {
          for (int i = 0; i < 2048; i++) {
            dst_stereo[i * 2] = pcm[i];
            dst_stereo[i * 2 + 1] = pcm[i];
          }
        } else {
          memcpy(pcm_buf, pcm, 8192);
        }
      }
      s->frame_idx++;
      s->cur_sample += req_samples;
      samples_read = req_samples;

      if ((s->cur_sample >= end_sample || s->frame_idx >= total_frames) &&
          (s->loop_num == 0 || !s->has_loop)) {
        end_flag = 1;
      }
    }

    if (!end_flag && s->total_samples > s->cur_sample) {
      remain_frames =
          (s->total_samples - s->cur_sample + req_samples - 1) / req_samples;
    } else {
      remain_frames = 0;
    }
    s->end_flag = end_flag;
  } else if (s) {
    end_flag = 0;
    const uint32_t req_samples =
        2048; /* ATRAC3+ standard frame is 2048 samples */
    const uint32_t bytes_per_sample = (s->channels == 1) ? 2 : 4;
    uint32_t end_sample = (s->has_loop && s->loop_end_sample > 0)
                              ? s->loop_end_sample
                              : s->total_samples;

    while (samples_read < req_samples) {
      if (s->cur_sample >= end_sample) {
        if (s->loop_num != 0 && s->has_loop) {
          s->cur_sample = s->loop_start_sample;
          if (s->file) {
            fseek(s->file,
                  s->data_offset + (long)s->loop_start_sample * bytes_per_sample,
                  SEEK_SET);
          }
        } else {
          end_flag = 1;
          break;
        }
      }

      uint32_t chunk_samples = req_samples - samples_read;
      if (s->cur_sample + chunk_samples > end_sample) {
        chunk_samples = end_sample - s->cur_sample;
      }

      size_t n = 0;
      if (s->file) {
        if (s->channels == 1) {
          int16_t mono_tmp[2048];
          n = fread(mono_tmp, 2, chunk_samples, s->file);
          int16_t *dst_stereo = (int16_t *)(pcm_buf + samples_read * 4);
          for (size_t i = 0; i < n; i++) {
            dst_stereo[i * 2] = mono_tmp[i];
            dst_stereo[i * 2 + 1] = mono_tmp[i];
          }
        } else {
          n = fread(pcm_buf + samples_read * 4, 4, chunk_samples, s->file);
        }
      } else {
        n = chunk_samples;
      }
      if (n == 0) {
        if (s->loop_num != 0 && s->has_loop) {
          s->cur_sample = s->loop_start_sample;
          if (s->file) {
            fseek(s->file,
                  s->data_offset + (long)s->loop_start_sample * bytes_per_sample,
                  SEEK_SET);
          }
        } else {
          end_flag = 1;
          break;
        }
      } else {
        s->cur_sample += (uint32_t)n;
        samples_read += (uint32_t)n;
      }
    }

    if (s->cur_sample >= end_sample && (s->loop_num == 0 || !s->has_loop)) {
      end_flag = 1;
    }

    if (!end_flag && s->total_samples > s->cur_sample) {
      remain_frames =
          (s->total_samples - s->cur_sample + req_samples - 1) / req_samples;
    } else {
      remain_frames = 0;
    }
    s->end_flag = end_flag;
  }
  atrac_unlock();

  {
    float bgm_gain = psp_config_get()->bgm_vol;
    if (bgm_gain < 0.999f) {
      int16_t *pcm16 = (int16_t *)pcm_buf;
      for (int i = 0; i < 4096; i++) {
        pcm16[i] = (int16_t)((float)pcm16[i] * bgm_gain);
      }
    }
  }
  if (outSamples) {
    void *dst = psp_mem_ptr(outSamples, 8192);
    if (dst) {
      memcpy(dst, pcm_buf, 8192);
    } else {
      for (uint32_t i = 0; i < 8192; i += 4) {
        uint32_t val = (uint32_t)pcm_buf[i] | ((uint32_t)pcm_buf[i + 1] << 8) |
                       ((uint32_t)pcm_buf[i + 2] << 16) |
                       ((uint32_t)pcm_buf[i + 3] << 24);
        psp_write32(outSamples + i, val);
      }
    }
  }
  if (outNumSamples) {
    psp_write32(outNumSamples, 2048);
  }
  if (outEndFlag) {
    psp_write32(outEndFlag, end_flag);
  }
  if (outRemainFrame) {
    psp_write32(outRemainFrame, remain_frames);
  }
  if (atracID != 0 && misc_verbose_logs()) {
    static int s_atrac_nz_log = 0;
    if (s_atrac_nz_log < 16 || end_flag) {
      s_atrac_nz_log++;
      fprintf(stderr,
              "[ATRAC-DEC #%d] id=%u active=%d samples=%u end=%d remain=%u\n",
              s_atrac_nz_log, atracID, s ? 1 : 0, samples_read, end_flag,
              remain_frames);
      fflush(stderr);
    }
  }
  psp_ret(0);
}

static void hle_AtracGetRemainFrame(void) {
  uint32_t atracID = psp_arg(0);
  uint32_t outRemainFrame = psp_arg(1);
  uint32_t remain = 0;
  atrac_lock();
  if (atracID < MAX_ATRAC_STREAMS && g_atrac[atracID].active) {
    if (!g_atrac[atracID].end_flag &&
        g_atrac[atracID].total_samples > g_atrac[atracID].cur_sample) {
      remain = (g_atrac[atracID].total_samples - g_atrac[atracID].cur_sample +
                2047) /
               2048;
    } else {
      remain = 0;
    }
  }
  atrac_unlock();
  if (outRemainFrame)
    psp_write32(outRemainFrame, remain);
  psp_ret(0);
}

void psp_misc_reset(void) {
  /* The interrupt mask is per thread and lives in the scheduler; a reset
   * here cannot reach another thread's bracket, and should not. */
  g_exit_requested = 0;
  g_buttons = 0;
  g_analog_x = g_analog_y = 128;
  g_ctrl_frame = 0;
  g_dialog_status = 0;
  psp_savedata_reset();
#ifdef _WIN32
  if (g_audio_cs_inited)
    EnterCriticalSection(&g_audio_cs);
#endif
  for (int i = 0; i < AUDIO_CHANNELS; i++) {
    g_audio[i].reserved = 0;
    g_audio[i].samples = 0;
    g_audio[i].format = 0;
    g_audio[i].vol_l = 0x8000;
    g_audio[i].vol_r = 0x8000;
    g_audio[i].write_pos = 0;
    g_audio[i].read_pos = 0;
    g_audio[i].prebuffered = 0;
    g_audio[i].last_l = 0;
    g_audio[i].last_r = 0;
  }
#ifdef _WIN32
  if (g_audio_cs_inited)
    LeaveCriticalSection(&g_audio_cs);
#endif
  g_audio_blocks = 0;
  atrac_lock();
  for (int i = 0; i < MAX_ATRAC_STREAMS; i++) {
    atrac_stream_free(&g_atrac[i]);
  }
  atrac_unlock();
}

void psp_misc_init(void) { psp_misc_reset(); }

/* sceDmac */
static void hle_DmacMemcpy(void) {
  uint32_t dst = psp_arg(0);
  uint32_t src = psp_arg(1);
  uint32_t n = psp_arg(2);

  if (n == 557056) {
    /* 512*272*4 PMF video presentation copy in displayThread: pace frame to 29.97 fps */
    psp_mpeg_pace_presentation();
  }

  void *d = psp_mem_ptr(dst, n);
  const void *s = psp_mem_ptr(src, n);
  if (d && s && n) {
    memcpy(d, s, n);
  } else {
    for (uint32_t i = 0; i < n; i++)
      psp_write8(dst + i, psp_read8(src + i));
  }
  psp_ret(0);
}

void psp_misc_register(void) {
  /* sceDmac */
  psp_hle_register(0x617F3FE6, "sceDmac", "sceDmacMemcpy", hle_DmacMemcpy);

  psp_hle_register(0x092968F4, "Kernel_Library", "sceKernelCpuSuspendIntr",
                   hle_CpuSuspendIntr);
  psp_hle_register(0x5F10D406, "Kernel_Library", "sceKernelCpuResumeIntr",
                   hle_CpuResumeIntr);
  psp_hle_register(0xA089ECA4, "Kernel_Library", "sceKernelMemset",
                   hle_KernelMemset);
  psp_hle_register(0x1839852A, "Kernel_Library", "sceKernelMemcpy",
                   hle_KernelMemcpy);
  psp_hle_register(0xE855BF76, "sceSasCore", "__sceSasSetOutputmode", hle_ok);
  psp_hle_register(0xE175EF66, "sceSasCore", "__sceSasGetOutputmode", hle_ok);
  psp_hle_register(0x132F1ECA, "sceAtrac3plus", "sceAtracReinit", hle_ok);
  psp_hle_register(0x61EB33F5, "sceAtrac3plus", "sceAtracReleaseAtracID",
                   hle_AtracReleaseAtracID);
  psp_hle_register(0x7A20E7AF, "sceAtrac3plus", "sceAtracSetDataAndGetID",
                   hle_AtracSetDataAndGetID);
  psp_hle_register(0x868120B5, "sceAtrac3plus", "sceAtracSetLoopNum",
                   hle_AtracSetLoopNum);
  psp_hle_register(0x9AE849A7, "sceAtrac3plus", "sceAtracGetRemainFrame",
                   hle_AtracGetRemainFrame);
  psp_hle_register(0x9CD7DE03, "sceAtrac3plus",
                   "sceAtracSetMOutHalfwayBufferAndGetID",
                   hle_AtracSetDataAndGetID);
  psp_hle_register(0x6A8C3CD5, "sceAtrac3plus", "sceAtracDecodeData",
                   hle_AtracDecodeData);
  psp_hle_register(0x469989AD, "scePower", "scePowerSetClockFrequency", hle_ok);

  psp_hle_register(0x79D1C3FA, "UtilsForUser", "sceKernelDcacheWritebackAll",
                   hle_CacheOp);
  psp_hle_register(0xB435DEC5, "UtilsForUser",
                   "sceKernelDcacheWritebackInvalidateAll", hle_CacheOp);
  psp_hle_register(0x3EE30821, "UtilsForUser", "sceKernelDcacheWritebackRange",
                   hle_CacheOp);
  psp_hle_register(0x34B9FA9E, "UtilsForUser",
                   "sceKernelDcacheWritebackInvalidateRange", hle_CacheOp);
  psp_hle_register(0xBFA98062, "UtilsForUser", "sceKernelDcacheInvalidateRange",
                   hle_CacheOp);
  psp_hle_register(0x27CC57F0, "UtilsForUser", "sceKernelLibcTime",
                   hle_LibcTime);
  psp_hle_register(0x91E4F6A7, "UtilsForUser", "sceKernelLibcClock",
                   hle_LibcClock);
  psp_hle_register(0x71EC4271, "UtilsForUser", "sceKernelLibcGettimeofday",
                   hle_LibcGettimeofday);
  psp_hle_register(0x37FB5C42, "UtilsForUser", "sceKernelGetGPI", hle_GetGPI);

  psp_hle_register(0x011F03C1, "sceRtc", "sceRtcGetAccumulativeTime",
                   hle_RtcGetAccumulativeTime);
  psp_hle_register(0x44F45E05, "sceRtc", "sceRtcTickAddTicks",
                   hle_RtcTickAddTicks);

  psp_hle_register(0x172D316E, "StdioForUser", "sceKernelStdin", hle_Stdin);
  psp_hle_register(0xA6BAB2E9, "StdioForUser", "sceKernelStdout", hle_Stdout);
  psp_hle_register(0xF78BA90A, "StdioForUser", "sceKernelStderr", hle_Stderr);

  psp_hle_register(0xEADB1BD7, "sceSuspendForUser", "sceKernelPowerLock",
                   hle_ok);
  psp_hle_register(0x3AEE7261, "sceSuspendForUser", "sceKernelPowerUnlock",
                   hle_ok);
  psp_hle_register(0x090CCB3F, "sceSuspendForUser", "sceKernelPowerTick",
                   hle_ok);

  psp_hle_register(0x05572A5F, "LoadExecForUser", "sceKernelExitGame",
                   hle_ExitGame);
  psp_hle_register(0x4AC57943, "LoadExecForUser",
                   "sceKernelRegisterExitCallback", hle_RegisterExitCallback);

  /* Observed but unidentified. The game calls this three times on its
   * heap-setup path, and an unimplemented call returns 0 -- which for a
   * module query means "no module" and makes heap establishment fail.
   * Eighteen plausible ModuleMgr names were tried against SHA-1 with no
   * match, so the name is genuinely unknown and is not invented here. */
  psp_hle_register_unnamed(0xF9275D98, "ModuleMgrForUser", hle_GetModuleId);
  psp_hle_register(0xF0A26395, "ModuleMgrForUser", "sceKernelGetModuleId",
                   hle_GetModuleId);
  psp_hle_register(0xD8B73127, "ModuleMgrForUser",
                   "sceKernelGetModuleIdByAddress", hle_GetModuleIdByAddress);
  psp_hle_register(0x50F0C1EC, "ModuleMgrForUser", "sceKernelStartModule",
                   hle_ModuleOk);
  psp_hle_register(0xD1FF982A, "ModuleMgrForUser", "sceKernelStopModule",
                   hle_ModuleOk);
  psp_hle_register(0x2E0911AA, "ModuleMgrForUser", "sceKernelUnloadModule",
                   hle_ModuleOk);

  psp_hle_register(0x1F4011E6, "sceCtrl", "sceCtrlSetSamplingMode",
                   hle_CtrlSet);
  psp_hle_register(0x6A2774F3, "sceCtrl", "sceCtrlSetSamplingCycle",
                   hle_CtrlSet);
  psp_hle_register(0x1F803938, "sceCtrl", "sceCtrlReadBufferPositive",
                   hle_ReadBufferPositive);

  psp_hle_register(0x5EC81C55, "sceAudio", "sceAudioChReserve", hle_ChReserve);
  psp_hle_register(0x6FC46853, "sceAudio", "sceAudioChRelease", hle_ChRelease);
  psp_hle_register(0x136CAF51, "sceAudio", "sceAudioOutputBlocking",
                   hle_OutputBlocking);
  psp_hle_register(0x13F592BC, "sceAudio", "sceAudioOutputPannedBlocking",
                   hle_OutputPannedBlocking);
  psp_hle_register(0xE2D56B2D, "sceAudio", "sceAudioOutputPanned",
                   hle_OutputPanned);
  psp_hle_register(0xB011922F, "sceAudio", "sceAudioGetChannelRestLength",
                   hle_GetChannelRestLength);
  psp_hle_register(0xCB2E439E, "sceAudio", "sceAudioSetChannelDataLen",
                   hle_SetChannelDataLen);
  psp_hle_register(0x95FD0C2D, "sceAudio", "sceAudioChangeChannelConfig",
                   hle_ok);
  psp_hle_register(0xB7E1D8E7, "sceAudio", "sceAudioChangeChannelVolume",
                   hle_ChangeChannelVolume);

  /* sceUmdUser */
  psp_hle_register(0x46EBB729, "sceUmdUser", "sceUmdCheckMedium",
                   hle_UmdCheckMedium);
  psp_hle_register(0xC6183D47, "sceUmdUser", "sceUmdActivate", hle_UmdActivate);
  psp_hle_register(0xBD2BDE07, "sceUmdUser", "sceUmdDeactivate",
                   hle_UmdActivate);
  psp_hle_register(0x8EF08FCE, "sceUmdUser", "sceUmdWaitDriveStat",
                   hle_UmdWaitDriveStat);
  psp_hle_register(0x56202973, "sceUmdUser", "sceUmdWaitDriveStatCB",
                   hle_UmdWaitDriveStat);
  psp_hle_register(0x4A9E5E29, "sceUmdUser", "sceUmdWaitDriveStatWithCB",
                   hle_UmdWaitDriveStat);
  psp_hle_register(0x6AF9B50A, "sceUmdUser", "sceUmdCancelWaitDriveStat",
                   hle_UmdWaitDriveStat);
  psp_hle_register(0x6B4A146C, "sceUmdUser", "sceUmdGetDriveStat",
                   hle_UmdGetDriveStat);
  psp_hle_register(0x6B4A046C, "sceUmdUser", "sceUmdGetDriveStat",
                   hle_UmdGetDriveStat);
  psp_hle_register(0x20628E6F, "sceUmdUser", "sceUmdGetErrorStat", hle_ok);
  psp_hle_register(0xAEE7404D, "sceUmdUser", "sceUmdRegisterUMDCallBack",
                   hle_UmdRegisterUMDCallBack);

  /* sceImpose */
  psp_hle_register(0x36AA6E91, "sceImpose", "sceImposeSetLanguageMode",
                   hle_ImposeSetLanguageMode);

  /* SysMemUserForUser */
  psp_hle_register(0x358CA1BB, "SysMemUserForUser",
                   "sceKernelSetCompilerVersion", hle_SetCompilerVersion);

  /* sceUtility */
  psp_hle_register(0x2A2B3DE0, "sceUtility", "sceUtilityLoadModule", hle_ok);
  psp_hle_register(0xE49BFE97, "sceUtility", "sceUtilityUnloadModule", hle_ok);
  psp_hle_register(0xE49BFE92, "sceUtility", "sceUtilityUnloadModule", hle_ok);
  psp_savedata_register();
  psp_hle_register(0x24AC31EB, "sceUtility",
                   "sceUtilityGamedataInstallInitStart",
                   hle_UtilityDialogInitStart);
  psp_hle_register(0x180F7B62, "sceUtility",
                   "sceUtilityGamedataInstallShutdown",
                   hle_UtilityDialogShutdownStart);
  psp_hle_register(0x2AD8E239, "sceUtility", "sceUtilityMsgDialogInitStart",
                   hle_UtilityDialogInitStart);
  psp_hle_register(0xB57E95D9, "sceUtility", "sceUtilityMsgDialogGetStatus",
                   hle_UtilityDialogGetStatus);
  psp_hle_register(0x67AF3428, "sceUtility", "sceUtilityMsgDialogShutdownStart",
                   hle_UtilityDialogShutdownStart);

  /* sceSuspendForUser */
  psp_hle_register(0x3E0271D3, "sceSuspendForUser", "sceKernelVolatileMemLock",
                   hle_VolatileMemLock);
  psp_hle_register(0xA569E425, "sceSuspendForUser",
                   "sceKernelVolatileMemUnlock", hle_ok);
  psp_hle_register(0x090CCB3F, "sceSuspendForUser", "sceKernelPowerTick",
                   hle_ok);

  /* sceNet / sceNetInet / sceNetResolver / sceNetApctl */
  psp_hle_register(0x39AF39A6, "sceNet", "sceNetInit", hle_ok);
  psp_hle_register(0x281928A9, "sceNet", "sceNetTerm", hle_ok);
  psp_hle_register(0x17943399, "sceNetInet", "sceNetInetInit", hle_ok);
  psp_hle_register(0xA9ED66B9, "sceNetInet", "sceNetInetTerm", hle_ok);
  psp_hle_register(0xF3370E61, "sceNetResolver", "sceNetResolverInit", hle_ok);
  psp_hle_register(0x6138194A, "sceNetResolver", "sceNetResolverTerm", hle_ok);
  psp_hle_register(0xE2F91F9B, "sceNetApctl", "sceNetApctlInit", hle_ok);
  psp_hle_register(0x8ABADD51, "sceNetApctl", "sceNetApctlAddHandler", hle_ok);
  psp_hle_register(0xB3EDD0EC, "sceNetApctl", "sceNetApctlTerm", hle_ok);
  psp_hle_register(0x5963991B, "sceNetApctl", "sceNetApctlDelHandler", hle_ok);

  /* sceSsl / sceHttp / sceGameUpdate */
  psp_hle_register(0x957ECBE2, "sceSsl", "sceSslInit", hle_ok);
  psp_hle_register(0x191CDEFF, "sceSsl", "sceSslEnd", hle_ok);
  psp_hle_register(0xAB1ABE07, "sceHttp", "sceHttpInit", hle_ok);
  psp_hle_register(0xD1C8945E, "sceHttp", "sceHttpEnd", hle_ok);
  psp_hle_register(0xD70D4847, "sceHttp", "sceHttpEnd", hle_ok);
  psp_hle_register(0xE4D21302, "sceHttps", "sceHttpsInit", hle_ok);
  psp_hle_register(0xF9D8EB63, "sceHttps", "sceHttpsEnd", hle_ok);
  psp_hle_register(0xCBE69FB3, "sceGameUpdate", "sceGameUpdateInit", hle_ok);
  psp_hle_register(0xBB4B68DE, "sceGameUpdate", "sceGameUpdateTerm", hle_ok);
}
