/* gpSP frame-time profiler, see profiler.h */
#ifdef GPSP_PROFILE

#include <stdio.h>
#include <string.h>
#include "common.h"
#include "libretro.h"
#include <stdarg.h>
#include "profiler.h"

#ifdef _3DS
unsigned long long svcGetSystemTick(void);
#define PROF_TICKS_PER_MS 268111.856
prof_t prof_now(void) { return svcGetSystemTick(); }
#else
#include <time.h>
#define PROF_TICKS_PER_MS 1000000.0
prof_t prof_now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (prof_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}
#endif

#define PROF_WINDOW      60   /* frames per on-screen update            */
#define PROF_LOG_EVERY   5    /* windows per log file entry (~5 s)      */
#define PROF_HOT_SIZE    1024 /* hot-PC hash table size (power of two)  */
#define PROF_HOT_REPORT  6
#define GBA_FRAME_CYCLES 280896

bool prof_enabled = false;

prof_t prof_video, prof_sound, prof_xlate, prof_vram, prof_smc;
static float last_vram, last_smc;
u32 prof_ram_flushes, prof_rom_flushes, prof_halt_cycles, prof_ram_pages;
u32 prof_ram_reused;

static prof_t emu_ticks, aud_ticks, out_ticks, gap_ticks;
static prof_t t_begin, t_emu_done, t_aud_done, t_last_end;
static bool skip_gap = true;
static u32 frames, windows;

/* Single slow frames, which the averages hide: per log entry, how many
 * frames took over HITCH_MS from one frame's end to the next (a missed
 * screen refresh, seen as a hitch), and where the slowest one's time went. */
#define HITCH_MS 25.0f
static prof_t f_gap, f_video0, f_sound0, f_xlate0;
static u32 f_ramfl0, f_romfl0, f_pages0;
static bool f_period_ok;
static u32 hitch_count;
static struct { float total, wait, cpu, gfx, snd, jit, aud, out; u32 ramfl, romfl, pages; } worst;
static float raw_ms(prof_t t) { return (float)(t / PROF_TICKS_PER_MS); }

static struct { u32 key; u32 count; } hot[PROF_HOT_SIZE];
static u32 hot_total;

/* where RAM flushes came from (per log period): writer PC, count, and the
 * RAM code ranges the last one threw away */
#define PROF_FLUSH_SRC 6
static struct { u32 key, cause, addr, count, iw_lo, iw_hi, ew_lo, ew_hi; } flush_src[PROF_FLUSH_SRC];
static u32 flush_src_other, flush_log_total, flush_by_cause[PROF_FL_CAUSES];
u32 prof_flush_cause, prof_flush_addr;
static const char *const flush_cause_name[PROF_FL_CAUSES] = {
   "CPU store over code", "DMA over code", "code run from VRAM", "RAM code cache full" };

void prof_note_ram_flush(u32 pc, u32 thumb, u32 iw_lo, u32 iw_hi, u32 ew_lo, u32 ew_hi)
{
   u32 key = (pc & ~1U) | (thumb & 1), i;
   u32 cause = prof_flush_cause < PROF_FL_CAUSES ? prof_flush_cause : PROF_FL_STORE;
   flush_log_total++;
   flush_by_cause[cause]++;
   for (i = 0; i < PROF_FLUSH_SRC; i++)
      if ((flush_src[i].key == key && flush_src[i].cause == cause) || !flush_src[i].count)
      {
         flush_src[i].key = key;
         flush_src[i].cause = cause;
         flush_src[i].addr = prof_flush_addr;
         flush_src[i].count++;
         flush_src[i].iw_lo = iw_lo; flush_src[i].iw_hi = iw_hi;
         flush_src[i].ew_lo = ew_lo; flush_src[i].ew_hi = ew_hi;
         return;
      }
   flush_src_other++;
}

static retro_environment_t prof_env;
static char log_path[1024];

extern u32 function_cc read_memory16(u32 address);
extern u32 function_cc read_memory32(u32 address);

