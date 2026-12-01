/* SPDX-License-Identifier: GPL-3.0-or-later */
/* librc8650 --- implementation.  See rc8650.h for the API contract.
 *
 * This wraps the patched gdb-14.2 m32c simulator core (mem.c, reg.c,
 * srcdest.c, misc.c, int.c and the generated r8c.c/m32c.c) with:
 *   - an S-record loader, so bfd is not needed,
 *   - ring buffers hooked into the core's UART and D/A taps,
 *   - a pump that advances the CPU only as far as the caller's audio demand,
 *   - idle detection, so callers know when an utterance is finished.
 */

#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rc8650.h"
#include "rcdict/rcdict.h"
#include "cpu.h"
#include "mem.h"

/* From the simulator core.  decode_opcode is a function pointer selected by
   m32c_set_cpu(); cpu.h declares it, along with the CPU_* constants. */
extern void update_timer_b2 (void);
extern void m32c_set_cpu (int cpu);
extern void mem_put_blk (int address, const void *bufptr, int nbytes);
extern void init_mem (void);
extern void init_regs (void);
extern void m32c_rc865x_reset (void);
extern int m32c_baremetal, m32c_rc865x, m32c_p8_or, m32c_p7_or;
extern int m32c_extflash_armed;
extern unsigned long long m32c_extflash_dirty;
extern int (*rc865x_hook_rx) (unsigned char *);
extern void (*rc865x_hook_tx) (unsigned char);
extern void (*rc865x_hook_dac) (unsigned char);
extern int m32c_rc865x_dac_period (void);
extern unsigned long long m32c_f1_clock;
extern int m32c_dma_write;
extern unsigned char m32c_rc865x_adc_in[10];
extern int trace, verbose, enable_counting, m32c_p6_driven;

/* Instruction budgets.  These are generous ceilings, not expected costs: the
 * engine normally leaves each loop early on a real signal from the chip.
 * BOOT_CAP covers the BIOS's calibrated delay loops, THINK_CAP the gap
 * between swallowing text and the first sample (letter-to-sound translation
 * and dictionary lookup), and QUIET_INSNS is how much silence with the DMA
 * stopped counts as end-of-utterance.
 *
 * THINK_CAP used to be what ended text the chip decides not to speak - a
 * bare CR, a single space, a lone quote or slash - and the caller saw the
 * full budget as a dead stop: 38 seconds at the old 400M, still about a
 * second at 8M.  The idle rule (IDLE_WINDOW) now ends those within a few
 * thousand instructions of the chip going idle, so THINK_CAP is only the
 * backstop for a chip that is neither speaking nor idle.
 *
 * 8M is measured, not guessed.  Time-to-first-sample was sampled across the
 * inputs most likely to make the translator work: dictionary-hostile proper
 * names, a 45-letter unbroken pseudo-word, runs of bare consonants, mixed
 * case, digits and symbols, and a full 1.5 KB buffer of text.  The worst was
 * 42 ms, about 445k instructions; the rest were under 25 ms.  8M leaves ~18x
 * headroom over that worst case and caps the silent-input stall at under a
 * second.
 *
 * QUIET_INSNS is now only a guard against a stuck TS pin, not the way
 * utterances end.  It is safe in that role because once speech is under way
 * the D/A is written on every tick of the sample clock without exception -
 * measured across sixty utterances covering every voice, both speed scales,
 * all sixteen punctuation modes, maximum word delay and reverb, comma-heavy and
 * sentence-heavy text: the longest gap between two samples anywhere was 206
 * instructions under the old clock and timing model.  Timer A3 now ticks every
 * 737 f1 cycles at the default rate, with the CPU at half that clock and each
 * instruction charged its own cycles, and real-time playback at 4 kHz stretches
 * the tick to two and a half times that.  There is no such thing as a pause in
 * the middle of speech.
 *
 * Quiet was never the right thing to END on, though, because the chip can go
 * quiet for a long time BEFORE it is finished starting: it emits a short burst
 * - 232 samples in the case that exposed this - and then spends up to 149k
 * instructions finishing its letter-to-sound work before the body arrives.
 * Any threshold small enough to be responsive is smaller than that, so an
 * utterance gets declared over during its own opening pause, and its speech
 * turns up glued to the front of the next one.
 *
 * What ends an utterance now is TS0, the chip's talk-status output - see
 * talk_status() and step_and_track().  It is exact at both ends, it stays low
 * across that opening burst, and it costs the caller nothing.  The Table 3
 * status messages are still recognised (see rc8650_set_status_messages) but
 * only so they can be kept out of the reply stream; they no longer decide when
 * output has stopped. */
#define BOOT_CAP    400000000UL
#define THINK_CAP     8000000UL
#define QUIET_INSNS    100000UL
/* How much audio an utterance must have produced before silence is allowed to
   end it, in samples.

   Neither of the rules below may act on a handful of samples, because a handful
   is what turns up when they are not this utterance's at all: the chip goes on
   writing for a moment after a Stop, so a caller that cancels and immediately
   writes the next utterance - a screen reader, all day - starts that utterance
   with the tail of the last one still trickling out.  Counted as "output has
   started", the think that follows reads as output that has stopped, and the
   utterance is declared over before it says anything.

   The chip's own opening burst is 231-387 samples, so 512 is above anything
   incidental and far below the shortest real utterance measured (1728 samples,
   for the single letter "a").  Under it, THINK_CAP is the backstop, which is
   what covers text the chip declines to speak. */
#define HEARD_ENOUGH      512UL

/* Telling "the chip has nothing to say" from "the chip is still thinking"
   without waiting out THINK_CAP.

   Input the chip says nothing for - a lone space, an index marker or prosody
   command on its own, and in the default punctuation mode any of ' " / [ ] _
   ` { } ~ - never raises TS.  The chip plays 153 samples of silence through
   DMA and goes idle within ~34k instructions.  None of the end-of-utterance
   rules can act on that (TS never rose, and 153 is under HEARD_ENOUGH), so
   until this rule existed only THINK_CAP ended it: 8M instructions, about a
   second of host time, with the caller blocked in rc8650_read - and for the
   NVDA driver, a cancel blocked behind it on the library lock.

   What the chip does when it is idle can be seen in what the CPU executes.
   The background loop and the timer interrupt that re-enters it visit exactly
   50 distinct PCs in every 16k-instruction window, on the RC8650 and the
   RC8660 alike.  Letter-to-sound work with nothing coming out visits 228-920
   (measured across a long hostile word, the voice-before-nG ordering whose
   opening burst comes before up to 149k instructions of parsing, and
   dictionary-hostile names), and is never mistaken for idle.  Playback can
   spin in as few as 4, but it writes the D/A as it does.

   That count is not enough on its own.  A lone CTRL+X, a command with no
   text after it (CTRL+A 0O) and CTRL+A 95J CR leave the chip in a loop of
   about 158 PCs, and other idle windows reach 196, too close to busy work's
   quietest 215 for any count to separate them.  Those inputs are not
   finished: the firmware is waiting for more bytes - a CR, or J's parameter
   bytes, of which the CR was only the first - and on a real unit that waiting
   costs nobody anything.  Here it held rc8650_read for the whole THINK_CAP.
   "The same PCs as the window before" separates them better, but not well
   enough: after a reset and a run of commands the chip works through its
   input buffer in a 231-PC loop that repeats its set for several windows
   before it speaks.

   So the firmware is asked instead.  Its input buffer (0x0872-0x1033 on the
   RC8650) is a read and a write pointer; dispatch handler 5, the code the
   idle loop itself calls to decide there is nothing to do, returns write
   minus read, with the read pointer at 0x08[sb], or at 0x0A[sb] while bit 2
   of 0x47[sb] is set, and the write pointer at 0x0E[sb].  Busy work always
   has something in that buffer, and it always either moves those pointers or
   moves through new code.  Across ~780 busy windows with no output on each
   chip (fresh boot, warm, after a cancel, after a reset and commands with no
   reads between; four prefix orders; long words, hostile names, numbers,
   symbols, markers, inline phonemes) not one had an empty buffer, and not one
   had still pointers and the previous window's PC set.  Of ~62,000 idle
   windows per chip all but six pass one test or the other.

   So: a window of IDLE_WINDOW instructions in which no input was taken and no
   sample produced, with TS low, DMA stopped and nothing left in the input
   ring, is idle if the CPU stayed within IDLE_PCS distinct PCs, or if the
   firmware's input buffer is empty, or if its pointers did not move and the
   CPU visited the same PCs as in the window before.  IDLE_RUNS of them in a
   row end the work - 32k instructions, about 4 ms of host time.  PCs go into a
   1024-bucket hash set, which can only undercount distinct PCs and merge sets
   that differ; everything above was measured through the same hash.

   The handler is found at boot by its bytes, the same in all six firmware
   sets, and its SB (0x123E on every RC8650 build, 0x29CE on the RC8660) is
   read the first time it runs.  Until then only the PC count applies. */
#define IDLE_WINDOW     16384UL
#define IDLE_PCS          100
#define IDLE_RUNS           2

/* The D/A runs at whatever rate the firmware programs into timer A3, which is
   not one rate: the formant setting (nF) moves it between about 9.1 and
   10.9 kHz - that is how the chip shifts every formant at once - and real-time
   playback (n#, n%) sets it anywhere from 4 to 11 kHz.  The library delivers
   one rate, so hook_dac resamples to it - unless the s16 path is rendering the
   staircase, which takes each sample with its own period.  NOMINAL_PERIOD is
   the D/A period, in f1 cycles, that output samples are spaced at: TA3 = 736,
   the value for speech at the default 5F and for the tone and DTMF generators,
   which divides by 737.  At that period the resampler passes samples through
   untouched.

   The RC8660 goes much further: its formant setting runs 0F-99F, seven
   cycles a step, from 1087 cycles (6.8 kHz) to 394 (18.7 kHz).  Above the
   output rate - any period below NOMINAL_PERIOD - hook_dac averages instead
   of interpolating; see there.

   MIN_PERIOD catches the moment before the firmware has programmed TA3 at
   all, when it reads 0.  It used to be 512, from the RC8650's fastest rate,
   and that silently discarded the RC8660's real periods above about 84F. */
#define NOMINAL_PERIOD 737
#define MIN_PERIOD      64

/* How long rc8650_read_serial keeps the CPU running for a reply that may still
 * be draining after the audio side has gone idle.  See rc8650_read_serial. */
#define SERIAL_GRACE   100000UL

/* How much of the pause after a full stop rc8650_stop lets the chip play, in
 * samples, so that its text translator lets go of a sentence a cancel cut off.
 * See rc8650_stop. */
