/*
 * Desk test of the handovers in usb_hal_shim.c (not part of the module).
 * Single-threaded, virtual clock. The MIXER "thread" runs nested inside the stock write of any other
 * stream (the shim holds no lock there), one MIXER write per 10 ms of that write's time. A stock write
 * after standby() takes a PCM reopen of 128 ms (as measured on the head unit). A stock write while
 * another stream holds the PCM fails to open it (EBUSY): it plays nothing, sleeps one buffer and
 * reports the bytes written; a stream's stock position fails (EPERM) while it has no open PCM. The mock stock HAL
 * reads the DAC's profile at an open only while no stream holds the PCM; otherwise the stream comes
 * back unread (empty rate list, 44100 Hz, 16-bit) and cannot write, as on the head unit; such an open
 * is accepted at any requested rate. A FLOAT config given to the mock stock open is a failure (the
 * stock HAL asserts on it). A stream's presentation position counts the frames written to it. A case may
 * have a DIRECT write once inside the prompt MIXER's next stock write (its thread resuming meanwhile).
 *
 * Build and run from the repository root (32-bit target, as the shim's struct checks require):
 *   zig cc -target x86-windows-gnu tools/desk_test_shim.c -o tools/shim_build/desk_test_shim.exe
 *   tools/shim_build/desk_test_shim.exe        (add any argument for every shim log line)
 * On Linux use -target x86-linux-musl. -DSHIM_SRC='"<file>"' tests another version of the shim, if it has the two
 * names this test uses: OWNER_IDLE_PREEMPT_NS and g_ov_source. r8's shim lacks both, so give it a wrapper file
 * that is passed as SHIM_SRC (r8's file name is a placeholder):
 *   #include "shim_r8.c"
 *   #define OWNER_IDLE_PREEMPT_NS DIRECT_IDLE_PREEMPT_NS
 *   static struct shim_stream_out *g_ov_source = NULL;
 * -DUSB_HIFI_DIAG builds the shim's diagnostic code and adds its cases D1-D6.
 */
#ifndef SHIM_SRC
#define SHIM_SRC "usb_hal_shim.c"
#endif
#define pthread_mutex_lock mock_mutex_lock
#define pthread_mutex_unlock mock_mutex_unlock
#define clock_gettime mock_clock_gettime
#define usleep mock_usleep
#define __android_log_print mock_log
#define dlopen mock_dlopen
#define dlsym mock_dlsym
#define dlclose mock_dlclose
#define dlerror mock_dlerror
#define realloc mock_realloc
#include SHIM_SRC
#undef usleep
#undef clock_gettime
#undef realloc
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

static int64_t g_now = 1000000000LL;
static int g_nested = 0;
static int n_mixer_preempt = 0, n_direct_preempt = 0, n_errors = 0;
static int verbose = 0;
static int fails = 0;
#ifdef USB_HIFI_DIAG
/* The diagnostic build's log lines: the last CRC line and the first four late-write summaries */
static int n_crc_lines = 0, n_late_lines = 0;
static char g_crc_line[256];
static char g_late_lines[4][256];
#endif

/* A lock taken twice (a deadlock on the head unit) or released more often than taken is a failure */
int mock_mutex_lock(bionic_mutex_t *m) { m->value++; if (m->value != 1) { printf("LOCK ERROR\n"); fails++; } return 0; }
int mock_mutex_unlock(bionic_mutex_t *m) { m->value--; if (m->value < 0) { printf("UNLOCK UNDERFLOW\n"); fails++; } return 0; }
int mock_clock_gettime(int c, struct bionic_timespec *ts) {
    (void)c; ts->tv_sec = (long)(g_now / 1000000000LL); ts->tv_nsec = (long)(g_now % 1000000000LL); return 0;
}
int mock_usleep(uint32_t us) { if (!g_nested) g_now += (int64_t)us * 1000; return 0; }
int mock_log(int prio, const char *tag, const char *fmt, ...) {
    (void)tag;
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if (strstr(buf, "MIXER preempting")) n_mixer_preempt++;
    if (strstr(buf, "DIRECT preempting")) n_direct_preempt++;
    if (prio == ANDROID_LOG_ERROR) n_errors++;
#ifdef USB_HIFI_DIAG
    if (strstr(buf, "diag bitperfect")) { n_crc_lines++; snprintf(g_crc_line, sizeof g_crc_line, "%s", buf); }
    if (strstr(buf, "diag late writes")) {
        if (n_late_lines < 4) snprintf(g_late_lines[n_late_lines], sizeof g_late_lines[0], "%s", buf);
        n_late_lines++;
    }
#endif
    if (verbose || prio == ANDROID_LOG_ERROR || strstr(buf, "preempting"))
        printf("  [t=%lld ms] %s\n", (long long)(g_now / 1000000LL), buf);
    return 0;
}
void *mock_dlopen(const char *f, int fl) { (void)f; (void)fl; return 0; }
void *mock_dlsym(void *h, const char *s) { (void)h; (void)s; return 0; }
int mock_dlclose(void *h) { (void)h; return 0; }
char *mock_dlerror(void) { return "mock"; }
/* The shim's buffer allocations fail while set (T31) */
static int g_realloc_fail = 0;
void *mock_realloc(void *p, size_t n) { return g_realloc_fail ? NULL : realloc(p, n); }

/* ---- mock stock streams ---- */
struct mock_out {
    struct audio_stream_out s;
    int direct;
    uint32_t rate;
    int standby;
    int unread;   /* profile not read at the open: the PCM was held */
    uint64_t presented;   /* frames written to the hardware */
    int voiced;           /* stock writes played carrying a non-zero sample */
};
static struct shim_stream_out *g_mixer_shim;
static int g_mixer_active = 0;        /* MIXER thread has a prompt playing */
static int32_t g_mixer_buf[1920 * 2]; /* up to 10 ms at 192 kHz, non-silent */
static uint32_t g_mixer_frames;
static uint64_t g_mixer_hw_written = 0;
static uint64_t g_prompt_written = 0;  /* frames the MIXER was given */
static uint64_t g_ring_in = 0;         /* of those, frames that entered (and stayed in) the ring */
static int g_direct_voiced = 0;        /* DIRECT stock writes carrying a non-zero sample */
static int g_busy_writes = 0;          /* stock writes that found the PCM held by another stream */
static struct shim_stream_out *g_mixer2_shim;   /* T25f: a second prompt MIXER, written after the first */
static uint32_t g_mixer2_frames;
static int g_mixer2_ring_changes = 0;  /* its writes that changed the ring */
/* T28: a DIRECT that writes once inside the prompt's next stock write */
static struct shim_stream_out *g_resume_direct;
/* T30: the prompt ends after this many MIXER writes (0: it plays until g_mixer_active is cleared) */
static int g_mixer_ticks_left = 0;

/* The kind of the owning stream */
enum { KIND_NONE, KIND_DIRECT, KIND_MIXER };
static int owner_kind(void) {
    return g_owner_stream ? (g_owner_stream->is_direct ? KIND_DIRECT : KIND_MIXER) : KIND_NONE;
}

static void mixer_tick(void);
static void direct_write(struct shim_stream_out *ds);
#define REOPEN_NS 128000000LL
#define PERIOD_NS 10000000LL

static struct mock_out *g_pcm_holder;   /* the stream whose PCM is open */
static int n_opens = 0, n_closes = 0, g_unread_writes = 0;
static int g_open_fail_left = 0;        /* stock opens to refuse */
static int g_force_unread = 0;          /* stock opens come back unread even with the PCM free */
static int64_t g_busy_ns = 0;           /* from the next stock open, another stream holds the PCM this long */
static int64_t g_busy_until = 0;

static uint32_t m_rate(const struct audio_stream *s) { return ((const struct mock_out *)s)->rate; }
static uint32_t m_fmt(const struct audio_stream *s) {
    return ((const struct mock_out *)s)->unread ? AUDIO_FORMAT_PCM_16_BIT : AUDIO_FORMAT_PCM_32_BIT;
}
static uint32_t m_ch(const struct audio_stream *s) { (void)s; return 0x3; }
static size_t m_bufsize(const struct audio_stream *s) { (void)s; return 448 * 8; }
static uint32_t m_latency(const struct audio_stream_out *s) { (void)s; return 20; }
static char *m_params(const struct audio_stream *s, const char *keys) {
    (void)keys;
    const char *v = ((const struct mock_out *)s)->unread ? "sup_sampling_rates=" :
                    "sup_sampling_rates=192000|96000|48000|44100";
    char *r = malloc(strlen(v) + 1);
    memcpy(r, v, strlen(v) + 1);
    return r;
}
static int m_standby(struct audio_stream *s) {
    struct mock_out *m = (struct mock_out *)s;
    m->standby = 1;
    if (g_pcm_holder == m) g_pcm_holder = NULL;
    return 0;
}
static intptr_t m_write(struct audio_stream_out *so, const void *b, size_t bytes) {
    struct mock_out *m = (struct mock_out *)so;
    if (m->unread) { g_unread_writes++; return -22; }
    int is_prompt = g_mixer_shim && m == (struct mock_out *)g_mixer_shim->orig;   /* the nested MIXER's */
    int64_t dur = (int64_t)((bytes / 8) * 1000000000ULL / m->rate);
    if (g_pcm_holder && g_pcm_holder != m) {
        g_busy_writes++;   /* EBUSY: nothing played, one buffer slept, the bytes reported written */
    } else {
        g_pcm_holder = m;
        m->presented += bytes / 8;
        if (m->standby) { m->standby = 0; dur += REOPEN_NS; }
        const int32_t *p = (const int32_t *)b;
        int voiced = 0;
        for (size_t i = 0; i < bytes / 4 && !voiced; i++) voiced = p[i] != 0;
        m->voiced += voiced;
        if (m->direct) g_direct_voiced += voiced;
        if (is_prompt) g_mixer_hw_written += bytes / 8;
    }
    if (is_prompt && g_resume_direct) {
        struct shim_stream_out *d = g_resume_direct;
        g_resume_direct = NULL;
        direct_write(d);
    }
    if (m->direct || (!is_prompt && !g_nested)) {
        /* The MIXER runs concurrently while another stream is blocked in the stock write */
        for (int64_t t = 0; t < dur; t += PERIOD_NS) { g_now += PERIOD_NS; mixer_tick(); }
    } else if (!g_nested) {
        g_now += dur;
    }
    return (intptr_t)bytes;
}

static int m_pres(const struct audio_stream_out *s, uint64_t *frames, void *ts) {
    (void)ts;
    const struct mock_out *m = (const struct mock_out *)s;
    if (m->standby) return -1;   /* -EPERM: no open PCM */
    *frames = m->presented;
    return 0;
}

