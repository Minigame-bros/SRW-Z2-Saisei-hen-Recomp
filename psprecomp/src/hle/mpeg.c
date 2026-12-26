/* psprecomp — sceMpeg HLE module.
 *
 * Provides PlayStation Portable MPEG / PMF cutscene video streaming and
 * decoding.
 */

#include "psprecomp/hle.h"
#include "psprecomp/iso_fs.h"
#include "atrac3plus_dec.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#include "wels/codec_api.h"
#include <windows.h>

#define SCE_MPEG_AVC_DECODE_SUCCESS 0
#define SCE_MPEG_ERROR_AVC_DECODE_FATAL 0x806101FE
#define SCE_MPEG_ERROR_NO_DATA 0x80618001

typedef long (*PFN_WelsCreateDecoder)(ISVCDecoder **ppDecoder);
typedef void (*PFN_WelsDestroyDecoder)(ISVCDecoder *pDecoder);

static HMODULE g_h264_dll = NULL;
static PFN_WelsCreateDecoder g_pfnCreateDecoder = NULL;
static PFN_WelsDestroyDecoder g_pfnDestroyDecoder = NULL;
static ISVCDecoder *g_h264_decoder = NULL;

static FILE *g_pmf_fp = NULL;
static int64_t g_pmf_base_off = 0;
static uint32_t g_pmf_offset = 2048;
static uint32_t g_pmf_size = 0;
static uint32_t g_pmf_pos = 0;
static int g_pmf_eof_counter = 0;

static uint8_t *g_pmf_audio_data = NULL;
static size_t g_pmf_audio_len = 0;
static size_t g_pmf_audio_pos = 0;

static LARGE_INTEGER g_movie_perf_freq;
static LARGE_INTEGER g_movie_target_time;
static int g_movie_pacing_inited = 0;
static uint32_t g_avc_pts = 0;
static uint32_t g_atrac_pts = 0;

#define PMF_STREAM_CAP (2 * 1024 * 1024)
static uint8_t *g_pmf_stream_buf = NULL;
static int g_pmf_stream_len = 0;

#define PMF_AT3_CAP (256 * 1024)
#define PMF_PCM_CAP (2 * 1024 * 1024)
static void    *g_pmf_at3_ctx = NULL;
static uint8_t *g_pmf_at3_buf = NULL;
static int      g_pmf_at3_len = 0;
static uint8_t *g_pmf_pcm_buf = NULL;
static int      g_pmf_pcm_len = 0;

static void pmf_decode_pending_atrac(void) {
  if (!g_pmf_at3_buf || g_pmf_at3_len < 8 || !g_pmf_pcm_buf)
    return;
  if (!g_pmf_at3_ctx) {
    g_pmf_at3_ctx = psp_at3p_create();
    if (!g_pmf_at3_ctx)
      return;
  }
  int off = 0;
  while (off + 8 <= g_pmf_at3_len) {
    if (g_pmf_at3_buf[off] != 0x0F || g_pmf_at3_buf[off + 1] != 0xD0) {
      off++;
      continue;
    }
    int frame_bytes =
        (((g_pmf_at3_buf[off + 2] & 0x03) << 8) | g_pmf_at3_buf[off + 3]) * 8 + 8;
    if (frame_bytes <= 0 || frame_bytes > 4096) {
      off += 2;
      continue;
    }
    if (off + 8 + frame_bytes > g_pmf_at3_len) {
      break;
    }
    int ch = 0;
    const int16_t *pcm = NULL;
    if (psp_at3p_decode(g_pmf_at3_ctx, g_pmf_at3_buf + off + 8, frame_bytes,
                        &ch, &pcm) == 0 &&
        pcm && g_pmf_pcm_len + 8192 <= PMF_PCM_CAP) {
      if (ch == 1) {
        int16_t *dst = (int16_t *)(g_pmf_pcm_buf + g_pmf_pcm_len);
        for (int i = 0; i < 2048; i++) {
          dst[i * 2] = pcm[i];
          dst[i * 2 + 1] = pcm[i];
        }
      } else {
        memcpy(g_pmf_pcm_buf + g_pmf_pcm_len, pcm, 8192);
      }
      g_pmf_pcm_len += 8192;
    }
    off += 8 + frame_bytes;
  }
  if (off > 0) {
    if (off < g_pmf_at3_len) {
      memmove(g_pmf_at3_buf, g_pmf_at3_buf + off, (size_t)(g_pmf_at3_len - off));
      g_pmf_at3_len -= off;
    } else {
      g_pmf_at3_len = 0;
    }
  }
}

