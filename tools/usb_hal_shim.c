/*
 * usb_hal_shim.c — 32-bit USB Audio HAL wrapper for UIS7870 / Android 13 (HIDL 7.1)
 *
 * Loaded by 32-bit android.hardware.audio.service in place of /vendor/lib/hw/audio.usb.default.so,
 * delegating hardware I/O to the stock HAL staged at /vendor/lib/hw/audio.usb.orig.so.
 *
 * Responsibilities:
 *   1. Format promotion for S32_LE-only USB DACs:
 *      Advertises PCM_24_BIT_PACKED, PCM_FLOAT, and PCM_16_BIT alongside PCM_32_BIT on S32_LE
 *      output ports, and packs those formats losslessly into S32_LE before calling orig->write().
 *      Pre-mutates PCM_FLOAT -> PCM_32_BIT before calling stock open_output_stream() because
 *      32-bit stock audio.usb.default.so calls __android_log_assert on 0x5 (0x2774 -> 0x2916).
 *   2. On-demand MIXER -> owner audio overlay (S32_LE hardware only):
 *      When a stream (a DIRECT, or another MIXER) owns the single ALSA playback substream,
 *      non-silent MIXER writes (navigation prompts, alerts) enter a 40 ms pre-buffer; the owner
 *      pre-ducks during the ~20 ms the pre-buffer takes to fill (about 2 owner writes, fitting the
 *      15 ms attack to 0.30 / -10.5 dB before voice onset). Once pre-buffered, voice is linearly
 *      resampled to the owner's rate and summed at 0.70 (-3.1 dB) onto the 0.30 ducked owner buffer
 *      (sum <= 1.00 headroom). While OV_IDLE and duck gain == 1.0, the owner takes the bit-perfect
 *      fast path.
 *   3. Explicit ALSA playback ownership handoff between DIRECT and MIXER via standby():
 *      - When DIRECT goes idle (e.g. podcast/music paused on focus loss), MIXER preempts DIRECT
 *        once DIRECT is outside the stock write and its last write ended >= 250 ms ago, and
 *        flushes any unread ring frames through MIXER hardware first so opening words are not lost.
 *        A DIRECT write in progress (including its PCM reopen) is never idle.
 *      - When DIRECT resumes, it preempts MIXER via standby() and takes back ownership; MIXER
 *        audio then goes to the overlay until DIRECT is idle again.
 *      - A DIRECT stream takes the device from another DIRECT under the same idle rule; until then
 *        its writes are paced and discarded, so two players playing at once never alternate.
 *      - A MIXER takes the device from another MIXER under the same idle rule; until then its sound
 *        goes to the overlay of the owning MIXER as it does with a DIRECT owner, so two mixer outputs
 *        never take the device from each other. The ring has one source at a time: a second MIXER
 *        sounding while the source sounds is paced and discarded; it becomes the source once the
 *        source's sound has ended, or at the same rate while the source writes silence.
 *   4. Deferred reopen of a stream opened while the DAC's single PCM was busy:
 *      The stock open then cannot read the DAC's profile, and the stream could not play. The shim
 *      reports the requested rate, channels and format, diverts the writes as above, and reopens
 *      the stock stream at the stream's first takeover of the device (at most REOPEN_MAX_TRIES tries,
 *      at least REOPEN_RETRY_NS apart).
 *   5. Diagnostic build only (USB_HIFI_DIAG, build_usb_shim.py --diag): a CRC-32 of the owning stream's
 *      S32 bytes after a zero run (the bit-perfect test) and a rate-capped late-write summary in logcat.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __LP64__
#error "This shim targets 32-bit android.hardware.audio.service (armeabi-v7a) only."
#endif

/* ---- Bionic libc / libdl / liblog declarations (armeabi-v7a LP32) ---- */
extern void *malloc(size_t size);
extern void *calloc(size_t nmemb, size_t size);
extern void *realloc(void *ptr, size_t size);
extern void free(void *ptr);
extern void *memcpy(void *dst, const void *src, size_t n);
extern size_t strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern char *strstr(const char *haystack, const char *needle);
extern int usleep(uint32_t usec);

#define CLOCK_MONOTONIC 1
struct bionic_timespec {
    long tv_sec;  /* 32-bit on Android LP32 bionic */
    long tv_nsec;
};
extern int clock_gettime(int clk_id, struct bionic_timespec *tp);

/*
 * On Android LP32 bionic (bionic/libc/include/dlfcn.h):
 *   RTLD_NOW   = 0x00000
 *   RTLD_LOCAL = 0x00000
 *   RTLD_GLOBAL = 0x00002 (NOT RTLD_NOW as on LP64/glibc!)
 */
#define BIONIC_LP32_RTLD_NOW_LOCAL 0
extern void *dlopen(const char *filename, int flags);
extern void *dlsym(void *handle, const char *symbol);
extern int dlclose(void *handle);
extern char *dlerror(void);

/* On Android LP32 bionic, pthread_mutex_t is { int32_t value; } where 0 == PTHREAD_MUTEX_INITIALIZER. */
typedef struct {
    int32_t value;
} bionic_mutex_t;
extern int pthread_mutex_lock(bionic_mutex_t *mutex);
extern int pthread_mutex_unlock(bionic_mutex_t *mutex);

#define ANDROID_LOG_INFO  4
#define ANDROID_LOG_ERROR 6
extern int __android_log_print(int prio, const char *tag, const char *fmt, ...);

#define LOG_TAG "usb_hifi_shim"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define ORIG_HAL_PATH "/vendor/lib/hw/audio.usb.orig.so"

/* ---- Android 13 HAL 7.1 / Audio HAL 3.2 ABI structs (verified against 32-bit ROM binary) ---- */

#define HARDWARE_MODULE_TAG          0x48574d54U
#define AUDIO_MODULE_API_VERSION_0_1 0x0001
#define HARDWARE_HAL_API_VERSION     0x0100

#define AUDIO_FORMAT_DEFAULT           0x00000000U
#define AUDIO_FORMAT_PCM_16_BIT        0x00000001U
#define AUDIO_FORMAT_PCM_32_BIT        0x00000003U
#define AUDIO_FORMAT_PCM_FLOAT         0x00000005U
#define AUDIO_FORMAT_PCM_24_BIT_PACKED 0x00000006U

#define AUDIO_OUTPUT_FLAG_DIRECT       0x00000001U
#define AUDIO_PORT_ROLE_SINK           2
#define AUDIO_PORT_TYPE_DEVICE         1

struct hw_module_t;
struct hw_device_t;

struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id, struct hw_device_t **device);
};

struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    struct hw_module_methods_t *methods;
    void *dso;
    uintptr_t reserved[25];
};

struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uintptr_t reserved[12];
    int (*close)(struct hw_device_t *device);
};

_Static_assert(sizeof(struct hw_module_t) == 128, "32-bit hw_module_t size");
_Static_assert(offsetof(struct hw_device_t, close) == 0x3c, "32-bit hw_device_t.close");
_Static_assert(sizeof(struct hw_device_t) == 0x40, "32-bit hw_device_t size");

struct audio_config_prefix {
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t format;
};

struct audio_profile {
    uint32_t format;
    uint32_t num_sample_rates;
    uint32_t sample_rates[32];
    uint32_t num_channel_masks;
    uint32_t channel_masks[32];
    uint32_t encapsulation_type;
};
_Static_assert(sizeof(struct audio_profile) == 0x110, "audio_profile size must be 0x110");

struct audio_port_v7_prefix {
    int32_t id;
    uint32_t role;
    uint32_t type;
    char name[128];
    uint32_t num_audio_profiles;
    struct audio_profile audio_profiles[32];
};
_Static_assert(offsetof(struct audio_port_v7_prefix, num_audio_profiles) == 0x8c, "port_v7.num_audio_profiles");
_Static_assert(offsetof(struct audio_port_v7_prefix, audio_profiles) == 0x90, "port_v7.audio_profiles");

struct audio_stream {
    uint32_t (*get_sample_rate)(const struct audio_stream *stream);
    int (*set_sample_rate)(struct audio_stream *stream, uint32_t rate);
    size_t (*get_buffer_size)(const struct audio_stream *stream);
    uint32_t (*get_channels)(const struct audio_stream *stream);
    uint32_t (*get_format)(const struct audio_stream *stream);
    int (*set_format)(struct audio_stream *stream, uint32_t format);
    int (*standby)(struct audio_stream *stream);
    int (*dump)(const struct audio_stream *stream, int fd);
    uint32_t (*get_device)(const struct audio_stream *stream);
    int (*set_device)(struct audio_stream *stream, uint32_t device);
    int (*set_parameters)(struct audio_stream *stream, const char *kv_pairs);
    char *(*get_parameters)(const struct audio_stream *stream, const char *keys);
    int (*add_audio_effect)(const struct audio_stream *stream, void *effect);
    int (*remove_audio_effect)(const struct audio_stream *stream, void *effect);
};

struct audio_stream_out {
    struct audio_stream common;
    uint32_t (*get_latency)(const struct audio_stream_out *stream);
    int (*set_volume)(struct audio_stream_out *stream, float left, float right);
    intptr_t (*write)(struct audio_stream_out *stream, const void *buffer, size_t bytes);
    int (*get_render_position)(const struct audio_stream_out *stream, uint32_t *dsp_frames);
    int (*get_next_write_timestamp)(const struct audio_stream_out *stream, int64_t *timestamp);
    int (*set_callback)(struct audio_stream_out *stream, void *cb, void *cookie);
    int (*pause)(struct audio_stream_out *stream);
    int (*resume)(struct audio_stream_out *stream);
    int (*drain)(struct audio_stream_out *stream, int type);
    int (*flush)(struct audio_stream_out *stream);
    int (*get_presentation_position)(const struct audio_stream_out *stream,
                                     uint64_t *frames, void *timestamp);
    void *reserved_ext[16];
};
_Static_assert(offsetof(struct audio_stream_out, get_presentation_position) == 0x60, "32-bit out.get_pres_pos");
_Static_assert(sizeof(struct audio_stream_out) == 0xa4, "32-bit audio_stream_out size");