void prof_init(void *envp)
{
   retro_environment_t env = (retro_environment_t)envp;
   const char *dir = NULL;
   prof_env = env;
   log_path[0] = '\0';
   if (env && env(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) && dir && *dir)
      snprintf(log_path, sizeof(log_path), "%s/gpsp_profile.txt", dir);
}

void prof_reset(void)
{
   prof_video = prof_sound = prof_xlate = prof_vram = prof_smc = 0;
   prof_ram_flushes = prof_rom_flushes = prof_halt_cycles = prof_ram_pages = 0;
   prof_ram_reused = 0;
   emu_ticks = aud_ticks = out_ticks = gap_ticks = 0;
   frames = 0;
   skip_gap = true;
   memset(hot, 0, sizeof(hot));
   hot_total = 0;
}

void prof_sample_pc(u32 pc, u32 cpsr)
{
   u32 key, h, i;
   if (!prof_enabled)
      return;
   key = (pc & ~1U) | ((cpsr >> 5) & 1);   /* bit 0 = Thumb */
   h = (key * 2654435761U) >> 22;           /* 10 bits */
   for (i = 0; i < 16; i++)
   {
      u32 slot = (h + i) & (PROF_HOT_SIZE - 1);
      if (hot[slot].key == key || !hot[slot].count)
      {
         hot[slot].key = key;
         hot[slot].count++;
         hot_total++;
         return;
      }
   }
}

void prof_frame_begin(void)
{
   if (!prof_enabled)
      return;
   t_begin = prof_now();
   f_gap = skip_gap ? 0 : t_begin - t_last_end;
   gap_ticks += f_gap;
   /* over 250 ms outside the core is a pause (menu, HOME), not a hitch */
   f_period_ok = !skip_gap && raw_ms(f_gap) < 250.0f;
   skip_gap = false;
   f_video0 = prof_video; f_sound0 = prof_sound; f_xlate0 = prof_xlate;
   f_ramfl0 = prof_ram_flushes; f_romfl0 = prof_rom_flushes; f_pages0 = prof_ram_pages;
}

/* this frame against the slowest one so far in this log entry */
static void note_frame(prof_t t_end)
{
   float total, gfx, snd, jit;
   if (!f_period_ok)
      return;
   total = raw_ms(f_gap + (t_end - t_begin));
   if (total > HITCH_MS)
      hitch_count++;
   if (total <= worst.total)
      return;
   gfx = raw_ms(prof_video - f_video0);
   snd = raw_ms(prof_sound - f_sound0);
   jit = raw_ms(prof_xlate - f_xlate0);
   worst.total = total;
   worst.wait = raw_ms(f_gap);
   worst.gfx = gfx; worst.snd = snd; worst.jit = jit;
   worst.cpu = raw_ms(t_emu_done - t_begin) - gfx - snd - jit;
   worst.aud = raw_ms(t_aud_done - t_emu_done);
   worst.out = raw_ms(t_end - t_aud_done);
   worst.ramfl = prof_ram_flushes - f_ramfl0;
   worst.romfl = prof_rom_flushes - f_romfl0;
   worst.pages = prof_ram_pages - f_pages0;
}

void prof_mark_emu_done(void)   { if (prof_enabled) t_emu_done = prof_now(); }
void prof_mark_audio_done(void) { if (prof_enabled) t_aud_done = prof_now(); }

static float ms(prof_t t) { return (float)(t / PROF_TICKS_PER_MS) / frames; }

static bool code_region(u32 addr)
{
   u32 r = addr >> 24;
   return r == 0x02 || r == 0x03 || (r >= 0x08 && r <= 0x0D);
}

/* The report goes to a buffer in memory; prof_flush_log() writes it to
 * gpsp_profile.txt. A frontend that sets prof_defer_log calls that only at
 * safe moments (gpSP 3D: when its menu opens or the game closes), so the
 * profiler never writes to the SD card while the game runs (on the 3DS that
 * could stall or freeze a game). If the buffer fills, later reports are
 * dropped until the next flush. */