static struct mock_out *g_next_open_mock;    /* set by open_stream; a reopen takes one of the pool */
static struct mock_out g_reopen_pool[8];
static int g_reopen_used = 0;
static int m_open(struct audio_hw_device *d, int32_t h, uint32_t dev, uint32_t fl, void *cfg,
                  struct audio_stream_out **out, const char *a) {
    (void)d; (void)h; (void)dev; (void)a;
    n_opens++;
    struct mock_out *m = g_next_open_mock ? g_next_open_mock : &g_reopen_pool[g_reopen_used++ & 7];
    g_next_open_mock = NULL;
    const struct audio_config_prefix *c = (const struct audio_config_prefix *)cfg;
    if (c->format == AUDIO_FORMAT_PCM_FLOAT) { printf("STOCK ASSERT (float format)\n"); fails++; return -22; }
    if (g_open_fail_left > 0) { g_open_fail_left--; return -19; }
    if (g_busy_ns) { g_busy_until = g_now + g_busy_ns; g_busy_ns = 0; }
    int unread = g_pcm_holder != NULL || g_force_unread || g_now < g_busy_until;
    memset(m, 0, sizeof *m);
    m->direct = (fl & AUDIO_OUTPUT_FLAG_DIRECT) != 0;
    m->rate = unread ? 44100 : c->sample_rate;
    m->standby = 1;
    m->unread = unread;
    m->s.common.get_sample_rate = m_rate; m->s.common.get_format = m_fmt; m->s.common.get_channels = m_ch;
    m->s.common.get_parameters = m_params; m->s.common.standby = m_standby; m->s.write = m_write;
    m->s.common.get_buffer_size = m_bufsize; m->s.get_latency = m_latency;
    m->s.get_presentation_position = m_pres;
    *out = &m->s; return 0;
}
static void m_close(struct audio_hw_device *d, struct audio_stream_out *out) {
    (void)d;
    n_closes++;
    if (g_pcm_holder == (struct mock_out *)out) g_pcm_holder = NULL;
}

static struct shim_stream_out *open_stream_fmt(struct shim_audio_device *sd, struct mock_out *m, int direct,
                                               uint32_t rate, uint32_t fmt) {
    g_next_open_mock = m;
    struct audio_config_prefix cfg = { rate, 0x3, fmt };
    struct audio_stream_out *so = 0;
    int r = shim_open_output_stream(&sd->dev, 1, 0x4000, direct ? 0x2001 : 0x2, &cfg, &so, "card=0;device=0");
    if (r) { printf("open failed\n"); return 0; }
    return (struct shim_stream_out *)so;
}
static struct shim_stream_out *open_stream(struct shim_audio_device *sd, struct mock_out *m, int direct, uint32_t rate) {
    return open_stream_fmt(sd, m, direct, rate, AUDIO_FORMAT_PCM_32_BIT);
}

/* A sound write of the MIXER; the ring grows by the frames it kept (none is consumed meanwhile) */
static void mixer_write(void) {
    uint32_t before = g_ov_count;
    g_mixer_shim->stream.write(&g_mixer_shim->stream, g_mixer_buf, g_mixer_frames * 8);
    g_prompt_written += g_mixer_frames;
    if (g_ov_count > before) g_ring_in += g_ov_count - before;
}

/* Every prompt frame reached the hardware directly or entered the ring (none dropped on a full ring) */
static int prompt_frames_kept(void) {
    return g_mixer_hw_written - g_mixer_shim->flushed_frames + g_ring_in == g_prompt_written;
}

static int32_t g_silence_buf[1920 * 2];
static void stream_write(struct shim_stream_out *s, const int32_t *buf, uint32_t frames) {
    s->stream.write(&s->stream, buf, frames * 8);
}

static void mixer_tick(void) {
    if (!g_mixer_active || g_nested) return;
    g_nested = 1;
    mixer_write();
    if (g_mixer_ticks_left > 0 && --g_mixer_ticks_left == 0) g_mixer_active = 0;
    if (g_mixer2_shim) {
        uint32_t count = g_ov_count, rate = g_ov_rate;
        stream_write(g_mixer2_shim, g_mixer_buf, g_mixer2_frames);
        if (g_ov_count != count || g_ov_rate != rate) g_mixer2_ring_changes++;
    }
    g_nested = 0;
}

/* Stock position errors of the streams read (EPERM on the head unit) */
static int g_pos_errors = 0;
static void read_position(struct shim_stream_out *s) {
    uint64_t f;
    struct bionic_timespec ts;
    if (s->stream.get_presentation_position(&s->stream, &f, &ts) != 0) g_pos_errors++;
}

static int32_t g_direct_buf[441 * 2];

static void direct_write(struct shim_stream_out *ds) {
    ds->stream.write(&ds->stream, g_direct_buf, sizeof g_direct_buf);
}

static void reset_globals(void) {
    g_owner_stream = NULL; g_mixer_shim = NULL;
    overlay_reset_all_locked();
    n_mixer_preempt = n_direct_preempt = n_errors = 0;
    g_pcm_holder = NULL; n_opens = n_closes = g_unread_writes = 0;
    g_open_fail_left = g_force_unread = 0;
    g_busy_ns = g_busy_until = 0;
    g_mixer_active = 0; g_mixer_hw_written = 0;
    g_prompt_written = 0; g_ring_in = 0; g_direct_voiced = 0;
    g_busy_writes = 0; g_mixer2_shim = NULL; g_mixer2_ring_changes = 0; g_pos_errors = 0;
    g_resume_direct = NULL; g_mixer_ticks_left = 0;
#ifdef USB_HIFI_DIAG
    n_crc_lines = n_late_lines = 0;
    g_crc_line[0] = 0;
    memset(g_late_lines, 0, sizeof g_late_lines);
#endif
}

#ifdef USB_HIFI_DIAG
/* The noise block of tools/make_bitperfect_test.py: xorshift32, one step per sample, the top bits kept */
static int32_t g_bp_block[DIAG_CRC_WINDOW_FRAMES * 2];
static void bp_noise_block(int bits, uint32_t seed) {
    uint32_t x = seed;
    for (uint32_t i = 0; i < DIAG_CRC_WINDOW_FRAMES * 2; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        g_bp_block[i] = (int32_t)x >> (32 - bits + 5);
    }
}

/* Plays lead frames of silence, the block and at least 0.1 s of silence through s in 10 ms writes, in the
 * client format fmt (bits: the block's sample width); with prompt, a prompt sounds 200 ms from the block's
 * start. Every write is a whole 10 ms: the mock's clock moves in 10 ms steps, so a shorter last write would
 * take more than 1.5 times its length and count as late */
static void bp_play(struct shim_stream_out *s, uint32_t fmt, int bits, uint32_t rate, uint32_t lead, int prompt) {
    uint32_t chunk = rate / 100;
    uint32_t total = (lead + DIAG_CRC_WINDOW_FRAMES + rate / 10 + chunk - 1) / chunk * chunk;
    size_t bps = format_bytes_per_sample(fmt);
    uint8_t *buf = calloc((size_t)total * 2, bps);
    for (uint32_t i = 0; i < DIAG_CRC_WINDOW_FRAMES * 2; i++) {
        int32_t v = g_bp_block[i];
        uint8_t *p = buf + ((size_t)lead * 2 + i) * bps;
        if (fmt == AUDIO_FORMAT_PCM_16_BIT) {
            int16_t s16 = (int16_t)v; memcpy(p, &s16, 2);
        } else if (fmt == AUDIO_FORMAT_PCM_24_BIT_PACKED) {
            p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16);
        } else if (fmt == AUDIO_FORMAT_PCM_32_BIT) {
            int32_t s32 = (int32_t)((uint32_t)v << (32 - bits)); memcpy(p, &s32, 4);
        } else {   /* float: exact for 16- and 24-bit samples */
            float f = (float)v / (bits == 16 ? 32768.0f : 8388608.0f); memcpy(p, &f, 4);
        }
    }
    for (uint32_t off = 0; off < total; off += chunk) {
        if (prompt && off + chunk > lead) { g_mixer_active = 1; g_mixer_ticks_left = 20; prompt = 0; }
        s->stream.write(&s->stream, buf + (size_t)off * 2 * bps, (size_t)chunk * 2 * bps);
    }
    free(buf);
}

/* The last CRC line's fields */
static unsigned bp_crc, bp_frames, bp_rate;
static char bp_kind[16], bp_overlay[4];
static void bp_parse(void) {
    bp_crc = bp_frames = bp_rate = 0; bp_kind[0] = bp_overlay[0] = 0;
    sscanf(g_crc_line, "diag bitperfect: crc=%x frames=%u rate=%u kind=%15s overlay=%3s",
           &bp_crc, &bp_frames, &bp_rate, bp_kind, bp_overlay);
}

/* Fields of late-write summary i: count, worst gap and worst write time in ms */
static int late_is(int i, unsigned count, unsigned gap_ms, unsigned write_ms) {
    unsigned c = 0, g = 99999, w = 99999;
    sscanf(g_late_lines[i], "diag late writes: count=%u worst_gap_ms=%u worst_write_ms=%u", &c, &g, &w);
    printf("  late[%d]: %s\n", i, g_late_lines[i]);
    return c == count && g == gap_ms && w == write_ms;
}
#endif

static void check(const char *name, int ok, const char *what) {
    printf("%s %s (%s)\n", name, ok ? "PASS" : "FAIL", what);
    if (!ok) fails++;
}