static int pmf_open(void) {
  if (g_pmf_fp)
    return 0;
  g_pmf_base_off = 0;
  if (psp_iso_is_mounted()) {
    const psp_iso_entry *e = psp_iso_find("/PSP_GAME/USRDIR/00001.PMF");
    if (e && !e->is_dir) {
      g_pmf_fp = psp_iso_open_raw();
      if (g_pmf_fp) {
        g_pmf_base_off = (int64_t)e->lba * (int64_t)PSP_ISO_SECTOR;
        _fseeki64(g_pmf_fp, g_pmf_base_off, SEEK_SET);
      }
    }
  }
  if (!g_pmf_fp) {
    const char *paths[] = {"extracted_iso/PSP_GAME/USRDIR/00001.PMF",
                           "PSP_GAME/USRDIR/00001.PMF", "00001.PMF", NULL};
    for (int i = 0; paths[i]; i++) {
      g_pmf_fp = psp_fopen_utf8(paths[i], "rb");
      if (g_pmf_fp)
        break;
    }
  }
  if (!g_pmf_fp) {
    fprintf(stderr, "video [PMF]: FAILED to open 00001.PMF\n");
    return -1;
  }
  uint8_t hdr[16];
  if (fread(hdr, 1, 16, g_pmf_fp) != 16 || memcmp(hdr, "PSMF", 4) != 0) {
    fprintf(stderr, "video [PMF]: Bad magic in PMF header\n");
    fclose(g_pmf_fp);
    g_pmf_fp = NULL;
    return -1;
  }
  g_pmf_offset = ((uint32_t)hdr[8] << 24) | ((uint32_t)hdr[9] << 16) |
                 ((uint32_t)hdr[10] << 8) | hdr[11];
  g_pmf_size = ((uint32_t)hdr[12] << 24) | ((uint32_t)hdr[13] << 16) |
               ((uint32_t)hdr[14] << 8) | hdr[15];
  g_pmf_pos = 0;
  _fseeki64(g_pmf_fp, g_pmf_base_off + (int64_t)g_pmf_offset, SEEK_SET);

  if (!g_pmf_stream_buf) {
    g_pmf_stream_buf = (uint8_t *)malloc(PMF_STREAM_CAP);
    g_pmf_stream_len = 0;
  }
  if (!g_pmf_at3_buf) {
    g_pmf_at3_buf = (uint8_t *)malloc(PMF_AT3_CAP);
    g_pmf_at3_len = 0;
  }
  if (!g_pmf_pcm_buf) {
    g_pmf_pcm_buf = (uint8_t *)malloc(PMF_PCM_CAP);
    g_pmf_pcm_len = 0;
  }
  g_pmf_at3_len = 0;
  g_pmf_pcm_len = 0;
  fprintf(stderr, "video [PMF]: Opened PMF stream offset=%u, size=%u\n",
          g_pmf_offset, g_pmf_size);

  if (!g_pmf_audio_data) {
    const char *audio_paths[] = {
        "extracted_assets/video/OP_AUDIO.wav",
        "extracted_assets/audio/OP_AUDIO.wav",
        "OP_AUDIO.wav",
        NULL};
    for (int i = 0; audio_paths[i]; i++) {
      FILE *af = fopen(audio_paths[i], "rb");
      if (af) {
        fseek(af, 0, SEEK_END);
        long fsize = ftell(af);
        if (fsize > 44) {
          fseek(af, 44, SEEK_SET); /* Skip 44-byte WAV header */
          g_pmf_audio_len = (size_t)(fsize - 44);
          g_pmf_audio_data = (uint8_t *)malloc(g_pmf_audio_len);
          if (g_pmf_audio_data) {
            fread(g_pmf_audio_data, 1, g_pmf_audio_len, af);
            g_pmf_audio_pos = 0;
            fprintf(stderr,
                    "video [PMF]: Loaded %s (%zu audio bytes, %.2f seconds)\n",
                    audio_paths[i], g_pmf_audio_len,
                    (double)g_pmf_audio_len / (44100.0 * 4.0));
          }
        }
        fclose(af);
        if (g_pmf_audio_data)
          break;
      }
    }
  }
  return 0;
}

static void h264_decoder_init(void) {
  if (g_h264_decoder)
    return;
  if (!g_h264_dll) {
    const char *dll_paths[] = {"openh264.dll", "deps/openh264/openh264.dll",
                               NULL};
    for (int i = 0; dll_paths[i]; i++) {
      g_h264_dll = LoadLibraryA(dll_paths[i]);
      if (g_h264_dll) {
        fprintf(stderr, "video [PMF]: Loaded %s\n", dll_paths[i]);
        break;
      }
    }
    if (!g_h264_dll) {
      fprintf(stderr, "video [PMF]: FAILED to load openh264.dll (error %lu)\n",
              GetLastError());
      return;
    }
    g_pfnCreateDecoder =
        (PFN_WelsCreateDecoder)GetProcAddress(g_h264_dll, "WelsCreateDecoder");
    g_pfnDestroyDecoder = (PFN_WelsDestroyDecoder)GetProcAddress(
        g_h264_dll, "WelsDestroyDecoder");
  }
  if (!g_pfnCreateDecoder || !g_pfnDestroyDecoder) {
    fprintf(
        stderr,
        "video [PMF]: FAILED to find WelsCreateDecoder / WelsDestroyDecoder\n");
    return;
  }

  if (g_pfnCreateDecoder(&g_h264_decoder) != 0 || !g_h264_decoder) {
    fprintf(stderr, "video [PMF]: WelsCreateDecoder failed\n");
    return;
  }

  SDecodingParam param;
  memset(&param, 0, sizeof(param));
  param.eEcActiveIdc = ERROR_CON_SLICE_COPY;
  param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
  if ((*g_h264_decoder)->Initialize(g_h264_decoder, &param) != 0) {
    fprintf(stderr, "video [PMF]: OpenH264 decoder Initialize failed\n");
    g_pfnDestroyDecoder(g_h264_decoder);
    g_h264_decoder = NULL;
    return;
  }
  fprintf(stderr, "video [PMF]: OpenH264 decoder initialized successfully\n");
}