struct audio_hw_device {
    struct hw_device_t common;
    uint32_t (*get_supported_devices)(const struct audio_hw_device *dev);
    int (*init_check)(const struct audio_hw_device *dev);
    int (*set_voice_volume)(struct audio_hw_device *dev, float volume);
    int (*set_master_volume)(struct audio_hw_device *dev, float volume);
    int (*get_master_volume)(struct audio_hw_device *dev, float *volume);
    int (*set_mode)(struct audio_hw_device *dev, int mode);
    int (*set_mic_mute)(struct audio_hw_device *dev, bool state);
    int (*get_mic_mute)(const struct audio_hw_device *dev, bool *state);
    int (*set_parameters)(struct audio_hw_device *dev, const char *kv);
    char *(*get_parameters)(const struct audio_hw_device *dev, const char *keys);
    size_t (*get_input_buffer_size)(const struct audio_hw_device *dev, const void *cfg);
    int (*open_output_stream)(struct audio_hw_device *dev, int32_t handle, uint32_t devices,
                              uint32_t flags, void *config,
                              struct audio_stream_out **stream_out, const char *address);
    void (*close_output_stream)(struct audio_hw_device *dev, struct audio_stream_out *out);
    int (*open_input_stream)(struct audio_hw_device *dev, int32_t handle, uint32_t devices,
                             void *config, void **stream_in, uint32_t flags,
                             const char *address, int source);
    void (*close_input_stream)(struct audio_hw_device *dev, void *stream_in);
    int (*get_microphones)(const struct audio_hw_device *dev, void *arr, size_t *cnt);
    int (*dump)(const struct audio_hw_device *dev, int fd);
    int (*set_master_mute)(struct audio_hw_device *dev, bool mute);
    int (*get_master_mute)(struct audio_hw_device *dev, bool *mute);
    int (*create_audio_patch)(struct audio_hw_device *dev, unsigned int num_src, const void *src,
                              unsigned int num_sink, const void *sink, int32_t *handle);
    int (*release_audio_patch)(struct audio_hw_device *dev, int32_t handle);
    int (*get_audio_port)(struct audio_hw_device *dev, void *port);
    int (*set_audio_port_config)(struct audio_hw_device *dev, const void *cfg);
    int (*add_device_effect)(struct audio_hw_device *dev, uint32_t device, void *effect);
    int (*remove_device_effect)(struct audio_hw_device *dev, uint32_t device, void *effect);
    int (*get_audio_port_v7)(struct audio_hw_device *dev, void *port);
    int (*set_device_connected_state_v7)(struct audio_hw_device *dev, const void *port, bool conn);
};
_Static_assert(offsetof(struct audio_hw_device, open_output_stream) == 0x6c, "32-bit open_output_stream");
_Static_assert(offsetof(struct audio_hw_device, get_audio_port) == 0x94, "32-bit get_audio_port");
_Static_assert(offsetof(struct audio_hw_device, get_audio_port_v7) == 0xa4, "32-bit get_audio_port_v7");
_Static_assert(sizeof(struct audio_hw_device) == 0xac, "32-bit audio_hw_device size");

/* ---- Single table of promoted formats for S32_LE sinks ---- */

struct promoted_fmt_entry {
    uint32_t format;
    const char *name;
};

static const struct promoted_fmt_entry k_promoted_fmts[] = {
    { AUDIO_FORMAT_PCM_24_BIT_PACKED, "AUDIO_FORMAT_PCM_24_BIT_PACKED" },
    { AUDIO_FORMAT_PCM_FLOAT,         "AUDIO_FORMAT_PCM_FLOAT" },
    { AUDIO_FORMAT_PCM_16_BIT,        "AUDIO_FORMAT_PCM_16_BIT" },
};
#define NUM_PROMOTED_FMTS (sizeof(k_promoted_fmts) / sizeof(k_promoted_fmts[0]))

/* ---- Time & format helpers ---- */

