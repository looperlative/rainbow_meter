// Copyright (C) 2026 Robert Amstadt
// SPDX-License-Identifier: GPL-3.0-only

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lv2/core/lv2.h"

// MOD's HMI extension, vendored rather than included from the sysroot: a stock
// machine has no copy at all, and the LoopPad one carries a local set_led_rgb
// patch. See the banner in lv2-hmi.h - a layout disagreement with mod-host's
// copy sends calls through the wrong vtable slot, so the two must stay in step.
#include "lv2-hmi.h"

#define RAINBOW_METER_URI "http://looperlative.com/plugins/rainbow_meter"

// --------------------------------------------------------------------------
//  Metering
// --------------------------------------------------------------------------
// One second of peak, latched. Not a rolling window and not a decay: the point
// of the pedal is a colour that can be read at a glance while playing, and a
// colour that is changing continuously cannot be. So the loudest sample of the
// second just ended is held for the whole of the next second.
#define BLOCK_SECONDS 1.0

// How long the LED confirms a press before metering resumes. Metering is
// paused for the whole window and a fresh block starts at the end of it, so the
// first colour after a press describes a full second of the newly selected pair
// rather than a second straddling both.
#define CONFIRM_SECONDS 2.0

// Reported when there is nothing to report. Floored rather than -inf so the
// port carries a number the modgui can compare against, and low enough to sit
// clearly below the bottom of the ladder.
#define LEVEL_FLOOR_DB -90.0f

// --------------------------------------------------------------------------
//  The colour ladder
// --------------------------------------------------------------------------
//  Six bands, not a continuous gradient, and EVERY CHANNEL IS 0 OR 255. That is
//  not a stylistic choice: the pad's LED channels are three levels, not 256 -
//  padd.c's pad_intensity() maps exactly 255 to LED_BRIGHT, 1..254 to LED_DIM
//  and 0 to LED_OFF - so any intermediate value collapses and neighbouring hues
//  become the same colour. An orange band at FF 80 00 would be indistinguishable
//  from the yellow one, which is why the rainbow here runs
//  magenta-blue-cyan-green-yellow-red and skips orange.
//
//  Restricting to the saturated corners also lands every band squarely on one of
//  the eight LV2_HMI_LED_Colour entries, which is what stock MOD firmware gets
//  when there is no set_led_rgb at all. So the RGB path and the fallback path
//  show the SAME six colours rather than merely similar ones.
//
//  Magenta stands in for violet. There is no violet corner.
//
//  The thresholds are dBFS and the ladder is therefore logarithmic. The top
//  band starts at -3, so red means the last three decibels of headroom and
//  nothing else. Below the bottom band the LED is dark: that is briefly
//  ambiguous with the pair-B press confirmation, which is acceptable because
//  the confirmation resolves within two seconds and a silent input has nothing
//  to say anyway.
//
//  modgui/javascript.js applies this same table to the level port. Change one,
//  change the other, or the pedal's face and its footswitch disagree.
// --------------------------------------------------------------------------
#define NUM_BANDS 6

// Lower edge of each band, quietest first. A peak at or above BAND_EDGE_DB[i]
// and below BAND_EDGE_DB[i+1] is band i.
static const float BAND_EDGE_DB[NUM_BANDS] = {
    -60.0f,   // magenta
    -45.0f,   // blue
    -33.0f,   // cyan
    -21.0f,   // green
    -12.0f,   // yellow
    -3.0f     // red
};

static const uint8_t BAND_RGB[NUM_BANDS][3] = {
    { 0xFF, 0x00, 0xFF },   // magenta - standing in for violet
    { 0x00, 0x00, 0xFF },   // blue
    { 0x00, 0xFF, 0xFF },   // cyan
    { 0x00, 0xFF, 0x00 },   // green
    { 0xFF, 0xFF, 0x00 },   // yellow
    { 0xFF, 0x00, 0x00 }    // red - back off
};

static const LV2_HMI_LED_Colour BAND_FALLBACK[NUM_BANDS] = {
    LV2_HMI_LED_Colour_Magenta,
    LV2_HMI_LED_Colour_Blue,
    LV2_HMI_LED_Colour_Cyan,
    LV2_HMI_LED_Colour_Green,
    LV2_HMI_LED_Colour_Yellow,
    LV2_HMI_LED_Colour_Red
};