static void pmf_cleanup(void) {
  if (g_pmf_eof_counter > 0) {
    g_pmf_eof_counter = 0;
    psp_ctrl_inject(0);
  }
  if (g_pmf_fp) {
    fclose(g_pmf_fp);
    g_pmf_fp = NULL;
  }
  if (g_pmf_stream_buf) {
    free(g_pmf_stream_buf);
    g_pmf_stream_buf = NULL;
    g_pmf_stream_len = 0;
  }
  if (g_pmf_at3_buf) {
    free(g_pmf_at3_buf);
    g_pmf_at3_buf = NULL;
    g_pmf_at3_len = 0;
  }
  if (g_pmf_pcm_buf) {
    free(g_pmf_pcm_buf);
    g_pmf_pcm_buf = NULL;
    g_pmf_pcm_len = 0;
  }
  if (g_pmf_at3_ctx) {
    psp_at3p_destroy(g_pmf_at3_ctx);
    g_pmf_at3_ctx = NULL;
  }
  g_pmf_pos = 0;
  g_pmf_size = 0;
  if (g_pmf_audio_data) {
    free(g_pmf_audio_data);
    g_pmf_audio_data = NULL;
    g_pmf_audio_len = 0;
    g_pmf_audio_pos = 0;
  }
  g_movie_pacing_inited = 0;
  g_avc_pts = 0;
  g_atrac_pts = 0;
  if (g_h264_decoder && g_pfnDestroyDecoder) {
    (*g_h264_decoder)->Uninitialize(g_h264_decoder);
    g_pfnDestroyDecoder(g_h264_decoder);
    g_h264_decoder = NULL;
  }
}

static void pmf_demux_more(void) {
  if (!g_pmf_fp || !g_pmf_stream_buf)
    return;
  uint8_t packet[2048];
  while (g_pmf_pos < g_pmf_size) {
    if (fread(packet, 1, 2048, g_pmf_fp) != 2048)
      break;
    g_pmf_pos += 2048;

    if (packet[0] != 0 || packet[1] != 0 || packet[2] != 1 ||
        packet[3] != 0xBA) {
      continue;
    }

    int idx = 14;
    while (idx + 6 < 2048) {
      if (packet[idx] != 0 || packet[idx + 1] != 0 || packet[idx + 2] != 1) {
        idx++;
        continue;
      }
      uint8_t stream_id = packet[idx + 3];
      uint16_t pes_len = ((uint16_t)packet[idx + 4] << 8) | packet[idx + 5];

      if (stream_id == 0xE0) {
        int pes_hdr_len = (pes_len >= 3) ? (3 + packet[idx + 8]) : 3;
        int data_start = idx + 6 + pes_hdr_len;
        int data_len = (pes_len > pes_hdr_len) ? ((int)pes_len - pes_hdr_len)
                                               : (2048 - data_start);
        if (data_start + data_len > 2048)
          data_len = 2048 - data_start;

        if (data_len > 0) {
          if (g_pmf_stream_len + data_len <= PMF_STREAM_CAP) {
            memcpy(g_pmf_stream_buf + g_pmf_stream_len, packet + data_start,
                   data_len);
            g_pmf_stream_len += data_len;
          } else {
            /* Stream buffer is full; pause demuxing and rewind packet so nothing is lost */
            g_pmf_pos -= 2048;
            _fseeki64(g_pmf_fp, g_pmf_base_off + (int64_t)g_pmf_offset + (int64_t)g_pmf_pos, SEEK_SET);
            return;
          }
        }
      } else if (stream_id == 0xBD && g_pmf_at3_buf) {
        int pes_hdr_len = (pes_len >= 3) ? (3 + packet[idx + 8]) : 3;
        int data_start = idx + 6 + pes_hdr_len;
        int data_len = (pes_len > pes_hdr_len) ? ((int)pes_len - pes_hdr_len)
                                               : (2048 - data_start);
        if (data_start + data_len > 2048)
          data_len = 2048 - data_start;
        /* Substream 0x00 = PSP ATRAC3+ audio; skip 4-byte substream header */
        if (data_len > 4 && packet[data_start] == 0x00) {
          int pay_len = data_len - 4;
          if (g_pmf_at3_len + pay_len <= PMF_AT3_CAP) {
            memcpy(g_pmf_at3_buf + g_pmf_at3_len, packet + data_start + 4,
                   (size_t)pay_len);
            g_pmf_at3_len += pay_len;
            pmf_decode_pending_atrac();
          }
        }
      }

      if (pes_len == 0)
        break;
      idx += 6 + pes_len;
    }

    /* Check if we have gathered at least 2 AUDs */
    int aud_count = 0;
    for (int i = 0; i < g_pmf_stream_len - 5; i++) {
      if (g_pmf_stream_buf[i] == 0 && g_pmf_stream_buf[i + 1] == 0 &&
          g_pmf_stream_buf[i + 2] == 0 && g_pmf_stream_buf[i + 3] == 1 &&
          (g_pmf_stream_buf[i + 4] & 0x1F) == 9) {
        aud_count++;
        if (aud_count >= 2)
          break;
      }
    }
    if (aud_count >= 2)
      break;
  }
}

static int pmf_has_au(void) {
  if (!g_pmf_stream_buf || g_pmf_stream_len < 5)
    return 0;
  for (int i = 0; i < g_pmf_stream_len - 4; i++) {
    if (g_pmf_stream_buf[i] == 0 && g_pmf_stream_buf[i + 1] == 0 &&
        g_pmf_stream_buf[i + 2] == 0 && g_pmf_stream_buf[i + 3] == 1 &&
        (g_pmf_stream_buf[i + 4] & 0x1F) == 9) {
      return 1;
    }
  }
  return 0;
}

typedef struct {
  uint32_t packets;        /* 0 */
  uint32_t packetsRead;    /* 4 */
  uint32_t packetsWritten; /* 8 */
  uint32_t packetsAvail;   /* 12: buffered packets ready to read */
  uint32_t packetSize;     /* 16: 2048 */
  uint32_t data;           /* 20: buffer pointer */
  uint32_t callback;       /* 24 */
  uint32_t callbackArg;    /* 28 */
  uint32_t dataUpperBound; /* 32 */
  uint32_t semaId;         /* 36 */
  uint32_t mpeg;           /* 40 */
} GuestMpegRingbuffer;