static inline int64_t monotonic_ns(void) {
    struct bionic_timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static inline uint32_t count_channels_from_mask(uint32_t mask) {
    uint32_t bits = mask & 0x3fffffffU;
    uint32_t c = 0;
    while (bits) {
        c += (bits & 1U);
        bits >>= 1;
    }
    return (c >= 1 && c <= 8) ? c : 2U;
}

static inline size_t format_bytes_per_sample(uint32_t fmt) {
    switch (fmt) {
        case AUDIO_FORMAT_PCM_16_BIT:        return 2;
        case AUDIO_FORMAT_PCM_24_BIT_PACKED: return 3;
        case AUDIO_FORMAT_PCM_32_BIT:        return 4;
        case AUDIO_FORMAT_PCM_FLOAT:         return 4;
        default:                             return 0;
    }
}

/* True when a client format plays on S32_LE hardware by conversion (S32 promotion) */
static inline bool promotes_to_s32(uint32_t hw_fmt, uint32_t client_fmt) {
    if (hw_fmt != AUDIO_FORMAT_PCM_32_BIT) return false;
    for (size_t i = 0; i < NUM_PROMOTED_FMTS; i++) {
        if (k_promoted_fmts[i].format == client_fmt) return true;
    }
    return false;
}

static bool is_buffer_silent(const void *buf, size_t bytes, uint32_t fmt) {
    if (fmt == AUDIO_FORMAT_PCM_FLOAT) {
        const uint32_t *p = (const uint32_t *)buf;
        size_t n = bytes >> 2;
        for (size_t i = 0; i < n; i++) {
            /* Treat both +0.0f and -0.0f as silent */
            if ((p[i] & 0x7fffffffU) != 0) return false;
        }
        return true;
    }
    const uint32_t *p32 = (const uint32_t *)buf;
    size_t n32 = bytes >> 2;
    for (size_t i = 0; i < n32; i++) {
        if (p32[i] != 0) return false;
    }
    const uint8_t *p8 = (const uint8_t *)(p32 + n32);
    size_t rem = bytes & 3;
    for (size_t i = 0; i < rem; i++) {
        if (p8[i] != 0) return false;
    }
    return true;
}

static void convert_to_s32(int32_t *dst, const void *src, uint32_t src_fmt, size_t samples) {
    if (src_fmt == AUDIO_FORMAT_PCM_32_BIT) {
        memcpy(dst, src, samples * 4);
    } else if (src_fmt == AUDIO_FORMAT_PCM_16_BIT) {
        const int16_t *s = (const int16_t *)src;
        for (size_t i = 0; i < samples; i++) {
            dst[i] = (int32_t)((uint32_t)(int32_t)s[i] << 16);
        }
    } else if (src_fmt == AUDIO_FORMAT_PCM_24_BIT_PACKED) {
        const uint8_t *p = (const uint8_t *)src;
        for (size_t i = 0; i < samples; i++) {
            uint32_t u = ((uint32_t)p[0] << 8) |
                         ((uint32_t)p[1] << 16) |
                         ((uint32_t)p[2] << 24);
            dst[i] = (int32_t)u;
            p += 3;
        }
    } else if (src_fmt == AUDIO_FORMAT_PCM_FLOAT) {
        const float *s = (const float *)src;
        for (size_t i = 0; i < samples; i++) {
            float f = s[i];
            if (!(f == f)) {
                dst[i] = 0;
            } else if (f >= 1.0f) {
                dst[i] = 0x7fffffff;
            } else if (f <= -1.0f) {
                dst[i] = (int32_t)0x80000000;
            } else {
                double d = (double)f * 2147483648.0;
                if (d >= 2147483647.0) dst[i] = 0x7fffffff;
                else if (d <= -2147483648.0) dst[i] = (int32_t)0x80000000;
                else dst[i] = (int32_t)(d >= 0.0 ? (d + 0.5) : (d - 0.5));
            }
        }
    }
}

/* ---- Explicit ALSA ownership + pre-buffered stereo S32 overlay state machine ---- */

/*
 * The ring holds what is still waiting when the owner pauses (up to ~140 ms after a DIRECT PCM reopen
 * during a prompt) plus the prompt pushed while the MIXER waits OWNER_IDLE_PREEMPT_NS for the paused
 * owner, with margin: 131072 frames = 682 ms at 192 kHz (the highest rate the patched ALSA table
 * allows), 1 MiB.
 */
#define OVERLAY_RING_FRAMES        131072U
#define OVERLAY_RING_MASK          (OVERLAY_RING_FRAMES - 1U)
/*
 * A MIXER takes the device from the owner (and a DIRECT from another DIRECT) only when the owner is
 * outside the stock write (in_write, which also covers the ~128 ms PCM reopen of a handover) and its
 * last write ended at least this long ago. The threshold separates a pause from short gaps between
 * the owner's writes (e.g. a track briefly not ready). Its cost: a prompt that starts while the owner
 * pauses waits up to 250 ms; its frames wait in the ring and are flushed first, so none are lost.
 */
#define OWNER_IDLE_PREEMPT_NS      250000000LL
#define OVERLAY_STALE_NS           300000000LL  /* Discard stale ring tail if unpushed for > 300 ms */
#define OVERLAY_PREBUF_MS          40U          /* 40 ms pre-buffer (>= 2x 20 ms chunks) */
#define OVERLAY_SILENCE_END_MS     250U         /* 250 ms continuous silence ends a prompt */
#define OVERLAY_DUCK_TARGET        0.30         /* -10.5 dB ducking of the owner during overlay */
#define OVERLAY_VOICE_SCALE        0.70         /* -3.1 dB voice scale (0.30 + 0.70 = 1.00 headroom) */
/* Reopens of a stream whose stock profile was unread; after the last it stays diverted */
#define REOPEN_MAX_TRIES           3U
/*
 * No reopen try within this time of the previous one. A stream that holds the PCM for a moment (a
 * stock PCM open takes ~128 ms, then its write) has let it go by the next try, and the three tries
 * span at least 1 s instead of a few writes.
 * Its cost: a stream whose try failed stays diverted up to this long before the next one.
 */
#define REOPEN_RETRY_NS            500000000LL
/*
 * What the stock proxy gives a read profile, used to report a stream before its reopen: a period of
 * ro.vendor.audio.usb.period_us (10 ms, set by post-fs-data.sh) rounded up to a multiple of 16 frames,
 * 2 periods (as the stock stream dumps show: 441 -> 448, 882 -> 896, 1920 frames, period_count 2).
 * USB_PERIOD_MS and the period_us value in post-fs-data.sh change together.
 */
#define USB_PERIOD_MS              10U
#define USB_PERIOD_COUNT           2U

enum ov_state {
    OV_IDLE = 0,
    OV_PREBUF = 1,
    OV_ACTIVE = 2,
    OV_FINISHING = 3,
};

struct shim_stream_out;

/* Static zero-initialized Bionic LP32 mutexes (valid without pthread_mutex_init). */
static bionic_mutex_t g_dlopen_lock = { 0 };
static bionic_mutex_t g_overlay_lock = { 0 };
/*
 * g_hw_switch_lock serializes stream ownership preempts (standby()) against
 * shim_close_output_stream() so preempt_prev->orig cannot be freed mid-standby().
 * It is taken ONLY on ownership transitions, standby and close, never on steady-state writes.
 * It is held across a stock standby() or close (so the PCM is closed before another stream can
 * take the device), never across a stock write; lock order: g_hw_switch_lock -> g_overlay_lock.
 */
static bionic_mutex_t g_hw_switch_lock = { 0 };

static struct shim_stream_out *g_owner_stream = NULL;
/* When the owning stream's last stock write returned; read only while it is outside a write. */
static int64_t g_owner_write_end_ns = 0;

static int32_t g_ov_ring[OVERLAY_RING_FRAMES * 2];
static uint32_t g_ov_read = 0;
static uint32_t g_ov_write = 0;
static uint32_t g_ov_count = 0;
static uint32_t g_ov_rate = 48000;
static enum ov_state g_ov_state = OV_IDLE;
static uint32_t g_ov_silent_frames = 0;
static int64_t g_ov_last_push_ns = 0;
static bool g_ov_primed = false;
static double g_ov_phase = 0.0;
static int32_t g_ov_prev_l = 0;
static int32_t g_ov_prev_r = 0;
static double g_ov_duck_gain = 1.0;
static double g_ov_voice_gain = 0.0;
static uint32_t g_ov_duck_hold_frames = 0;
/* The MIXER whose frames the ring holds, while not OV_IDLE (NULL once it left) */
static struct shim_stream_out *g_ov_source = NULL;

static void overlay_clear_ring_locked(void) {
    g_ov_read = 0;
    g_ov_write = 0;
    g_ov_count = 0;
    g_ov_silent_frames = 0;
    g_ov_primed = false;
    g_ov_phase = 0.0;
    g_ov_prev_l = 0;
    g_ov_prev_r = 0;
}

static void overlay_reset_all_locked(void) {
    overlay_clear_ring_locked();
    g_ov_state = OV_IDLE;
    g_ov_last_push_ns = 0;
    g_ov_duck_gain = 1.0;
    g_ov_voice_gain = 0.0;
    g_ov_duck_hold_frames = 0;
    g_ov_source = NULL;
}

static void overlay_push_s32_locked(const int32_t *s32, uint32_t frames,
                                    uint32_t ch, uint32_t rate, bool silent, int64_t now) {
    if (frames == 0) return;

    if (g_ov_state == OV_IDLE) {
        if (silent) return;
        g_ov_rate = rate;
        g_ov_state = OV_PREBUF;
        g_ov_silent_frames = 0;
        g_ov_primed = false;
        g_ov_phase = 0.0;
    } else if (rate != g_ov_rate) {
        /* Preserve g_ov_duck_gain across a mid-prompt rate change to avoid a gain step. */
        overlay_clear_ring_locked();
        if (silent) {
            g_ov_state = OV_FINISHING;
            return;
        }
        g_ov_rate = rate;
        g_ov_state = OV_PREBUF;
    }

    if (silent) {
        g_ov_silent_frames += frames;
        uint32_t end_thresh = (g_ov_rate * OVERLAY_SILENCE_END_MS) / 1000U;
        if (g_ov_silent_frames >= end_thresh) {
            g_ov_state = OV_FINISHING;
            return;
        }
        /* Keep pushing short inter-word pauses so speech timing is preserved */
    } else {
        g_ov_silent_frames = 0;
        g_ov_last_push_ns = now;
        if (g_ov_state == OV_FINISHING) {
            /* Always re-enter PREBUF for full 40 ms jitter margin on sentence 2+;
             * g_ov_duck_gain < 0.9999 keeps duck smooth without stepping. */
            g_ov_state = OV_PREBUF;
        }
    }

    for (uint32_t i = 0; i < frames; i++) {
        if (g_ov_count >= OVERLAY_RING_FRAMES) {
            g_ov_read = (g_ov_read + 1U) & OVERLAY_RING_MASK;
            g_ov_count--;
        }
        int32_t l = (ch >= 1) ? s32[i * ch] : 0;
        int32_t r_samp = (ch >= 2) ? s32[i * ch + 1] : l;
        uint32_t idx = g_ov_write * 2U;
        g_ov_ring[idx]     = l;
        g_ov_ring[idx + 1] = r_samp;
        g_ov_write = (g_ov_write + 1U) & OVERLAY_RING_MASK;
        g_ov_count++;
    }

    if (g_ov_state == OV_PREBUF) {
        uint32_t prebuf_frames = (g_ov_rate * OVERLAY_PREBUF_MS) / 1000U;
        if (g_ov_count >= prebuf_frames) {
            g_ov_state = OV_ACTIVE;
        }
    }
}

static void overlay_mix_onto_s32_locked(int32_t *dst_s32, uint32_t dst_frames,
                                        uint32_t dst_ch, uint32_t dst_rate) {
    if (dst_frames == 0) return;

    double step = (double)g_ov_rate / (double)dst_rate;
    double duck_attack_slew  = 1.0 / ((double)dst_rate * 0.015); /* 15 ms attack */
    double duck_release_slew = 1.0 / ((double)dst_rate * 0.150); /* 150 ms smooth release */
    double voice_slew        = 1.0 / ((double)dst_rate * 0.005); /* 5 ms voice fade */
    uint32_t hold_reset      = (dst_rate * 150U) / 1000U;        /* 150 ms hold between sentences */

    bool drain_ring = (g_ov_state == OV_ACTIVE || g_ov_state == OV_FINISHING);

    for (uint32_t i = 0; i < dst_frames; i++) {
        bool have_voice = false;
        int32_t ov_l = 0, ov_r = 0;

        if (drain_ring) {
            if (!g_ov_primed && g_ov_count > 0) {
                uint32_t idx = g_ov_read * 2U;
                g_ov_prev_l = g_ov_ring[idx];
                g_ov_prev_r = g_ov_ring[idx + 1];
                g_ov_read = (g_ov_read + 1U) & OVERLAY_RING_MASK;
                g_ov_count--;
                g_ov_primed = true;
                g_ov_phase = 0.0;
            }

            while (g_ov_phase >= 1.0 && g_ov_count > 0) {
                uint32_t idx = g_ov_read * 2U;
                g_ov_prev_l = g_ov_ring[idx];
                g_ov_prev_r = g_ov_ring[idx + 1];
                g_ov_read = (g_ov_read + 1U) & OVERLAY_RING_MASK;
                g_ov_count--;
                g_ov_phase -= 1.0;
            }

            if (g_ov_primed && g_ov_count > 0) {
                uint32_t next_idx = g_ov_read * 2U;
                int32_t nl = g_ov_ring[next_idx];
                int32_t nr = g_ov_ring[next_idx + 1];
                double frac = g_ov_phase;
                ov_l = (int32_t)((double)g_ov_prev_l + ((double)nl - (double)g_ov_prev_l) * frac);
                ov_r = (int32_t)((double)g_ov_prev_r + ((double)nr - (double)g_ov_prev_r) * frac);
                g_ov_phase += step;
                have_voice = true;
                g_ov_duck_hold_frames = hold_reset;
            } else if (g_ov_primed) {
                /*
                 * Underrun or end of ring: hold last sample steady and drop have_voice so the
                 * 5 ms voice_gain ramp fades out smoothly without a click.
                 */
                ov_l = g_ov_prev_l;
                ov_r = g_ov_prev_r;
            }
        }

        double voice_target = have_voice ? OVERLAY_VOICE_SCALE : 0.0;
        if (g_ov_voice_gain < voice_target) {
            g_ov_voice_gain += voice_slew;
            if (g_ov_voice_gain > voice_target) g_ov_voice_gain = voice_target;
        } else if (g_ov_voice_gain > voice_target) {
            g_ov_voice_gain -= voice_slew;
            if (g_ov_voice_gain < voice_target) g_ov_voice_gain = voice_target;
        }

        double duck_target;
        if (have_voice || g_ov_state == OV_ACTIVE || g_ov_state == OV_PREBUF) {
            duck_target = OVERLAY_DUCK_TARGET;
        } else if (g_ov_duck_hold_frames > 0) {
            g_ov_duck_hold_frames--;
            duck_target = OVERLAY_DUCK_TARGET;
        } else {
            duck_target = 1.0;
        }

        if (g_ov_duck_gain > duck_target) {
            g_ov_duck_gain -= duck_attack_slew;
            if (g_ov_duck_gain < duck_target) g_ov_duck_gain = duck_target;
        } else if (g_ov_duck_gain < duck_target) {
            g_ov_duck_gain += duck_release_slew;
            if (g_ov_duck_gain > duck_target) g_ov_duck_gain = duck_target;
        }

        double dl = (double)dst_s32[i * dst_ch] * g_ov_duck_gain +
                    (double)ov_l * g_ov_voice_gain;
        if (dl >= 2147483647.0) dst_s32[i * dst_ch] = 0x7fffffff;
        else if (dl <= -2147483648.0) dst_s32[i * dst_ch] = (int32_t)0x80000000;
        else dst_s32[i * dst_ch] = (int32_t)dl;

        if (dst_ch >= 2) {
            double dr = (double)dst_s32[i * dst_ch + 1] * g_ov_duck_gain +
                        (double)ov_r * g_ov_voice_gain;
            if (dr >= 2147483647.0) dst_s32[i * dst_ch + 1] = 0x7fffffff;
            else if (dr <= -2147483648.0) dst_s32[i * dst_ch + 1] = (int32_t)0x80000000;
            else dst_s32[i * dst_ch + 1] = (int32_t)dr;
        }

        if ((g_ov_state == OV_FINISHING || g_ov_state == OV_IDLE) &&
            g_ov_count == 0 && g_ov_duck_hold_frames == 0 &&
            g_ov_duck_gain >= 0.9999 && g_ov_voice_gain <= 0.0001) {
            overlay_reset_all_locked();
            break;
        }
    }
}

/* ---- Shim stream_out wrapper ---- */

struct shim_stream_out {
    struct audio_stream_out stream;
    struct audio_stream_out *orig;
    bool is_direct;
    uint32_t hw_fmt;
    uint32_t hw_rate;   /* guaranteed non-zero at open (an unread stock rate of 0 is never kept) */
    uint32_t channels;  /* guaranteed 1..8 at open */
    uint32_t client_format;
    size_t client_bps;
    bool needs_conv;
    bool in_write;      /* the owner: inside the stock write (guarded by g_overlay_lock) */
    /* Single-writer conversion buffer (owned exclusively by AudioFlinger's threadLoop) */
    int32_t *conv_buf;
    size_t conv_cap_bytes;
    /* Diversion state: ov_next_pace_ns touched only on the stream's own writer thread */
    int64_t ov_next_pace_ns;
    bool ov_pace_reset;
    bool diverted_active;
    uint64_t diverted_frames;      /* cumulative frames diverted (paced, discarded or pushed to the ring) */
    uint64_t flushed_frames;       /* cumulative ring frames flushed to MIXER hw on takeover */
    uint64_t last_hw_frames;       /* last good stock presentation frame count */
    uint64_t last_reported_frames; /* monotonic floor for get_presentation_position */
    /*
     * Deferred reopen: the stock stream was opened while the DAC's PCM was busy, so its profile is
     * unread. Until the reopen at a takeover, the requested rate, channels and format are reported and
     * the writes are diverted. The reopen is done and these fields change only by the writing thread
     * under g_hw_switch_lock; hw_rate, channels and client_format stay as reported. Getters on other
     * threads read reopen_pending with is_reopen_pending() (acquire).
     */
    bool reopen_pending;
    uint32_t reopen_tries;
    int64_t reopen_next_ns;                /* no try before this time (REOPEN_RETRY_NS) */
    struct audio_hw_device *hal;           /* the stock device, for the reopen */
    int32_t open_handle;
    uint32_t open_devices;
    uint32_t open_flags;
    struct audio_config_prefix open_cfg;   /* as given to the stock open; reported while pending */
    char *open_address;
    /*
     * The unread stock stream, kept open until the wrapper closes: another thread may still be in a
     * call on it when orig is replaced. Side effect: it carries the same I/O handle as the reopened
     * stream, so a stock lookup of a stream by I/O handle (audio patches) may reach it instead, and the
     * stock device dump lists it (Profile INVALID). It never holds the PCM and is never written.
     */
    struct audio_stream_out *unread_orig;
#ifdef USB_HIFI_DIAG
    /* Diagnostic build only: touched only by the stream's own writer thread, in dac_write() */
    uint32_t dg_zero_run;      /* all-zero frames just handed to the DAC, counted up to half a second */
    uint32_t dg_win_left;      /* frames left in the open CRC window (0: none open) */
    uint32_t dg_crc;
    bool dg_mixed;             /* the overlay (a prompt or its duck) was mixed onto a write of the window */
    int64_t dg_last_end_ns;    /* when its last stock write returned */
    uint32_t dg_late_count;    /* late writes since the last summary */
    int64_t dg_late_gap_ns;    /* the worst of their gaps */
    int64_t dg_late_write_ns;  /* the worst of their write times */
    int64_t dg_late_log_ns;    /* when the last summary was logged */
#endif
};

static inline struct shim_stream_out *to_shim_out(const void *s) {
    return (struct shim_stream_out *)s;
}

static bool ensure_conv_buf(struct shim_stream_out *w, size_t bytes) {
    if (bytes <= w->conv_cap_bytes) return true;
    int32_t *nb = (int32_t *)realloc(w->conv_buf, bytes);
    if (!nb) return false;
    w->conv_buf = nb;
    w->conv_cap_bytes = bytes;
    return true;
}

/* Single owner-release helper shared by shim_out_standby and shim_close_output_stream. */
static void release_owner_locked(struct shim_stream_out *w) {
    if (g_owner_stream == w) {
        g_owner_stream = NULL;
        /* Prompt frames still in the ring are kept for the next owner (MIXER or DIRECT) */
        if (g_ov_count == 0) {
            overlay_reset_all_locked();
        }
    } else if (w == g_ov_source) {
        if (g_ov_state != OV_IDLE) g_ov_state = OV_FINISHING;
        g_ov_source = NULL;
    }
}

#ifdef USB_HIFI_DIAG
/*
 * Diagnostic build only (build_usb_shim.py --diag); the normal build has none of this code. Both
 * checks look at what the owning stream (DIRECT or MIXER) hands to the stock write on S32 hardware.
 *  A. Bit-perfect check: after at least half a second of all-zero frames, the next frame with a
 *     non-zero sample opens a window of DIAG_CRC_WINDOW_FRAMES frames; once it is full, the CRC-32
 *     (zlib's) of exactly those S32 bytes is logged with the stream kind, its rate and whether the
 *     overlay was mixed onto the window (a prompt, or its duck, changes the bytes). Half a second of
 *     all-zero frames inside a window drops it (playback restarted) and arms the next one.
 *     tools/make_bitperfect_test.py writes test files of that shape and prints the CRC to expect.
 *  B. Late writes: in continuous playback (the stream's previous write ended less than
 *     OWNER_IDLE_PREEMPT_NS ago; a longer gap is a pause), a write is late when it starts more than
 *     1.5 times its yardstick after the previous one ended, or takes more than 1.5 times its
 *     yardstick: the duration of the write or of the stream's HAL buffer (a period), whichever is
 *     longer (a short write may block for a whole period). A summary (count, worst gap, worst write
 *     time) is logged at most once per second, and only when something was late.
 * Cost: outside a window one zero test per sample; inside it two lookups of a 16-entry table per byte
 * (7680 bytes per 10 ms at 96 kHz stereo); no lock, no allocation, no thread, no file.
 */
#define DIAG_CRC_WINDOW_FRAMES 131072U   /* BLOCK_FRAMES in tools/make_bitperfect_test.py */
#define DIAG_LATE_LOG_NS       1000000000LL

/* CRC-32 with the reflected polynomial 0xEDB88320 (as zlib), four bits per step */
static uint32_t diag_crc32(uint32_t crc, const uint8_t *p, size_t n) {
    static const uint32_t k_nibble[16] = {
        0x00000000U, 0x1DB71064U, 0x3B6E20C8U, 0x26D930ACU, 0x76DC4190U, 0x6B6B51F4U, 0x4DB26158U, 0x5005713CU,
        0xEDB88320U, 0xF00F9344U, 0xD6D6A3E8U, 0xCB61B38CU, 0x9B64C2B0U, 0x86D3D2D4U, 0xA00AE278U, 0xBDBDF21CU,
    };
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        crc = (crc >> 4) ^ k_nibble[crc & 15U];
        crc = (crc >> 4) ^ k_nibble[crc & 15U];
    }
    return crc;
}