int main(int argc, char **argv) {
    (void)argv; verbose = argc > 1;
    static struct audio_hw_device orig_dev;
    orig_dev.open_output_stream = m_open;
    orig_dev.close_output_stream = m_close;
    static struct shim_audio_device sd;
    sd.orig = &orig_dev;
    static struct mock_out mm, dm;
    for (int i = 0; i < 1920 * 2; i++) g_mixer_buf[i] = (i & 1) ? 100000 : -100000;
    for (int i = 0; i < 441 * 2; i++) g_direct_buf[i] = 5000000;
    uint32_t mixer_rates[2] = { 48000, 192000 };
    struct shim_stream_out *ds;

    for (int ri = 0; ri < 2; ri++) {
        uint32_t mrate = mixer_rates[ri];
        g_mixer_frames = mrate / 100;
        printf("=== MIXER rate %u ===\n", mrate);

        /* T4: prompt playing on MIXER (owner), then Play pressed: DIRECT writes back to back */
        reset_globals();
        g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 20; i++) mixer_write();
        g_mixer_active = 1;
        for (int i = 0; i < 300; i++) direct_write(ds);
        printf("T4: direct_preempts=%d mixer_preempts=%d owner=%d ov_state=%d prompt=%llu hw_written=%llu ring_in=%llu\n",
               n_direct_preempt, n_mixer_preempt, owner_kind(), (int)g_ov_state,
               (unsigned long long)g_prompt_written, (unsigned long long)g_mixer_hw_written,
               (unsigned long long)g_ring_in);
        check("T4", n_direct_preempt == 1 && n_mixer_preempt == 0 && owner_kind() == KIND_DIRECT &&
                    g_ov_state != OV_IDLE && prompt_frames_kept(),
              "no handover loop; the prompt continues in the overlay, no frame dropped");

        /* T10: then the music pauses again while the prompt goes on: the frames still in the ring
         * and those pushed until the MIXER takes the device all fit the ring and are flushed */
        g_mixer_active = 0;
        uint32_t standing = g_ov_count;
        uint64_t pushed = 0;
        uint64_t flushed0 = g_mixer_shim->flushed_frames;
        for (int i = 0; i < 100 && owner_kind() != KIND_MIXER; i++) {
            mixer_write();
            if (owner_kind() != KIND_MIXER) pushed += g_mixer_frames; /* the takeover write goes to hw */
        }
        uint64_t flushed = g_mixer_shim->flushed_frames - flushed0;
        printf("T10: standing=%u pushed=%llu flushed=%llu owner=%d mixer_preempts=%d\n", standing,
               (unsigned long long)pushed, (unsigned long long)flushed, owner_kind(), n_mixer_preempt);
        check("T10", owner_kind() == KIND_MIXER && n_mixer_preempt == 1 && standing > 0 &&
                     flushed == standing + pushed && prompt_frames_kept(),
              "no prompt frame lost when the music pauses after Play during a prompt");

        /* T3: music playing (DIRECT), then paused just as a prompt starts */
        reset_globals();
        g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 50; i++) direct_write(ds);
        int64_t pause_t = g_now;
        uint64_t prompt_frames = 0;
        int64_t takeover_t = 0;
        for (int i = 0; i < 100; i++) {
            mixer_write();
            prompt_frames += g_mixer_frames;
            if (!takeover_t && owner_kind() == KIND_MIXER) takeover_t = g_now;
        }
        printf("T3: mixer_preempts=%d takeover_after=%lld ms flushed=%llu prompt=%llu hw_written=%llu\n",
               n_mixer_preempt, (long long)((takeover_t - pause_t) / 1000000LL),
               (unsigned long long)g_mixer_shim->flushed_frames, (unsigned long long)prompt_frames,
               (unsigned long long)g_mixer_hw_written);
        check("T3", n_mixer_preempt == 1 && g_mixer_hw_written == prompt_frames,
              "one takeover; every prompt frame reached the hardware");

        /* T1: prompt over music: DIRECT keeps writing, MIXER nested */
        reset_globals();
        g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
        ds = open_stream(&sd, &dm, 1, 44100);
        direct_write(ds);
        g_mixer_active = 1;
        int reached_active = 0;
        for (int i = 0; i < 100; i++) {
            direct_write(ds);
            if (g_ov_state == OV_ACTIVE) reached_active = 1;
        }
        printf("T1: mixer_preempts=%d direct_preempts=%d overlay_active=%d\n",
               n_mixer_preempt, n_direct_preempt, reached_active);
        check("T1", n_mixer_preempt == 0 && reached_active, "the prompt plays in the overlay");

        /* T5: prompt over music whose DIRECT writes have gaps of 240 ms (MIXER writes alone there) */
        reset_globals();
        g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
        ds = open_stream(&sd, &dm, 1, 44100);
        g_mixer_active = 1;
        for (int k = 0; k < 10; k++) {
            for (int i = 0; i < 5; i++) direct_write(ds);
            for (int i = 0; i < 24; i++) mixer_write();
        }
        printf("T5: mixer_preempts=%d owner=%d\n", n_mixer_preempt, owner_kind());
        check("T5", n_mixer_preempt == 0 && owner_kind() == KIND_DIRECT, "a gap under 250 ms is no pause");

        /* T6: prompt over music, then the player releases DIRECT (a: standby, b: close) while
         * prompt frames wait in the ring; c: as a, but MIXER writes again only after 1 s */
        for (int v = 0; v < 3; v++) {
            reset_globals();
            g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
            ds = open_stream(&sd, &dm, 1, 44100);
            g_mixer_active = 1;
            for (int i = 0; i < 20; i++) direct_write(ds);
            g_mixer_active = 0;
            uint32_t ring = g_ov_count;
            if (v == 1) shim_close_output_stream(&sd.dev, &ds->stream);
            else ds->stream.common.standby(&ds->stream.common);
            if (v == 2) g_now += 1000000000LL;
            mixer_write();
            uint64_t want_flush = (v == 2) ? 0 : ring;
            printf("T6%c: ring=%u flushed=%llu hw_written=%llu owner=%d mixer_preempts=%d\n", 'a' + v, ring,
                   (unsigned long long)g_mixer_shim->flushed_frames,
                   (unsigned long long)g_mixer_hw_written, owner_kind(), n_mixer_preempt);
            char name[4] = { 'T', '6', (char)('a' + v), 0 };
            check(name, ring > 0 && owner_kind() == KIND_MIXER && n_mixer_preempt == 0 &&
                        g_mixer_shim->flushed_frames == want_flush &&
                        g_mixer_hw_written == want_flush + g_mixer_frames,
                  v == 2 ? "a stale prompt tail is dropped" : "the waiting prompt frames play first");
        }

        /* T7: music paused (DIRECT still owner), a 10 ms click, then 1 s of silence, then a prompt.
         * T8: a 100 ms word at the pause, a 400 ms gap of silence, then more speech.
         * The waiting sound takes the device at the 250 ms idle mark, silence or not: nothing lost. */
        for (int v = 0; v < 2; v++) {
            int sound1 = v ? 10 : 1, gap = v ? 40 : 100, sound2 = v ? 10 : 1;
            reset_globals();
            g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
            ds = open_stream(&sd, &dm, 1, 44100);
            for (int i = 0; i < 5; i++) direct_write(ds);
            int64_t pause_t = g_now;
            int64_t takeover_t = 0;
            uint32_t first = 0;
            for (int i = 0; i < sound1 + gap + sound2; i++) {
                int64_t start = g_now;
                if (i < sound1 || i >= sound1 + gap) mixer_write();
                else stream_write(g_mixer_shim, g_silence_buf, g_mixer_frames);
                if (i == sound1 - 1) first = g_ov_count;
                if (!takeover_t && owner_kind() == KIND_MIXER) takeover_t = start;
            }
            uint64_t total = (uint64_t)(sound1 + gap + sound2) * g_mixer_frames;
            long long at_ms = (long long)((takeover_t - pause_t) / 1000000LL);
            printf("T%d: first=%u takeover_at=%lld ms flushed=%llu hw_written=%llu total=%llu mixer_preempts=%d\n",
                   7 + v, first, at_ms, (unsigned long long)g_mixer_shim->flushed_frames,
                   (unsigned long long)g_mixer_hw_written, (unsigned long long)total, n_mixer_preempt);
            check(v ? "T8" : "T7", first > 0 && n_mixer_preempt == 1 && at_ms >= 250 && at_ms < 260 &&
                        g_mixer_shim->flushed_frames >= first && g_mixer_hw_written == total,
                  v ? "the first word plays at the idle mark, not lost" :
                      "the click plays at the idle mark, not before the prompt");
        }

        /* T9: as T7, but the MIXER goes to standby right after the click; a prompt 1 s later
         * takes the device without the old click */
        reset_globals();
        g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        mixer_write();
        uint32_t click = g_ov_count;
        g_mixer_shim->stream.common.standby(&g_mixer_shim->stream.common);
        g_now += 1000000000LL;
        g_mixer_hw_written = 0;
        mixer_write();
        printf("T9: click=%u flushed=%llu hw_written=%llu owner=%d mixer_preempts=%d\n", click,
               (unsigned long long)g_mixer_shim->flushed_frames,
               (unsigned long long)g_mixer_hw_written, owner_kind(), n_mixer_preempt);
        check("T9", click > 0 && owner_kind() == KIND_MIXER && n_mixer_preempt == 1 &&
                    g_mixer_shim->flushed_frames == 0 && g_mixer_hw_written == g_mixer_frames,
              "a stale click is dropped on takeover from an idle DIRECT");

        /* T11: music paused, a prompt takes the device at the idle mark, then the music resumes
         * inside the same prompt: DIRECT takes the device back once, the prompt goes on in the overlay */
        reset_globals();
        g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        for (int i = 0; i < 40; i++) mixer_write();
        int took = (owner_kind() == KIND_MIXER);
        g_mixer_active = 1;
        int overlay_active = 0;
        for (int i = 0; i < 100; i++) {
            direct_write(ds);
            if (g_ov_state == OV_ACTIVE) overlay_active = 1;
        }
        printf("T11: took=%d mixer_preempts=%d direct_preempts=%d owner=%d overlay_active=%d prompt=%llu hw_written=%llu ring_in=%llu\n",
               took, n_mixer_preempt, n_direct_preempt, owner_kind(), overlay_active,
               (unsigned long long)g_prompt_written, (unsigned long long)g_mixer_hw_written,
               (unsigned long long)g_ring_in);
        check("T11", took && n_mixer_preempt == 1 && n_direct_preempt == 1 && owner_kind() == KIND_DIRECT &&
                     overlay_active && prompt_frames_kept(),
              "music resuming inside a prompt takes the device back once; the prompt goes on");

        /* T12: music paused (DIRECT stays owner), 50 ms of a prompt goes to the ring, the MIXER
         * goes to standby inside the idle wait, the music resumes 5 s later without the old prompt */
        for (int i = 0; i < 441 * 2; i++) g_direct_buf[i] = 0;
        reset_globals();
        g_mixer_shim = open_stream(&sd, &mm, 0, mrate);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        for (int i = 0; i < 5; i++) mixer_write();
        uint32_t waiting = g_ov_count;
        g_mixer_shim->stream.common.standby(&g_mixer_shim->stream.common);
        g_now += 5000000000LL;
        g_direct_voiced = 0;
        for (int i = 0; i < 30; i++) direct_write(ds);
        printf("T12: waiting=%u voiced_direct_writes=%d ring=%u ov_state=%d owner=%d\n",
               waiting, g_direct_voiced, g_ov_count, (int)g_ov_state, owner_kind());
        check("T12", waiting > 0 && g_direct_voiced == 0 && g_ov_count == 0 && g_ov_state == OV_IDLE &&
                     owner_kind() == KIND_DIRECT, "a stale prompt is not mixed over the resumed music");
        for (int i = 0; i < 441 * 2; i++) g_direct_buf[i] = 5000000;
    }

    /* T15: music paused on DIRECT (its PCM stays open), a second player opens a 16-bit
     * MIXER (stock profile unread), then plays: AudioFlinger is given the requested config, the writes
     * wait in the ring until the 250 ms idle mark, then one reopen (PROMOTE) and every frame plays; the
     * presentation position never goes back across the reopen. T15f: the same with a FLOAT MIXER (the
     * reopen gives the stock HAL PCM_32, never FLOAT) */
    for (int v = 0; v < 2; v++) {
        static int16_t m16[441 * 2];
        static float mf[441 * 2];
        for (int i = 0; i < 441 * 2; i++) { m16[i] = (i & 1) ? 1000 : -1000; mf[i] = (i & 1) ? 0.03f : -0.03f; }
        uint32_t req_fmt = v ? AUDIO_FORMAT_PCM_FLOAT : AUDIO_FORMAT_PCM_16_BIT;
        const void *mbuf = v ? (const void *)mf : (const void *)m16;
        size_t mbytes = v ? sizeof mf : sizeof m16;
        reset_globals();
        g_mixer_frames = 441;
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        g_mixer_shim = open_stream_fmt(&sd, &mm, 0, 44100, req_fmt);
        struct audio_stream *c = &g_mixer_shim->stream.common;
        uint32_t rate = c->get_sample_rate(c), fmt = c->get_format(c), ch = c->get_channels(c);
        size_t buf = c->get_buffer_size(c);
        uint32_t lat = g_mixer_shim->stream.get_latency(&g_mixer_shim->stream);
        int opens0 = n_opens, errors0 = n_errors, fails0 = fails;
        uint64_t given = 0, pos = 0;
        int monotonic = 1;
        for (int i = 0; i < 60; i++) {
            g_mixer_shim->stream.write(&g_mixer_shim->stream, mbuf, mbytes);
            given += 441;
            uint64_t p = 0;
            struct bionic_timespec ts;
            g_mixer_shim->stream.get_presentation_position(&g_mixer_shim->stream, &p, &ts);
            if (p < pos) monotonic = 0;
            pos = p;
        }
        printf("T15%s: rate=%u fmt=%#x ch=%#x buf=%u latency=%u reopens=%d promote=%d mixer_preempts=%d "
               "unread_writes=%d hw_written=%llu given=%llu position=%llu monotonic=%d errors=%d\n",
               v ? "f" : "", rate, fmt, ch, (unsigned)buf, lat, n_opens - opens0, g_mixer_shim->needs_conv,
               n_mixer_preempt, g_unread_writes, (unsigned long long)g_mixer_hw_written,
               (unsigned long long)given, (unsigned long long)pos, monotonic, errors0);
        check(v ? "T15f" : "T15", rate == 44100 && fmt == req_fmt && ch == 0x3 &&
                     buf == 448 * 2 * (v ? 4U : 2U) && lat == 20 && errors0 == 1 &&
                     n_opens - opens0 == 1 && fails == fails0 && g_mixer_shim->needs_conv &&
                     n_mixer_preempt == 1 && g_unread_writes == 0 && g_mixer_hw_written == given &&
                     n_errors == errors0 && monotonic && pos == given,
              v ? "a FLOAT MIXER reopens as PCM_32 and plays, no frame lost, position monotonic" :
                  "a MIXER opened while the paused DIRECT held the DAC plays after one reopen, no frame lost, "
                  "position monotonic");
        if (!v) {
            int closes0 = n_closes;
            shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
            check("T15b", n_closes - closes0 == 2, "closing it closes both stock streams");
        }
    }

    /* T16: as T15, but the reopen is refused, then comes back unread twice: three tries, at least
     * 500 ms apart, then the stream stays diverted (paced) without a loop; the music then resumes */
    reset_globals();
    g_mixer_frames = 441;
    ds = open_stream(&sd, &dm, 1, 44100);
    for (int i = 0; i < 5; i++) direct_write(ds);
    g_mixer_shim = open_stream(&sd, &mm, 0, 44100);
    g_open_fail_left = 1;
    g_force_unread = 1;
    {
        int opens0 = n_opens, closes0 = n_closes;
        int64_t t0 = g_now;
        for (int i = 0; i < 200; i++) mixer_write();
        int64_t took_ms = (g_now - t0) / 1000000LL;
        printf("T16: reopens=%d closed=%d owner=%d unread_writes=%d errors=%d took=%lld ms\n",
               n_opens - opens0, n_closes - closes0, owner_kind(), g_unread_writes, n_errors, took_ms);
        check("T16", n_opens - opens0 == 3 && n_closes - closes0 == 2 && owner_kind() == KIND_NONE &&
                     g_unread_writes == 0 && n_errors == 4 && took_ms >= 1990 && took_ms <= 2010,
              "a failed reopen is retried at most 3 times; the stream stays diverted in real time");
        g_force_unread = 0;
        direct_write(ds);
        check("T16b", owner_kind() == KIND_DIRECT && g_owner_stream == ds, "the music resumes on DIRECT");
    }

    /* T16c: as T15, but another stream holds the PCM for 300 ms from the first reopen try (a 128 ms PCM
     * open and its writes): that try comes back unread, the next, 500 ms later, plays */
    reset_globals();
    g_mixer_frames = 441;
    ds = open_stream(&sd, &dm, 1, 44100);
    for (int i = 0; i < 5; i++) direct_write(ds);
    g_mixer_shim = open_stream(&sd, &mm, 0, 44100);
    g_busy_ns = 300000000LL;
    {
        int opens0 = n_opens, closes0 = n_closes;
        uint64_t hw0 = g_mixer_hw_written;
        for (int i = 0; i < 100; i++) mixer_write();
        printf("T16c: reopens=%d closed=%d owner_is_mixer=%d unread_writes=%d errors=%d hw_written=%llu\n",
               n_opens - opens0, n_closes - closes0, owner_kind() == KIND_MIXER && g_owner_stream == g_mixer_shim,
               g_unread_writes, n_errors, (unsigned long long)(g_mixer_hw_written - hw0));
        check("T16c", n_opens - opens0 == 2 && n_closes - closes0 == 1 && owner_kind() == KIND_MIXER &&
                      g_owner_stream == g_mixer_shim && g_unread_writes == 0 &&
                      n_errors == 2 && g_mixer_hw_written > hw0,
              "a PCM held for a moment at the first try: the spaced second try plays");
    }

    /* T17: a MIXER opened while DIRECT plays (profile unread), then a prompt over the music: the overlay
     * works without a reopen. T17b: closing it, never reopened, closes its one stock stream. T17c: a MIXER
     * opened unread at 96000 while the music holds the DAC reports 96000, and once the music pauses it
     * reopens at 96000 and plays. T17d: an unread open without a rate is refused with -22, its stock
     * stream closed */
    reset_globals();
    g_mixer_frames = 441;
    ds = open_stream(&sd, &dm, 1, 44100);
    direct_write(ds);
    g_mixer_shim = open_stream(&sd, &mm, 0, 44100);
    {
        int opens0 = n_opens;
        int unread = (n_errors == 1);   /* the open's E line */
        g_mixer_active = 1;
        int reached_active = 0;
        for (int i = 0; i < 100; i++) {
            direct_write(ds);
            if (g_ov_state == OV_ACTIVE) reached_active = 1;
        }
        printf("T17: unread=%d reopens=%d overlay_active=%d mixer_preempts=%d unread_writes=%d\n", unread,
               n_opens - opens0, reached_active, n_mixer_preempt, g_unread_writes);
        check("T17", unread && n_opens == opens0 && reached_active && n_mixer_preempt == 0 &&
                     g_unread_writes == 0 && prompt_frames_kept(),
              "a prompt from an unread MIXER plays in the overlay");
        g_mixer_active = 0;
        int closes0 = n_closes;
        int never_reopened = n_opens == opens0;   /* no reopen, so no second stock stream */
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        check("T17b", never_reopened && n_closes - closes0 == 1, "closing a never-reopened stream: one stock close");

        g_mixer_frames = 960;
        int errors0 = n_errors;
        g_mixer_shim = open_stream(&sd, &mm, 0, 96000);
        struct audio_stream *c = &g_mixer_shim->stream.common;
        uint32_t rate = c->get_sample_rate(c), ch = c->get_channels(c);
        int pending = (n_errors == errors0 + 1);   /* the open's E line */
        opens0 = n_opens;
        uint64_t hw0 = g_mixer_hw_written;
        for (int i = 0; i < 50; i++) mixer_write();
        uint32_t stock_rate = ((struct mock_out *)g_mixer_shim->orig)->rate;
        printf("T17c: pending=%d rate=%u ch=%#x reopens=%d stock_rate=%u owner_is_mixer=%d unread_writes=%d "
               "hw_written=%llu\n", pending, rate, ch, n_opens - opens0, stock_rate,
               owner_kind() == KIND_MIXER && g_owner_stream == g_mixer_shim, g_unread_writes,
               (unsigned long long)(g_mixer_hw_written - hw0));
        check("T17c", pending && rate == 96000 && ch == 0x3 && n_opens - opens0 == 1 && stock_rate == 96000 &&
                      owner_kind() == KIND_MIXER && g_owner_stream == g_mixer_shim &&
                      g_unread_writes == 0 && g_mixer_hw_written > hw0,
              "an unread MIXER at 96000 reports 96000 and plays after one reopen at 96000");

        struct audio_config_prefix cfg = { 0, 0x3, AUDIO_FORMAT_PCM_32_BIT };
        struct audio_stream_out *so = 0;
        static struct mock_out m0;
        g_next_open_mock = &m0;
        closes0 = n_closes;
        int r = shim_open_output_stream(&sd.dev, 1, 0x4000, 0x2, &cfg, &so, "card=0;device=0");
        check("T17d", m0.unread && r == -22 && so == 0 && n_closes - closes0 == 1,
              "an unread open without a rate is refused with -22, its stock stream closed");
    }

    /* T18: a prompt plays on the MIXER (its PCM open), the player starts: its DIRECT opens unread, then
     * its first write takes the device and reopens it */
    reset_globals();
    g_mixer_frames = 480;
    g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
    for (int i = 0; i < 5; i++) mixer_write();
    ds = open_stream(&sd, &dm, 1, 44100);
    {
        int opens0 = n_opens;
        int unread = (n_errors == 1);   /* the open's E line */
        for (int i = 0; i < 10; i++) direct_write(ds);
        printf("T18: unread=%d reopens=%d direct_preempts=%d owner=%d unread_writes=%d\n", unread,
               n_opens - opens0, n_direct_preempt, owner_kind(), g_unread_writes);
        check("T18", unread && n_opens - opens0 == 1 && n_direct_preempt == 1 &&
                     owner_kind() == KIND_DIRECT && g_owner_stream == ds && g_unread_writes == 0,
              "a DIRECT opened while a prompt held the DAC plays after one reopen");
    }

    /* T18b: as T18, but the reopen is refused, then comes back unread twice: three tries, at least 500 ms
     * apart, then the DIRECT stays diverted (paced) without a loop; the prompt then takes the device
     * again */
    reset_globals();
    g_mixer_frames = 480;
    g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
    for (int i = 0; i < 5; i++) mixer_write();
    ds = open_stream(&sd, &dm, 1, 44100);
    g_open_fail_left = 1;
    g_force_unread = 1;
    {
        int opens0 = n_opens, closes0 = n_closes;
        int64_t t0 = g_now;
        for (int i = 0; i < 200; i++) direct_write(ds);
        int64_t took_ms = (g_now - t0) / 1000000LL;
        printf("T18b: reopens=%d closed=%d direct_preempts=%d owner=%d unread_writes=%d errors=%d "
               "took=%lld ms\n", n_opens - opens0, n_closes - closes0, n_direct_preempt, owner_kind(),
               g_unread_writes, n_errors, took_ms);
        check("T18b", n_opens - opens0 == 3 && n_closes - closes0 == 2 && n_direct_preempt == 1 &&
                      owner_kind() == KIND_NONE && g_unread_writes == 0 && n_errors == 4 &&
                      took_ms >= 1990 && took_ms <= 2010,
              "a failed DIRECT reopen is retried at most 3 times; the stream stays diverted in real time");
        g_force_unread = 0;
        mixer_write();
        check("T18c", owner_kind() == KIND_MIXER && g_owner_stream == g_mixer_shim,
              "the prompt takes the device again");
    }

    /* T19: a MIXER owns the DAC (its PCM open) and stops writing, a second MIXER opens unread, then plays:
     * its sound waits in the ring until the first has been idle 250 ms; then the first is put in standby,
     * one reopen, and the waiting frames play first */
    reset_globals();
    g_mixer_frames = 480;
    g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
    for (int i = 0; i < 5; i++) mixer_write();
    {
        static struct mock_out m2;
        struct shim_stream_out *s2 = open_stream(&sd, &m2, 0, 44100);
        int unread = (n_errors == 1);   /* the open's E line */
        int opens0 = n_opens;
        int64_t pause_t = g_now, took_t = 0;
        for (int i = 0; i < 40; i++) {
            int64_t start = g_now;
            s2->stream.write(&s2->stream, g_direct_buf, sizeof g_direct_buf);
            if (!took_t && g_owner_stream == s2) took_t = start;
        }
        long long at_ms = (long long)((took_t - pause_t) / 1000000LL);
        uint64_t played = ((struct mock_out *)s2->orig)->presented;
        printf("T19: unread=%d takeover_at=%lld ms reopens=%d mixer_preempts=%d owner_is_second=%d unread_writes=%d "
               "flushed=%llu played=%llu busy=%d\n", unread, at_ms, n_opens - opens0, n_mixer_preempt,
               g_owner_stream == s2, g_unread_writes, (unsigned long long)s2->flushed_frames,
               (unsigned long long)played, g_busy_writes);
        check("T19", unread && took_t && at_ms >= 250 && at_ms < 260 && n_opens - opens0 == 1 &&
                     n_mixer_preempt == 1 && owner_kind() == KIND_MIXER && g_owner_stream == s2 &&
                     g_unread_writes == 0 && s2->flushed_frames > 0 && played == 40 * 441 && g_busy_writes == 0,
              "a second MIXER takes the DAC from a paused MIXER owner at its idle mark, one reopen, no frame lost");
        shim_close_output_stream(&sd.dev, &s2->stream);
    }

    /* T20: music paused on a DIRECT (its PCM stays open, no standby), a second player starts on its own
     * DIRECT (opened unread): it waits, paced, until the first has been idle 250 ms, then takes the device
     * once, with one reopen. T20b: the first player resumes while the second plays: it waits; once the
     * second pauses, it takes the device back at the idle mark and its position counts its stock frames
     * again. T20c: two DIRECT players playing at once: the one holding the device keeps it, no handover */
    reset_globals();
    ds = open_stream(&sd, &dm, 1, 44100);
    for (int i = 0; i < 5; i++) direct_write(ds);
    {
        static struct mock_out dm2;
        int64_t pause_t = g_now;
        struct shim_stream_out *ds2 = open_stream(&sd, &dm2, 1, 44100);
        int unread = (n_errors == 1);   /* the open's E line */
        int opens0 = n_opens;
        int64_t took_t = 0;
        for (int i = 0; i < 60; i++) {
            int64_t start = g_now;
            direct_write(ds2);
            if (!took_t && g_owner_stream == ds2) took_t = start;
        }
        long long at_ms = (long long)((took_t - pause_t) / 1000000LL);
        printf("T20: unread=%d takeover_at=%lld ms direct_preempts=%d reopens=%d owner_is_second=%d unread_writes=%d\n",
               unread, at_ms, n_direct_preempt, n_opens - opens0, g_owner_stream == ds2, g_unread_writes);
        check("T20", unread && took_t && at_ms >= 250 && at_ms < 260 && n_direct_preempt == 1 &&
                     n_opens - opens0 == 1 && owner_kind() == KIND_DIRECT && g_owner_stream == ds2 &&
                     g_unread_writes == 0,
              "a new DIRECT takes the device from a paused DIRECT at the idle mark, once");

        for (int i = 0; i < 50; i++) { direct_write(ds2); direct_write(ds); }
        int kept = (g_owner_stream == ds2 && n_direct_preempt == 1);
        int64_t pause2_t = g_now;
        took_t = 0;
        uint64_t p0 = 0, p1 = 0;
        int after = 0;   /* writes after the takeover write */
        struct bionic_timespec ts;
        for (int i = 0; i < 60; i++) {
            int64_t start = g_now;
            direct_write(ds);
            if (took_t) after++;
            else if (g_owner_stream == ds) {
                took_t = start;
                ds->stream.get_presentation_position(&ds->stream, &p0, &ts);
            }
        }
        ds->stream.get_presentation_position(&ds->stream, &p1, &ts);
        at_ms = (long long)((took_t - pause2_t) / 1000000LL);
        printf("T20b: kept=%d takeback_at=%lld ms direct_preempts=%d owner_is_first=%d position_step=%llu want=%d\n",
               kept, at_ms, n_direct_preempt, g_owner_stream == ds, (unsigned long long)(p1 - p0), after * 441);
        check("T20b", kept && took_t && at_ms >= 250 && at_ms < 260 && n_direct_preempt == 2 &&
                      g_owner_stream == ds && p1 - p0 == (uint64_t)after * 441,
              "the resumed DIRECT waits while the other plays, takes the device back at its idle mark");
        shim_close_output_stream(&sd.dev, &ds2->stream);
    }
    reset_globals();
    ds = open_stream(&sd, &dm, 1, 44100);
    {
        static struct mock_out dm3;
        struct shim_stream_out *ds3 = open_stream(&sd, &dm3, 1, 44100);
        for (int i = 0; i < 100; i++) { direct_write(ds); direct_write(ds3); }
        printf("T20c: direct_preempts=%d owner_is_first=%d first_written=%llu second_written=%llu\n",
               n_direct_preempt, g_owner_stream == ds, (unsigned long long)dm.presented,
               (unsigned long long)dm3.presented);
        check("T20c", n_direct_preempt == 0 && g_owner_stream == ds && dm.presented == 100 * 441 &&
                      dm3.presented == 0,
              "two DIRECT players at once: the one holding the device keeps it, no handover");
        shim_close_output_stream(&sd.dev, &ds3->stream);
    }

    /* T21: two DIRECT players at once (as T20c), then the one holding the device goes to standby (a) or
     * closes (b): the waiting DIRECT takes the device at its next write, without waiting for an idle mark */
    for (int v = 0; v < 2; v++) {
        static struct mock_out dm4;
        reset_globals();
        ds = open_stream(&sd, &dm, 1, 44100);
        struct shim_stream_out *ds4 = open_stream(&sd, &dm4, 1, 44100);
        for (int i = 0; i < 20; i++) { direct_write(ds); direct_write(ds4); }
        int waited = (g_owner_stream == ds && dm4.presented == 0);
        if (v) shim_close_output_stream(&sd.dev, &ds->stream);
        else ds->stream.common.standby(&ds->stream.common);
        direct_write(ds4);
        printf("T21%c: waited=%d owner_is_waiter=%d waiter_written=%llu\n", 'a' + v, waited,
               g_owner_stream == ds4, (unsigned long long)dm4.presented);
        char name[5] = { 'T', '2', '1', (char)('a' + v), 0 };
        check(name, waited && owner_kind() == KIND_DIRECT && g_owner_stream == ds4 && dm4.presented == 441,
              v ? "the waiting DIRECT takes the device at once when the holder closes"
                : "the waiting DIRECT takes the device at once when the holder goes to standby");
        shim_close_output_stream(&sd.dev, &ds4->stream);
    }

    /* T22: three DIRECT players: the first pauses holding the device, the other two write in turn: one of
     * them takes the device at the idle mark, once, and the third keeps waiting (no handover between the
     * two); once the holder pauses, the third takes the device at its idle mark */
    reset_globals();
    ds = open_stream(&sd, &dm, 1, 44100);
    for (int i = 0; i < 5; i++) direct_write(ds);
    {
        static struct mock_out dm5, dm6;
        struct shim_stream_out *ds5 = open_stream(&sd, &dm5, 1, 44100);
        struct shim_stream_out *ds6 = open_stream(&sd, &dm6, 1, 44100);
        for (int i = 0; i < 100; i++) { direct_write(ds5); direct_write(ds6); }
        struct shim_stream_out *holder = g_owner_stream;
        struct shim_stream_out *third = (holder == ds5) ? ds6 : ds5;
        struct mock_out *third_m = (holder == ds5) ? &dm6 : &dm5;
        int one_took = (holder == ds5 || holder == ds6) && n_direct_preempt == 1 && third_m->presented == 0;
        int64_t pause_t = g_now;
        int64_t took_t = 0;
        for (int i = 0; i < 60; i++) {
            int64_t start = g_now;
            direct_write(third);
            if (!took_t && g_owner_stream == third) took_t = start;
        }
        long long at_ms = (long long)((took_t - pause_t) / 1000000LL);
        printf("T22: one_took=%d takeover_at=%lld ms direct_preempts=%d owner_is_third=%d\n",
               one_took, at_ms, n_direct_preempt, g_owner_stream == third);
        check("T22", one_took && took_t && at_ms >= 250 && at_ms < 260 && n_direct_preempt == 2 &&
                     g_owner_stream == third,
              "three DIRECT players: one handover at each idle mark, none while two play");
        shim_close_output_stream(&sd.dev, &ds5->stream);
        shim_close_output_stream(&sd.dev, &ds6->stream);
    }

    /* T23: music paused on a DIRECT, a prompt starts 100 ms later (pushed to the ring, the paused DIRECT
     * still holding the device), a second DIRECT takes the device at the idle mark: the prompt frames
     * waiting in the ring are kept and play in its overlay */
    reset_globals();
    g_mixer_frames = 480;
    g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
    ds = open_stream(&sd, &dm, 1, 44100);
    for (int i = 0; i < 5; i++) direct_write(ds);
    {
        static struct mock_out dm7;
        struct shim_stream_out *ds7 = open_stream(&sd, &dm7, 1, 44100);
        int64_t pause_t = g_now;
        uint32_t ring_before = 0;
        for (int i = 0; i < 60 && g_owner_stream != ds7; i++) {
            int64_t idle = g_now - pause_t;
            if (idle >= 100000000LL && idle < OWNER_IDLE_PREEMPT_NS) mixer_write();
            ring_before = g_ov_count;
            direct_write(ds7);
        }
        uint32_t ring_after = g_ov_count;
        int took = (g_owner_stream == ds7);
        /* The kept frames drain into the DIRECT's output: its own frames are made silent for the drain
         * (as in T12), so a voiced write carries prompt sound */
        for (int i = 0; i < 441 * 2; i++) g_direct_buf[i] = 0;
        int voiced0 = g_direct_voiced;
        for (int i = 0; i < 20 && g_ov_count > 0; i++) direct_write(ds7);
        int voiced = g_direct_voiced - voiced0, drained = (g_ov_count == 0);
        for (int i = 0; i < 441 * 2; i++) g_direct_buf[i] = 5000000;
        g_mixer_active = 1;
        for (int i = 0; i < 30; i++) direct_write(ds7);
        g_mixer_active = 0;
        for (int i = 0; i < 100; i++) direct_write(ds7);
        printf("T23: took=%d ring_before=%u ring_after=%u drained=%d voiced=%d direct_preempts=%d "
               "mixer_preempts=%d left=%u\n", took, ring_before, ring_after, drained, voiced,
               n_direct_preempt, n_mixer_preempt, g_ov_count);
        check("T23", took && n_direct_preempt == 1 && n_mixer_preempt == 0 && ring_before > 0 &&
                     ring_after == ring_before && drained && voiced > 0 && prompt_frames_kept() &&
                     g_ov_count == 0,
              "a DIRECT taking the device from a paused DIRECT keeps the prompt waiting in the ring");
        shim_close_output_stream(&sd.dev, &ds7->stream);
    }

    /* T24: as T23, but the paused DIRECT goes to standby (a) or closes (b) while prompt frames wait in
     * the ring, and a waiting DIRECT writes before the MIXER: it takes the released device, keeps the
     * ring and plays it in its overlay */
    for (int v = 0; v < 2; v++) {
        static struct mock_out dm8;
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        struct shim_stream_out *ds8 = open_stream(&sd, &dm8, 1, 44100);
        int64_t pause_t = g_now;
        uint32_t ring_before = 0;
        int released = 0;
        for (int i = 0; i < 60 && !released; i++) {
            int64_t idle = g_now - pause_t;
            if (idle >= 100000000LL) mixer_write();
            if (idle >= 150000000LL) {
                ring_before = g_ov_count;
                if (v) shim_close_output_stream(&sd.dev, &ds->stream);
                else ds->stream.common.standby(&ds->stream.common);
                released = 1;
            }
            direct_write(ds8);
        }
        uint32_t ring_after = g_ov_count;
        int took = (owner_kind() == KIND_DIRECT && g_owner_stream == ds8);
        for (int i = 0; i < 441 * 2; i++) g_direct_buf[i] = 0;              /* as T23 */
        int voiced0 = g_direct_voiced;
        for (int i = 0; i < 20 && g_ov_count > 0; i++) direct_write(ds8);
        int voiced = g_direct_voiced - voiced0, drained = (g_ov_count == 0);
        for (int i = 0; i < 441 * 2; i++) g_direct_buf[i] = 5000000;
        g_mixer_active = 1;
        for (int i = 0; i < 30; i++) direct_write(ds8);
        g_mixer_active = 0;
        for (int i = 0; i < 100; i++) direct_write(ds8);
        printf("T24%c: took=%d ring_before=%u ring_after=%u drained=%d voiced=%d direct_preempts=%d "
               "mixer_preempts=%d left=%u\n", 'a' + v, took, ring_before, ring_after, drained, voiced,
               n_direct_preempt, n_mixer_preempt, g_ov_count);
        char name[5] = { 'T', '2', '4', (char)('a' + v), 0 };
        check(name, released && took && n_direct_preempt == 0 && n_mixer_preempt == 0 && ring_before > 0 &&
                    ring_after == ring_before && drained && voiced > 0 && prompt_frames_kept() &&
                    g_ov_count == 0,
              v ? "a DIRECT taking the device after the holder closed keeps the prompt waiting in the ring"
                : "a DIRECT taking the device after the holder went to standby keeps the prompt waiting in the ring");
        shim_close_output_stream(&sd.dev, &ds8->stream);
        if (!v) shim_close_output_stream(&sd.dev, &ds->stream);
    }

    /* T25: Android Auto's MIXER (48 kHz) holds the DAC writing silence; a prompt opens a second MIXER
     * (192 kHz, profile unread) and plays for 1 s: it is mixed into the first's output, which keeps the
     * device: no handover, no reopen, no busy write, no position error; once the prompt stops, the overlay
     * ends. T25b: the same over music: the music is ducked during the prompt */
    for (int v = 0; v < 2; v++) {
        static struct mock_out am;
        reset_globals();
        struct shim_stream_out *aa = open_stream(&sd, &am, 0, 48000);
        const int32_t *aabuf = v ? g_mixer_buf : g_silence_buf;
        for (int i = 0; i < 20; i++) stream_write(aa, aabuf, 480);
        g_mixer_frames = 1920;
        g_mixer_shim = open_stream(&sd, &mm, 0, 192000);
        int unread = (n_errors == 1);   /* the open's E line */
        int opens0 = n_opens, voiced0 = am.voiced;
        double min_duck = 1.0;
        g_mixer_active = 1;
        for (int i = 0; i < 100; i++) {
            stream_write(aa, aabuf, 480);
            read_position(aa);
            read_position(g_mixer_shim);
            if (g_ov_duck_gain < min_duck) min_duck = g_ov_duck_gain;
        }
        g_mixer_active = 0;
        int voiced = am.voiced - voiced0, kept = prompt_frames_kept();
        for (int i = 0; i < 100; i++) stream_write(aa, aabuf, 480);
        printf("T25%s: unread=%d reopens=%d mixer_preempts=%d owner_is_aa=%d busy=%d pos_errors=%d voiced=%d "
               "min_duck=%.2f prompt=%llu ring_in=%llu hw_written=%llu end_state=%d end_duck=%.2f\n", v ? "b" : "",
               unread, n_opens - opens0, n_mixer_preempt, g_owner_stream == aa, g_busy_writes, g_pos_errors, voiced,
               min_duck, (unsigned long long)g_prompt_written, (unsigned long long)g_ring_in,
               (unsigned long long)g_mixer_hw_written, (int)g_ov_state, g_ov_duck_gain);
        check(v ? "T25b" : "T25", unread && n_opens == opens0 && n_mixer_preempt == 0 && g_owner_stream == aa &&
                     g_busy_writes == 0 && g_pos_errors == 0 && voiced > 0 && kept && g_mixer_hw_written == 0 &&
                     (v ? min_duck < 0.31 : 1) && g_ov_state == OV_IDLE && g_ov_duck_gain == 1.0,
              v ? "a prompt over Android Auto's music is mixed in and ducks it; no handover"
                : "a prompt while Android Auto's MIXER writes silence is mixed into its output; no handover");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &aa->stream);
    }

    /* T25c: as T25, but the Android Auto MIXER goes to standby during the prompt (c), or stops writing
     * without standby (d): the prompt's MIXER takes the device (at once, or at the 250 ms idle mark), with
     * one reopen, and the frames waiting in the ring play first: none lost, no busy write */
    for (int v = 0; v < 2; v++) {
        static struct mock_out am;
        reset_globals();
        struct shim_stream_out *aa = open_stream(&sd, &am, 0, 48000);
        for (int i = 0; i < 20; i++) stream_write(aa, g_silence_buf, 480);
        g_mixer_frames = 1920;
        g_mixer_shim = open_stream(&sd, &mm, 0, 192000);
        int opens0 = n_opens;
        g_mixer_active = 1;
        for (int i = 0; i < 30; i++) stream_write(aa, g_silence_buf, 480);
        g_mixer_active = 0;
        if (!v) aa->stream.common.standby(&aa->stream.common);
        int64_t stop_t = g_now, took_t = 0;
        for (int i = 0; i < 60; i++) {
            int64_t start = g_now;
            mixer_write();
            if (!took_t && g_owner_stream == g_mixer_shim) took_t = start;
        }
        long long at_ms = (long long)((took_t - stop_t) / 1000000LL);
        printf("T25%c: takeover_at=%lld ms reopens=%d mixer_preempts=%d busy=%d flushed=%llu prompt=%llu "
               "hw_written=%llu ring_in=%llu\n", 'c' + v, at_ms, n_opens - opens0, n_mixer_preempt, g_busy_writes,
               (unsigned long long)g_mixer_shim->flushed_frames, (unsigned long long)g_prompt_written,
               (unsigned long long)g_mixer_hw_written, (unsigned long long)g_ring_in);
        char name[5] = { 'T', '2', '5', (char)('c' + v), 0 };
        check(name, took_t && (v ? at_ms >= 250 && at_ms < 260 : at_ms == 0) && n_opens - opens0 == 1 &&
                    n_mixer_preempt == v && g_busy_writes == 0 && g_mixer_shim->flushed_frames > 0 &&
                    g_unread_writes == 0 && prompt_frames_kept(),
              v ? "the prompt takes the device from a paused Android Auto MIXER at its idle mark, nothing lost"
                : "the prompt takes the device when the Android Auto MIXER goes to standby, nothing lost");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &aa->stream);
    }

    /* T25e: the reversed order: the prompt's MIXER (192 kHz) holds the DAC, then Android Auto's music opens
     * a MIXER (48 kHz, unread) and plays: it is mixed into the prompt's output; once the prompt's MIXER goes
     * to standby, the music takes the device with one reopen, its waiting frames first: none lost */
    {
        static struct mock_out tm, am;
        reset_globals();
        struct shim_stream_out *tone = open_stream(&sd, &tm, 0, 192000);
        for (int i = 0; i < 5; i++) stream_write(tone, g_mixer_buf, 1920);
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &am, 0, 48000);   /* the nested MIXER is Android Auto's here */
        int unread = (n_errors == 1);
        int opens0 = n_opens, reached_active = 0;
        g_mixer_active = 1;
        for (int i = 0; i < 100; i++) {
            stream_write(tone, g_mixer_buf, 1920);
            read_position(tone);
            read_position(g_mixer_shim);
            if (g_ov_state == OV_ACTIVE) reached_active = 1;
        }
        g_mixer_active = 0;
        int owner_kept = (g_owner_stream == tone);
        tone->stream.common.standby(&tone->stream.common);
        for (int i = 0; i < 20; i++) mixer_write();
        printf("T25e: unread=%d owner_kept=%d overlay_active=%d reopens=%d mixer_preempts=%d busy=%d pos_errors=%d "
               "owner_is_aa=%d flushed=%llu\n", unread, owner_kept, reached_active, n_opens - opens0,
               n_mixer_preempt, g_busy_writes, g_pos_errors, g_owner_stream == g_mixer_shim,
               (unsigned long long)g_mixer_shim->flushed_frames);
        check("T25e", unread && owner_kept && reached_active && n_opens - opens0 == 1 && n_mixer_preempt == 0 &&
                      g_busy_writes == 0 && g_pos_errors == 0 && g_owner_stream == g_mixer_shim &&
                      g_mixer_shim->flushed_frames > 0 && g_unread_writes == 0 && prompt_frames_kept(),
              "music starting during a prompt is mixed into the prompt's output, then takes the device; none lost");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &tone->stream);
    }

    /* T25f: music on a DIRECT, two prompt MIXERs at different rates (48 and 192 kHz) play at once: the
     * first to sound owns the ring, the other is not pushed, so the ring is never cleared by a rate change
     * and every frame of the first enters it */
    {
        static struct mock_out m2;
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        struct shim_stream_out *p2 = open_stream(&sd, &m2, 0, 192000);
        ds = open_stream(&sd, &dm, 1, 44100);
        direct_write(ds);
        g_mixer2_shim = p2;
        g_mixer2_frames = 1920;
        g_mixer_active = 1;
        int reached_active = 0;
        for (int i = 0; i < 100; i++) {
            direct_write(ds);
            if (g_ov_state == OV_ACTIVE) reached_active = 1;
        }
        g_mixer_active = 0;
        printf("T25f: overlay_active=%d second_ring_changes=%d ring_rate=%u mixer_preempts=%d busy=%d prompt=%llu "
               "ring_in=%llu\n", reached_active, g_mixer2_ring_changes, g_ov_rate, n_mixer_preempt, g_busy_writes,
               (unsigned long long)g_prompt_written, (unsigned long long)g_ring_in);
        check("T25f", reached_active && g_mixer2_ring_changes == 0 && g_ov_rate == 48000 && n_mixer_preempt == 0 &&
                      g_busy_writes == 0 && g_owner_stream == ds && prompt_frames_kept(),
              "two prompts at different rates over music: one ring source, the ring never cleared");
        g_mixer2_shim = NULL;
        shim_close_output_stream(&sd.dev, &p2->stream);
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &ds->stream);
    }

    /* T26: two prompts one after the other on two MIXERs, over music on a DIRECT (T26), over Android Auto's
     * MIXER writing silence (T26b), and with the second at another rate over music (T26c): the first sounds
     * 500 ms, then writes silence; the second sounds 500 ms from 100 ms after the first's sound ended (T26c:
     * 350 ms, once the first has finished): every frame of the second enters the ring */
    for (int v = 0; v < 3; v++) {
        static struct mock_out pa, pb, own;
        reset_globals();
        uint32_t b_frames = v == 2 ? 1920 : 480;
        int b_start = v == 2 ? 85 : 60;
        struct shim_stream_out *pA = open_stream(&sd, &pa, 0, 48000);
        struct shim_stream_out *pB = open_stream(&sd, &pb, 0, b_frames * 100);
        struct shim_stream_out *o = open_stream(&sd, &own, v != 1, v == 1 ? 48000 : 44100);
        uint64_t b_given = 0, b_in = 0;
        for (int i = 0; i < 200; i++) {
            if (v == 1) stream_write(o, g_silence_buf, 480); else direct_write(o);
            g_nested = 1;   /* both prompt threads write while the owner plays */
            stream_write(pA, i < 50 ? g_mixer_buf : g_silence_buf, 480);
            int sound = i >= b_start && i < b_start + 50;
            uint32_t before = g_ov_count;
            stream_write(pB, sound ? g_mixer_buf : g_silence_buf, b_frames);
            if (sound) {
                b_given += b_frames;
                if (g_ov_count > before) b_in += g_ov_count - before;
            }
            g_nested = 0;
        }
        printf("T26%s: owner_kept=%d second_given=%llu second_in_ring=%llu mixer_preempts=%d busy=%d end_state=%d\n",
               v == 0 ? "" : v == 1 ? "b" : "c", g_owner_stream == o, (unsigned long long)b_given,
               (unsigned long long)b_in, n_mixer_preempt, g_busy_writes, (int)g_ov_state);
        check(v == 0 ? "T26" : v == 1 ? "T26b" : "T26c",
              g_owner_stream == o && b_given == 50 * b_frames && b_in == b_given && n_mixer_preempt == 0 &&
              g_busy_writes == 0 && g_ov_state == OV_IDLE,
              v == 0 ? "a second prompt after the first, over music: none of its start lost"
              : v == 1 ? "a second prompt after the first, over Android Auto's MIXER: none of its start lost"
                       : "a second prompt at another rate once the first has finished: none of its start lost");
        shim_close_output_stream(&sd.dev, &pA->stream);
        shim_close_output_stream(&sd.dev, &pB->stream);
        shim_close_output_stream(&sd.dev, &o->stream);
    }

    /* T27: Android Auto's MIXER (48 kHz) holds the DAC writing silence while a prompt MIXER (48 kHz) plays in
     * its overlay; music starts on a DIRECT: it takes the device at once, the prompt's frames waiting in the
     * ring are kept, and the prompt goes on in the DIRECT's overlay: none dropped, no busy write */
    {
        static struct mock_out am;
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        struct shim_stream_out *aa = open_stream(&sd, &am, 0, 48000);
        ds = open_stream(&sd, &dm, 1, 44100);
        stream_write(aa, g_silence_buf, 480);
        g_mixer_active = 1;
        for (int i = 0; i < 30; i++) stream_write(aa, g_silence_buf, 480);
        g_mixer_active = 0;
        uint32_t ring_before = g_ov_count;
        direct_write(ds);   /* the takeover: no prompt write during it */
        uint32_t ring_after = g_ov_count;
        int took = (g_owner_stream == ds), reached_active = 0;
        g_mixer_active = 1;
        for (int i = 0; i < 100; i++) {
            direct_write(ds);
            if (g_ov_state == OV_ACTIVE) reached_active = 1;
        }
        g_mixer_active = 0;
        for (int i = 0; i < 100; i++) direct_write(ds);
        printf("T27: took=%d ring_before=%u ring_after=%u overlay_active=%d direct_preempts=%d mixer_preempts=%d "
               "busy=%d hw_written=%llu left=%u\n", took, ring_before, ring_after, reached_active, n_direct_preempt,
               n_mixer_preempt, g_busy_writes, (unsigned long long)g_mixer_hw_written, g_ov_count);
        check("T27", took && ring_before > 0 && ring_after == ring_before && reached_active && n_direct_preempt == 1 &&
                     n_mixer_preempt == 0 && g_busy_writes == 0 && g_mixer_hw_written == 0 && prompt_frames_kept() &&
                     g_ov_count == 0 && g_owner_stream == ds,
              "music taking the device from Android Auto's MIXER keeps the prompt playing in its overlay");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &aa->stream);
        shim_close_output_stream(&sd.dev, &ds->stream);
    }

    /* T28: music on a DIRECT pauses while a prompt plays; the prompt's MIXER takes the device at the idle mark
     * and flushes its waiting frames; the music resumes during the first flushed chunk: the flush stops there
     * (no further write to the PCM the DIRECT now holds) and the rest of the prompt plays in the DIRECT's
     * overlay. The prompt's write in flight finds the PCM busy (one busy write) */
    {
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        g_resume_direct = ds;
        for (int i = 0; i < 40 && !n_mixer_preempt; i++) mixer_write();
        uint32_t left = g_ov_count;
        uint64_t flushed = g_mixer_shim->flushed_frames;
        int busy = g_busy_writes;
        uint64_t ring_in0 = g_ring_in;
        g_mixer_active = 1;
        for (int i = 0; i < 30; i++) direct_write(ds);
        g_mixer_active = 0;
        for (int i = 0; i < 100; i++) direct_write(ds);
        printf("T28: mixer_preempts=%d direct_preempts=%d flushed=%llu busy=%d left=%u owner_is_direct=%d "
               "pushed_after=%llu end_left=%u\n", n_mixer_preempt, n_direct_preempt, (unsigned long long)flushed,
               busy, left, g_owner_stream == ds, (unsigned long long)(g_ring_in - ring_in0), g_ov_count);
        check("T28", n_mixer_preempt == 1 && n_direct_preempt == 1 && flushed == 1024 && busy == 1 && left > 0 &&
                     g_owner_stream == ds && g_ring_in > ring_in0 && g_ov_count == 0 && g_busy_writes == 1,
              "the flush stops when the music resumes; the rest of the prompt plays over the music");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &ds->stream);
    }

    /* T29: music on a DIRECT pauses while a prompt (48 kHz) plays; the prompt's MIXER goes to standby with its
     * frames waiting in the ring; another MIXER (44.1 kHz, writing silence) takes the device at the idle mark:
     * it does not flush frames that are not its own; they play in its overlay */
    {
        static struct mock_out m2;
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        struct shim_stream_out *c = open_stream(&sd, &m2, 0, 44100);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        for (int i = 0; i < 15; i++) mixer_write();   /* 150 ms of the prompt waits in the ring */
        g_mixer_shim->stream.common.standby(&g_mixer_shim->stream.common);
        uint32_t ring = g_ov_count;
        g_now += 120000000LL;   /* past the DIRECT's idle mark */
        for (int i = 0; i < 50; i++) stream_write(c, g_silence_buf, 441);
        printf("T29: ring=%u owner_is_second=%d mixer_preempts=%d flushed=%llu voiced=%d busy=%d left=%u\n", ring,
               g_owner_stream == c, n_mixer_preempt, (unsigned long long)c->flushed_frames, m2.voiced, g_busy_writes,
               g_ov_count);
        check("T29", ring > 0 && g_owner_stream == c && n_mixer_preempt == 1 && c->flushed_frames == 0 &&
                     m2.voiced > 0 && g_busy_writes == 0 && g_ov_count == 0,
              "a MIXER taking the device keeps another MIXER's waiting frames in its overlay, never flushes them");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &c->stream);
        shim_close_output_stream(&sd.dev, &ds->stream);
    }

    /* T30: music on a DIRECT pauses; a MIXER c (48 kHz) sounds 150 ms, then writes silence and takes the
     * device at the idle mark with its frames waiting in the ring; during its flush the prompt MIXER
     * (48 kHz) sounds a few writes and takes the ring: the flush stops after its first chunk, never
     * writing the prompt's frames at full gain; the rest plays in c's overlay */
    {
        static struct mock_out m3;
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        struct shim_stream_out *c = open_stream(&sd, &m3, 0, 48000);
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 5; i++) direct_write(ds);
        for (int i = 0; i < 60 && g_owner_stream != c; i++) {
            stream_write(c, i < 15 ? g_mixer_buf : g_silence_buf, 480);
            if (i == 20) { g_mixer_active = 1; g_mixer_ticks_left = 3; }   /* sounds inside c's stock writes */
        }
        int took = (g_owner_stream == c), src_prompt = (g_ov_source == g_mixer_shim);
        uint64_t flushed = c->flushed_frames;
        int voiced0 = m3.voiced;
        for (int i = 0; i < 100 && g_ov_count > 0; i++) stream_write(c, g_silence_buf, 480);
        int voiced = m3.voiced - voiced0;
        printf("T30: took=%d flushed=%llu src_is_prompt=%d prompt_given=%llu prompt_ring_in=%llu left=%u voiced=%d "
               "busy=%d\n", took, (unsigned long long)flushed, src_prompt, (unsigned long long)g_prompt_written,
               (unsigned long long)g_ring_in, g_ov_count, voiced, g_busy_writes);
        check("T30", took && flushed == 1024 && src_prompt && g_prompt_written > 0 && prompt_frames_kept() &&
                     g_ov_count == 0 && voiced > 0 && g_busy_writes == 0,
              "a flush stops when another MIXER's sound takes the ring; the prompt plays in the overlay");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &c->stream);
        shim_close_output_stream(&sd.dev, &ds->stream);
    }

    /* T13: sample values of the conversions and of the overlay sum */
    {
        int32_t out[4];
        const int16_t s16[4] = { 32767, -32768, 1, -1 };
        convert_to_s32(out, s16, AUDIO_FORMAT_PCM_16_BIT, 4);
        int ok16 = out[0] == 0x7fff0000 && out[1] == (int32_t)0x80000000 && out[2] == 0x10000 && out[3] == -65536;
        /* 24-bit packed, little endian: 0x7fffff, 0x800000, 0x000001, 0xffffff */
        const uint8_t s24[12] = { 0xff, 0xff, 0x7f, 0x00, 0x00, 0x80, 0x01, 0x00, 0x00, 0xff, 0xff, 0xff };
        convert_to_s32(out, s24, AUDIO_FORMAT_PCM_24_BIT_PACKED, 4);
        int ok24 = out[0] == 0x7fffff00 && out[1] == (int32_t)0x80000000 && out[2] == 0x100 && out[3] == -256;
        /* float: 0.5 and -0.25 exact, 2^-31 is one step, 1.0 and below -1.0 clip */
        const float sf[4] = { 0.5f, -0.25f, 1.0f / 2147483648.0f, 1.0f };
        convert_to_s32(out, sf, AUDIO_FORMAT_PCM_FLOAT, 4);
        int okf = out[0] == 0x40000000 && out[1] == (int32_t)0xe0000000 && out[2] == 1 && out[3] == 0x7fffffff;
        const float sf2[2] = { -1.5f, -1.0f };
        convert_to_s32(out, sf2, AUDIO_FORMAT_PCM_FLOAT, 2);
        okf = okf && out[0] == (int32_t)0x80000000 && out[1] == (int32_t)0x80000000;
        printf("T13: s16=%d s24=%d float=%d\n", ok16, ok24, okf);
        check("T13", ok16 && ok24 && okf, "16-bit, 24-bit packed and float convert to the exact S32 values");

        /* T14: full-scale music under a full-scale prompt at the start of the duck: the sum is above
         * full scale and saturates instead of wrapping */
        reset_globals();
        for (uint32_t i = 0; i < 8; i++) { g_ov_ring[i * 2] = 0x7fffffff; g_ov_ring[i * 2 + 1] = (int32_t)0x80000000; }
        g_ov_write = 8; g_ov_count = 8; g_ov_rate = 48000; g_ov_state = OV_ACTIVE;
        int32_t mix[8] = { 0x7fffffff, (int32_t)0x80000000, 0x7fffffff, (int32_t)0x80000000,
                           0x7fffffff, (int32_t)0x80000000, 0x7fffffff, (int32_t)0x80000000 };
        overlay_mix_onto_s32_locked(mix, 4, 2, 48000);
        int sat = 1;
        for (int i = 0; i < 4; i++) sat = sat && mix[i * 2] == 0x7fffffff && mix[i * 2 + 1] == (int32_t)0x80000000;
        printf("T14: duck=%.4f voice=%.4f saturated=%d\n", g_ov_duck_gain, g_ov_voice_gain, sat);
        check("T14", sat && g_ov_duck_gain + g_ov_voice_gain > 1.0, "the overlay sum saturates at full scale");
        reset_globals();
    }

    /* T31: prompt over music (as T1), the MIXER's first diverted write cannot allocate its conversion buffer:
     * nothing enters the ring, but the write still counts in the MIXER's reported position */
    {
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        ds = open_stream(&sd, &dm, 1, 44100);
        direct_write(ds);
        g_realloc_fail = 1;
        mixer_write();
        g_realloc_fail = 0;
        uint64_t pos = 0;
        struct bionic_timespec ts;
        int r = g_mixer_shim->stream.get_presentation_position(&g_mixer_shim->stream, &pos, &ts);
        printf("T31: owner=%d ring=%u diverted=%d r=%d pos=%llu\n", owner_kind(), g_ov_count,
               (int)g_mixer_shim->diverted_active, r, (unsigned long long)pos);
        check("T31", owner_kind() == KIND_DIRECT && g_ov_count == 0 && g_mixer_shim->diverted_active && r == 0 &&
                     pos == g_mixer_frames,
              "a diverted write whose buffer cannot be allocated still counts in the position");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &ds->stream);
        reset_globals();
    }