bool prof_defer_log = false;
static char plog[64 * 1024];   /* about 5 minutes of reports */
static size_t plog_len;

static void pf(const char *fmt, ...)
{
   va_list ap;
   int n;
   if (plog_len >= sizeof(plog) - 1)
      return;
   va_start(ap, fmt);
   n = vsnprintf(plog + plog_len, sizeof(plog) - plog_len, fmt, ap);
   va_end(ap);
   if (n < 0)
      return;
   plog_len += (size_t)n;
   if (plog_len >= sizeof(plog))
      plog_len = sizeof(plog) - 1;
}

/* a line from the frontend into the report (e.g. which build this is) */
void prof_log_line(const char *line)
{
   pf("%s\n", line);
}

void prof_flush_log(void)
{
   FILE *f;
   if (!plog_len || !log_path[0] || !(f = fopen(log_path, "a")))
   {
      plog_len = 0;
      return;
   }
   fwrite(plog, 1, plog_len, f);
   fclose(f);
   plog_len = 0;
}

static void write_log(float cpu, float gfx, float snd, float jit,
      float out, float aud, float wait, u32 halt_pct)
{
   u32 i, n, j;
   u32 idx[PROF_HOT_REPORT];
   u32 code = read_memory32(0x080000AC);

   if (!log_path[0])
      return;

   if (windows == PROF_LOG_EVERY)
      pf("=== gpSP profile, game code %.4s ===\n"
                 "ms per frame (16.7 = full speed): cpu = GBA CPU emulation (excl. gfx/snd/jit), "
                 "gfx = GBA drawing, snd = sound, jit = dynarec translation, out = video_cb, "
                 "aud = audio_cb, wait = outside the core\n", (const char*)&code);

   pf("cpu %.2f gfx %.2f snd %.2f jit %.2f | out %.2f aud %.2f wait %.2f | "
              "halt %u%% ramflush %u romflush %u rampages %u reused %u | vram code %.2f smc %.2f (part of cpu)\n",
         cpu, gfx, snd, jit, out, aud, wait, halt_pct,
         prof_ram_flushes, prof_rom_flushes, prof_ram_pages, prof_ram_reused, last_vram, last_smc);

   /* the slowest single frame since the last entry (frame end to frame end) */
   pf("  frames over %.0f ms: %u | slowest %.1f ms: wait %.1f cpu %.1f gfx %.1f snd %.1f jit %.1f "
      "out %.1f aud %.1f | ramflush %u romflush %u rampages %u\n",
         HITCH_MS, hitch_count, worst.total, worst.wait, worst.cpu, worst.gfx, worst.snd,
         worst.jit, worst.out, worst.aud, worst.ramfl, worst.romfl, worst.pages);
   hitch_count = 0;
   memset(&worst, 0, sizeof(worst));

   /* RAM flushes since the last entry: which GBA code wrote over translated
    * code, and how much RAM code there was to throw away */
   if (flush_log_total)
   {
      pf("  ram flushes in the last %u frames: %u (store %u, dma %u, vram %u, full %u)\n",
            PROF_WINDOW * PROF_LOG_EVERY, flush_log_total,
            flush_by_cause[PROF_FL_STORE], flush_by_cause[PROF_FL_DMA],
            flush_by_cause[PROF_FL_VRAM], flush_by_cause[PROF_FL_FULL]);
      for (i = 0; i < PROF_FLUSH_SRC && flush_src[i].count; i++)
      {
         u32 pc = flush_src[i].key & ~1U, thumb = flush_src[i].key & 1, a;
         pf("  flush (%s, addr %08X) at %08X %s x%u, iwram code %X-%X ewram code %X-%X:",
               flush_cause_name[flush_src[i].cause], flush_src[i].addr,
               pc, thumb ? "T" : "A", flush_src[i].count,
               flush_src[i].iw_lo, flush_src[i].iw_hi, flush_src[i].ew_lo, flush_src[i].ew_hi);
         if (code_region(pc))
         {
            if (thumb)
               for (a = pc - 8; a < pc + 16; a += 2)
                  pf(" %04X", read_memory16(a) & 0xFFFF);
            else
               for (a = pc - 8; a < pc + 16; a += 4)
                  pf(" %08X", read_memory32(a));
         }
         pf("\n");
      }
      if (flush_src_other)
         pf("  flush from other places x%u\n", flush_src_other);
      memset(flush_src, 0, sizeof(flush_src));
      memset(flush_by_cause, 0, sizeof(flush_by_cause));
      flush_src_other = flush_log_total = 0;
   }

   /* top hot PCs (where update_gba was entered from = loop/branch targets) */
   for (n = 0; n < PROF_HOT_REPORT; n++)
   {
      u32 best = PROF_HOT_SIZE, bc = 0;
      for (i = 0; i < PROF_HOT_SIZE; i++)
      {
         bool used = false;
         for (j = 0; j < n; j++)
            if (idx[j] == i) used = true;
         if (!used && hot[i].count > bc) { bc = hot[i].count; best = i; }
      }
      if (best == PROF_HOT_SIZE)
         break;
      idx[n] = best;
   }
   for (i = 0; i < n; i++)
   {
      u32 key = hot[idx[i]].key, pc = key & ~1U, thumb = key & 1;
      u32 pct = hot_total ? hot[idx[i]].count * 100 / hot_total : 0;
      pf("  hot %08X %s %u%%:", pc, thumb ? "T" : "A", pct);
      if (code_region(pc))
      {
         u32 a;
         if (thumb)
            for (a = pc - 8; a < pc + 24; a += 2)
               pf(" %04X", read_memory16(a) & 0xFFFF);
         else
            for (a = pc - 8; a < pc + 24; a += 4)
               pf(" %08X", read_memory32(a));
      }
      pf("\n");
   }
   if (!prof_defer_log)
      prof_flush_log();
}