static void diag_crc_feed(struct shim_stream_out *w, const int32_t *s, uint32_t frames, bool mixed) {
    uint32_t ch = w->channels;
    uint32_t half_s = w->hw_rate / 2U;
    for (uint32_t i = 0; i < frames; i++) {
        const int32_t *f = s + (size_t)i * ch;
        bool zero = true;
        for (uint32_t c = 0; c < ch; c++) zero = zero && f[c] == 0;
        if (zero) {
            /* Half a second of silence inside a window: playback restarted, the window is dropped */
            if (w->dg_zero_run < half_s && ++w->dg_zero_run == half_s) w->dg_win_left = 0;
            if (w->dg_win_left == 0) continue;
        } else {
            bool armed = (w->dg_zero_run >= half_s);
            w->dg_zero_run = 0;
            if (w->dg_win_left == 0) {
                if (!armed) continue;
                w->dg_win_left = DIAG_CRC_WINDOW_FRAMES;
                w->dg_crc = 0xFFFFFFFFU;
                w->dg_mixed = false;
            }
        }
        w->dg_crc = diag_crc32(w->dg_crc, (const uint8_t *)f, (size_t)ch * 4U);
        w->dg_mixed = w->dg_mixed || mixed;
        if (--w->dg_win_left == 0) {
            LOGI("diag bitperfect: crc=%08x frames=%u rate=%u kind=%s overlay=%s",
                 (unsigned)(w->dg_crc ^ 0xFFFFFFFFU), DIAG_CRC_WINDOW_FRAMES, (unsigned)w->hw_rate,
                 w->is_direct ? "DIRECT" : "MIXER", w->dg_mixed ? "yes" : "no");
        }
    }
}

/* Milliseconds of a non-negative time, up to 4000 (32-bit division: 64-bit needs a helper the import
 * allow-list does not have) */
static uint32_t diag_ms(int64_t ns) {
    if (ns > 4000000000LL) ns = 4000000000LL;
    return (uint32_t)ns / 1000000U;
}

/* frames: the yardstick, max(the write's frames, the stream's HAL buffer frames) */
static void diag_late_check(struct shim_stream_out *w, uint32_t frames, int64_t start, int64_t end) {
    uint32_t dur_us = (uint32_t)(((double)frames * 1000000.0) / (double)w->hw_rate);
    int64_t dur_ns = (int64_t)dur_us * 1000LL;
    int64_t gap_ns = start - w->dg_last_end_ns;
    int64_t write_ns = end - start;
    if (w->dg_last_end_ns != 0 && gap_ns < OWNER_IDLE_PREEMPT_NS &&
        (gap_ns * 2 > dur_ns * 3 || write_ns * 2 > dur_ns * 3)) {
        w->dg_late_count++;
        if (gap_ns > w->dg_late_gap_ns) w->dg_late_gap_ns = gap_ns;
        if (write_ns > w->dg_late_write_ns) w->dg_late_write_ns = write_ns;
    }
    w->dg_last_end_ns = end;
    if (w->dg_late_count > 0 && end - w->dg_late_log_ns >= DIAG_LATE_LOG_NS) {
        LOGI("diag late writes: count=%u worst_gap_ms=%u worst_write_ms=%u kind=%s rate=%u",
             (unsigned)w->dg_late_count, (unsigned)diag_ms(w->dg_late_gap_ns),
             (unsigned)diag_ms(w->dg_late_write_ns), w->is_direct ? "DIRECT" : "MIXER",
             (unsigned)w->hw_rate);
        w->dg_late_count = 0;
        w->dg_late_gap_ns = 0;
        w->dg_late_write_ns = 0;
        w->dg_late_log_ns = end;
    }
}

/* The owning stream's stock write, with the two checks on S32 hardware */
static intptr_t dac_write(struct shim_stream_out *w, const void *buf, size_t bytes, bool mixed) {
    int64_t start = monotonic_ns();
    intptr_t written = w->orig->write(w->orig, buf, bytes);
    if (w->hw_fmt == AUDIO_FORMAT_PCM_32_BIT) {
        int64_t end = monotonic_ns();
        uint32_t frames = (uint32_t)(bytes / (4U * w->channels));
        uint32_t hal_frames = (uint32_t)(w->orig->common.get_buffer_size(&w->orig->common) / (4U * w->channels));
        diag_late_check(w, frames > hal_frames ? frames : hal_frames, start, end);
        diag_crc_feed(w, (const int32_t *)buf, frames, mixed);
    }
    return written;
}
#else
/* The normal build: the stock write alone */
#define dac_write(w, buf, bytes, mixed) ((w)->orig->write((w)->orig, (buf), (bytes)))
#endif

/* Single write helper for pass-through, S32 promotion, and overlay mixing. */
static intptr_t write_converted(struct shim_stream_out *w, const void *buffer,
                                size_t bytes, bool mix_overlay) {
    if (!w->needs_conv && !mix_overlay) {
        return dac_write(w, buffer, bytes, false);
    }
    size_t samples = bytes / w->client_bps;
    size_t frames = samples / w->channels;
    if (frames == 0) return 0;
    size_t out_bytes = samples * 4;

    if (!ensure_conv_buf(w, out_bytes)) {
        return -12; /* -ENOMEM */
    }
    convert_to_s32(w->conv_buf, buffer, w->client_format, samples);
    if (mix_overlay) {
        pthread_mutex_lock(&g_overlay_lock);
        overlay_mix_onto_s32_locked(w->conv_buf, (uint32_t)frames, w->channels, w->hw_rate);
        pthread_mutex_unlock(&g_overlay_lock);
    }
    intptr_t written = dac_write(w, w->conv_buf, out_bytes, mix_overlay);
    if (written > 0) {
        return (intptr_t)(((size_t)written / 4) * w->client_bps);
    }
    return written;
}

/*
 * True when the owning stream (g_owner_stream != NULL) has paused: it is outside the stock write and
 * its last write ended >= OWNER_IDLE_PREEMPT_NS ago. A write in progress (a PCM reopen included) is
 * never idle.
 */
static bool owner_idle_locked(int64_t now, uint32_t *idle_ms_out) {
    if (g_owner_stream->in_write) return false;
    int64_t idle_ns = (now > g_owner_write_end_ns) ? (now - g_owner_write_end_ns) : 0;
    if (idle_ms_out) {
        int64_t clamped = (idle_ns > 4000000000LL) ? 4000000000LL : idle_ns;
        *idle_ms_out = (uint32_t)((uint32_t)clamped / 1000000U);
    }
    return idle_ns >= OWNER_IDLE_PREEMPT_NS;
}

/*
 * Called by a DIRECT stream that does not own the device: true while the owner is another DIRECT that
 * has not paused (owner_idle_locked). The newcomer then waits (paced and discarded) instead of taking
 * the device, so two players playing at once do not take it from each other on every write: the one
 * that holds the device is heard, the other is silent until the first pauses, goes to standby or closes.
 */
static bool other_direct_playing_locked(int64_t now) {
    return g_owner_stream != NULL && g_owner_stream->is_direct && !owner_idle_locked(now, NULL);
}

/* Prompt frames left in the ring by the previous holder are still worth playing: the prompt pushed
 * sound no more than OVERLAY_STALE_NS ago */
static bool ring_fresh_locked(int64_t now) {
    return g_ov_count > 0 && now - g_ov_last_push_ns <= OVERLAY_STALE_NS;
}