// Band index for "quieter than the bottom of the ladder", and for the white
// pair-A confirmation. Neither is a rainbow band, so both sit outside 0..5.
#define BAND_DARK  (-1)
#define BAND_WHITE (-2)

// How often the LED thread wakes. It sends nothing when nothing changed, so
// this is an upper bound on latency and not on traffic - and with a meter that
// steps once a second, almost every wakeup sends nothing. 20 Hz is here for the
// press confirmation, which is the only sub-second event the pedal has.
#define LED_INTERVAL_NS (50 * 1000 * 1000)

typedef enum {
    PORT_SELECT      = 0,
    PORT_LEVEL       = 1,
    PORT_ACTIVE_PAIR = 2,
    PORT_AUDIO_BASE  = 3
} PortIndex;

// Audio inputs, in port order: pair A left/right then pair B left/right.
#define NUM_AUDIO_IN 4

typedef struct {
    // Control ports. Named after their port symbols. level and active_pair are
    // connectionOptional, so both may legitimately be NULL.
    const float* select;
    float* level;
    float* active_pair;

    const float* audio_in[NUM_AUDIO_IN];

    double sample_rate;

    // --- audio thread only -------------------------------------------------
    bool first_run;
    bool prev_select;
    int pair;                   // 1 = A, 2 = B
    float peak;                 // running max over the block in progress
    float display_peak;         // the latched value the LED and level report
    uint32_t block_frames;      // frames into the block in progress
    uint32_t block_length;      // BLOCK_SECONDS at the host rate
    uint32_t confirm_frames;    // frames left of the press confirmation
    uint32_t confirm_length;    // CONFIRM_SECONDS at the host rate

    // --- shared ------------------------------------------------------------
    // What the LED should show, packed into one word so the LED thread reads a
    // single consistent value rather than a band from one moment and a pair
    // from another. Low byte is band + 8 (biased so the negatives fit in a
    // byte), next byte is the pair.
    atomic_uint led_state;

    // --- LED thread --------------------------------------------------------
    const LV2_HMI_WidgetControl* hmi_wc;
    atomic_uintptr_t hmi_addr;      // LV2_HMI_Addressing, 0 when unaddressed
    uint32_t hmi_caps;
    uint8_t hmi_last[3];
    bool hmi_last_valid;

    pthread_t led_thread;
    pthread_mutex_t led_mutex;
    pthread_cond_t led_wake;
    atomic_bool led_thread_stop;
    bool led_thread_running;
} RainbowMeter;

// --------------------------------------------------------------------------
//  Shared state packing
// --------------------------------------------------------------------------
static unsigned
pack_led_state(int band, int pair)
{
    return (unsigned)(band + 8) | ((unsigned)pair << 8);
}

static void
unpack_led_state(unsigned packed, int* band, int* pair)
{
    *band = (int)(packed & 0xFFu) - 8;
    *pair = (int)((packed >> 8) & 0xFFu);
}

// Which band a linear peak falls in, or BAND_DARK below the ladder. Done in dB
// rather than by comparing against precomputed linear thresholds so that the
// table above is the single description of the scale.
static int
band_for_peak(float peak)
{
    if (!(peak > 0.0f)) {
        return BAND_DARK;
    }

    const float db = 20.0f * log10f(peak);

    int band = BAND_DARK;
    for (int i = 0; i < NUM_BANDS; i++) {
        if (db >= BAND_EDGE_DB[i]) {
            band = i;
        }
    }
    return band;
}

static float
peak_to_db(float peak)
{
    if (!(peak > 0.0f)) {
        return LEVEL_FLOOR_DB;
    }

    const float db = 20.0f * log10f(peak);
    return db < LEVEL_FLOOR_DB ? LEVEL_FLOOR_DB : db;
}