typedef struct {
  uint32_t pts;
  uint32_t dts;
  uint32_t esBuffer;
  uint32_t esSize;
} GuestMpegAu;

static int g_mpeg_inited = 0;
static uint32_t g_mpeg_data = 0;
static uint32_t g_mpeg_data_size = 0;
static int g_mpeg_decode_count = 0;

static void hle_MpegInit(void) {
  g_mpeg_inited = 1;
  fprintf(stderr, "video [PMF]: sceMpegInit called\n");
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegFinish(void) {
  g_mpeg_inited = 0;
  pmf_cleanup();
  fprintf(stderr, "video [PMF]: sceMpegFinish called\n");
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegRingbufferQueryMemSize(void) {
  int packets = (int)psp_arg(0);
  if (packets <= 0)
    packets = 960;
  uint32_t size = (uint32_t)packets * (104 + 2048);
  psp_ret(size);
}

static void hle_MpegQueryMemSize(void) { psp_ret(0x10000u); /* 64KB */ }

static void hle_MpegRingbufferConstruct(void) {
  uint32_t rb = psp_arg(0);
  uint32_t packets = psp_arg(1);
  uint32_t data = psp_arg(2);
  uint32_t size = psp_arg(3);
  uint32_t callback = psp_arg(4);
  uint32_t callbackArg = psp_arg(5);

  if (rb) {
    psp_write32(rb + 0, packets);
    psp_write32(rb + 4, 0);  /* packetsRead */
    psp_write32(rb + 8, 0);  /* packetsWritten / writePos */
    psp_write32(rb + 12, 0); /* packetsAvail (initially 0) */
    psp_write32(rb + 16, 2048);
    psp_write32(rb + 20, data);
    psp_write32(rb + 24, callback);
    psp_write32(rb + 28, callbackArg);
    psp_write32(rb + 32, data + size);
  }
  fprintf(stderr,
          "video [PMF]: sceMpegRingbufferConstruct rb=0x%08X packets=%u "
          "data=0x%08X size=%u\n",
          rb, packets, data, size);
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegRingbufferDestruct(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_MpegCreate(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t data = psp_arg(1);
  uint32_t size = psp_arg(2);
  uint32_t ringbuffer = psp_arg(3);
  uint32_t frameWidth = psp_arg(4);

  g_mpeg_data = data;
  g_mpeg_data_size = size;

  pmf_open();
  h264_decoder_init();

  fprintf(stderr,
          "video [PMF]: sceMpegCreate mpeg=0x%08X data=0x%08X size=%u "
          "ringbuffer=0x%08X frameWidth=%u\n",
          mpeg, data, size, ringbuffer, frameWidth);

  if (mpeg) {
    psp_write32(mpeg + 0, 0x504D4600); /* magic */
    psp_write32(mpeg + 4, frameWidth ? frameWidth : 512);
    psp_write32(mpeg + 8, ringbuffer);
    psp_write32(mpeg + 12, data);
  }
  if (ringbuffer) {
    psp_write32(ringbuffer + 40, mpeg);
  }
  g_avc_pts = 0;
  g_atrac_pts = 0;
  g_mpeg_decode_count = 0;
  g_pmf_eof_counter = 0;
  g_pmf_audio_pos = 0;
  g_movie_pacing_inited = 0;
  const char *skip = getenv("SRWZ2_SKIP_MOVIE");
  if (skip && atoi(skip) > 0) {
    g_pmf_pos = g_pmf_size;
    g_pmf_eof_counter = 1;
    fprintf(stderr, "video [PMF]: SRWZ2_SKIP_MOVIE active -> fast-forwarding to EOF\n");
  }
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegDelete(void) {
  pmf_cleanup();
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegRingbufferAvailableSize(void) {
  uint32_t rb = psp_arg(0);
  uint32_t freePackets = 0;
  if (rb) {
    uint32_t packets = psp_read32(rb + 0);
    if (packets == 0)
      packets = 960;
    /* When movie has finished all video frames (EOF), return full 960 so
     * 0898EE38 sees ringbuffer is fully consumed and exits cleanly to B.B. STUDIO & Battle Demo! */
    if (g_pmf_pos >= g_pmf_size || g_pmf_eof_counter > 0) {
      freePackets = packets;
    } else {
      /* While movie is still playing, provide space for readThread but != 960 */
      freePackets = 500;
    }
  }
  psp_ret(freePackets);
}

static void hle_MpegRingbufferPut(void) {
  uint32_t rb = psp_arg(0);
  int numPackets = (int)psp_arg(1);
  int added = numPackets;

  /* Check readThread's accumulated byte count and target total file size.
   * In 0899D4C8, readThread checks: bnel $s0, $v0 (accumulated_bytes == total_file_size).
   * For 00001.PMF: total_size = 48,566,272 bytes = 23,714 packets.
   * 23,714 % 32 = 2 packets remainder!
   * The final Put call must return exactly 2 packets so that $s0 matches total_size exactly.
   */
  uint32_t current_bytes = psp_cpu.r[PSP_REG_S0];
  uint32_t struct_ptr = psp_cpu.r[PSP_REG_S1];
  uint32_t total_bytes = 0;
  if (struct_ptr >= 0x08800000 && struct_ptr < 0x0A000000) {
    total_bytes = psp_read32(struct_ptr + 0);
  }
  if (total_bytes > 0 && current_bytes + ((uint32_t)added << 11) > total_bytes) {
    added = (int)((total_bytes - current_bytes) >> 11);
    if (added < 0) added = 0;
    fprintf(stderr,
            "video [PMF]: RingbufferPut clamped final packets: %d (cur=%u, total=%u) -> triggers EOF flag 0x10!\n",
            added, current_bytes, total_bytes);
  }

  if (rb) {
    uint32_t written = psp_read32(rb + 8);
    psp_write32(rb + 8, written + (uint32_t)added);
    psp_write32(rb + 12, 32); /* Keep nominal buffered count */
  }
  psp_ret((uint32_t)added);
}

static void hle_MpegRegistStream(void) {
  uint32_t streamType = psp_arg(1);
  uint32_t streamNum = psp_arg(2);
  uint32_t handle = 0x08E10000u + streamType * 0x100u + streamNum * 4u;
  fprintf(stderr,
          "video [PMF]: sceMpegRegistStream type=%u num=%u -> handle=0x%08X\n",
          streamType, streamNum, handle);
  psp_ret(handle);
}

static void hle_MpegUnRegistStream(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_MpegQueryStreamOffset(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t streamHeader = psp_arg(1);
  uint32_t offsetPtr = psp_arg(2);
  uint32_t offset = 2048;

  if (streamHeader) {
    const uint8_t *h = (const uint8_t *)psp_mem_ptr(streamHeader, 16);
    if (h && memcmp(h, "PSMF", 4) == 0) {
      offset = ((uint32_t)h[8] << 24) | ((uint32_t)h[9] << 16) |
               ((uint32_t)h[10] << 8) | (uint32_t)h[11];
    }
  }
  fprintf(stderr,
          "video [PMF]: sceMpegQueryStreamOffset header=0x%08X -> offset=%u\n",
          streamHeader, offset);
  if (offsetPtr)
    psp_write32(offsetPtr, offset);
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegQueryStreamSize(void) {
  uint32_t streamHeader = psp_arg(0);
  uint32_t sizePtr = psp_arg(1);
  uint32_t size = 48564224; /* 00001.PMF stream payload size */

  if (streamHeader) {
    const uint8_t *h = (const uint8_t *)psp_mem_ptr(streamHeader, 16);
    if (h && memcmp(h, "PSMF", 4) == 0) {
      size = ((uint32_t)h[12] << 24) | ((uint32_t)h[13] << 16) |
             ((uint32_t)h[14] << 8) | (uint32_t)h[15];
    }
  }
  fprintf(stderr,
          "video [PMF]: sceMpegQueryStreamSize header=0x%08X -> size=%u\n",
          streamHeader, size);
  if (sizePtr)
    psp_write32(sizePtr, size);
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegMallocAvcEsBuf(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t esBuf = g_mpeg_data ? g_mpeg_data : 0x09500000u;
  fprintf(stderr,
          "video [PMF]: sceMpegMallocAvcEsBuf mpeg=0x%08X -> esBuf=0x%08X\n",
          mpeg, esBuf);
  psp_ret(esBuf);
}

static void hle_MpegFreeAvcEsBuf(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t buf = psp_arg(1);
  fprintf(stderr, "video [PMF]: sceMpegFreeAvcEsBuf mpeg=0x%08X buf=0x%08X\n",
          mpeg, buf);
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegQueryAtracEsSize(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t esSizePtr = psp_arg(1);
  uint32_t outSizePtr = psp_arg(2);
  fprintf(stderr,
          "video [PMF]: sceMpegQueryAtracEsSize mpeg=0x%08X esSizePtr=0x%08X "
          "outSizePtr=0x%08X\n",
          mpeg, esSizePtr, outSizePtr);
  if (esSizePtr)
    psp_write32(esSizePtr, 2048);
  if (outSizePtr)
    psp_write32(outSizePtr, 8192); /* ATRAC3plus stereo frame = 2048 samples = 8192 bytes */
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegInitAu(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t esBuf = psp_arg(1);
  uint32_t au = psp_arg(2);
  fprintf(stderr,
          "video [PMF]: sceMpegInitAu mpeg=0x%08X esBuf=0x%08X au=0x%08X\n",
          mpeg, esBuf, au);
  if (au) {
    psp_write32(au + 0, 0);     /* pts */
    psp_write32(au + 4, 0);     /* dts */
    psp_write32(au + 8, esBuf); /* esBuffer */
    psp_write32(au + 12, 0);    /* esSize */
  }
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegGetAvcAu(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t streamHandle = psp_arg(1);
  uint32_t au = psp_arg(2);
  uint32_t attr = psp_arg(3);

  if (g_pmf_pos >= g_pmf_size || g_pmf_eof_counter > 0) {
    g_pmf_eof_counter++;
    if (g_pmf_eof_counter == 1) {
      fprintf(stderr,
              "video [PMF]: sceMpegGetAvcAu EOF reached (frame %d) -> triggering clean 0898EEE4 finish!\n",
              g_mpeg_decode_count);
    }
    if (mpeg) {
      uint32_t rb = psp_read32(mpeg + 8);
      if (rb) {
        psp_write32(rb + 12, 0); /* ringbuffer empty -> availSize = 960 */
      }
    }
    psp_ret(SCE_MPEG_ERROR_NO_DATA);
    return;
  }

  if (mpeg) {
    uint32_t rb = psp_read32(mpeg + 8);
    if (rb) {
      uint32_t avail = psp_read32(rb + 12);
      if (avail >= 2) {
        psp_write32(rb + 12, avail - 2);
        psp_write32(rb + 4, psp_read32(rb + 4) + 2);
      }
    }
  }
  pmf_demux_more();
  if (au) {
    if (g_atrac_pts > g_avc_pts + 3003) {
      g_avc_pts = g_atrac_pts;
    }
    psp_write32(au + 0, g_avc_pts);
    psp_write32(au + 4, g_avc_pts);
    psp_write32(au + 12, 4096); /* esSize */
    g_avc_pts += 3003; /* standard 29.97 / 30 fps PTS increment */
  }
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegGetAtracAu(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t streamHandle = psp_arg(1);
  uint32_t au = psp_arg(2);
  uint32_t attr = psp_arg(3);

  if (g_pmf_pos >= g_pmf_size || g_pmf_eof_counter > 0) {
    fprintf(stderr, "video [PMF]: sceMpegGetAtracAu EOF reached\n");
    if (mpeg) {
      uint32_t rb = psp_read32(mpeg + 8);
      if (rb) {
        psp_write32(rb + 12, 0); /* ringbuffer empty -> availSize = 960 */
      }
    }
    psp_ret(SCE_MPEG_ERROR_NO_DATA);
    return;
  }

  if (mpeg) {
    uint32_t rb = psp_read32(mpeg + 8);
    if (rb) {
      uint32_t avail = psp_read32(rb + 12);
      if (avail >= 1) {
        psp_write32(rb + 12, avail - 1);
        psp_write32(rb + 4, psp_read32(rb + 4) + 1);
      }
    }
  }
  if (au) {
    psp_write32(au + 0, g_atrac_pts);
    psp_write32(au + 4, g_atrac_pts);
    psp_write32(au + 12, 2048);
    g_atrac_pts += 4179; /* 2048 samples @ 44.1 kHz in 90 kHz timebase (4179.59 ticks) */
  }
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegAvcDecode(void) {
  /* (mpeg, au, frameWidth, bufferPtr, statusPtr) */
  uint32_t mpeg = psp_arg(0);
  uint32_t au = psp_arg(1);
  uint32_t frameWidth = psp_arg(2);
  uint32_t bufferPtr = psp_arg(3);
  uint32_t statusPtr = psp_arg(4);

  g_mpeg_decode_count++;

  const char *short_movie = getenv("SRWZ2_SHORT_MOVIE");
  int movie_limit = short_movie ? atoi(short_movie) : 0;
  if (movie_limit == 1) movie_limit = 5;
  if (movie_limit > 0 && g_mpeg_decode_count > movie_limit) {
    if (g_pmf_pos < g_pmf_size) {
      g_pmf_pos = g_pmf_size;
      g_pmf_stream_len = 0;
      fprintf(stderr, "video [PMF]: SRWZ2_SHORT_MOVIE simulated EOF at frame #%d\n", g_mpeg_decode_count);
    }
  }

  if (g_mpeg_decode_count <= 5 || (g_mpeg_decode_count % 300) == 0) {
    fprintf(stderr,
            "video [PMF]: sceMpegAvcDecode #%d frameWidth=%u bufPtr=0x%08X "
            "statusPtr=0x%08X (pos=%u/%u)\n",
            g_mpeg_decode_count, frameWidth, bufferPtr, statusPtr, g_pmf_pos,
            g_pmf_size);
  }

  /* Resolve destination frame buffer address */
  uint32_t dst = bufferPtr;
  if (bufferPtr >= 0x08800000 && bufferPtr < 0x08F00000) {
    uint32_t deref = psp_read32(bufferPtr);
    if (deref >= 0x04000000 && deref < 0x0A000000) {
      dst = deref;
    }
  }

  int decoded_real_frame = 0;

  if (g_h264_decoder && g_pmf_stream_buf && dst) {
    /* Find complete AU between first AUD and next AUD */
    int first_aud = -1;
    for (int i = 0; i < g_pmf_stream_len - 5; i++) {
      if (g_pmf_stream_buf[i] == 0 && g_pmf_stream_buf[i + 1] == 0 &&
          g_pmf_stream_buf[i + 2] == 0 && g_pmf_stream_buf[i + 3] == 1 &&
          (g_pmf_stream_buf[i + 4] & 0x1F) == 9) {
        first_aud = i;
        break;
      }
    }

    int next_aud = -1;
    if (first_aud >= 0) {
      for (int i = first_aud + 5; i < g_pmf_stream_len - 5; i++) {
        if (g_pmf_stream_buf[i] == 0 && g_pmf_stream_buf[i + 1] == 0 &&
            g_pmf_stream_buf[i + 2] == 0 && g_pmf_stream_buf[i + 3] == 1 &&
            (g_pmf_stream_buf[i + 4] & 0x1F) == 9) {
          next_aud = i;
          break;
        }
      }
    }

    int au_len = 0;
    int shift_len = 0;
    if (first_aud >= 0) {
      if (next_aud > first_aud) {
        au_len = next_aud - first_aud;
        shift_len = next_aud;
      } else if (g_pmf_pos >= g_pmf_size && g_pmf_stream_len > first_aud) {
        /* Last frame at EOF: consume all remaining stream data */
        au_len = g_pmf_stream_len - first_aud;
        shift_len = g_pmf_stream_len;
      }
    }

    if (au_len > 0) {
      uint8_t *au_data = g_pmf_stream_buf + first_aud;

      uint8_t *yuv_planes[3] = {NULL, NULL, NULL};
      SBufferInfo buf_info;
      memset(&buf_info, 0, sizeof(buf_info));

      DECODING_STATE ret =
          (*g_h264_decoder)
              ->DecodeFrameNoDelay(g_h264_decoder, au_data, au_len, yuv_planes,
                                   &buf_info);

      if (buf_info.iBufferStatus == 1) {
        int w = buf_info.UsrData.sSystemBuffer.iWidth;
        int h = buf_info.UsrData.sSystemBuffer.iHeight;
        int yStride = buf_info.UsrData.sSystemBuffer.iStride[0];
        int uvStride = buf_info.UsrData.sSystemBuffer.iStride[1];

        uint32_t stride = frameWidth ? frameWidth : 512;
        uint32_t *px = (uint32_t *)psp_mem_ptr(dst, stride * 272 * 4);
        if (px && w > 0 && h > 0) {
          uint8_t *Y = yuv_planes[0];
          uint8_t *Cb = yuv_planes[1];
          uint8_t *Cr = yuv_planes[2];

          for (int y = 0; y < h && y < 272; y++) {
            for (int x = 0; x < w && x < 480; x++) {
              int y_val = Y[y * yStride + x];
              int cb_val = Cb[(y / 2) * uvStride + (x / 2)] - 128;
              int cr_val = Cr[(y / 2) * uvStride + (x / 2)] - 128;

              int r = y_val + (int)(1.402f * cr_val);
              int g = y_val - (int)(0.344f * cb_val) - (int)(0.714f * cr_val);
              int b = y_val + (int)(1.772f * cb_val);

              if (r < 0)
                r = 0;
              else if (r > 255)
                r = 255;
              if (g < 0)
                g = 0;
              else if (g > 255)
                g = 255;
              if (b < 0)
                b = 0;
              else if (b > 255)
                b = 255;

              px[y * stride + x] = 0xFF000000u | ((uint32_t)b << 16) |
                                   ((uint32_t)g << 8) | (uint32_t)r;
            }
          }
          decoded_real_frame = 1;
        }
      }

      /* Shift buffer */
      if (shift_len >= g_pmf_stream_len) {
        g_pmf_stream_len = 0;
      } else {
        memmove(g_pmf_stream_buf, g_pmf_stream_buf + shift_len,
                g_pmf_stream_len - shift_len);
        g_pmf_stream_len -= shift_len;
      }
    }
  }

  if (!decoded_real_frame) {
    if (statusPtr) {
      psp_write32(statusPtr, 0);
    }
    if (g_pmf_pos >= g_pmf_size || g_pmf_eof_counter > 0) {
      g_pmf_eof_counter++;
      g_pmf_stream_len = 0;
      if (mpeg) {
        uint32_t rb = psp_read32(mpeg + 8);
        if (rb) {
          psp_write32(rb + 12, 0); /* ringbuffer empty -> availSize = 960 */
        }
      }
      psp_ret(SCE_KERNEL_ERROR_OK);
      return;
    }
    psp_ret(SCE_KERNEL_ERROR_OK);
    return;
  }

  if (statusPtr) {
    psp_write32(statusPtr, 1); /* 1 = frame ready for display */
  }

  /* Decoding finished: return immediately so boot thread signals semaphore to displayThread.
   * Real-time presentation pacing is handled at presentation time in psp_mpeg_pace_presentation(). */
  psp_ret(SCE_KERNEL_ERROR_OK);
}

void psp_mpeg_pace_presentation(void) {
  if (!g_pmf_fp)
    return;

  if (!g_movie_pacing_inited) {
    QueryPerformanceFrequency(&g_movie_perf_freq);
    QueryPerformanceCounter(&g_movie_target_time);
    g_movie_pacing_inited = 1;
    return;
  }

  double frame_ticks =
      (double)g_movie_perf_freq.QuadPart * (1001.0 / 30000.0);
  g_movie_target_time.QuadPart += (LONGLONG)frame_ticks;

  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);

  /* If we fell behind by more than 2 frames, resync target to avoid burst */
  if ((double)now.QuadPart >
      (double)g_movie_target_time.QuadPart + frame_ticks * 2.0) {
    g_movie_target_time = now;
    return;
  }

  while (now.QuadPart < g_movie_target_time.QuadPart) {
    LONGLONG remaining_ticks =
        g_movie_target_time.QuadPart - now.QuadPart;
    double remaining_ms = (double)remaining_ticks * 1000.0 /
                          (double)g_movie_perf_freq.QuadPart;
    if (remaining_ms > 2.0) {
      /* Yield guest CPU to other guest threads (boot thread, soundThread) */
      psp_threadman_yield();
    } else {
      SwitchToThread();
    }
    QueryPerformanceCounter(&now);
  }
}

static void hle_MpegAvcDecodeStop(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t frameWidth = psp_arg(1);
  uint32_t bufferPtr = psp_arg(2);
  uint32_t statusPtr = psp_arg(3);
  fprintf(stderr, "video [PMF]: sceMpegAvcDecodeStop mpeg=0x%08X\n", mpeg);
  if (statusPtr) {
    psp_write32(statusPtr, 0);
  }
  if (g_pmf_eof_counter > 0) {
    g_pmf_eof_counter = 0;
    psp_ctrl_inject(0);
  }
  g_movie_pacing_inited = 0;
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegAtracDecode(void) {
  /* (mpeg, au, bufferPtr, init) */
  uint32_t mpeg = psp_arg(0);
  uint32_t au = psp_arg(1);
  uint32_t bufferPtr = psp_arg(2);
  uint32_t init = psp_arg(3);
  if (bufferPtr) {
    uint8_t *p = (uint8_t *)psp_mem_ptr(bufferPtr, 8192);
    if (p) {
      if (g_pmf_pcm_buf && g_pmf_pcm_len > 0) {
        int to_copy = g_pmf_pcm_len < 8192 ? g_pmf_pcm_len : 8192;
        memcpy(p, g_pmf_pcm_buf, (size_t)to_copy);
        if (to_copy < g_pmf_pcm_len) {
          memmove(g_pmf_pcm_buf, g_pmf_pcm_buf + to_copy,
                  (size_t)(g_pmf_pcm_len - to_copy));
          g_pmf_pcm_len -= to_copy;
        } else {
          g_pmf_pcm_len = 0;
        }
        if (to_copy < 8192) {
          memset(p + to_copy, 0, (size_t)(8192 - to_copy));
        }
      } else if (g_pmf_audio_data && g_pmf_audio_pos < g_pmf_audio_len) {
        size_t avail = g_pmf_audio_len - g_pmf_audio_pos;
        size_t to_copy = avail < 8192 ? avail : 8192;
        memcpy(p, g_pmf_audio_data + g_pmf_audio_pos, to_copy);
        g_pmf_audio_pos += to_copy;
        if (to_copy < 8192) {
          memset(p + to_copy, 0, 8192 - to_copy);
        }
      } else {
        memset(p, 0, 8192);
      }
    }
  }
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegFlushAllStream(void) {
  uint32_t mpeg = psp_arg(0);
  fprintf(stderr, "video [PMF]: sceMpegFlushAllStream mpeg=0x%08X\n", mpeg);
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegFlushStream(void) {
  uint32_t mpeg = psp_arg(0);
  uint32_t stream = psp_arg(1);
  fprintf(stderr, "video [PMF]: sceMpegFlushStream mpeg=0x%08X stream=0x%08X\n",
          mpeg, stream);
  psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_MpegGetAvcDetail(void) {
  uint32_t detail = psp_arg(1);
  if (detail) {
    psp_write32(detail + 0, 0); /* error */
    psp_write32(detail + 4, 0);
  }
  psp_ret(SCE_KERNEL_ERROR_OK);
}

void psp_mpeg_register(void) {
  psp_hle_register(0x682A619B, "sceMpeg", "sceMpegInit", hle_MpegInit);
  psp_hle_register(0x874624D6, "sceMpeg", "sceMpegFinish", hle_MpegFinish);
  psp_hle_register(0xD7A29F46, "sceMpeg", "sceMpegRingbufferQueryMemSize",
                   hle_MpegRingbufferQueryMemSize);
  psp_hle_register(0xC132E22F, "sceMpeg", "sceMpegQueryMemSize",
                   hle_MpegQueryMemSize);
  psp_hle_register(0x37295ED8, "sceMpeg", "sceMpegRingbufferConstruct",
                   hle_MpegRingbufferConstruct);
  psp_hle_register(0x13407F13, "sceMpeg", "sceMpegRingbufferDestruct",
                   hle_MpegRingbufferDestruct);
  psp_hle_register(0xD8C5F121, "sceMpeg", "sceMpegCreate", hle_MpegCreate);
  psp_hle_register(0x606A4649, "sceMpeg", "sceMpegDelete", hle_MpegDelete);
  psp_hle_register(0xB5F6DC87, "sceMpeg", "sceMpegRingbufferAvailableSize",
                   hle_MpegRingbufferAvailableSize);
  psp_hle_register(0xB240A59E, "sceMpeg", "sceMpegRingbufferPut",
                   hle_MpegRingbufferPut);
  psp_hle_register(0x42560F23, "sceMpeg", "sceMpegRegistStream",
                   hle_MpegRegistStream);
  psp_hle_register(0x591A4AA2, "sceMpeg", "sceMpegUnRegistStream",
                   hle_MpegUnRegistStream);
  psp_hle_register(0x21FF80E4, "sceMpeg", "sceMpegQueryStreamOffset",
                   hle_MpegQueryStreamOffset);
  psp_hle_register(0x611E9E11, "sceMpeg", "sceMpegQueryStreamSize",
                   hle_MpegQueryStreamSize);
  psp_hle_register(0x167AFD9E, "sceMpeg", "sceMpegInitAu", hle_MpegInitAu);
  psp_hle_register(0xFE246728, "sceMpeg", "sceMpegGetAvcAu", hle_MpegGetAvcAu);
  psp_hle_register(0xE1CE83A7, "sceMpeg", "sceMpegGetAtracAu",
                   hle_MpegGetAtracAu);
  psp_hle_register(0x0E3C2E9D, "sceMpeg", "sceMpegAvcDecode",
                   hle_MpegAvcDecode);
  psp_hle_register(0x740FCCD1, "sceMpeg", "sceMpegAvcDecodeStop",
                   hle_MpegAvcDecodeStop);
  psp_hle_register(0x800C44DF, "sceMpeg", "sceMpegAtracDecode",
                   hle_MpegAtracDecode);
  psp_hle_register(0x707B7629, "sceMpeg", "sceMpegFlushAllStream",
                   hle_MpegFlushAllStream);
  psp_hle_register(0xA780CF7E, "sceMpeg", "sceMpegMallocAvcEsBuf",
                   hle_MpegMallocAvcEsBuf);
  psp_hle_register(0xCEB870B1, "sceMpeg", "sceMpegFreeAvcEsBuf",
                   hle_MpegFreeAvcEsBuf);
  psp_hle_register(0xF8DCB679, "sceMpeg", "sceMpegQueryAtracEsSize",
                   hle_MpegQueryAtracEsSize);
  psp_hle_register(0x4571CC64, "sceMpeg", "sceMpegGetAvcDetail",
                   hle_MpegGetAvcDetail);
}