/*
 * The ring takes a MIXER's frames when the owner (DIRECT or another MIXER) plays S32 and the ring is
 * idle, its source left, or w is its source. Another MIXER's sound is taken (and w becomes the source)
 * once the source's sound has ended, or at the same rate while the source writes silence: two sources
 * sounding at once would interleave in the ring, and at different rates clear it in turn. Two same-rate
 * prompts at once take the ring from each other at each other's pauses (the first takes it back at the
 * second's next silent write); each loses only what it says while the other is the source.
 */
static bool ring_takes_locked(const struct shim_stream_out *w, bool silent) {
    if (g_owner_stream == NULL || g_owner_stream->hw_fmt != AUDIO_FORMAT_PCM_32_BIT) return false;
    if (g_ov_state == OV_IDLE || g_ov_source == NULL || g_ov_source == w) return true;
    return !silent && (g_ov_state == OV_FINISHING || (g_ov_silent_frames > 0 && w->hw_rate == g_ov_rate));
}

static inline bool should_push_locked(const struct shim_stream_out *w, bool silent) {
    return ring_takes_locked(w, silent) && (!silent || g_ov_state != OV_IDLE);
}

/* Flush unread stereo S32 ring frames through MIXER orig->write when the MIXER that pushed them takes
 * the device from an idle owner, or after the owner released it. It stops, leaving the rest in the
 * ring for the overlay, when w loses the device (a DIRECT resumed) or the ring (another MIXER's sound). */
static void flush_ring_to_mixer_hw(struct shim_stream_out *w) {
    if (w->hw_fmt == AUDIO_FORMAT_PCM_32_BIT && w->channels == 2) {
        for (;;) {
            uint32_t chunk_frames = 0;
            pthread_mutex_lock(&g_overlay_lock);
            if (g_owner_stream != w || g_ov_source != w) {
                pthread_mutex_unlock(&g_overlay_lock);
                return;
            }
            if (g_ov_count == 0 || g_ov_rate != w->hw_rate) {
                pthread_mutex_unlock(&g_overlay_lock);
                break;
            }
            chunk_frames = (g_ov_count > 1024U) ? 1024U : g_ov_count;
            size_t chunk_bytes = (size_t)chunk_frames * 2U * 4U;
            if (!ensure_conv_buf(w, chunk_bytes)) {
                pthread_mutex_unlock(&g_overlay_lock);
                break;
            }
            for (uint32_t i = 0; i < chunk_frames; i++) {
                uint32_t idx = g_ov_read * 2U;
                w->conv_buf[i * 2U]     = g_ov_ring[idx];
                w->conv_buf[i * 2U + 1] = g_ov_ring[idx + 1];
                g_ov_read = (g_ov_read + 1U) & OVERLAY_RING_MASK;
                g_ov_count--;
            }
            pthread_mutex_unlock(&g_overlay_lock);

            intptr_t wr = w->orig->write(w->orig, w->conv_buf, chunk_bytes);
            if (wr <= 0) {
                break;
            }
            pthread_mutex_lock(&g_overlay_lock);
            w->flushed_frames += (uint64_t)((size_t)wr / 8U);
            pthread_mutex_unlock(&g_overlay_lock);
        }
    }
    pthread_mutex_lock(&g_overlay_lock);
    overlay_reset_all_locked();
    pthread_mutex_unlock(&g_overlay_lock);
}

static void log_stream_format(const char *call, const struct shim_stream_out *w,
                              uint32_t req_rate, uint32_t req_fmt) {
    if (w->needs_conv) {
        LOGI("%s(%s flags=%#x): rate=%u->%u ch=%u fmt=%#x->S32_LE (PROMOTE)",
             call, w->is_direct ? "DIRECT" : "MIXER", w->open_flags, req_rate, w->hw_rate, w->channels, req_fmt);
    } else {
        LOGI("%s(%s flags=%#x): rate=%u->%u ch=%u fmt=%#x->%#x (PASSTHROUGH)",
             call, w->is_direct ? "DIRECT" : "MIXER", w->open_flags, req_rate, w->hw_rate, w->channels, req_fmt,
             w->hw_fmt);
    }
}

/*
 * True when the stock stream's profile was not read (the DAC's PCM was busy at the stock open): its
 * rate is 0 or its rate list is empty. The stock out_get_parameters lists the stream's own profile
 * (device_get_parameters, audio.usb.default.so 0x4524); the stream dump shows "Profile is INVALID".
 */
static bool stock_profile_unread(struct audio_stream_out *o) {
    static const char key[] = "sup_sampling_rates=";
    if (o->common.get_sample_rate(&o->common) == 0) return true;
    if (!o->common.get_parameters) return false;
    char *res = o->common.get_parameters(&o->common, "sup_sampling_rates");
    if (!res) return false;
    char *val = strstr(res, key);
    bool unread = val && (val[sizeof(key) - 1] < '0' || val[sizeof(key) - 1] > '9');
    free(res);
    return unread;
}

/* Bytes given to a stock reopen as its config: the 32-bit audio_config (88 bytes), zeroed past the prefix */
#define AUDIO_CONFIG_BYTES 128U

/*
 * Reopens the stock stream of a stream whose profile was unread, at a takeover (under g_hw_switch_lock,
 * the DAC's PCM closed). The new stock stream must match what was reported (rate, channels, the client
 * format directly or by S32 promotion), else it is closed again. Returns true when orig is the new one.
 */
static bool reopen_stock_locked(struct shim_stream_out *w) {
    const char *kind = w->is_direct ? "DIRECT" : "MIXER";
    w->reopen_tries++;
    w->reopen_next_ns = monotonic_ns() + REOPEN_RETRY_NS;   /* used only if this try fails */
    /* A copy: the stock open may write the config back, the saved arguments stay for the next try */
    struct {
        struct audio_config_prefix prefix;
        uint8_t rest[AUDIO_CONFIG_BYTES - sizeof(struct audio_config_prefix)];   /* zeroed: not named */
    } cfg = { .prefix = w->open_cfg };
    struct audio_stream_out *o = NULL;
    int ret = w->hal->open_output_stream(w->hal, w->open_handle, w->open_devices, w->open_flags,
                                         &cfg, &o, w->open_address);
    if (ret != 0 || !o) {
        LOGE("reopen_output_stream(%s): refused by stock HAL: %d (try %u of %u)",
             kind, ret, w->reopen_tries, REOPEN_MAX_TRIES);
        return false;
    }
    uint32_t rate = o->common.get_sample_rate(&o->common);
    uint32_t ch = count_channels_from_mask(o->common.get_channels(&o->common));
    uint32_t hw_fmt = o->common.get_format(&o->common);
    bool promote = promotes_to_s32(hw_fmt, w->client_format);
    bool unread = stock_profile_unread(o);
    if (unread || rate != w->hw_rate || ch != w->channels || (!promote && hw_fmt != w->client_format)) {
        LOGE("reopen_output_stream(%s): stock unread=%d rate=%u ch=%u fmt=%#x, reported rate=%u ch=%u "
             "fmt=%#x (try %u of %u)", kind, unread, rate, ch, hw_fmt, w->hw_rate, w->channels,
             w->client_format, w->reopen_tries, REOPEN_MAX_TRIES);
        w->hal->close_output_stream(w->hal, o);
        return false;
    }
    pthread_mutex_lock(&g_overlay_lock);   /* the owner's hw_fmt is read under it (should_push_locked) */
    w->hw_fmt = hw_fmt;
    w->needs_conv = promote;
    pthread_mutex_unlock(&g_overlay_lock);
    w->unread_orig = w->orig;
    /*
     * Release order, paired with the acquire load in is_reopen_pending(): a getter that sees
     * reopen_pending false sees the new orig, hw_fmt and needs_conv. Calls that read orig without the
     * flag get either stock stream; both stay open until the wrapper closes.
     */
    __atomic_store_n(&w->orig, o, __ATOMIC_RELEASE);
    __atomic_store_n(&w->reopen_pending, false, __ATOMIC_RELEASE);
    log_stream_format("reopen_output_stream", w, w->open_cfg.sample_rate, w->client_format);
    return true;
}

/*
 * True when a stream whose stock profile is unread does not take the device now: its last reopen try
 * failed less than REOPEN_RETRY_NS ago, or it has made all its tries (then until it is closed)
 */
static inline bool reopen_on_hold(const struct shim_stream_out *w, int64_t now) {
    return w->reopen_pending && (w->reopen_tries >= REOPEN_MAX_TRIES || now < w->reopen_next_ns);
}

/* Single divert (MIXER, a stream whose stock profile is unread, or a DIRECT waiting while another DIRECT
 * plays) + monotonic bookkeeping + real-time pacing helper. */
static intptr_t divert_and_pace_mixer(struct shim_stream_out *w, const void *buffer,
                                      size_t bytes, size_t samples, size_t frames,
                                      bool push_to_ring, bool silent, int64_t now) {
    if (push_to_ring) {
        size_t out_bytes = samples * 4;
        if (ensure_conv_buf(w, out_bytes)) {
            convert_to_s32(w->conv_buf, buffer, w->client_format, samples);
            pthread_mutex_lock(&g_overlay_lock);
            if (ring_takes_locked(w, silent)) {
                overlay_push_s32_locked(w->conv_buf, (uint32_t)frames,
                                        w->channels, w->hw_rate, silent, now);
                if (g_ov_state != OV_IDLE) g_ov_source = w;
            }
            w->diverted_active = true;
            w->diverted_frames += (uint64_t)frames;
            pthread_mutex_unlock(&g_overlay_lock);
        }
    } else {
        pthread_mutex_lock(&g_overlay_lock);
        w->diverted_active = true;
        w->diverted_frames += (uint64_t)frames;
        pthread_mutex_unlock(&g_overlay_lock);
    }

    uint32_t dur_us = (uint32_t)(((double)frames * 1000000.0) / (double)w->hw_rate);
    int64_t dur_ns = (int64_t)dur_us * 1000LL;
    int64_t cur = monotonic_ns();
    if (w->ov_next_pace_ns == 0 || (cur - w->ov_next_pace_ns) > 100000000LL) {
        w->ov_next_pace_ns = cur + dur_ns;
    } else {
        w->ov_next_pace_ns += dur_ns;
    }
    int64_t sleep_ns = w->ov_next_pace_ns - cur;
    if (sleep_ns > 500000LL) {
        if (sleep_ns > 50000000LL) sleep_ns = 50000000LL;
        usleep((uint32_t)((uint32_t)sleep_ns / 1000U));
    }
    return (intptr_t)bytes;
}

/* For getters on other threads: the acquire load pairs with the release stores at the reopen */
static inline bool is_reopen_pending(const struct shim_stream_out *w) {
    return __atomic_load_n(&w->reopen_pending, __ATOMIC_ACQUIRE);
}

/* Period of the stream before its reopen: as the stock proxy computes it for a read profile */
static uint32_t pending_period_frames(const struct shim_stream_out *w) {
    return ((w->hw_rate * USB_PERIOD_MS / 1000U) + 15U) & ~15U;
}