// --------------------------------------------------------------------------
//  HMI LEDs
// --------------------------------------------------------------------------
static void
hmi_paint(RainbowMeter* self, int band, LV2_HMI_Addressing a,
          const uint8_t rgb[3])
{
    const LV2_HMI_WidgetControl* wc = self->hmi_wc;

    // Both tests are needed. The size alone would trust a host that reports a
    // big struct with an empty slot; the NULL check alone would read past the
    // end of a smaller struct to find out.
    if (wc->size >= LV2_HMI_WIDGETCONTROL_SIZE_SET_LED_RGB
        && wc->set_led_rgb != NULL) {
        wc->set_led_rgb(wc->handle, a, rgb[0], rgb[1], rgb[2],
                        LV2_HMI_LED_Blink_None, 0);
        return;
    }

    // Stock MOD firmware: eight fixed colours, no RGB. Every band was chosen to
    // be one of them, so this shows the same ladder rather than an approximation
    // of it. set_led_with_brightness and not set_led_with_blink because a
    // footswitch that blinks continuously is a distraction, not information.
    LV2_HMI_LED_Colour colour = LV2_HMI_LED_Colour_Off;
    if (band == BAND_WHITE) {
        colour = LV2_HMI_LED_Colour_White;
    } else if (band >= 0 && band < NUM_BANDS) {
        colour = BAND_FALLBACK[band];
    }

    wc->set_led_with_brightness(wc->handle, a, colour,
                                colour == LV2_HMI_LED_Colour_Off ? 0 : 100);
}

static void
hmi_update_led(RainbowMeter* self)
{
    if (self->hmi_wc == NULL) {
        return;
    }

    LV2_HMI_Addressing a = (LV2_HMI_Addressing)atomic_load_explicit(
        &self->hmi_addr, memory_order_acquire);

    if (a == NULL) {
        return;
    }

    if ((self->hmi_caps & LV2_HMI_AddressingCapability_LED) == 0) {
        return;
    }

    int band = BAND_DARK;
    int pair = 1;
    unpack_led_state(atomic_load_explicit(&self->led_state,
                                          memory_order_acquire),
                     &band, &pair);

    uint8_t rgb[3] = { 0, 0, 0 };
    if (band == BAND_WHITE) {
        rgb[0] = rgb[1] = rgb[2] = 0xFF;
    } else if (band >= 0 && band < NUM_BANDS) {
        rgb[0] = BAND_RGB[band][0];
        rgb[1] = BAND_RGB[band][1];
        rgb[2] = BAND_RGB[band][2];
    }

    if (self->hmi_last_valid
        && self->hmi_last[0] == rgb[0]
        && self->hmi_last[1] == rgb[1]
        && self->hmi_last[2] == rgb[2]) {
        return;
    }

    self->hmi_last[0] = rgb[0];
    self->hmi_last[1] = rgb[1];
    self->hmi_last[2] = rgb[2];
    self->hmi_last_valid = true;

    hmi_paint(self, band, a, rgb);
}

// Painting runs here and never in run(): set_led_rgb takes a mutex inside
// mod-host and writes to a shared-memory ring, neither of which belongs on the
// audio thread.
static void*
led_thread_main(void* arg)
{
    RainbowMeter* self = (RainbowMeter*)arg;

    pthread_mutex_lock(&self->led_mutex);

    while (!atomic_load_explicit(&self->led_thread_stop,
                                 memory_order_acquire)) {
        hmi_update_led(self);

        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += LED_INTERVAL_NS;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }

        pthread_cond_timedwait(&self->led_wake, &self->led_mutex, &deadline);
    }

    pthread_mutex_unlock(&self->led_mutex);
    return NULL;
}

static void
hmi_addressed(LV2_Handle handle, uint32_t index, LV2_HMI_Addressing addressing,
              const LV2_HMI_AddressingInfo* info)
{
    RainbowMeter* self = (RainbowMeter*)handle;

    // One button, so this is an equality test rather than a range. Any other
    // port of ours can be addressed too and we have nothing to paint for it.
    if (index != (uint32_t)PORT_SELECT) {
        return;
    }

    self->hmi_caps = (info != NULL) ? info->caps : 0u;

    // Invalidate the cache so the next pass repaints unconditionally: the
    // actuator has just been bound and is showing whatever the surface decided,
    // not what we last sent.
    self->hmi_last_valid = false;

    // Released last, so a reader that sees the handle also sees the caps.
    atomic_store_explicit(&self->hmi_addr, (uintptr_t)addressing,
                          memory_order_release);
}

static void
hmi_unaddressed(LV2_Handle handle, uint32_t index)
{
    RainbowMeter* self = (RainbowMeter*)handle;

    if (index != (uint32_t)PORT_SELECT) {
        return;
    }

    // Store first thing: once this returns, the host is free to hand the same
    // addressing to another plugin.
    atomic_store_explicit(&self->hmi_addr, 0, memory_order_release);
}