#define CANCEL_PAUSE 256

/* How long rc8650_stop runs the CPU to get the Stop actually delivered.  A
 * stop is over in a few thousand instructions; this is a ceiling. */
#define STOP_CAP      2000000UL

/* Table 3.  Which pair the chip uses depends on POR bit 7 (V86), which the
 * caller may be changing per utterance to pick a speed scale, so accept all
 * four rather than tracking which scale is in force. */
#define MSG_STARTED_V86  's'
#define MSG_STOPPED_V86  't'
#define MSG_STARTED_V8600 'B'
#define MSG_STOPPED_V8600 'E'
/* The other two Table 3 messages.  Nothing here acts on them, but they are
 * status rather than data and would otherwise turn up in the middle of a
 * caller's index-marker stream.  V86=1 only; the V8600 scale has no
 * equivalent. */
#define MSG_BUF_EMPTY    'e'
#define MSG_BUF_FULL     'f'

/* Queues.  Input starts at IN_CAP and grows on demand, because rc8650_write
 * promises to take all of len: text never comes near it (the chip's own
 * buffer is 2 KB), but tone-generator and recorded-audio data are streams the
 * chip consumes at its own pace, and a second of PCM is already over 10 KB.
 * Dropping the overflow would truncate them without a word.  The others are
 * bounded: audio can outrun the caller, so give it room for a couple of
 * seconds. */
#define IN_CAP  8192
/* Replies are small, but the A/D converter in continuous mode sends a byte
 * every character time - 11,520 a second at 115200 baud - so give it over a
 * second's worth between drains. */
#define SER_CAP 16384
#define PCM_CAP 32768
/* Index markers only accumulate between two reads, and the caller drains them
 * every chunk; even one marker per word could not fill this. */
#define MARK_CAP 64

struct rc8650
{
  unsigned char *in;		/* grows; see in_put */
  size_t in_cap, in_head, in_tail;

  unsigned char ser[SER_CAP];
  size_t ser_head, ser_tail;

  unsigned char pcm[PCM_CAP];
  unsigned pcm_per[PCM_CAP];	/* f1 cycles each of those is held for */
  size_t pcm_head, pcm_tail;

  rc8650_index_mark mark[MARK_CAP];
  size_t mark_head, mark_tail;

  uint64_t samples_out;		/* samples the D/A has produced */
  uint64_t samples_read;	/* samples handed to the caller */

  unsigned long since_sample;	/* instructions since the last D/A write */
  unsigned long thinking;	/* instructions since input was handed over */
  int work;			/* something queued that has not been spoken */
  int started;			/* TS has been seen asserted for this work */
  int dma_seen;			/* DMA0 has run for this work */
  unsigned long heard;		/* samples produced for this work */

  /* The idle rule in step_and_track: the PCs seen this window, as a 1024-bit
   * hash set, how many, how far through the window, and how many idle
   * windows in a row. */
  unsigned char pcset[128], pcset_prev[128];
  unsigned pc_distinct;
  unsigned long h5_pc;		/* dispatch handler 5, 0 if not found */
  unsigned in_sb;		/* its SB, 0 until it has run */
  unsigned in_ptr[3];		/* its pointers at the window's start */
  int ptr_moved;
  unsigned long pc_steps;
  int idle_runs;

  /* The firmware's own writes to its flash (the 255W greeting): which 8 KB
   * units of the 0x80000 window they touched, and those units' contents.
   * They are the chip's nonvolatile memory, so a reset must not lose them. */
  unsigned long long nv_mask;
  unsigned char *nv;		/* 0x80000 bytes once anything is written */
  int booted;

  int status_msgs;		/* caller has enabled STM; trust Table 3 */
  int talking;			/* a start message has arrived, no stop yet */
  int audio_pump;		/* inside rc8650_read, so tx bytes are status */
  int index_marks;		/* caller wants nI markers captured */
  unsigned chip;		/* 8650 or 8660, from the firmware header */
  int profiled;			/* profile below has been probed */
  rc8650_profile profile;
  unsigned max_mark;		/* highest marker number the chip sends */

  rcdict_options dict;		/* pronunciation rules; profile always set */

  unsigned char *image;		/* decoded firmware, kept for reset */
  size_t image_len;
  unsigned char *image_srec;
  size_t image_srec_len;

  int cd_run;			/* CPU-written D/A samples since the last DMA one */
  int cd_active;		/* code-driven D/A output is being rendered */
  unsigned char cd_level;	/* the D/A's level since cd_t */
  unsigned long long cd_t;	/* f1 time the level was accounted up to */
  unsigned long long cd_end;	/* f1 time the current output sample ends */
  double cd_acc;		/* level x cycles in the current output sample */

  int rs_have;			/* a D/A sample is held in rs_prev */
  unsigned char rs_prev;	/* the last D/A sample */
  long rs_acc;			/* f1 cycles from rs_prev to the next output */
  long ds_fill;			/* f1 cycles of the output sample filled so far */
  double ds_acc;		/* level x cycles in that output sample */

  unsigned lowpass_hz;		/* 0 = bypass; the corner in use */
  unsigned lowpass_req;		/* the corner asked for, before clamping */
  unsigned lowpass_order;	/* 1 or 2 */
  unsigned out_rate;		/* s16 path's rate; 0 = the D/A's own */
  unsigned dac_rate;		/* D/A rate the staircase is held at, at the
				   default sample clock */
  double sc_acc;		/* staircase: level x time in this output sample */
  double sc_fill;		/* staircase: how much of it is filled, 0..1 */
  double sc_level;		/* staircase: the D/A sample being held */
  double sc_left;		/* staircase: how much of its period is left */
  double rs_hist[8];		/* staircase: the chip's last 8 samples, for
				   resampling them to a different D/A rate */
  unsigned rs_per[8];		/* the f1 period of each of those */
  double rs_phase;		/* where the next held sample falls after
				   rs_hist[3], in chip samples */
  double lq[64];		/* staircase: levels waiting to be held */
  double lq_t[64];		/* and for how long, in output samples */
  unsigned lq_head, lq_n;
  unsigned sc_period;		/* f1 period of the last sample taken */
  double b0, b1, b2, a1, a2;	/* biquad coefficients */
  double x1, x2, y1, y2;	/* biquad state */
};

/* The core is full of file-scope state, so one engine per process. */
static rc8650_t *the_engine = NULL;

/* --- the output stage ---------------------------------------------------- */

/* Headroom before the biquad.  The D/A's excursion is not symmetric about
 * midscale (a spoken sentence measures 0..218 against a 128 idle level), so
 * (v - 128) << 8 already touches -32768 at the negative peak; a low-pass with
 * any ringing at all would clip there.  Backing off a little costs a fraction
 * of a dB and leaves room for the overshoot. */
#define OUT_GAIN 0.85

static void
biquad_reset (rc8650_t *e)
{
  int i;

  e->x1 = e->x2 = e->y1 = e->y2 = 0.0;
  e->sc_acc = e->sc_fill = e->sc_level = e->sc_left = 0.0;
  memset (e->rs_hist, 0, sizeof e->rs_hist);
  for (i = 0; i < 8; i++)
    e->rs_per[i] = NOMINAL_PERIOD;
  e->rs_phase = 0.0;
  e->lq_head = e->lq_n = 0;
  e->sc_period = NOMINAL_PERIOD;
}

/* The low-pass at whichever rate the s16 path runs: a second-order
 * Butterworth (RBJ cookbook, Q = 1/sqrt(2)) or a first-order one (bilinear
 * one-pole), both from lowpass_req.  At the D/A's own rate the corner is
 * clamped below its 5008 Hz Nyquist, as it always was; at a higher output rate
 * it may go as far as 45% of that rate. */
static void
biquad_design (rc8650_t *e, unsigned hz)
{
  double rate = e->out_rate ? e->out_rate : RC8650_SAMPLE_RATE;
  unsigned max = e->out_rate ? (unsigned) (0.45 * e->out_rate) : RC8650_MAX_LOWPASS_HZ;
  double w0, cw, sw, alpha, a0;

  e->lowpass_req = hz;
  if (!hz)
    {
      e->lowpass_hz = 0;
      biquad_reset (e);
      return;
    }
  if (hz < 500)
    hz = 500;
  if (hz > max)
    hz = max;

  w0 = 2.0 * 3.14159265358979323846 * hz / rate;
  if (e->lowpass_order == 1)
    {
      double k = tan (w0 / 2.0);
      e->b0 = e->b1 = k / (1.0 + k);
      e->b2 = 0.0;
      e->a1 = (k - 1.0) / (k + 1.0);
      e->a2 = 0.0;
    }
  else
    {
      cw = cos (w0);
      sw = sin (w0);
      alpha = sw / (2.0 * 0.70710678118654752440);

      a0 = 1.0 + alpha;
      e->b0 = ((1.0 - cw) / 2.0) / a0;
      e->b1 = (1.0 - cw) / a0;
      e->b2 = e->b0;
      e->a1 = (-2.0 * cw) / a0;
      e->a2 = (1.0 - alpha) / a0;
    }

  e->lowpass_hz = hz;
  biquad_reset (e);
}

/* A level (D/A units scaled to 16 bits, about zero) through the low-pass. */
static int16_t
filter_sample (rc8650_t *e, double x)
{
  double y;

  if (e->lowpass_hz)
    {
      y = e->b0 * x + e->b1 * e->x1 + e->b2 * e->x2
	- e->a1 * e->y1 - e->a2 * e->y2;
      e->x2 = e->x1;
      e->x1 = x;
      e->y2 = e->y1;
      e->y1 = y;
    }
  else
    y = x;

  if (y > 32767.0)
    y = 32767.0;
  else if (y < -32768.0)
    y = -32768.0;
  return (int16_t) y;
}

/* One raw D/A sample (unsigned, midscale 128) to a signed 16-bit sample. */
static int16_t
out_sample (rc8650_t *e, unsigned char raw)
{
  return filter_sample (e, (raw - 128) * 256.0 * OUT_GAIN);
}

void
rc8650_set_lowpass_hz (rc8650_t *e, unsigned hz)
{
  if (e)
    biquad_design (e, hz);
}

void
rc8650_set_lowpass_order (rc8650_t *e, unsigned order)
{
  if (!e)
    return;
  e->lowpass_order = order == 1 ? 1 : 2;
  biquad_design (e, e->lowpass_req);
}

void
rc8650_set_output_rate (rc8650_t *e, unsigned hz)
{
  if (!e)
    return;
  e->out_rate = hz ? (hz < 8000 ? 8000 : hz > 192000 ? 192000 : hz) : 0;
  biquad_design (e, e->lowpass_req);
}