#ifdef USB_HIFI_DIAG
    /* D1-D6: the diagnostic build. D1: each test file of make_bitperfect_test.py gives the CRC the
     * generator prints, through the DIRECT and the MIXER path (the MIXER starts 0.5 s and 123 frames
     * before the block, the DIRECT a second before it), and no write is late. The client formats cover
     * every conversion and the S32 pass-through (a 24-bit file as PCM_32 is sample << 8) */
    {
        static const struct { int bits; uint32_t rate; uint32_t seed; unsigned crc; uint32_t fmt[2]; } files[3] = {
            /* the CRCs make_bitperfect_test.py prints; fmt: { MIXER, DIRECT } */
            { 16, 44100, 0x9E3779B9U, 0xe3444387U, { AUDIO_FORMAT_PCM_16_BIT, AUDIO_FORMAT_PCM_16_BIT } },
            { 24, 96000, 0x7F4A7C15U, 0x80152899U, { AUDIO_FORMAT_PCM_FLOAT, AUDIO_FORMAT_PCM_24_BIT_PACKED } },
            { 24, 44100, 0x2545F491U, 0x80e42598U, { AUDIO_FORMAT_PCM_FLOAT, AUDIO_FORMAT_PCM_32_BIT } },
        };
        static struct mock_out bm;
        struct shim_stream_out *s;
        int all_ok = 1;
        for (int fi = 0; fi < 3; fi++) {
            bp_noise_block(files[fi].bits, files[fi].seed);
            for (int direct = 1; direct >= 0; direct--) {
                uint32_t rate = files[fi].rate;
                uint32_t fmt = files[fi].fmt[direct];
                reset_globals();
                s = open_stream_fmt(&sd, &bm, direct, rate, fmt);
                bp_play(s, fmt, files[fi].bits, rate, direct ? rate : rate / 2 + 123, 0);
                bp_parse();
                int ok = n_crc_lines == 1 && bp_crc == files[fi].crc && bp_frames == DIAG_CRC_WINDOW_FRAMES &&
                         bp_rate == rate && strcmp(bp_kind, direct ? "DIRECT" : "MIXER") == 0 &&
                         strcmp(bp_overlay, "no") == 0 && n_late_lines == 0;
                printf("D1: %d-bit %u Hz fmt=%u %s: lines=%d crc=%08x expect=%08x frames=%u overlay=%s late=%d\n",
                       files[fi].bits, rate, fmt, bp_kind, n_crc_lines, bp_crc, files[fi].crc, bp_frames,
                       bp_overlay, n_late_lines);
                all_ok = all_ok && ok;
                shim_close_output_stream(&sd.dev, &s->stream);
            }
        }
        check("D1", all_ok, "each test file gives the generator's CRC through the DIRECT and the MIXER path");

        /* D2: one sample of the block changed by one step: another CRC */
        bp_noise_block(16, files[0].seed);
        g_bp_block[2 * 1000 + 1] += 1;
        reset_globals();
        s = open_stream_fmt(&sd, &bm, 1, 44100, AUDIO_FORMAT_PCM_16_BIT);
        bp_play(s, AUDIO_FORMAT_PCM_16_BIT, 16, 44100, 44100, 0);
        bp_parse();
        printf("D2: lines=%d crc=%08x frames=%u\n", n_crc_lines, bp_crc, bp_frames);
        check("D2", n_crc_lines == 1 && bp_frames == DIAG_CRC_WINDOW_FRAMES && bp_crc != files[0].crc,
              "one changed sample changes the CRC");
        shim_close_output_stream(&sd.dev, &s->stream);

        /* D3: less than half a second of silence before the block: no window */
        bp_noise_block(16, files[0].seed);
        reset_globals();
        s = open_stream_fmt(&sd, &bm, 1, 44100, AUDIO_FORMAT_PCM_16_BIT);
        bp_play(s, AUDIO_FORMAT_PCM_16_BIT, 16, 44100, 44100 * 4 / 10, 0);
        printf("D3: lines=%d\n", n_crc_lines);
        check("D3", n_crc_lines == 0, "a zero run under half a second opens no window");
        shim_close_output_stream(&sd.dev, &s->stream);

        /* D4: a prompt sounds during the block: the line says overlay=yes and the CRC differs */
        reset_globals();
        g_mixer_frames = 480;
        g_mixer_shim = open_stream(&sd, &mm, 0, 48000);
        s = open_stream_fmt(&sd, &bm, 1, 44100, AUDIO_FORMAT_PCM_16_BIT);
        bp_play(s, AUDIO_FORMAT_PCM_16_BIT, 16, 44100, 44100, 1);
        bp_parse();
        printf("D4: lines=%d crc=%08x overlay=%s prompt=%llu\n", n_crc_lines, bp_crc, bp_overlay,
               (unsigned long long)g_prompt_written);
        check("D4", n_crc_lines == 1 && strcmp(bp_overlay, "yes") == 0 && bp_crc != files[0].crc &&
                    g_prompt_written > 0,
              "a prompt during the window is shown (overlay=yes)");
        shim_close_output_stream(&sd.dev, &g_mixer_shim->stream);
        shim_close_output_stream(&sd.dev, &s->stream);

        /* D5: late writes (S32 DIRECT, 10 ms writes): quiet in steady playback, also for a short write
         * that blocks a whole period (the mock's clock moves in 10 ms steps; its HAL buffer is 448 frames);
         * a summary at once for the first late write, then at most one per second; a write that takes long
         * (a PCM reopen) counts; a gap of a pause (>= 250 ms) does not */
        reset_globals();
        ds = open_stream(&sd, &dm, 1, 44100);
        for (int i = 0; i < 100; i++) direct_write(ds);
        stream_write(ds, g_direct_buf, 100);
        for (int i = 0; i < 10; i++) direct_write(ds);
        int quiet0 = n_late_lines == 0;
        g_now += 30000000LL; direct_write(ds);
        int first_at_once = n_late_lines == 1;
        g_now += 40000000LL; direct_write(ds);
        g_now += 20000000LL; direct_write(ds);
        int capped = n_late_lines == 1;
        for (int i = 0; i < 100; i++) direct_write(ds);
        dm.standby = 1; direct_write(ds);
        for (int i = 0; i < 100; i++) direct_write(ds);
        g_now += 300000000LL; direct_write(ds);
        for (int i = 0; i < 200; i++) direct_write(ds);
        printf("D5: quiet0=%d first_at_once=%d capped=%d lines=%d\n", quiet0, first_at_once, capped, n_late_lines);
        int lines_ok = n_late_lines == 3;
        lines_ok = late_is(0, 1, 30, 10) && lines_ok;
        lines_ok = late_is(1, 2, 40, 10) && lines_ok;
        lines_ok = late_is(2, 1, 0, 140) && lines_ok;
        check("D5", quiet0 && first_at_once && capped && lines_ok,
              "late writes give one summary per second at most, and none in steady playback or for a pause");
        shim_close_output_stream(&sd.dev, &ds->stream);

        /* D6: playback restarts mid-block (50000 frames, then silence), then the whole block plays: one
         * line, with the generator's CRC (the first window is dropped, the second one opens) */
        reset_globals();
        s = open_stream_fmt(&sd, &bm, 1, 44100, AUDIO_FORMAT_PCM_16_BIT);
        bp_noise_block(16, files[0].seed);
        memset(g_bp_block + 50000 * 2, 0, (DIAG_CRC_WINDOW_FRAMES - 50000) * 2 * sizeof g_bp_block[0]);
        bp_play(s, AUDIO_FORMAT_PCM_16_BIT, 16, 44100, 44100, 0);
        bp_noise_block(16, files[0].seed);
        bp_play(s, AUDIO_FORMAT_PCM_16_BIT, 16, 44100, 0, 0);
        bp_parse();
        printf("D6: lines=%d crc=%08x expect=%08x frames=%u\n", n_crc_lines, bp_crc, files[0].crc, bp_frames);
        check("D6", n_crc_lines == 1 && bp_crc == files[0].crc && bp_frames == DIAG_CRC_WINDOW_FRAMES,
              "a restart mid-block drops the open window and the next block gets its own");
        shim_close_output_stream(&sd.dev, &s->stream);
    }
#endif
    printf("%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails ? 1 : 0;
}