static uint32_t shim_out_get_sample_rate(const struct audio_stream *s) {
    struct shim_stream_out *w = to_shim_out(s);
    if (is_reopen_pending(w)) return w->hw_rate;
    return w->orig->common.get_sample_rate(&w->orig->common);
}
static int shim_out_set_sample_rate(struct audio_stream *s, uint32_t rate) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->common.set_sample_rate(&w->orig->common, rate);
}
static size_t shim_out_get_buffer_size(const struct audio_stream *s) {
    struct shim_stream_out *w = to_shim_out(s);
    if (is_reopen_pending(w)) return (size_t)pending_period_frames(w) * w->channels * w->client_bps;
    size_t hw_bytes = w->orig->common.get_buffer_size(&w->orig->common);
    if (!w->needs_conv) return hw_bytes;
    return (hw_bytes / 4) * w->client_bps;
}
static uint32_t shim_out_get_channels(const struct audio_stream *s) {
    struct shim_stream_out *w = to_shim_out(s);
    if (is_reopen_pending(w)) return w->open_cfg.channel_mask;
    return w->orig->common.get_channels(&w->orig->common);
}
static uint32_t shim_out_get_format(const struct audio_stream *s) {
    struct shim_stream_out *w = to_shim_out(s);
    if (is_reopen_pending(w) || w->needs_conv) return w->client_format;
    return w->orig->common.get_format(&w->orig->common);
}
static int shim_out_set_format(struct audio_stream *s, uint32_t fmt) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->common.set_format(&w->orig->common, fmt);
}
static int shim_out_standby(struct audio_stream *s) {
    struct shim_stream_out *w = to_shim_out(s);
    pthread_mutex_lock(&g_hw_switch_lock);
    pthread_mutex_lock(&g_overlay_lock);
    release_owner_locked(w);
    w->ov_pace_reset = true;
    w->diverted_active = false;
    pthread_mutex_unlock(&g_overlay_lock);
    int r = w->orig->common.standby(&w->orig->common);
    pthread_mutex_unlock(&g_hw_switch_lock);
    return r;
}
static int shim_out_dump(const struct audio_stream *s, int fd) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->common.dump(&w->orig->common, fd);
}
static int shim_out_set_parameters(struct audio_stream *s, const char *kv) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->common.set_parameters(&w->orig->common, kv);
}

static char *augment_sup_formats(char *orig_str) {
    if (!orig_str) return NULL;
    char *key = strstr(orig_str, "sup_formats=");
    if (!key) return orig_str;
    char *val_start = key + 12;
    char *val_end = val_start;
    while (*val_end && *val_end != ';') val_end++;

    bool has_32 = false;
    {
        char saved = *val_end;
        *val_end = '\0';
        has_32 = (strstr(val_start, "AUDIO_FORMAT_PCM_32_BIT") != NULL);
        *val_end = saved;
    }
    if (!has_32) return orig_str;

    size_t orig_len = strlen(orig_str);
    char *out = (char *)malloc(orig_len + 128);
    if (!out) return orig_str;

    size_t prefix_len = (size_t)(val_end - orig_str);
    memcpy(out, orig_str, prefix_len);
    size_t pos = prefix_len;

    char saved = *val_end;
    *val_end = '\0';
    for (size_t i = 0; i < NUM_PROMOTED_FMTS; i++) {
        if (!strstr(val_start, k_promoted_fmts[i].name)) {
            size_t elen = strlen(k_promoted_fmts[i].name);
            out[pos++] = '|';
            memcpy(out + pos, k_promoted_fmts[i].name, elen);
            pos += elen;
        }
    }
    *val_end = saved;

    size_t tail_len = strlen(val_end);
    memcpy(out + pos, val_end, tail_len + 1);
    free(orig_str);
    return out;
}

static char *shim_out_get_parameters(const struct audio_stream *s, const char *keys) {
    struct shim_stream_out *w = to_shim_out(s);
    char *res = w->orig->common.get_parameters(&w->orig->common, keys);
    if (keys && strstr(keys, "sup_formats")) {
        res = augment_sup_formats(res);
    }
    return res;
}
static int shim_out_add_audio_effect(const struct audio_stream *s, void *e) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->common.add_audio_effect(&w->orig->common, e);
}
static int shim_out_remove_audio_effect(const struct audio_stream *s, void *e) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->common.remove_audio_effect(&w->orig->common, e);
}
static uint32_t shim_out_get_latency(const struct audio_stream_out *s) {
    struct shim_stream_out *w = to_shim_out(s);
    if (is_reopen_pending(w)) return pending_period_frames(w) * USB_PERIOD_COUNT * 1000U / w->hw_rate;
    return w->orig->get_latency(w->orig);
}
static int shim_out_set_volume(struct audio_stream_out *s, float left, float right) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->set_volume(w->orig, left, right);
}

/*
 * The owner (DIRECT or MIXER) starts a stock write: a stale prompt tail is aged out, the owner is marked
 * in the write (never idle, a PCM reopen included), and the result says whether the ring is mixed onto it.
 */
static bool owner_write_begin_locked(struct shim_stream_out *w, int64_t now) {
    /* Age out any stale prompt tail left in the ring if MIXER hasn't pushed in >300 ms */
    if (g_ov_state != OV_IDLE && g_ov_last_push_ns != 0 &&
        (now - g_ov_last_push_ns) > OVERLAY_STALE_NS) {
        if ((now - g_owner_write_end_ns) > OVERLAY_STALE_NS) {
            /* The owner was paused too: what waits in the ring is from before the pause, in
             * every state (the MIXER may have gone to standby without taking the device) */
            overlay_reset_all_locked();
        } else if (g_ov_state == OV_PREBUF) {
            overlay_clear_ring_locked();
            g_ov_state = (g_ov_duck_gain < 0.999) ? OV_FINISHING : OV_IDLE;
        } else if (g_ov_state == OV_ACTIVE) {
            g_ov_state = OV_FINISHING;
        }
    }
    w->in_write = true;
    /* Include OV_PREBUF so the owner pre-ducks during the ~20 ms the pre-buffer takes to fill */
    return w->hw_fmt == AUDIO_FORMAT_PCM_32_BIT && (g_ov_state != OV_IDLE || g_ov_duck_gain < 0.9999);
}

/* The stock write returned: false when w lost the device during it */
static bool owner_write_end(struct shim_stream_out *w) {
    pthread_mutex_lock(&g_overlay_lock);
    w->in_write = false;
    bool kept = (g_owner_stream == w);
    if (kept) {
        g_owner_write_end_ns = monotonic_ns();
    }
    pthread_mutex_unlock(&g_overlay_lock);
    return kept;
}

static intptr_t shim_out_write(struct audio_stream_out *s, const void *buffer, size_t bytes) {
    struct shim_stream_out *w = to_shim_out(s);
    if (bytes == 0) return 0;
    if (w->client_bps == 0) {
        return w->orig->write(w->orig, buffer, bytes);
    }

    int64_t now = monotonic_ns();
    size_t samples = bytes / w->client_bps;
    size_t frames = samples / w->channels;
    if (frames == 0) return 0;

    if (!w->is_direct) {
        /* ---- MIXER stream ---- */
        bool silent = is_buffer_silent(buffer, bytes, w->client_format);

        pthread_mutex_lock(&g_overlay_lock);
        if (w->ov_pace_reset) {
            w->ov_next_pace_ns = 0;
            w->ov_pace_reset = false;
        }
        bool other_owns = (g_owner_stream != NULL && g_owner_stream != w);

        if (other_owns && !owner_idle_locked(now, NULL)) {
            /* The owner (DIRECT or another MIXER) plays: this sound goes to its overlay */
            bool should_push = should_push_locked(w, silent);
            pthread_mutex_unlock(&g_overlay_lock);
            return divert_and_pace_mixer(w, buffer, bytes, samples, frames,
                                         should_push, silent, now);
        }

        if (other_owns && silent && g_ov_count == 0) {
            /* The owner is idle here: do not tear down its handle just for MIXER trailing silence.
             * Frames waiting in the ring take the device even on silence, so they play at the
             * idle mark, not at the next sound */
            pthread_mutex_unlock(&g_overlay_lock);
            return divert_and_pace_mixer(w, buffer, bytes, samples, frames,
                                         false, true, now);
        }

        if (reopen_on_hold(w, now)) {
            /* Its profile is unread and it may not try a reopen now: paced and discarded */
            pthread_mutex_unlock(&g_overlay_lock);
            return divert_and_pace_mixer(w, buffer, bytes, samples, frames, false, silent, now);
        }

        /* Take/keep hardware ownership for MIXER (preempting an idle owner if needed) */
        bool mix_overlay = false;
        bool flush_ring = false;
        if (g_owner_stream == w) {
            w->diverted_active = false;
            mix_overlay = owner_write_begin_locked(w, now);
            pthread_mutex_unlock(&g_overlay_lock);
        } else {
            pthread_mutex_unlock(&g_overlay_lock);
            pthread_mutex_lock(&g_hw_switch_lock);
            pthread_mutex_lock(&g_overlay_lock);
            struct shim_stream_out *preempt_prev = g_owner_stream;
            uint32_t takeover_idle_ms = 0;
            uint32_t takeover_ring = g_ov_count;
            if (preempt_prev != NULL) {
                int64_t tnow = monotonic_ns();
                if (!owner_idle_locked(tnow, &takeover_idle_ms)) {
                    /* The owner resumed (or another stream took the device) while we waited for
                     * g_hw_switch_lock -> divert cleanly */
                    bool push = should_push_locked(w, silent);
                    pthread_mutex_unlock(&g_overlay_lock);
                    pthread_mutex_unlock(&g_hw_switch_lock);
                    return divert_and_pace_mixer(w, buffer, bytes, samples, frames,
                                                 push, silent, tnow);
                }
            }
            /* Taking the device from an idle or released owner: this stream's own frames waiting in
             * the ring play first, unless the prompt stopped pushing sound more than OVERLAY_STALE_NS
             * ago (an old tail left when the owner was released, or when the MIXER stopped writing
             * before the owner went idle). Frames of another MIXER, still pushing or gone, stay in the
             * ring and go on in this stream's overlay */
            if (!ring_fresh_locked(now)) {
                overlay_reset_all_locked();
            } else if (g_ov_source == w) {
                flush_ring = true;
            }
            g_owner_stream = w;
            w->in_write = true;
            w->diverted_active = false;
            w->ov_next_pace_ns = 0;
            pthread_mutex_unlock(&g_overlay_lock);
            if (preempt_prev) {
                /* Its PCM is closed before the reopen or the write, which would otherwise find it busy */
                LOGI("MIXER preempting idle %s via standby() (idle_ms=%u ring=%u)",
                     preempt_prev->is_direct ? "DIRECT" : "MIXER", takeover_idle_ms, takeover_ring);
                preempt_prev->orig->common.standby(&preempt_prev->orig->common);
            }
            if (w->reopen_pending && !reopen_stock_locked(w)) {
                pthread_mutex_lock(&g_overlay_lock);
                release_owner_locked(w);
                w->in_write = false;
                pthread_mutex_unlock(&g_overlay_lock);
                pthread_mutex_unlock(&g_hw_switch_lock);
                return divert_and_pace_mixer(w, buffer, bytes, samples, frames, false, silent, now);
            }
            pthread_mutex_unlock(&g_hw_switch_lock);
        }

        /* Preserve any prompt audio queued in the ring while the owner was pausing or releasing */
        if (flush_ring) {
            flush_ring_to_mixer_hw(w);
        }

        intptr_t ret = write_converted(w, buffer, bytes, mix_overlay);

        /* Post-write ownership re-check: covers DIRECT preempting MIXER mid-write */
        if (!owner_write_end(w)) {
            w->orig->common.standby(&w->orig->common);
        }
        return ret;
    }

    /* ---- DIRECT stream ---- */
    pthread_mutex_lock(&g_overlay_lock);
    bool already_owner = (g_owner_stream == w);
    bool mix_overlay = false;
    if (already_owner) {
        mix_overlay = owner_write_begin_locked(w, now);
        pthread_mutex_unlock(&g_overlay_lock);
    } else if (reopen_on_hold(w, now) || other_direct_playing_locked(now)) {
        /* Its profile is unread and it may not try a reopen now, or another DIRECT is playing:
         * paced and discarded */
        pthread_mutex_unlock(&g_overlay_lock);
        return divert_and_pace_mixer(w, buffer, bytes, samples, frames, false, false, now);
    } else {
        pthread_mutex_unlock(&g_overlay_lock);
        pthread_mutex_lock(&g_hw_switch_lock);
        pthread_mutex_lock(&g_overlay_lock);
        int64_t tnow = monotonic_ns();
        if (other_direct_playing_locked(tnow)) {
            /* Another DIRECT took the device or resumed while we waited for g_hw_switch_lock */
            pthread_mutex_unlock(&g_overlay_lock);
            pthread_mutex_unlock(&g_hw_switch_lock);
            return divert_and_pace_mixer(w, buffer, bytes, samples, frames, false, false, tnow);
        }
        struct shim_stream_out *preempt_prev = (g_owner_stream != w) ? g_owner_stream : NULL;
        /* Taking the device from a paused or released DIRECT: prompt frames waiting in the ring
         * (pushed while that DIRECT held the device) play in this stream's overlay, unless the
         * prompt stopped pushing sound more than OVERLAY_STALE_NS ago */
        if (!ring_fresh_locked(tnow)) {
            overlay_reset_all_locked();
        }
        uint32_t takeover_ring = g_ov_count;
        unsigned long long waited_frames = (unsigned long long)w->diverted_frames;
        g_owner_stream = w;
        w->in_write = true;
        w->diverted_active = false;   /* its position counts the stock frames again */
        pthread_mutex_unlock(&g_overlay_lock);
        if (preempt_prev) {
            LOGI("DIRECT preempting previous stream via standby() (ring=%u diverted=%llu)",
                 takeover_ring, waited_frames);
            preempt_prev->orig->common.standby(&preempt_prev->orig->common);
        }
        if (w->reopen_pending && !reopen_stock_locked(w)) {
            pthread_mutex_lock(&g_overlay_lock);
            release_owner_locked(w);
            w->in_write = false;
            pthread_mutex_unlock(&g_overlay_lock);
            pthread_mutex_unlock(&g_hw_switch_lock);
            return divert_and_pace_mixer(w, buffer, bytes, samples, frames, false, false, now);
        }
        pthread_mutex_unlock(&g_hw_switch_lock);
    }

    /* in_write keeps MIXER from taking the device during the write, a PCM reopen included */
    intptr_t ret = write_converted(w, buffer, bytes, mix_overlay);
    owner_write_end(w);
    return ret;
}