unsigned
rc8650_get_output_rate (rc8650_t *e)
{
  return e && e->out_rate ? e->out_rate : RC8650_SAMPLE_RATE;
}

void
rc8650_set_dac_rate (rc8650_t *e, unsigned hz)
{
  if (e)
    e->dac_rate = hz ? (hz < 4000 ? 4000 : hz > 20000 ? 20000 : hz)
      : RC8650_SAMPLE_RATE;
}

unsigned
rc8650_get_lowpass_hz (rc8650_t *e)
{
  return e ? e->lowpass_hz : 0;
}

/* --- status messages ----------------------------------------------------- */

void
rc8650_set_status_messages (rc8650_t *e, int on)
{
  if (!e)
    return;
  e->status_msgs = on ? 1 : 0;
  if (!on)
    e->talking = 0;
}

/* --- index markers ------------------------------------------------------- */

void
rc8650_set_index_marks (rc8650_t *e, int on)
{
  if (!e)
    return;
  e->index_marks = on ? 1 : 0;
  if (!on)
    e->mark_head = e->mark_tail = 0;
}

static void
mark_put (rc8650_t *e, unsigned char value)
{
  size_t next = (e->mark_head + 1) % MARK_CAP;
  if (next == e->mark_tail)
    return;			/* full: drop, rather than block the CPU */
  e->mark[e->mark_head].sample_pos = e->samples_out;
  e->mark[e->mark_head].value = value;
  e->mark[e->mark_head].reserved = 0;
  e->mark_head = next;
}

unsigned
rc8650_max_index_mark (rc8650_t *e)
{
  return e ? e->max_mark : RC8650_MAX_INDEX_MARK;
}

unsigned
rc8650_chip (rc8650_t *e)
{
  return e ? e->chip : 0;
}

/* --- the profile ---------------------------------------------------------- */

static int hexbyte (const char *p);

/* Datasheet Table 7 (RC8650) and its RC8660 counterpart, which adds three. */
static const char *const voice_names[] = {
  "Perfect Paul", "Vader", "Big Bob", "Precise Pete", "Ricochet Randy",
  "Biff", "Skip", "Robo Robert", "Goliath", "Alvin", "Gretchen",
};

/* The RC8650's two speed scales interleaved into one ladder, sorted by how
   long one fixed sentence took at each rung (macos/Sources/Shared/
   RC8650Chip.swift, re-measured 2026-08-01).  The power-on rate is (V86, 1). */
static const rc8650_rung ladder_8650[] = {
  {0, 0, 0, 26572}, {0, 1, 0, 24686}, {0, 2, 0, 22036}, {0, 3, 0, 20890},
  {0, 4, 0, 18529}, {0, 5, 0, 17131}, {0x80, 0, 0, 16773}, {0, 6, 0, 16422},
  {0, 7, 0, 15504}, {0x80, 1, 0, 15375}, {0x80, 2, 0, 14695},
  {0x80, 3, 0, 13777}, {0, 8, 0, 13582}, {0x80, 4, 0, 13198},
  {0, 9, 0, 12617}, {0x80, 5, 0, 12233}, {0x80, 6, 0, 9443},
  {0x80, 7, 0, 9199}, {0x80, 8, 0, 8493}, {0x80, 9, 0, 7653},
};

/* The RC8660 on its own speed scale only, nS 0-13, with V86 set as it powers
   up.  Its two scales are not interleaved the way the RC8650's are: clearing
   V86 on the RC8660 does not just slow it down, it switches it into V8600
   compatibility, where the formant setting runs 0-9 instead of 0-99 and 12?
   answers in the RC8650's 23 bytes - flipping it per rung would change the
   voice under the user's feet.  Lengths are of "The quick brown fox." */
static const rc8650_rung ladder_8660[] = {
  {0x80, 0, 0, 25180}, {0x80, 1, 0, 23727}, {0x80, 2, 0, 21219},
  {0x80, 3, 0, 20405}, {0x80, 4, 0, 19003}, {0x80, 5, 0, 17675},
  {0x80, 6, 0, 16359}, {0x80, 7, 0, 15624}, {0x80, 8, 0, 13393},
  {0x80, 9, 0, 13027}, {0x80, 10, 0, 11457}, {0x80, 11, 0, 11293},
  {0x80, 12, 0, 10335}, {0x80, 13, 0, 10042},
};

/* 12? field offsets (Table 19). */
enum
{ Q_FORMANT = 2, Q_PITCH = 3, Q_SPEED = 4, Q_TONE = 6, Q_EXPRESSION = 7,
  Q_ARTICULATION = 11, Q_REVERB = 12, Q_POR = 14, Q_TEXT_DELAY = 20,
  Q_VOICE = 21 };

/* One Interrogate, returning its length.  want is the reply length once
   known, and reading stops there; 0 reads until the chip stops sending.

   The reply is not always want long, though: the RC8660 sends its four extra
   bytes only on its own speed scale, and with V86 clear - emulating the
   V8600 - answers in the RC8650's 23.  So once 23 have arrived the pending
   command is written off, and a missing tail costs SERIAL_GRACE rather than
   THINK_CAP: waiting for bytes that were never coming made one probe take 15
   seconds of chip time. */
static size_t
interrogate (rc8650_t *e, uint8_t *r, size_t cap, size_t want)
{
  size_t n = 0, k;
  rc8650_command (e, "12?");
  while (n < cap && (!want || n < want))
    {
      if (n >= 23)
	e->work = 0;
      k = rc8650_read_serial (e, r + n, (want ? want : cap) - n);
      if (!k)
	break;
      n += k;
    }
  return n;
}

/* Send nX and report whether the Interrogate field reads back n. */
static int
sticks (rc8650_t *e, unsigned n, char letter, int field, size_t len)
{
  char cmd[16];
  uint8_t r[64];

  snprintf (cmd, sizeof cmd, "%u%c", n, letter);
  rc8650_command (e, cmd);
  return interrogate (e, r, sizeof r, len) >= 23 && r[field] == n;
}

/* The highest n for which nX sticks.  Every range here is 0..max with no
   holes, so this is a binary search: a formant change costs the chip about
   29 ms, and walking the RC8660's 0-99 one value at a time was most of a
   2.9-second probe. */
static unsigned
highest (rc8650_t *e, char letter, int field, size_t len, unsigned limit)
{
  unsigned lo = 0, hi = limit;	/* lo sticks; everything above hi does not */

  while (lo < hi)
    {
      unsigned mid = lo + (hi - lo + 1) / 2;
      if (sticks (e, mid, letter, field, len))
	lo = mid;
      else
	hi = mid - 1;
    }
  return lo;
}

static int
probe (rc8650_t *e)
{
  rc8650_profile *p = &e->profile;
  uint8_t r[64];
  size_t len;
  unsigned v, i;
  int por, speed;

  memset (p, 0, sizeof *p);
  p->chip = e->chip;
  p->version = mem_get_qi (0xa0004) | mem_get_qi (0xa0005) << 8;
  p->model = mem_get_qi (0xa0006);
  p->max_index_mark = e->max_mark;

  len = interrogate (e, r, sizeof r, 0);
  if (len < 23)
    return -1;
  p->interrogate_len = len;
  por = r[Q_POR];
  p->por_default = por;
  speed = r[Q_SPEED];

  for (v = 0; v < RC8650_MAX_VOICES; v++)
    {
      char cmd[16];
      snprintf (cmd, sizeof cmd, "%uO", v);
      rc8650_command (e, cmd);
      if (interrogate (e, r, sizeof r, len) < 23 || r[Q_VOICE] != v)
	break;
      p->preset[v].pitch = r[Q_PITCH];
      p->preset[v].articulation = r[Q_ARTICULATION];
      p->preset[v].formant = r[Q_FORMANT];
      p->preset[v].tone = r[Q_TONE];
      p->preset[v].expression = r[Q_EXPRESSION];
      p->preset[v].reverb = r[Q_REVERB];
      p->preset[v].word_delay = r[Q_TEXT_DELAY];
      p->voice_name[v] = v < sizeof voice_names / sizeof *voice_names
	&& p->chip ? voice_names[v] : NULL;
    }
  p->voices = v;
  rc8650_command (e, "0O");
  /* Formant before the speed scales are touched: see ladder_8660. */
  p->formant_max = highest (e, 'F', Q_FORMANT, len, 255);

  /* Only V86 moves.  The other bits stay as the chip has them: on the RC8660
     bit 4 is R50, and with it clear the chip emulates the RC8650, so what was
     measured would be the RC8650's ranges rather than its own. */
  {
    char cmd[16];
    snprintf (cmd, sizeof cmd, "%dG", por | 0x80);
    rc8650_command (e, cmd);
    p->speed_max_v86 = highest (e, 'S', Q_SPEED, len, 63);
    snprintf (cmd, sizeof cmd, "%dG", por & ~0x80);
    rc8650_command (e, cmd);
    /* The V8600 scale answers in 23 bytes on every chip. */
    p->speed_max_v8600 = highest (e, 'S', Q_SPEED, 23, 63);
  }

  /* Back to power-on settings: voice, registers and all. */
  rc8650_command (e, "@");
  interrogate (e, r, sizeof r, len);

  if (p->chip == 8650 && p->speed_max_v86 == 9 && p->speed_max_v8600 == 9)
    {
      p->rungs = sizeof ladder_8650 / sizeof *ladder_8650;
      memcpy (p->rate, ladder_8650, sizeof ladder_8650);
    }
  else if (p->chip == 8660 && p->speed_max_v86 == 13 && (por & 0x80))
    {
      p->rungs = sizeof ladder_8660 / sizeof *ladder_8660;
      memcpy (p->rate, ladder_8660, sizeof ladder_8660);
    }
  if (p->rungs)
    {
      /* The rung the chip powers up on.  Not always the same one: models 2
	 and 8 start on the V8600 scale at 5S, the others on V86 at 1S. */
      for (i = 0; i < p->rungs; i++)
	if (p->rate[i].v86 == (por & 0x80) && p->rate[i].speed == speed)
	  p->rate_default = i;
    }
  else
    {
      /* Not measured: the scale the chip powers up on, slowest first.  Its
	 power-on speed is what 12? reported before probing. */
      unsigned max = (por & 0x80) ? p->speed_max_v86 : p->speed_max_v8600;
      for (i = 0; i <= max && i < RC8650_MAX_RUNGS; i++)
	{
	  p->rate[i].v86 = por & 0x80;
	  p->rate[i].speed = i;
	}
      p->rungs = i;
      p->rate_default = speed < i ? speed : 0;
    }

  /* Probing left commands' bookkeeping behind; nothing is pending now. */
  e->work = e->started = e->heard = e->dma_seen = 0;
  e->thinking = e->since_sample = 0;
  e->pcm_head = e->pcm_tail = 0;
  e->samples_read = e->samples_out;
  e->profiled = 1;
  return 0;
}