// --------------------------------------------------------------------------
//  LV2
// --------------------------------------------------------------------------
static LV2_Handle
instantiate(const LV2_Descriptor* descriptor, double rate,
            const char* bundle_path, const LV2_Feature* const* features)
{
    (void)descriptor;
    (void)bundle_path;

    RainbowMeter* self = (RainbowMeter*)calloc(1, sizeof(RainbowMeter));
    if (!self) {
        return NULL;
    }

    self->sample_rate = rate;

    // Both derived from the host rate, never from an assumed 48000: a 96 kHz
    // host must still get a one-second block and a two-second confirmation.
    self->block_length = (uint32_t)(BLOCK_SECONDS * rate);
    if (self->block_length < 1) {
        self->block_length = 1;
    }
    self->confirm_length = (uint32_t)(CONFIRM_SECONDS * rate);

    self->pair = 1;
    self->first_run = true;
    atomic_init(&self->led_state, pack_led_state(BAND_DARK, 1));
    atomic_init(&self->hmi_addr, 0);
    atomic_init(&self->led_thread_stop, false);

    for (uint32_t i = 0; features && features[i]; i++) {
        if (strcmp(features[i]->URI, LV2_HMI__WidgetControl) == 0) {
            self->hmi_wc = (const LV2_HMI_WidgetControl*)features[i]->data;
        }
    }

    if (pthread_mutex_init(&self->led_mutex, NULL) != 0) {
        free(self);
        return NULL;
    }
    if (pthread_cond_init(&self->led_wake, NULL) != 0) {
        pthread_mutex_destroy(&self->led_mutex);
        free(self);
        return NULL;
    }

    return (LV2_Handle)self;
}

static void
connect_port(LV2_Handle instance, uint32_t port, void* data)
{
    RainbowMeter* self = (RainbowMeter*)instance;

    switch ((PortIndex)port) {
        case PORT_SELECT:      self->select = (const float*)data; return;
        case PORT_LEVEL:       self->level = (float*)data; return;
        case PORT_ACTIVE_PAIR: self->active_pair = (float*)data; return;
        default: break;
    }

    const uint32_t audio = port - PORT_AUDIO_BASE;
    if (audio < NUM_AUDIO_IN) {
        self->audio_in[audio] = (const float*)data;
    }
}

static void
activate(LV2_Handle instance)
{
    RainbowMeter* self = (RainbowMeter*)instance;

    self->peak = 0.0f;
    self->display_peak = 0.0f;
    self->block_frames = 0;
    self->confirm_frames = 0;
    self->pair = 1;

    // Deliberately not seeded from *select here: the port may not be connected
    // yet. run() seeds the edge detector on its first call instead.
    self->first_run = true;

    atomic_store_explicit(&self->led_state, pack_led_state(BAND_DARK, 1),
                          memory_order_release);

    self->hmi_last_valid = false;

    if (!self->led_thread_running) {
        atomic_store_explicit(&self->led_thread_stop, false,
                              memory_order_release);
        if (pthread_create(&self->led_thread, NULL, led_thread_main, self)
            == 0) {
            self->led_thread_running = true;
        }
        // A failed pthread_create is not fatal. The pedal still meters and
        // still drives its modgui; it just has no hardware LED.
    }
}