static int shim_out_get_render_position(const struct audio_stream_out *s, uint32_t *dsp_frames) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->get_render_position(w->orig, dsp_frames);
}
static int shim_out_get_next_write_timestamp(const struct audio_stream_out *s, int64_t *ts) {
    struct shim_stream_out *w = to_shim_out(s);
    return w->orig->get_next_write_timestamp(w->orig, ts);
}
static uint64_t report_frames_locked(struct shim_stream_out *w, uint64_t hw_f) {
    uint64_t adj_hw = (hw_f > w->flushed_frames) ? (hw_f - w->flushed_frames) : 0;
    uint64_t rep = adj_hw + w->diverted_frames;
    if (rep < w->last_reported_frames) rep = w->last_reported_frames;
    w->last_reported_frames = rep;
    return rep;
}

static int shim_out_get_presentation_position(const struct audio_stream_out *s,
                                              uint64_t *frames, void *ts) {
    struct shim_stream_out *w = to_shim_out(s);
    pthread_mutex_lock(&g_overlay_lock);
    if (w->diverted_active) {
        uint64_t rep = report_frames_locked(w, w->last_hw_frames);
        pthread_mutex_unlock(&g_overlay_lock);
        if (frames) *frames = rep;
        if (ts) clock_gettime(CLOCK_MONOTONIC, (struct bionic_timespec *)ts);
        return 0;
    }
    pthread_mutex_unlock(&g_overlay_lock);

    uint64_t orig_f = 0;
    int r = w->orig->get_presentation_position(w->orig, &orig_f, ts);
    if (r == 0) {
        pthread_mutex_lock(&g_overlay_lock);
        w->last_hw_frames = orig_f;
        uint64_t rep = report_frames_locked(w, orig_f);
        pthread_mutex_unlock(&g_overlay_lock);
        if (frames) *frames = rep;
    }
    return r;
}

/* ---- Shim audio_hw_device wrapper ---- */

struct shim_audio_device {
    struct audio_hw_device dev;
    struct audio_hw_device *orig;
};

static inline struct shim_audio_device *to_shim_dev(const void *d) {
    return (struct shim_audio_device *)d;
}

static int shim_dev_close(struct hw_device_t *d) {
    struct shim_audio_device *w = to_shim_dev(d);
    int r = w->orig->common.close(&w->orig->common);
    free(w);
    return r;
}
static int shim_init_check(const struct audio_hw_device *d) {
    return to_shim_dev(d)->orig->init_check(to_shim_dev(d)->orig);
}
static int shim_set_voice_volume(struct audio_hw_device *d, float v) {
    return to_shim_dev(d)->orig->set_voice_volume(to_shim_dev(d)->orig, v);
}
static int shim_set_master_volume(struct audio_hw_device *d, float v) {
    return to_shim_dev(d)->orig->set_master_volume(to_shim_dev(d)->orig, v);
}
static int shim_set_mode(struct audio_hw_device *d, int m) {
    return to_shim_dev(d)->orig->set_mode(to_shim_dev(d)->orig, m);
}
static int shim_set_mic_mute(struct audio_hw_device *d, bool s) {
    return to_shim_dev(d)->orig->set_mic_mute(to_shim_dev(d)->orig, s);
}
static int shim_get_mic_mute(const struct audio_hw_device *d, bool *s) {
    return to_shim_dev(d)->orig->get_mic_mute(to_shim_dev(d)->orig, s);
}
static int shim_set_parameters(struct audio_hw_device *d, const char *kv) {
    return to_shim_dev(d)->orig->set_parameters(to_shim_dev(d)->orig, kv);
}
static char *shim_get_parameters(const struct audio_hw_device *d, const char *k) {
    return to_shim_dev(d)->orig->get_parameters(to_shim_dev(d)->orig, k);
}
static size_t shim_get_input_buffer_size(const struct audio_hw_device *d, const void *cfg) {
    return to_shim_dev(d)->orig->get_input_buffer_size(to_shim_dev(d)->orig, cfg);
}
static int shim_open_input_stream(struct audio_hw_device *d, int32_t handle, uint32_t devices,
                                  void *config, void **stream_in, uint32_t flags,
                                  const char *address, int source) {
    return to_shim_dev(d)->orig->open_input_stream(
        to_shim_dev(d)->orig, handle, devices, config, stream_in, flags, address, source);
}
static void shim_close_input_stream(struct audio_hw_device *d, void *stream_in) {
    to_shim_dev(d)->orig->close_input_stream(to_shim_dev(d)->orig, stream_in);
}
static int shim_dump(const struct audio_hw_device *d, int fd) {
    return to_shim_dev(d)->orig->dump(to_shim_dev(d)->orig, fd);
}
static int shim_create_audio_patch(struct audio_hw_device *d, unsigned int ns, const void *s,
                                   unsigned int nd, const void *dst, int32_t *h) {
    return to_shim_dev(d)->orig->create_audio_patch(to_shim_dev(d)->orig, ns, s, nd, dst, h);
}
static int shim_release_audio_patch(struct audio_hw_device *d, int32_t h) {
    return to_shim_dev(d)->orig->release_audio_patch(to_shim_dev(d)->orig, h);
}
static int shim_get_audio_port(struct audio_hw_device *d, void *port_void) {
    return to_shim_dev(d)->orig->get_audio_port(to_shim_dev(d)->orig, port_void);
}

static int shim_get_audio_port_v7(struct audio_hw_device *d, void *port_void) {
    struct shim_audio_device *w = to_shim_dev(d);
    int ret = w->orig->get_audio_port_v7(w->orig, port_void);
    if (ret == 0 && port_void) {
        struct audio_port_v7_prefix *p = (struct audio_port_v7_prefix *)port_void;
        if (p->type == AUDIO_PORT_TYPE_DEVICE && p->role == AUDIO_PORT_ROLE_SINK) {
            int idx32 = -1;
            for (uint32_t i = 0; i < p->num_audio_profiles && i < 32; i++) {
                if (p->audio_profiles[i].format == AUDIO_FORMAT_PCM_32_BIT) {
                    idx32 = (int)i;
                    break;
                }
            }
            if (idx32 >= 0) {
                for (size_t k = 0; k < NUM_PROMOTED_FMTS; k++) {
                    bool present = false;
                    for (uint32_t i = 0; i < p->num_audio_profiles && i < 32; i++) {
                        if (p->audio_profiles[i].format == k_promoted_fmts[k].format) {
                            present = true;
                            break;
                        }
                    }
                    if (!present && p->num_audio_profiles < 32) {
                        struct audio_profile *dst = &p->audio_profiles[p->num_audio_profiles];
                        memcpy(dst, &p->audio_profiles[idx32], sizeof(struct audio_profile));
                        dst->format = k_promoted_fmts[k].format;
                        p->num_audio_profiles++;
                    }
                }
                LOGI("get_audio_port_v7: S32_LE sink augmented to %u profiles",
                     p->num_audio_profiles);
            }
        }
    }
    return ret;
}