int
rc8650_get_profile (rc8650_t *e, rc8650_profile *out)
{
  if (!e || !out || !e->booted)
    return -1;
  if (!e->profiled && probe (e) != 0)
    return -1;
  *out = e->profile;
  return 0;
}

int
rc8650_image_info (const void *srec, size_t len, rc8650_profile *out)
{
  const char *t = srec;
  size_t i = 0;
  int got = 0;
  uint8_t h[8];

  if (!t || !out)
    return -1;
  memset (out, 0, sizeof *out);
  /* The header is the first eight bytes at 0xA0000; take them from whichever
     records cover them. */
  while (i < len && got != 0xff)
    {
      size_t s = i, e;
      int type, count, ab, j;
      unsigned addr = 0;

      while (i < len && t[i] != '\n' && t[i] != '\r')
	i++;
      e = i;
      while (i < len && (t[i] == '\n' || t[i] == '\r'))
	i++;
      if (e - s < 10 || t[s] != 'S' || t[s + 1] < '1' || t[s + 1] > '3')
	continue;
      type = t[s + 1];
      ab = type - '0' + 1;
      count = hexbyte (t + s + 2);
      if (count < 0)
	continue;
      for (j = 0; j < ab; j++)
	addr = (addr << 8) | (unsigned) hexbyte (t + s + 4 + 2 * j);
      for (j = 0; j < count - ab - 1; j++)
	{
	  unsigned a = addr + j;
	  int b;
	  if (a < 0xa0000 || a >= 0xa0008)
	    continue;
	  if (s + 4 + 2 * (ab + j) + 2 > e)
	    break;
	  b = hexbyte (t + s + 4 + 2 * (ab + j));
	  if (b < 0)
	    break;
	  h[a - 0xa0000] = b;
	  got |= 1 << (a - 0xa0000);
	}
    }
  /* fe 0c 04 fc: the jmp.b over the header that every image begins with. */
  if (got != 0xff || h[0] != 0xfe)
    return -1;
  out->version = h[4] | h[5] << 8;
  out->model = h[6];
  out->chip = h[7] == 0x05 ? 8660 : h[7] == 0x04 ? 8650 : 0;
  out->max_index_mark = out->chip == 8660 ? RC8660_MAX_INDEX_MARK
    : RC8650_MAX_INDEX_MARK;
  return 0;
}

size_t
rc8650_read_index_marks (rc8650_t *e, rc8650_index_mark *marks, size_t max)
{
  size_t n = 0;

  if (!e || !marks)
    return 0;
  /* Deliberately does not step the CPU, unlike rc8650_read_serial.  A caller
     polls this between audio chunks; running the chip on here would render
     ahead of the audio the caller is pacing itself against, and with the pump
     flag down (see hook_tx) any marker produced would be filed as reply data
     rather than recognised. */
  while (n < max && e->mark_tail != e->mark_head)
    {
      marks[n++] = e->mark[e->mark_tail];
      e->mark_tail = (e->mark_tail + 1) % MARK_CAP;
    }
  return n;
}

uint64_t
rc8650_samples_read (rc8650_t *e)
{
  return e ? e->samples_read : 0;
}

/* --- ring helpers -------------------------------------------------------- */

#define RING_EMPTY(e, n) ((e)->n##_head == (e)->n##_tail)

/* Returns 1 if the byte was stored, 0 if the ring was full. */
static int
ring_put (unsigned char *buf, size_t cap, size_t *head, size_t tail,
	  unsigned char v)
{
  size_t next = (*head + 1) % cap;
  if (next == tail)
    return 0;			/* full: drop, rather than block the CPU */
  buf[*head] = v;
  *head = next;
  return 1;
}

static size_t
ring_get (const unsigned char *buf, size_t cap, size_t head, size_t *tail,
	  unsigned char *out, size_t max)
{
  size_t n = 0;
  while (n < max && *tail != head)
    {
      out[n++] = buf[*tail];
      *tail = (*tail + 1) % cap;
    }
  return n;
}

/* Queue one byte of input, doubling the ring when it is full.  Returns 1 if
 * stored, 0 only if memory ran out. */
static int
in_put (rc8650_t *e, unsigned char v)
{
  if ((e->in_head + 1) % e->in_cap == e->in_tail)
    {
      size_t cap = e->in_cap * 2, n = 0;
      unsigned char *in = malloc (cap);
      if (!in)
	return 0;
      while (e->in_tail != e->in_head)
	{
	  in[n++] = e->in[e->in_tail];
	  e->in_tail = (e->in_tail + 1) % e->in_cap;
	}
      free (e->in);
      e->in = in;
      e->in_cap = cap;
      e->in_tail = 0;
      e->in_head = n;
    }
  return ring_put (e->in, e->in_cap, &e->in_head, e->in_tail, v);
}

/* --- hooks called from the emulator core --------------------------------- */

static int
hook_rx (unsigned char *b)
{
  rc8650_t *e = the_engine;
  if (!e || RING_EMPTY (e, in))
    return 0;			/* nothing queued: not EOF, just idle */
  *b = e->in[e->in_tail];
  e->in_tail = (e->in_tail + 1) % e->in_cap;
  /* The chip taking input is progress as much as a sample is: it bounds the
     give-up rule in step_and_track by what the chip is doing, not by what the
     host happens to have queued. */
  e->thinking = 0;
  return 1;
}

static void
hook_tx (unsigned char b)
{
  rc8650_t *e = the_engine;
  if (!e)
    return;

  /* Status messages, when the caller has enabled them, are control signalling
     rather than data: they say when output starts and stops, which is what
     ends an utterance here.  Consume them - leaving them in the reply stream
     would put two stray bytes in front of every query.

     Only while pumping audio, though.  A query reply is pulled by
     rc8650_read_serial, and one of its bytes could easily happen to equal 's'
     or 'E'; restricting the interpretation to the audio path means a reply can
     never be mistaken for a status message, and status can never be mistaken
     for a reply. */
  if (e->status_msgs && e->audio_pump)
    switch (b)
      {
      case MSG_STARTED_V86:
      case MSG_STARTED_V8600:
	e->talking = 1;
	return;
      case MSG_STOPPED_V86:
      case MSG_STOPPED_V8600:
	/* TS0 ends the utterance now (see step_and_track), so this no longer
	   clears e->work - it only closes out e->talking.  The byte is still
	   consumed, which is the part that matters here: it would otherwise
	   sit in front of the next query reply. */
	e->talking = 0;
	return;
      case MSG_BUF_EMPTY:
      case MSG_BUF_FULL:
	return;
      default:
	break;
      }

  /* An index marker (Table 20): "the RC8650 transmits the marker number to the
     host via the TXD pin.  Note that this value is a binary number between 0
     and 99, not a literal ASCII number string as was used in the command to
     place the marker."  Nothing else the chip sends unbidden while it is
     speaking falls in that range, so during the audio pump a byte of 0..99 is
     a marker - and it is timestamped here, at the instruction that wrote it to
     U0TB, which is the moment the chip has spoken the text up to it.

     The same two conditions as above keep this from misreading data: a query
     reply is pulled by rc8650_read_serial with the pump flag down, and the
     range test leaves the Table 3 bytes to the switch above.  Markers 66 and
     69 are the exception - 'B' and 'E' are consumed by the switch whichever
     speed scale is in force - and are the caller's to avoid; see
     rc8650_set_index_marks.

     Measured: with a marker in front of each of five short sentences, every
     marker arrived in the silence between the previous sentence's last sample
     and its own first one - up to 137 ms ahead of the word it marks, never
     behind it. */
  if (e->index_marks && e->audio_pump && b <= e->max_mark)
    {
      mark_put (e, b);
      return;
    }

  ring_put (e->ser, SER_CAP, &e->ser_head, e->ser_tail, b);
}

/* One output sample.  Only a stored sample is counted: samples_out is the
   clock index markers are timestamped against and samples_read chases it one
   delivery at a time, so a sample counted here but dropped by a full ring
   would leave every later marker permanently one sample out of reach. */
static void
dac_put (rc8650_t *e, unsigned char v, unsigned period)
{
  size_t at = e->pcm_head;

  if (ring_put (e->pcm, PCM_CAP, &e->pcm_head, e->pcm_tail, v))
    {
      e->pcm_per[at] = period;
      e->samples_out++;
    }
}

static void
dac_out (rc8650_t *e, unsigned char v)
{
  dac_put (e, v, NOMINAL_PERIOD);
}

/* D/A writes the CPU makes itself, rather than the DMA on the sample clock,
   are rendered by time.  The musical tone generator is the one that does
   this: a cycle-counted loop writing pulses a few dozen microseconds wide,
   much narrower than an output sample, so counting writes as samples - right
   for DMA output, where each write lasts exactly one sample-clock period -
   loses both its pitch and its energy.  Here the D/A is a level held between
   writes, and each output sample is that level averaged over NOMINAL_PERIOD
   f1 cycles of the simulator's clock.

   Only once such writes are sustained, though: CD_RUN of them with no DMA
   sample between.  Speech, DTMF and the sinusoidal generator open with a
   couple of CPU writes before the DMA takes over - a 0 at boot, a 128 at the
   start of output - and rendering the gap between those by time put nine
   samples of 0 in front of every first utterance.  Below CD_RUN a write is
   one sample, as it always was. */
#define CD_RUN 16

static void
cd_advance (rc8650_t *e, unsigned long long now)
{
  while (now >= e->cd_end)
    {
      e->cd_acc += e->cd_level * (double) (e->cd_end - e->cd_t);
      dac_out (e, (unsigned char) lround (e->cd_acc / NOMINAL_PERIOD));
      e->cd_acc = 0;
      e->cd_t = e->cd_end;
      e->cd_end += NOMINAL_PERIOD;
    }
  e->cd_acc += e->cd_level * (double) (now - e->cd_t);
  e->cd_t = now;
}

/* Close the output sample in progress, holding the last level to its end. */
static void
cd_flush (rc8650_t *e)
{
  if (!e->cd_active)
    return;
  cd_advance (e, e->cd_end);
  e->cd_active = 0;
}