static void
run(LV2_Handle instance, uint32_t n_samples)
{
    RainbowMeter* self = (RainbowMeter*)instance;

    // The trigger port is the only one that is not connectionOptional, but a
    // host that has not connected the audio yet must not crash us either.
    if (!self->select) {
        return;
    }

    const bool select_pressed = *self->select > 0.5f;

    // mod-host hands trigger ports to the first run() after a restart already
    // sitting at 1.0, and with prev_select starting false that reads as a press
    // - the pedal would swap pairs on every restart. Seed instead.
    if (self->first_run) {
        self->prev_select = select_pressed;
        self->first_run = false;
    }

    const bool select_triggered = select_pressed && !self->prev_select;
    self->prev_select = select_pressed;

    if (select_triggered) {
        self->pair = (self->pair == 1) ? 2 : 1;

        // Everything about the block in progress described the other pair, so
        // none of it survives. The confirmation window then runs before a new
        // block starts.
        self->peak = 0.0f;
        self->display_peak = 0.0f;
        self->block_frames = 0;
        self->confirm_frames = self->confirm_length;
    }

    const float* left = self->audio_in[self->pair == 1 ? 0 : 2];
    const float* right = self->audio_in[self->pair == 1 ? 1 : 3];

    if (self->confirm_frames > 0) {
        // Metering is paused for the whole window. Consume the block against
        // it and accumulate nothing.
        self->confirm_frames = (n_samples >= self->confirm_frames)
                                   ? 0
                                   : self->confirm_frames - n_samples;
    } else if (left && right && n_samples > 0) {
        float peak = self->peak;
        uint32_t block_frames = self->block_frames;
        const uint32_t block_length = self->block_length;
        float display_peak = self->display_peak;

        for (uint32_t i = 0; i < n_samples; i++) {
            const float l = fabsf(left[i]);
            const float r = fabsf(right[i]);
            const float m = l > r ? l : r;
            if (m > peak) {
                peak = m;
            }

            if (++block_frames >= block_length) {
                // Latch and start the next second. The latched value is what
                // the LED and the level port report for the whole of it.
                display_peak = peak;
                peak = 0.0f;
                block_frames = 0;
            }
        }

        self->peak = peak;
        self->block_frames = block_frames;
        self->display_peak = display_peak;
    }

    const bool confirming = self->confirm_frames > 0;

    int band;
    if (confirming) {
        // White for pair A, dark for pair B. Which pair is being confirmed is
        // the pair now selected, since the toggle happens before the window.
        band = (self->pair == 1) ? BAND_WHITE : BAND_DARK;
    } else {
        band = band_for_peak(self->display_peak);
    }

    atomic_store_explicit(&self->led_state, pack_led_state(band, self->pair),
                          memory_order_release);

    if (self->level) {
        *self->level = confirming ? LEVEL_FLOOR_DB
                                  : peak_to_db(self->display_peak);
    }
    if (self->active_pair) {
        *self->active_pair = (float)self->pair;
    }
}

static void
stop_led_thread(RainbowMeter* self)
{
    if (!self->led_thread_running) {
        return;
    }

    // Signal under the mutex the thread waits on, so a stop raised while it is
    // between wakeups is seen immediately rather than up to 50 ms later.
    pthread_mutex_lock(&self->led_mutex);
    atomic_store_explicit(&self->led_thread_stop, true, memory_order_release);
    pthread_cond_signal(&self->led_wake);
    pthread_mutex_unlock(&self->led_mutex);

    pthread_join(self->led_thread, NULL);
    self->led_thread_running = false;
}

static void
deactivate(LV2_Handle instance)
{
    RainbowMeter* self = (RainbowMeter*)instance;

    // The thread goes down here and not only in cleanup(): a deactivated plugin
    // must stop painting, or a pedal switched off keeps colouring its LED.
    stop_led_thread(self);
}

static void
cleanup(LV2_Handle instance)
{
    RainbowMeter* self = (RainbowMeter*)instance;
    if (!self) {
        return;
    }

    // activate() without a matching deactivate() is legal for a host that is
    // simply tearing everything down, so this cannot assume the thread is gone.
    stop_led_thread(self);

    pthread_cond_destroy(&self->led_wake);
    pthread_mutex_destroy(&self->led_mutex);
    free(self);
}

static const void*
extension_data(const char* uri)
{
    // The LED is the whole point of the pedal, and mod-host only asks for this
    // if rainbow_meter.ttl advertises hmi:PluginNotification.
    static const LV2_HMI_PluginNotification notification = {
        hmi_addressed,
        hmi_unaddressed
    };

    if (strcmp(uri, LV2_HMI__PluginNotification) == 0) {
        return &notification;
    }
    return NULL;
}

static const LV2_Descriptor descriptor = {
    RAINBOW_METER_URI,
    instantiate,
    connect_port,
    activate,
    run,
    deactivate,
    cleanup,
    extension_data
};

LV2_SYMBOL_EXPORT
const LV2_Descriptor*
lv2_descriptor(uint32_t index)
{
    switch (index) {
        case 0:  return &descriptor;
        default: return NULL;
    }
}