void prof_frame_end(void)
{
   prof_t t_end;
   if (!prof_enabled)
      return;
   t_end = prof_now();
   note_frame(t_end);
   emu_ticks += t_emu_done - t_begin;
   aud_ticks += t_aud_done - t_emu_done;
   out_ticks += t_end - t_aud_done;
   t_last_end = t_end;

   if (++frames >= PROF_WINDOW)
   {
      float gfx = ms(prof_video), snd = ms(prof_sound), jit = ms(prof_xlate);
      last_vram = ms(prof_vram);
      last_smc = ms(prof_smc);
      float cpu = ms(emu_ticks) - gfx - snd - jit;
      float out = ms(out_ticks), aud = ms(aud_ticks);
      float wait = frames > 1 ? (float)(gap_ticks / PROF_TICKS_PER_MS) / (frames - 1) : 0;
      u32 halt_pct = (u32)((unsigned long long)prof_halt_cycles * 100 / ((unsigned long long)GBA_FRAME_CYCLES * frames));
      char msg[128];

      /* most telling first: the 3DS stats panel shows about 38 characters
       * (fl = RAM / ROM translation cache flushes in the last 60 frames,
       * pg = RAM code pages dropped by writes instead of a full flush) */
      snprintf(msg, sizeof(msg), "jit%.1f fl%u/%u pg%u cpu%.1f gfx%.1f snd%.1f out%.1f aud%.1f wait%.1f",
            jit, prof_ram_flushes, prof_rom_flushes, prof_ram_pages, cpu, gfx, snd, out, aud, wait);
      if (prof_env)
      {
         struct retro_message m = { msg, 90 };
         prof_env(RETRO_ENVIRONMENT_SET_MESSAGE, &m);
      }

      if (++windows % PROF_LOG_EVERY == 0)
      {
         write_log(cpu, gfx, snd, jit, out, aud, wait, halt_pct);
         skip_gap = true; /* don't count the file write as frontend time */
      }

      prof_reset();
      skip_gap = windows % PROF_LOG_EVERY == 0;
   }
}

#endif