static void
hook_dac (unsigned char v)
{
  rc8650_t *e = the_engine;
  if (!e)
    return;
  if (!m32c_dma_write && ++e->cd_run < CD_RUN)
    dac_out (e, v);
  else if (!m32c_dma_write)
    {
      if (!e->cd_active)
	{
	  e->cd_active = 1;
	  e->cd_t = m32c_f1_clock;
	  e->cd_end = m32c_f1_clock + NOMINAL_PERIOD;
	  e->cd_acc = 0;
	}
      else
	cd_advance (e, m32c_f1_clock);
      e->cd_level = v;
    }
  if (!m32c_dma_write)
    goto heard;
  e->cd_run = 0;
  cd_flush (e);

  /* Resample to NOMINAL_PERIOD by linear interpolation between this sample
     and the last, each held for the period now programmed.  An output instant
     that lands exactly on a D/A sample gets that sample, so at the nominal
     period - all speech at 5F, and the tone and DTMF generators - this is a
     straight copy.  It also never waits for a sample that has not arrived,
     which would hold the last one of every utterance back.

     When the D/A runs faster than the output - a period below
     NOMINAL_PERIOD, which the RC8660's upper formant settings reach at up to
     1.9 times the output rate - interpolating would alias everything above
     5 kHz back down into the band.  So there each output sample is instead
     the D/A's level averaged over its period, each D/A sample held for the
     period programmed when it was written: the same box the code-driven
     path uses.

     None of that happens while the s16 path renders the staircase: it wants
     the D/A's own samples and how long each is held, because a D/A whose
     clock changes takes its images with it.  Resampling first pinned them
     about 10,017 Hz whatever the formant setting, and cut the RC8660's faster
     ones off at 5 kHz. */
  {
    long p = m32c_rc865x_dac_period ();

    if (p < MIN_PERIOD)
      p = NOMINAL_PERIOD;
    if (e->out_rate)
      {
	dac_put (e, v, (unsigned) p);
	e->rs_have = 0;		/* if it is used again, it starts afresh */
	e->ds_fill = 0;
	e->ds_acc = 0;
      }
    else if (p < NOMINAL_PERIOD && e->rs_have)
      {
	long left = p, take;

	while (left > 0)
	  {
	    take = NOMINAL_PERIOD - e->ds_fill;
	    if (take > left)
	      take = left;
	    e->ds_acc += v * (double) take;
	    e->ds_fill += take;
	    left -= take;
	    if (e->ds_fill == NOMINAL_PERIOD)
	      {
		dac_out (e, (unsigned char) lround (e->ds_acc / NOMINAL_PERIOD));
		e->ds_acc = 0;
		e->ds_fill = 0;
	      }
	  }
	/* Should the period rise again, interpolation resumes at the next
	   sample, as if this one had landed on an output instant. */
	e->rs_acc = NOMINAL_PERIOD;
      }
    else if (e->ds_fill)
      {
	/* Back from averaging: close the output sample in progress with
	   this level, then carry on interpolating from here. */
	e->ds_acc += v * (double) (NOMINAL_PERIOD - e->ds_fill);
	dac_out (e, (unsigned char) lround (e->ds_acc / NOMINAL_PERIOD));
	e->ds_acc = 0;
	e->ds_fill = 0;
	e->rs_acc = NOMINAL_PERIOD;
      }
    else if (!e->rs_have)
      {
	dac_out (e, v);
	e->rs_have = 1;
	e->rs_acc = NOMINAL_PERIOD;
      }
    else
      {
	for (; e->rs_acc <= p; e->rs_acc += NOMINAL_PERIOD)
	  dac_out (e, (unsigned char) lround (e->rs_prev
					      + (v - e->rs_prev)
					      * (double) e->rs_acc / p));
	e->rs_acc -= p;
      }
    e->rs_prev = v;
  }
heard:
  e->since_sample = 0;
  /* Audio is flowing, so this work item is alive whatever the pins say - that
     keeps THINK_CAP from expiring mid-utterance if TS is ever unavailable. */
  if (e->heard < HEARD_ENOUGH)
    e->heard++;
  e->thinking = 0;
}

/* --- S-record loading ---------------------------------------------------- */