static int shim_open_output_stream(struct audio_hw_device *d, int32_t handle, uint32_t devices,
                                   uint32_t flags, void *config_void,
                                   struct audio_stream_out **stream_out, const char *address) {
    struct shim_audio_device *w = to_shim_dev(d);
    struct audio_config_prefix *cfg = (struct audio_config_prefix *)config_void;
    uint32_t req_fmt = cfg ? cfg->format : AUDIO_FORMAT_DEFAULT;
    uint32_t req_rate = cfg ? cfg->sample_rate : 0;
    uint32_t req_mask = cfg ? cfg->channel_mask : 0;

    /*
     * CRITICAL: Stock 32-bit audio.usb.default.so maps config->format via
     * pcm_format_from_audio_format() (tbb @ 0x2774) and calls __android_log_assert
     * at 0x2916 ("invalid audio format 0x5") for AUDIO_FORMAT_PCM_FLOAT.
     * Pre-mutate PCM_FLOAT -> PCM_32_BIT before delegating, and restore on error.
     */
    if (cfg && req_fmt == AUDIO_FORMAT_PCM_FLOAT) {
        cfg->format = AUDIO_FORMAT_PCM_32_BIT;
    }

    struct audio_stream_out *orig_out = NULL;
    int ret = w->orig->open_output_stream(
        w->orig, handle, devices, flags, config_void, &orig_out, address);
    if (ret != 0 || !orig_out) {
        LOGE("open_output_stream(%s flags=%#x devices=%#x): rate=%u ch_mask=%#x fmt=%#x refused by stock HAL: %d",
             (flags & AUDIO_OUTPUT_FLAG_DIRECT) ? "DIRECT" : "MIXER", flags, devices,
             req_rate, req_mask, req_fmt, ret);
        if (cfg && req_fmt == AUDIO_FORMAT_PCM_FLOAT) {
            cfg->format = req_fmt;
        }
        return ret;
    }

    struct shim_stream_out *sw = (struct shim_stream_out *)calloc(1, sizeof(*sw));
    if (!sw) {
        w->orig->close_output_stream(w->orig, orig_out);
        if (cfg && req_fmt == AUDIO_FORMAT_PCM_FLOAT) {
            cfg->format = req_fmt;
        }
        return -12;
    }
    sw->orig = orig_out;
    sw->is_direct = ((flags & AUDIO_OUTPUT_FLAG_DIRECT) != 0);
    sw->open_flags = flags;
    sw->hw_fmt = orig_out->common.get_format(&orig_out->common);

    if (stock_profile_unread(orig_out)) {
        /*
         * The DAC's PCM was busy (another stream holds it), so the stock stream cannot play. Report the
         * requested config and reopen the stock stream at this stream's first takeover.
         */
        LOGE("open_output_stream(%s flags=%#x): stock profile unread (DAC busy): stock rate=%u ch_mask=%#x "
             "fmt=%#x, requested rate=%u ch_mask=%#x fmt=%#x",
             sw->is_direct ? "DIRECT" : "MIXER", flags,
             orig_out->common.get_sample_rate(&orig_out->common),
             orig_out->common.get_channels(&orig_out->common), sw->hw_fmt, req_rate, req_mask, req_fmt);
        size_t req_bps = format_bytes_per_sample(req_fmt);
        /* Nothing complete to report: refused, as the stock stream could not play */
        int refuse = (req_rate == 0 || req_mask == 0 || req_bps == 0) ? -22 : 0;
        if (!refuse && address) {
            size_t len = strlen(address) + 1;
            sw->open_address = (char *)malloc(len);
            if (sw->open_address) memcpy(sw->open_address, address, len);
            else refuse = -12;
        }
        if (refuse) {
            free(sw);
            w->orig->close_output_stream(w->orig, orig_out);
            if (cfg && req_fmt == AUDIO_FORMAT_PCM_FLOAT) {
                cfg->format = req_fmt;
            }
            return refuse;
        }
        sw->reopen_pending = true;
        sw->hal = w->orig;
        sw->open_handle = handle;
        sw->open_devices = devices;
        sw->open_cfg.sample_rate = req_rate;
        sw->open_cfg.channel_mask = req_mask;
        sw->open_cfg.format = (req_fmt == AUDIO_FORMAT_PCM_FLOAT) ? AUDIO_FORMAT_PCM_32_BIT : req_fmt;
        sw->hw_fmt = AUDIO_FORMAT_DEFAULT;   /* known at the reopen */
        sw->hw_rate = req_rate;
        sw->channels = count_channels_from_mask(req_mask);
        sw->client_format = req_fmt;
        sw->client_bps = req_bps;
        cfg->sample_rate = req_rate;
        cfg->channel_mask = req_mask;
        cfg->format = req_fmt;
    } else {
        sw->hw_rate = orig_out->common.get_sample_rate(&orig_out->common);
        sw->channels = count_channels_from_mask(orig_out->common.get_channels(&orig_out->common));
        if (promotes_to_s32(sw->hw_fmt, req_fmt)) {
            sw->needs_conv = true;
            sw->client_format = req_fmt;
            sw->client_bps = format_bytes_per_sample(req_fmt);
            if (cfg) cfg->format = req_fmt;
        } else {
            sw->needs_conv = false;
            sw->client_format = sw->hw_fmt;
            sw->client_bps = format_bytes_per_sample(sw->hw_fmt);
        }
        log_stream_format("open_output_stream", sw, req_rate, req_fmt);
    }

    if (orig_out->common.get_sample_rate)     sw->stream.common.get_sample_rate     = shim_out_get_sample_rate;
    if (orig_out->common.set_sample_rate)     sw->stream.common.set_sample_rate     = shim_out_set_sample_rate;
    if (orig_out->common.get_buffer_size)     sw->stream.common.get_buffer_size     = shim_out_get_buffer_size;
    if (orig_out->common.get_channels)        sw->stream.common.get_channels        = shim_out_get_channels;
    if (orig_out->common.get_format)          sw->stream.common.get_format          = shim_out_get_format;
    if (orig_out->common.set_format)          sw->stream.common.set_format          = shim_out_set_format;
    if (orig_out->common.standby)             sw->stream.common.standby             = shim_out_standby;
    if (orig_out->common.dump)                sw->stream.common.dump                = shim_out_dump;
    if (orig_out->common.set_parameters)      sw->stream.common.set_parameters      = shim_out_set_parameters;
    if (orig_out->common.get_parameters)      sw->stream.common.get_parameters      = shim_out_get_parameters;
    if (orig_out->common.add_audio_effect)    sw->stream.common.add_audio_effect    = shim_out_add_audio_effect;
    if (orig_out->common.remove_audio_effect) sw->stream.common.remove_audio_effect = shim_out_remove_audio_effect;

    if (orig_out->get_latency)               sw->stream.get_latency               = shim_out_get_latency;
    if (orig_out->set_volume)                sw->stream.set_volume                = shim_out_set_volume;
    if (orig_out->write)                     sw->stream.write                     = shim_out_write;
    if (orig_out->get_render_position)       sw->stream.get_render_position       = shim_out_get_render_position;
    if (orig_out->get_next_write_timestamp)  sw->stream.get_next_write_timestamp  = shim_out_get_next_write_timestamp;
    if (orig_out->get_presentation_position) sw->stream.get_presentation_position = shim_out_get_presentation_position;

    *stream_out = &sw->stream;
    return 0;
}

static void shim_close_output_stream(struct audio_hw_device *d, struct audio_stream_out *out) {
    struct shim_audio_device *w = to_shim_dev(d);
    if (!out) return;
    struct shim_stream_out *sw = to_shim_out(out);

    pthread_mutex_lock(&g_hw_switch_lock);
    pthread_mutex_lock(&g_overlay_lock);
    release_owner_locked(sw);
    pthread_mutex_unlock(&g_overlay_lock);
    w->orig->close_output_stream(w->orig, sw->orig);
    if (sw->unread_orig) {
        w->orig->close_output_stream(w->orig, sw->unread_orig);
    }
    pthread_mutex_unlock(&g_hw_switch_lock);

    free(sw->open_address);
    free(sw->conv_buf);
    free(sw);
}

/* ---- Module entry point (HMI) ---- */

static struct hw_module_t *g_orig_hmi = NULL;

static int shim_module_open(const struct hw_module_t *module, const char *id,
                            struct hw_device_t **device) {
    if (!id || strcmp(id, "audio_hw_if") != 0) {
        return -22;
    }

    pthread_mutex_lock(&g_dlopen_lock);
    if (!g_orig_hmi) {
        void *h = dlopen(ORIG_HAL_PATH, BIONIC_LP32_RTLD_NOW_LOCAL);
        if (!h) {
            LOGE("dlopen(%s) failed: %s", ORIG_HAL_PATH, dlerror());
            pthread_mutex_unlock(&g_dlopen_lock);
            return -2;
        }
        struct hw_module_t *hmi = (struct hw_module_t *)dlsym(h, "HMI");
        if (!hmi || !hmi->methods || !hmi->methods->open) {
            LOGE("dlsym(HMI) failed on %s", ORIG_HAL_PATH);
            dlclose(h);
            pthread_mutex_unlock(&g_dlopen_lock);
            return -22;
        }
        g_orig_hmi = hmi;
        LOGI("Loaded stock USB Audio HAL from %s (mod_api=%#x hal_api=%#x)",
             ORIG_HAL_PATH, g_orig_hmi->module_api_version, g_orig_hmi->hal_api_version);
#ifdef USB_HIFI_DIAG
        LOGI("diagnostic build");
#endif
    }
    struct hw_module_t *orig_hmi = g_orig_hmi;
    pthread_mutex_unlock(&g_dlopen_lock);

    struct hw_device_t *orig_hw = NULL;
    int ret = orig_hmi->methods->open(orig_hmi, id, &orig_hw);
    if (ret != 0 || !orig_hw) {
        LOGE("orig open failed: %d", ret);
        return ret;
    }

    struct shim_audio_device *sw = (struct shim_audio_device *)calloc(1, sizeof(*sw));
    if (!sw) {
        orig_hw->close(orig_hw);
        return -12;
    }
    struct audio_hw_device *orig = (struct audio_hw_device *)orig_hw;
    sw->orig = orig;

    sw->dev.common.tag     = orig->common.tag;
    sw->dev.common.version = orig->common.version;
    sw->dev.common.module  = (struct hw_module_t *)module;
    sw->dev.common.close   = shim_dev_close;

    if (orig->init_check)            sw->dev.init_check            = shim_init_check;
    if (orig->set_voice_volume)      sw->dev.set_voice_volume      = shim_set_voice_volume;
    if (orig->set_master_volume)     sw->dev.set_master_volume     = shim_set_master_volume;
    if (orig->set_mode)              sw->dev.set_mode              = shim_set_mode;
    if (orig->set_mic_mute)          sw->dev.set_mic_mute          = shim_set_mic_mute;
    if (orig->get_mic_mute)          sw->dev.get_mic_mute          = shim_get_mic_mute;
    if (orig->set_parameters)        sw->dev.set_parameters        = shim_set_parameters;
    if (orig->get_parameters)        sw->dev.get_parameters        = shim_get_parameters;
    if (orig->get_input_buffer_size) sw->dev.get_input_buffer_size = shim_get_input_buffer_size;
    if (orig->open_output_stream)    sw->dev.open_output_stream    = shim_open_output_stream;
    if (orig->close_output_stream)   sw->dev.close_output_stream   = shim_close_output_stream;
    if (orig->open_input_stream)     sw->dev.open_input_stream     = shim_open_input_stream;
    if (orig->close_input_stream)    sw->dev.close_input_stream    = shim_close_input_stream;
    if (orig->dump)                  sw->dev.dump                  = shim_dump;
    if (orig->create_audio_patch)    sw->dev.create_audio_patch    = shim_create_audio_patch;
    if (orig->release_audio_patch)   sw->dev.release_audio_patch   = shim_release_audio_patch;
    if (orig->get_audio_port)        sw->dev.get_audio_port        = shim_get_audio_port;
    if (orig->get_audio_port_v7)     sw->dev.get_audio_port_v7     = shim_get_audio_port_v7;

    *device = &sw->dev.common;
    return 0;
}

static struct hw_module_methods_t g_shim_methods = {
    .open = shim_module_open,
};

__attribute__((visibility("default")))
struct hw_module_t HMI = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
    .hal_api_version = HARDWARE_HAL_API_VERSION,
    .id = "audio",
    .name = "USB audio HW HAL (Direct PCM + Overlay Shim)",
    .author = "UIS7870 USB Direct HiFi",
    .methods = &g_shim_methods,
    .dso = NULL,
};