static int
hexval (int c)
{
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

static int
hexbyte (const char *p)
{
  int hi = hexval (p[0]), lo = hexval (p[1]);
  return (hi < 0 || lo < 0) ? -1 : (hi << 4) | lo;
}

/* Parse S1/S2/S3 records straight into simulator memory.  Returns 0 on
 * success, -1 on a malformed image. */
static int
load_srec (const char *text, size_t len)
{
  size_t i = 0;
  int loaded = 0;

  while (i < len)
    {
      size_t start = i, end;
      int type, count, addr_bytes, j, b;
      unsigned int addr = 0;
      unsigned char data[256];
      int ndata;

      while (end = i, i < len && text[i] != '\n' && text[i] != '\r')
	i++;
      while (i < len && (text[i] == '\n' || text[i] == '\r'))
	i++;
      end = i;
      while (end > start
	     && (text[end - 1] == '\n' || text[end - 1] == '\r'))
	end--;
      if (end - start < 4 || text[start] != 'S')
	continue;

      type = text[start + 1];
      if (type < '1' || type > '3')
	continue;		/* S0 header, S7/8/9 start address: skip */
      addr_bytes = type - '0' + 1;

      count = hexbyte (text + start + 2);
      if (count < 0)
	return -1;

      for (j = 0; j < addr_bytes; j++)
	{
	  b = hexbyte (text + start + 4 + 2 * j);
	  if (b < 0)
	    return -1;
	  addr = (addr << 8) | (unsigned) b;
	}

      ndata = count - addr_bytes - 1;	/* minus address, minus checksum */
      if (ndata < 0 || (size_t) ndata > sizeof data)
	return -1;
      if (start + 4 + 2 * (size_t) (addr_bytes + ndata) > end)
	return -1;

      for (j = 0; j < ndata; j++)
	{
	  b = hexbyte (text + start + 4 + 2 * (addr_bytes + j));
	  if (b < 0)
	    return -1;
	  data[j] = (unsigned char) b;
	}

      if (ndata)
	{
	  mem_put_blk ((int) addr, data, ndata);
	  loaded = 1;
	}
    }
  return loaded ? 0 : -1;
}

static void step (rc8650_t *e);

/* --- chip state ---------------------------------------------------------- */

/* DMA0 enable (DM0CON bit 3) is the firmware's own "playback in progress"
 * signal: it programs the channel when an utterance starts and disables it
 * when the sample ring has drained. */
static int
dma_active (void)
{
  return (mem_get_qi (0x2c) & 0x08) != 0;
}

/* TS0, the chip's own talk-status output.  The datasheet describes the pin as
 * "TALK STATUS: Indicates whether a voice channel is active", and says of the
 * tone generator's Play command that "the TS0 pin and TS flag are asserted at
 * this time, enabling the host to synchronize to the playing of the tone data.
 * TS becomes inactive after all of the data has been played."  Synchronising
 * to output is what the pin is for.
 *
 * On this firmware it is P9 bit 2.  RC Systems document the module pin, not
 * which M16C port drives it, so that mapping is established here rather than
 * quoted: the TS Pin Control command (nK, Table 16) drives this bit and only
 * this bit exactly as documented - 1K idles it low and raises it while
 * speaking, 3K forces it high, 2K forces it low, and 0K inverts the automatic
 * behaviour.  It is an output (PD9 bit 2 is set by the firmware at boot).
 *
 * Measured against the sample stream it is exact: high from the first sample
 * of an utterance through the last, with no dropouts in between, across
 * speech, the sinusoidal generator and the DTMF dialer. */
#define P9_ADDR 0x3f1
#define P9_TS   0x04

static int
talk_status (void)
{
  return (mem_get_qi (P9_ADDR) & P9_TS) != 0;
}

/* CTS# is P6_0 (0x03EC), driven low when the chip can accept data.  Waiting
 * for it is a precise "boot finished" signal, far better than a fixed delay. */
static int
chip_ready (void)
{
  return m32c_p6_driven && (mem_get_qi (0x3ec) & 0x01) == 0;
}

/* --- boot ---------------------------------------------------------------- */

static void
set_err (char **err, const char *msg)
{
  if (err)
    {
      *err = malloc (strlen (msg) + 1);
      if (*err)
	strcpy (*err, msg);
    }
}

static int
boot (rc8650_t *e, char **err)
{
  unsigned int reset;
  int i;

  m32c_set_cpu (CPU_M16C);	/* the -m m16c mode of the standalone sim */

  /* What the firmware wrote to its flash survives the reset, as it does on
   * the chip: save it before memory is wiped, put it back over the image. */
  if (e->booted && m32c_extflash_dirty)
    {
      if (!e->nv)
	e->nv = malloc (0x80000);
      if (e->nv)
	{
	  for (i = 0; i < 64; i++)
	    if (m32c_extflash_dirty & (1ULL << i))
	      mem_get_blk (0x80000 + i * 0x2000, e->nv + i * 0x2000, 0x2000);
	  e->nv_mask |= m32c_extflash_dirty;
	}
    }
  m32c_extflash_dirty = 0;

  /* A cold boot, every time.  Memory, registers and the peripheral models all
   * outlive a reload of the image, and the firmware relies on power-on state:
   * left as the last session had them, the first utterance after
   * rc8650_reset lost its opening 558 samples. */
  init_mem ();
  init_regs ();
  {
    /* The analog inputs are the caller's, not the chip's: keep them. */
    unsigned char in[sizeof m32c_rc865x_adc_in];
    memcpy (in, m32c_rc865x_adc_in, sizeof in);
    m32c_rc865x_reset ();
    memcpy (m32c_rc865x_adc_in, in, sizeof in);
  }

  /* The board configuration established in notes.md: bare-metal memory (no
   * newlib syscall traps), the RC865x peripheral set, port 8 bit 4 tied high
   * for the companion-chip handshake, and SUSP0# (P7.7) tied high as the
   * datasheet asks of an unused one - low, it means "suspend audio output". */
  m32c_baremetal = 1;
  m32c_rc865x = 1;
  m32c_p8_or = 0x10;
  m32c_p7_or = 0x80;
  trace = verbose = enable_counting = 0;

  m32c_extflash_armed = 0;
  if (load_srec ((const char *) e->image_srec, e->image_srec_len) != 0)
    {
      set_err (err, "firmware image contains no usable S-records");
      return -1;
    }
  for (i = 0; i < 64; i++)
    if (e->nv_mask & (1ULL << i))
      mem_put_blk (0x80000 + i * 0x2000, e->nv + i * 0x2000, 0x2000);
  m32c_extflash_dirty = e->nv_mask;
  m32c_extflash_armed = 1;	/* flash writes are command cycles from now on */

  /* Start where the reset vector points, exactly as the S-record path in the
   * standalone simulator does. */
  reset = mem_get_psi (0xffffc) & 0xfffff;
  if (reset == 0 || reset == 0xfffff)
    {
      set_err (err, "firmware image has no reset vector at 0xFFFFC");
      return -1;
    }
  put_reg (pc, reset);
  e->booted = 1;
  e->profiled = 0;

  /* Dispatch handler 5 - the firmware's input-buffer occupancy - for the idle
   * rule; see IDLE_WINDOW. */
  {
    static const unsigned char h5[] = { 0x73, 0xa0, 0x08, 0x5a, 0x47, 0x6a,
      0x04, 0x73, 0xa0, 0x0a, 0xa9, 0xa0, 0x0e, 0x75, 0x50, 0xf3 };
    unsigned long a;
    size_t k;
    e->h5_pc = 0;
    e->in_sb = 0;
    for (a = 0xa0000; a < 0xfc000 && !e->h5_pc; a++)
      {
	for (k = 0; k < sizeof h5 && mem_get_qi (a + k) == h5[k]; k++)
	  ;
	if (k == sizeof h5)
	  e->h5_pc = a;
      }
  }

  /* Firmware header byte 7 is the family (notes.md section 3), and the
   * families differ in more than the name: the RC8660 numbers its index
   * markers to 255. */
  switch (mem_get_qi (0xa0007))
    {
    case 0x05:
      e->chip = 8660;
      e->max_mark = RC8660_MAX_INDEX_MARK;
      break;
    case 0x04:
      e->chip = 8650;
      e->max_mark = RC8650_MAX_INDEX_MARK;
      break;
    default:
      e->chip = 0;
      e->max_mark = RC8650_MAX_INDEX_MARK;
      break;
    }
  e->since_sample = 0;
  e->thinking = 0;
  e->work = e->started = e->talking = e->heard = e->dma_seen = 0;
  e->mark_head = e->mark_tail = 0;
  e->samples_out = e->samples_read = 0;
  e->rs_have = e->cd_active = e->cd_run = 0;
  e->ds_fill = 0;
  e->ds_acc = 0;

  /* Run the BIOS and firmware init through to the point where the chip
   * asserts CTS#, so callers get a device that is ready to be spoken to. */
  {
    unsigned long budget = BOOT_CAP;
    while (budget-- && !chip_ready ())
      step (e);
    if (!chip_ready ())
      {
	set_err (err, "firmware did not finish booting (CTS# never asserted)");
	e->booted = 0;
	return -1;
      }
  }
  return 0;
}

/* --- lifecycle ----------------------------------------------------------- */

rc8650_t *
rc8650_new_from_memory (const void *srec, size_t len, char **err)
{
  rc8650_t *e;

  if (the_engine)
    {
      set_err (err, "librc8650 supports one engine per process "
	       "(the emulator core keeps global state)");
      return NULL;
    }
  if (!srec || !len)
    {
      set_err (err, "no firmware image supplied");
      return NULL;
    }

  e = calloc (1, sizeof *e);
  if (!e)
    {
      set_err (err, "out of memory");
      return NULL;
    }
  e->image_srec = malloc (len);
  if (!e->image_srec)
    {
      free (e);
      set_err (err, "out of memory");
      return NULL;
    }
  memcpy (e->image_srec, srec, len);
  e->image_srec_len = len;
  e->in = malloc (IN_CAP);
  if (!e->in)
    {
      free (e->image_srec);
      free (e);
      set_err (err, "out of memory");
      return NULL;
    }
  e->in_cap = IN_CAP;
  e->lowpass_order = 2;
  e->dac_rate = RC8650_SAMPLE_RATE;
  biquad_design (e, RC8650_DEFAULT_LOWPASS_HZ);
  rcdict_options_init (&e->dict, &rcdict_rc8650);

  the_engine = e;
  rc865x_hook_rx = hook_rx;
  rc865x_hook_tx = hook_tx;
  rc865x_hook_dac = hook_dac;

  if (boot (e, err) != 0)
    {
      rc8650_free (e);
      return NULL;
    }
  return e;
}

rc8650_t *
rc8650_new (const char *srec_path, char **err)
{
  FILE *f;
  long size;
  char *buf;
  rc8650_t *e;
  size_t got;

  if (!srec_path)
    {
      set_err (err, "no firmware path supplied");
      return NULL;
    }
  f = fopen (srec_path, "rb");
  if (!f)
    {
      char msg[512];
      snprintf (msg, sizeof msg, "cannot open firmware '%s'", srec_path);
      set_err (err, msg);
      return NULL;
    }
  if (fseek (f, 0, SEEK_END) != 0 || (size = ftell (f)) <= 0)
    {
      fclose (f);
      set_err (err, "cannot determine firmware size");
      return NULL;
    }
  rewind (f);
  buf = malloc ((size_t) size);
  if (!buf)
    {
      fclose (f);
      set_err (err, "out of memory");
      return NULL;
    }
  got = fread (buf, 1, (size_t) size, f);
  fclose (f);

  e = rc8650_new_from_memory (buf, got, err);
  free (buf);
  return e;
}

void
rc8650_free (rc8650_t *e)
{
  if (!e)
    return;
  if (the_engine == e)
    {
      rc865x_hook_rx = NULL;
      rc865x_hook_tx = NULL;
      rc865x_hook_dac = NULL;
      the_engine = NULL;
    }
  free (e->in);
  free (e->image_srec);
  free (e->image);
  free (e->nv);
  free (e);
}

void
rc8650_reset (rc8650_t *e)
{
  if (!e)
    return;
  e->in_head = e->in_tail = 0;
  e->ser_head = e->ser_tail = 0;
  e->pcm_head = e->pcm_tail = 0;
  biquad_reset (e);
  boot (e, NULL);
}

/* --- input --------------------------------------------------------------- */

void
rc8650_write (rc8650_t *e, const void *data, size_t len)
{
  const unsigned char *p = data;
  size_t i;
  if (!e || !p)
    return;
  for (i = 0; i < len; i++)
    if (!in_put (e, p[i]))
      break;			/* out of memory: nothing better to do */
  e->work = 1;
  e->started = e->heard = e->dma_seen = 0;
  e->thinking = 0;
  e->idle_runs = 0;
}

/* --- pronunciation dictionary ---------------------------------------------
 *
 * The rules live in rcdict/, which knows nothing about this library; all that
 * happens here is that rc8650_say runs its text through them.  See rcdict.h
 * for the file format, and dict-lab/RESULTS.md for why the substitutions are
 * shaped the way they are.
 */

void
rc8650_set_dictionary (rc8650_t *e, const rcdict *d, int inline_phonemes)
{
  if (!e)
    return;
  e->dict.dict = d;		/* borrowed: the caller keeps ownership */
  e->dict.inline_phonemes = inline_phonemes ? 1 : 0;
}

size_t
rc8650_expand (rc8650_t *e, const char *in, size_t inlen,
	       char *out, size_t outcap)
{
  if (!e || !in)
    return 0;
  return rcdict_expand (&e->dict, in, inlen, out, outcap, NULL, NULL);
}

void
rc8650_say (rc8650_t *e, const char *text)
{
  size_t len, need;
  char stackbuf[1024], *buf = NULL;

  if (!e || !text)
    return;
  len = strlen (text);

  /* No dictionary and no escape means nothing to do, which is the common
     case and stays allocation-free. */
  if (!e->dict.dict && !e->dict.inline_phonemes)
    {
      rc8650_write (e, text, len);
      rc8650_write (e, "\r", 1);	/* nothing is spoken until CR or NUL */
      return;
    }

  need = rcdict_expand (&e->dict, text, len, NULL, 0, NULL, NULL);
  buf = (need < sizeof stackbuf) ? stackbuf : malloc (need + 1);
  if (!buf)
    {				/* speak it unexpanded rather than not at all */
      rc8650_write (e, text, len);
      rc8650_write (e, "\r", 1);
      return;
    }
  rcdict_expand (&e->dict, text, len, buf, need + 1, NULL, NULL);
  rc8650_write (e, buf, need);
  rc8650_write (e, "\r", 1);
  if (buf != stackbuf)
    free (buf);
}

void
rc8650_command (rc8650_t *e, const char *cmd)
{
  unsigned char lead = RC8650_CTRL_A;
  if (!e || !cmd)
    return;
  rc8650_write (e, &lead, 1);
  rc8650_write (e, cmd, strlen (cmd));
  rc8650_write (e, "\r", 1);
}

static size_t pcm_available (rc8650_t *e);

/* Hand the chip a CTRL+X and run it until it has taken effect. */
static void
deliver_stop (rc8650_t *e)
{
  unsigned char ctrl_x = 0x18;
  unsigned long budget;

  /* Drop what the host queued but the chip has not collected yet, then hand
     over the chip's own Stop. */
  e->in_head = e->in_tail = 0;
  in_put (e, ctrl_x);

  /* Deliver it, here and now.  Queuing the byte is not enough: the CPU only
     advances inside a read, and a caller that cancels goes on to write the
     NEXT utterance before it reads anything.  The stop would then still be
     sitting in the queue in front of that text, and two separate things go
     wrong when the pump finally runs.

     The chip is still playing the old utterance, so the new text is written
     while the DMA is up; end-of-utterance detection latches onto that and then
     ends the "utterance" the moment the stop takes effect - before the new
     text has produced a sample.  And with status messages on, the stop the
     chip reports for the cancelled utterance is the first one the new
     utterance sees, which ends it just as dead.  Either way the text is gone,
     and it surfaces glued to the front of whatever is spoken next.

     So run the CPU until the chip has taken the byte and gone quiet.  It costs
     a few thousand instructions and it makes cancel mean what it says. */
  if (e->booted)
    {
      budget = STOP_CAP;
      while (budget-- && (!RING_EMPTY (e, in) || dma_active ()))
	step (e);
      /* Let the stop message out, so it cannot be mistaken for the end of the
         next utterance.  hook_tx swallows it: audio_pump is what marks these
         bytes as status rather than reply data. */
      if (e->status_msgs)
	{
	  budget = SERIAL_GRACE;
	  e->audio_pump = 1;
	  while (budget-- && e->talking)
	    step (e);
	  e->audio_pump = 0;
	}
    }

  e->work = e->started = e->talking = e->heard = e->dma_seen = 0;
  e->since_sample = e->thinking = 0;
  e->idle_runs = 0;
  /* The audio being dropped here was counted as produced, and the markers
     pointing into it are now meaningless.  Drop them and close the gap, so
     samples_read stays a position in the same stream that later markers are
     timestamped against instead of trailing it forever by whatever a cancel
     happened to throw away. */
  e->mark_head = e->mark_tail = 0;
  e->samples_read = e->samples_out;
  e->pcm_head = e->pcm_tail = 0;
  e->rs_have = e->cd_active = e->cd_run = 0;
  e->ds_fill = 0;
  e->ds_acc = 0;
  /* Whatever the filter was ringing on has just been dropped; carrying its
     state into the next utterance would start it with a click. */
  biquad_reset (e);
}

void
rc8650_stop (rc8650_t *e)
{
  int interrupted;
  unsigned long budget;
  uint64_t start;

  if (!e)
    return;
  interrupted = e->work || !RING_EMPTY (e, in) || pcm_available (e) > 0;
  deliver_stop (e);
  if (!interrupted || !e->booted)
    return;

  /* A Stop leaves the text translator mid-sentence.  Its output for the next
     utterance then lacks the sentence-initial pitch reset and phrase markers
     ("p2 / /" in the stream at 0x10BC), and that utterance is spoken with
     different prosody: "Hello there." after a cancel came back 500 samples
     longer and different throughout, at all twelve interrupt points tried.
     Whether the board does the same is not known, but a cancel that colours
     the next thing said is not what a caller means by one.

     What is left behind is the cut-off sentence's text, still in the
     translator's window at 0x08FB (upper-cased, up to its period), and the
     translator's place in it; after a sentence that ran to the end that window
     is empty.  A full stop is what clears it.  So give the chip one, let it
     run into the silent sentence-final pause that follows, and stop again.

     How far into the pause is measured, not derived: the translator finishes
     with the period somewhere in its first 64 samples, depending on where the
     sentence was cut (2 samples fixed four interrupt points of twelve, 32 fixed
     ten, 64 all twelve).  CANCEL_PAUSE is four times that.  Twelve of twelve
     follow-on utterances then match a clean one byte for byte, for about
     10 ms of host time.  TS is no use as the signal: it rises before the
     pause, when the period has not been dealt with yet. */
  in_put (e, '.');
  in_put (e, '\r');
  start = e->samples_out;
  e->audio_pump = 1;		/* its start message is status, not a reply */
  budget = THINK_CAP;
  while (budget-- && e->samples_out - start < CANCEL_PAUSE)
    step (e);
  e->audio_pump = 0;
  deliver_stop (e);
}

/* --- the pump ------------------------------------------------------------ */

/* Advance the CPU one instruction, keeping the peripherals in step.  This is
 * the body of the standalone simulator's main loop, minus the tracing. */
static void
step (rc8650_t *e)
{
  decode_opcode ();
  update_timer_b2 ();
  e->since_sample++;
  e->thinking++;
}

/* The firmware's input-buffer pointers - read, alternate read, write - for
 * the idle rule; see IDLE_WINDOW.  Plain RAM, so reading has no effect. */
static void
input_pointers (rc8650_t *e, unsigned out[3])
{
  out[0] = mem_get_hi (e->in_sb + 0x08);
  out[1] = mem_get_hi (e->in_sb + 0x0a);
  out[2] = mem_get_hi (e->in_sb + 0x0e);
}

/* Advance one instruction and re-evaluate whether the chip still owes us
 * anything.  Work finishes either when playback has run and then stopped, or
 * when the chip swallowed the input without ever starting to speak (a query
 * command, or text that produced nothing). */
static void
step_and_track (rc8650_t *e)
{
  step (e);

  /* TS0 decides this now.  It is what the chip itself uses to tell a host when
     output starts and stops, it needs no caller opt-in, and unlike the Table 3
     status messages it also covers the tone, DTMF and recorded-audio paths,
     which report no status at all.  It is also the only signal that gets the
     opening burst right: the chip emits a couple of samples and then spends up
     to 149k instructions on letter-to-sound before real speech begins, and TS
     stays low across that, where a quiet timeout cannot tell it from the end.

     The previous STM/Table 3 path is kept below, disabled.  hook_tx still
     consumes the status bytes when the caller has enabled them - that is not
     end-of-utterance logic, it is keeping two stray bytes out of the reply
     stream - it just no longer drives e->work.

  if (e->status_msgs)
    {
      if (dma_active ())
	{
	  e->started = 1;
	  e->thinking = 0;
	}
      else if (!e->talking && e->thinking > THINK_CAP)
	e->work = 0;
      return;
    }
  */

  if (talk_status ())
    {
      /* TS has just risen.  Whatever since_sample counted up to this moment
         was the chip *thinking*, not its output stalling, so it must not be
         carried into the quiet rule below - which is about output that has
         stopped coming.

         This is what used to lose an utterance outright.  The chip emits a
         couple of hundred samples with TS still low, spends up to 149k
         instructions on letter-to-sound, and only then raises TS.  When that
         think took longer than QUIET_INSNS - measured at 109,623 instructions
         the first time a given command set is parsed - since_sample was
         already over the threshold on the very first step with TS high, so the
         rule below fired immediately and ended the utterance at the exact
         moment the chip announced it was about to speak.  The caller got the
         233-sample opening burst and nothing else, and the text still sitting
         in the input ring surfaced glued to the front of whatever was spoken
         next.

         Reproducible from a cold boot, and worst wherever the parse is
         slowest: the first utterance after boot, the first one carrying a
         command the chip has not been given before, and the one after a Stop. */
      if (!e->started)
	e->since_sample = 0;
      e->started = 1;
      /* Only once audio has actually been produced does TS being asserted mean
         "still talking".  Before that it is just a pin that happens to be
         high, and treating it as liveness would let anything holding it there
         - the Forced High mode of the nK command, say - stall the pump
         indefinitely.  Leaving THINK_CAP running until the first sample keeps
         that case bounded. */
      if (e->heard >= HEARD_ENOUGH)
	{
	  e->thinking = 0;
	  /* Stuck asserted with nothing coming out: a forced-high pin never
	     falls at all.  This costs nothing during real output, where the D/A
	     is written on every sample-clock tick without exception. */
	  if (e->since_sample > QUIET_INSNS)
	    e->work = 0;
	  return;
	}
    }
  else if (e->started && e->heard >= HEARD_ENOUGH)
    {
      /* Asserted, then released: the utterance is over, exactly.

         Only once a sample has come out, though.  TS belongs to the chip, not
         to the current call, and it can still be high from the utterance
         before: a caller that cancels part-way and immediately writes the next
         one - which is what a screen reader does all day - can start that
         utterance with the pin still asserted.  Without this guard the pump
         took that stale high as "this utterance has started", the fall that
         followed as "and now it has finished", and returned zero samples for
         text the chip went on to speak into the next read.

         e->heard is exactly the right test because rc8650_write clears it, so
         it means "a sample has been produced since the caller last wrote". */
      e->work = 0;
      return;
    }

  /* The chip is idle: see IDLE_WINDOW. */
  {
    unsigned p = get_reg (pc);
    unsigned h = (p ^ (p >> 10)) & 1023;
    if (!(e->pcset[h >> 3] & (1 << (h & 7))))
      {
	e->pcset[h >> 3] |= 1 << (h & 7);
	e->pc_distinct++;
      }
    if (!e->in_sb && e->h5_pc && (p & 0xfffff) == e->h5_pc)
      {
	e->in_sb = get_reg (sb);
	input_pointers (e, e->in_ptr);
	e->ptr_moved = 1;	/* this window started before we could look */
      }
    if (e->in_sb && (e->pc_steps & 255) == 255)
      {
	unsigned now[3];
	input_pointers (e, now);
	if (memcmp (now, e->in_ptr, sizeof now))
	  e->ptr_moved = 1;
      }
    if (++e->pc_steps >= IDLE_WINDOW)
      {
	unsigned now[3];
	int looping = e->pc_distinct <= IDLE_PCS;
	if (e->in_sb)
	  {
	    input_pointers (e, now);
	    if (memcmp (now, e->in_ptr, sizeof now))
	      e->ptr_moved = 1;
	    /* Handler 5's own sum: write minus whichever read pointer bit 2
	       of 0x47[sb] selects. */
	    if (now[2] == ((mem_get_qi (e->in_sb + 0x47) & 4) ? now[1] : now[0]))
	      looping = 1;
	    else if (!e->ptr_moved
		     && !memcmp (e->pcset, e->pcset_prev, sizeof e->pcset))
	      looping = 1;
	    memcpy (e->in_ptr, now, sizeof now);
	    e->ptr_moved = 0;
	  }
	if (looping && e->thinking >= IDLE_WINDOW
	    && e->since_sample >= IDLE_WINDOW && RING_EMPTY (e, in)
	    && !talk_status () && !dma_active ())
	  {
	    if (++e->idle_runs >= IDLE_RUNS)
	      e->work = 0;
	  }
	else
	  e->idle_runs = 0;
	memcpy (e->pcset_prev, e->pcset, sizeof e->pcset);
	memset (e->pcset, 0, sizeof e->pcset);
	e->pc_distinct = 0;
	e->pc_steps = 0;
      }
  }

  /* Nothing out and nothing taken in for THINK_CAP: the chip has finished
     with this work, or will not finish it.  This must not wait for the input
     queue to drain.  After the musical tone generator's Quit frame the chip
     holds CTS# high until it has played the buffer, and while SUSP0# was left
     low the emulation never played it: bytes stayed queued, TS stayed high,
     fewer than HEARD_ENOUGH samples arrived, and with the queue as a condition
     every rule here was blocked - rc8650_read never returned.
     hook_rx counts a byte taken as progress, so a chip that is reading its
     input is never given up on. */
  if (e->thinking > THINK_CAP)
    e->work = 0;
}

static size_t
pcm_available (rc8650_t *e)
{
  return (e->pcm_head + PCM_CAP - e->pcm_tail) % PCM_CAP;
}

/* Run the CPU until max_samples are waiting, or the chip stops producing.
   The body of both reads. */
static void
pump (rc8650_t *e, size_t max_samples)
{
  /* Run until we can satisfy the request, or the chip finishes.
   *
   * The early break is what keeps the tail of an utterance playable.  Ending
   * an utterance can only be *concluded*, never observed: it takes QUIET_INSNS
   * of silence to tell "finished" from "pausing between phrases", and the last
   * chunk is by definition a short one.  Without the break, the audio already
   * sitting in the ring stays there for the whole of that quiet period -
   * measured at 210 ms against 25 ms for every other chunk of the same
   * utterance - and a caller streaming to an audio device runs dry and plays a
   * gap just before the final few samples.
   *
   * DMA0 going inactive is the firmware's own signal that its sample ring has
   * drained, so at that moment everything it has produced is already in ours:
   * returning it costs nothing and waiting cannot add to it.  The caller gets
   * a short read, which the contract has always permitted, and the quiet
   * period is then waited out on the *next* call - by which time the audio is
   * playing rather than queued behind it. */
  e->audio_pump = 1;		/* tx bytes are status messages, not replies */
  while (pcm_available (e) < max_samples && e->work)
    {
      step_and_track (e);
      if (dma_active ())
	e->dma_seen = 1;
      /* Only once DMA has run: the musical tone generator writes the D/A
	 from code and never starts it, so for that "DMA idle" says nothing,
	 and taking it as the end would hand back one sample per read.  TS
	 falling ends that output exactly. */
      else if (e->started && e->dma_seen && pcm_available (e) > 0)
	break;
    }
  e->audio_pump = 0;
  if (!e->work)
    cd_flush (e);
}

size_t
rc8650_read (rc8650_t *e, uint8_t *pcm, size_t max_samples, int *done)
{
  size_t n;

  if (done)
    *done = 0;
  if (!e || !pcm || !max_samples || !e->booted)
    {
      if (done)
	*done = 1;
      return 0;
    }

  pump (e, max_samples);
  n = ring_get (e->pcm, PCM_CAP, e->pcm_head, &e->pcm_tail, pcm,
		max_samples);
  e->samples_read += n;

  if (done && n == 0 && !e->work)
    *done = 1;
  return n;
}

/* Queue a level to be held for one D/A period, in output samples.  dac_rate is
   the rate at the default sample clock; period says where the firmware has
   that clock now, and the D/A's rate moves with it. */
static void
stair_queue (rc8650_t *e, double level, unsigned period)
{
  unsigned at;

  if (e->lq_n >= 64)
    return;
  at = (e->lq_head + e->lq_n++) % 64;
  e->lq[at] = level;
  e->lq_t[at] = (double) e->out_rate / e->dac_rate
    * ((double) period / NOMINAL_PERIOD);
}

/* One chip sample in, the levels the D/A holds out: the sample itself
   when the D/A runs at the chip's rate, otherwise the chip's stream
   resampled to the D/A's (Lanczos, a = 4), so a D/A clocked differently
   moves the images and nothing else - pitch, formants and timing stay
   where the chip put them.  Latency is four chip samples. */
static void
stair_push (rc8650_t *e, double level, unsigned period)
{
  double step;
  int j;

  e->sc_period = period;
  if (e->dac_rate == RC8650_SAMPLE_RATE)
    {
      stair_queue (e, level, period);
      return;
    }
  memmove (e->rs_hist, e->rs_hist + 1, 7 * sizeof e->rs_hist[0]);
  memmove (e->rs_per, e->rs_per + 1, 7 * sizeof e->rs_per[0]);
  e->rs_hist[7] = level;
  e->rs_per[7] = period;
  step = (double) RC8650_SAMPLE_RATE / e->dac_rate;
  while (e->rs_phase < 1.0)
    {
      double sum = 0.0, wsum = 0.0;
      for (j = -3; j <= 4; j++)
	{
	  double x = e->rs_phase - j, w;
	  if (fabs (x) < 1e-9)
	    w = 1.0;
	  else
	    w = 4.0 * sin (M_PI * x) * sin (M_PI * x / 4.0) / (M_PI * M_PI * x * x);
	  sum += w * e->rs_hist[3 + j];
	  wsum += w;
	}
      /* This level falls in the span rs_hist[3] was held for. */
      stair_queue (e, sum / wsum, e->rs_per[3]);
      e->rs_phase += step;
    }
  e->rs_phase -= 1.0;
}

/* Spend the held levels on output samples, each one the level averaged over
   its own span, until they run out or the buffer is full.  Returns the new
   fill of pcm. */
static size_t
stair_hold (rc8650_t *e, int16_t *pcm, size_t total, size_t max)
{
  double take;

  while (total < max)
    {
      if (e->sc_left <= 0.0)
	{
	  if (!e->lq_n)
	    break;
	  e->sc_level = e->lq[e->lq_head];
	  e->sc_left = e->lq_t[e->lq_head];
	  e->lq_head = (e->lq_head + 1) % 64;
	  e->lq_n--;
	}
      take = 1.0 - e->sc_fill;
      if (take > e->sc_left)
	take = e->sc_left;
      e->sc_acc += e->sc_level * take;
      e->sc_fill += take;
      e->sc_left -= take;
      if (e->sc_left < 1e-9)
	e->sc_left = 0.0;
      if (e->sc_fill >= 1.0 - 1e-9)
	{
	  pcm[total++] = filter_sample (e, e->sc_acc);
	  e->sc_acc = 0.0;
	  e->sc_fill = 0.0;
	}
    }
  return total;
}

size_t
rc8650_read_s16 (rc8650_t *e, int16_t *pcm, size_t max_samples, int *done)
{
  uint8_t tmp[1024];
  size_t total = 0;
  int d = 0;

  if (e && pcm && max_samples && e->booted && e->out_rate)
    {
      /* The D/A as it really is: a staircase, each level held for one D/A
	 period (out_rate / dac_rate output samples at the default sample
	 clock, rarely a whole number; longer or shorter as the formant
	 setting and real-time playback move that clock), and every output sample the level averaged over its own span - so the
	 images either side of each multiple of the D/A rate come out at the
	 strength the sample-and-hold gives them, under the low-pass, instead
	 of being removed by whatever resamples the 10 kHz stream later.

	 As many chip samples are asked for as should fit if the clock stays
	 where the last one left it.  Should it slow down partway, those that
	 do not fit stay in the ring; the levels the last one taken makes that
	 the buffer cannot take wait in lq, and a level a buffer shorter than a
	 D/A period cannot take whole is held over in sc_level/sc_left.  The
	 short-read rule below still holds. */
      double per = (double) e->out_rate / e->dac_rate;
      double per_in = (double) e->out_rate / RC8650_SAMPLE_RATE;

      while (total < max_samples)
	{
	  size_t want, n, i;

	  /* Finish what is held over first. */
	  total = stair_hold (e, pcm, total, max_samples);
	  if (total >= max_samples)
	    break;

	  /* As many chip samples as should fit, at least one. */
	  {
	    double clock = (double) e->sc_period / NOMINAL_PERIOD;
	    double room = (double) (max_samples - total) - per * clock - 2.0;
	    want = room > per_in * clock ? (size_t) (room / (per_in * clock)) : 1;
	  }
	  if (want > sizeof tmp)
	    want = sizeof tmp;
	  pump (e, want);
	  n = pcm_available (e);
	  if (n > want)
	    n = want;
	  d = n == 0 && !e->work;
	  for (i = 0; i < n && total < max_samples; i++)
	    {
	      unsigned char v = e->pcm[e->pcm_tail];
	      unsigned period = e->pcm_per[e->pcm_tail];

	      e->pcm_tail = (e->pcm_tail + 1) % PCM_CAP;
	      e->samples_read++;
	      stair_push (e, (v - 128) * 256.0 * OUT_GAIN, period);
	      total = stair_hold (e, pcm, total, max_samples);
	    }
	  if (n < want)
	    break;
	}
      if (done)
	*done = d && total == 0;
      return total;
    }

  /* tmp is a conversion window, not a buffering policy: this loop exists to
     convert in slices, and must not turn rc8650_read's short read back into a
     blocking one by going round again to top the caller's buffer up.  Doing
     that was worth 200 ms of dead air at the end of every utterance - the
     short read is precisely the signal that nothing more is ready yet. */
  while (total < max_samples)
    {
      size_t want = max_samples - total;
      size_t n, i;

      if (want > sizeof tmp)
	want = sizeof tmp;
      n = rc8650_read (e, tmp, want, &d);
      for (i = 0; i < n; i++)
	pcm[total + i] = out_sample (e, tmp[i]);
      total += n;
      if (n < want)
	break;
    }
  if (done)
    *done = d;
  return total;
}

size_t
rc8650_read_serial (rc8650_t *e, void *buf, size_t len)
{
  if (!e || !buf || !len)
    return 0;
  /* Give the CPU a chance to answer a freshly queued query.
   *
   * e->work alone is the wrong condition to run on: it tracks *audio*, and a
   * reply keeps trickling out of the UART after the chip has finished making
   * any.  A 12? interrogation is 23 bytes that arrive one every ~25
   * instructions, starting ~1400 after the command is queued; stopping the
   * moment work clears truncates it, and the caller cannot tell a short reply
   * from a finished one.  That was survivable only while work happened to
   * outlast the reply, which is not something the audio path should be
   * responsible for guaranteeing.
   *
   * So keep stepping while there is work OR while a small grace budget lasts.
   * SERIAL_GRACE is ~9 ms, thousands of times the observed inter-byte gap and
   * six times the wait for the first byte, and it bounds what a caller polling
   * a chip that has nothing to say can lose. */
  if (RING_EMPTY (e, ser))
    {
      unsigned long budget = THINK_CAP, grace = SERIAL_GRACE;
      while (budget-- && RING_EMPTY (e, ser) && (e->work || grace--))
	step_and_track (e);
    }
  return ring_get (e->ser, SER_CAP, e->ser_head, &e->ser_tail, buf, len);
}

int
rc8650_is_speaking (rc8650_t *e)
{
  if (!e)
    return 0;
  return e->work || pcm_available (e) > 0;
}

void
rc8650_set_analog_input (rc8650_t *e, unsigned channel, uint8_t value)
{
  /* AN0-AN3 are the M16C's own AN0-AN3.  AMPOUT is ANEX1: the AMP bit puts
     the converter in external op-amp mode, which sends the selected pin out
     on ANEX0 (AMPIN) and converts what comes back on ANEX1. */
  static const unsigned char map[] = { 0, 1, 2, 3, 9 };

  if (e && channel < sizeof map)
    m32c_rc865x_adc_in[map[channel]] = value;
}

int
rc8650_chip_id (rc8650_t *e, uint8_t buf[8])
{
  size_t n;
  if (!e || !buf)
    return -1;
  rc8650_command (e, "6?");
  n = rc8650_read_serial (e, buf, 8);
  while (n < 8)
    {
      size_t more = rc8650_read_serial (e, buf + n, 8 - n);
      if (!more)
	break;
      n += more;
    }
  return n == 8 ? 0 : -1;
}

unsigned
rc8650_sample_rate (void)
{
  return RC8650_SAMPLE_RATE;
}

const char *
rc8650_version (void)
{
  return "librc8650 0.4.0 (RC8650 firmware on an emulated Renesas M16C)";
}
