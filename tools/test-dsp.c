// Copyright (C) 2026 Robert Amstadt
// SPDX-License-Identifier: GPL-3.0-only

// Offline checks for the Rainbow Meter DSP.
//
//     make test
//
// dlopens the native rainbow_meter.so and drives the real LV2 entry points.
// Nothing here is built for or run on the device.
//
// WHAT THESE ARE GUARDING. Every check below stands for a failure that is
// silent at build time and shows up only as "the LED says the wrong thing":
//
//   * A footswitch port that arrives HIGH at startup is not a press. mod-host
//     does exactly that after a restart, and read as an edge it would swap the
//     pedal to pair B on every reboot - a pedal that quietly watches the wrong
//     signal is worse than one that does not work.
//   * The block is one SECOND at the host rate, and derived from the rate
//     rather than assumed. A hardcoded 48000 would make the meter step twice a
//     second at 96 kHz.
//   * The peak LATCHES. It must not step before the second is up, and it must
//     hold for the whole of the next second rather than following the signal.
//   * The scale is dB and the band edges are the ones in the colour table. A
//     signal walked up in level must cross every band once, in order, and red
//     must appear only above -3 dBFS.
//   * A press pauses metering for two seconds and starts a fresh block. If the
//     accumulator were left running, the first reading after a swap would be
//     the loudest sample of BOTH pairs.
//   * The inactive pair is not read. If it were, the pedal would be a meter of
//     whatever is loudest rather than of what was selected.
//   * level and active_pair are connectionOptional, so run() must survive both
//     being NULL. A host that connects neither is not a bug in the host.
//   * The LED thread starts and stops cleanly. A thread left running past
//     cleanup() reads freed memory; one never started must not make run() fail.

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lv2/core/lv2.h>

#define RAINBOW_METER_URI "http://looperlative.com/plugins/rainbow_meter"

#define RATE 48000.0
#define N    4800            /* 0.1 s per block */

/* Must match BAND_EDGE_DB in rainbow_meter.c. Copied rather than shared
   because the point of the checks below is to catch the C changing. */
#define BAND_MAGENTA 0
#define BAND_BLUE    1
#define BAND_CYAN    2
#define BAND_GREEN   3
#define BAND_YELLOW  4
#define BAND_RED     5
#define BAND_DARK   (-1)

static int failures = 0;

static void
check(int ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

static const LV2_Descriptor*
find(const LV2_Descriptor* (*get)(uint32_t), const char* uri)
{
    for (uint32_t i = 0; ; ++i) {
        const LV2_Descriptor* d = get(i);
        if (!d) return NULL;
        if (strcmp(d->URI, uri) == 0) return d;
    }
}

/* Ports 0-2 are control, 3-6 the two input pairs. */
static float select_p, level_p, active_pair_p;

typedef struct {
    const LV2_Descriptor* d;
    LV2_Handle h;
    float* a_left;
    float* a_right;
    float* b_left;
    float* b_right;
} Rig;

/* An un-primed rig: no run() has happened yet, so the plugin has not seen its
   control ports at all. Only the startup-trigger check wants this. */
static Rig
rig_make(const LV2_Descriptor* d, double rate)
{
    Rig r;
    r.d = d;
    r.a_left = calloc(N, sizeof(float));
    r.a_right = calloc(N, sizeof(float));
    r.b_left = calloc(N, sizeof(float));
    r.b_right = calloc(N, sizeof(float));

    r.h = d->instantiate(d, rate, "", NULL);
    d->connect_port(r.h, 0, &select_p);
    d->connect_port(r.h, 1, &level_p);
    d->connect_port(r.h, 2, &active_pair_p);
    d->connect_port(r.h, 3, r.a_left);
    d->connect_port(r.h, 4, r.a_right);
    d->connect_port(r.h, 5, r.b_left);
    d->connect_port(r.h, 6, r.b_right);
    d->activate(r.h);

    select_p = 0.0f;
    level_p = 0.0f;
    active_pair_p = 0.0f;
    return r;
}

/* The usual rig. The zero-length run() is the plugin's first block, which is
   where it takes its baseline reading of the trigger port - a trigger port
   already high there is the startup case, not a press. */
static Rig
rig_primed(const LV2_Descriptor* d)
{
    Rig r = rig_make(d, RATE);
    d->run(r.h, 0);
    return r;
}

static void
rig_free(Rig* r)
{
    r->d->deactivate(r->h);
    r->d->cleanup(r->h);
    free(r->a_left);
    free(r->a_right);
    free(r->b_left);
    free(r->b_right);
}

static void
fill(float* buf, uint32_t n, float amplitude)
{
    for (uint32_t i = 0; i < n; i++) {
        buf[i] = amplitude;
    }
}

static void
silence(Rig* r, uint32_t n)
{
    memset(r->a_left, 0, n * sizeof(float));
    memset(r->a_right, 0, n * sizeof(float));
    memset(r->b_left, 0, n * sizeof(float));
    memset(r->b_right, 0, n * sizeof(float));
}

/* Run whole seconds of audio, in N-sample blocks. */
static void
run_seconds(Rig* r, double seconds)
{
    const uint32_t blocks = (uint32_t)(seconds * RATE / N);
    for (uint32_t i = 0; i < blocks; i++) {
        r->d->run(r->h, N);
    }
}

/* One momentary press: high for a block, then low. */
static void
press(Rig* r)
{
    select_p = 1.0f;
    r->d->run(r->h, N);
    select_p = 0.0f;
    r->d->run(r->h, N);
}

static float
db(float amplitude)
{
    return 20.0f * log10f(amplitude);
}

/* The band the reported level falls in, using the same walk as the plugin. */
static int
band_of(float level_db)
{
    static const float edges[6] = { -60.0f, -45.0f, -33.0f, -21.0f, -12.0f, -3.0f };
    int band = BAND_DARK;
    for (int i = 0; i < 6; i++) {
        if (level_db >= edges[i]) band = i;
    }
    return band;
}

// --------------------------------------------------------------------------

static void
test_starts_on_pair_a(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    run_seconds(&r, 1.2);
    check(active_pair_p == 1.0f, "starts on pair A");
    rig_free(&r);
}

/* mod-host hands trigger ports to the first run() after a restart already at
   1.0. Read as an edge, the pedal would come up watching pair B. */
static void
test_high_at_startup_is_not_a_press(const LV2_Descriptor* d)
{
    Rig r = rig_make(d, RATE);
    select_p = 1.0f;             /* high before the plugin has ever run */
    d->run(r.h, N);
    select_p = 0.0f;
    run_seconds(&r, 1.2);

    check(active_pair_p == 1.0f,
          "a trigger port already high at startup is not a press");
    rig_free(&r);
}

static void
test_press_toggles_pair(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);

    press(&r);
    const int after_first = (int)active_pair_p;

    press(&r);
    const int after_second = (int)active_pair_p;

    press(&r);
    const int after_third = (int)active_pair_p;

    check(after_first == 2 && after_second == 1 && after_third == 2,
          "each press toggles the pair A-B-A-B");
    rig_free(&r);
}

/* A trigger port that never returns to 0 must produce exactly one edge. Held
   down, the pedal must not flip pairs once a block. */
static void
test_held_switch_is_one_press(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);

    select_p = 1.0f;
    for (int i = 0; i < 8; i++) {
        d->run(r.h, N);
    }

    check(active_pair_p == 2.0f, "a held switch is one press, not many");
    rig_free(&r);
}

/* The whole scale, walked. Each amplitude is placed in the middle of its band
   so that a small change in the edges does not make this fail spuriously - what
   is being checked is that the mapping exists and is monotonic, and that red
   starts where the table says. */
static void
test_band_ladder(const LV2_Descriptor* d)
{
    static const struct { float amp_db; int band; const char* what; } cases[] = {
        { -70.0f, BAND_DARK,    "below -60 dBFS is dark" },
        { -52.0f, BAND_MAGENTA, "-52 dBFS is the magenta band" },
        { -38.0f, BAND_BLUE,    "-38 dBFS is the blue band" },
        { -26.0f, BAND_CYAN,    "-26 dBFS is the cyan band" },
        { -16.0f, BAND_GREEN,   "-16 dBFS is the green band" },
        {  -7.0f, BAND_YELLOW,  "-7 dBFS is the yellow band" },
        {  -1.0f, BAND_RED,     "-1 dBFS is the red band" },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Rig r = rig_primed(d);
        const float amp = powf(10.0f, cases[i].amp_db / 20.0f);
        fill(r.a_left, N, amp);
        fill(r.a_right, N, amp);

        run_seconds(&r, 1.5);        /* past the first latch */
        check(band_of(level_p) == cases[i].band, cases[i].what);
        rig_free(&r);
    }
}

/* -3 dBFS is the lower edge of red, so it and anything above it must be red and
   anything below must not be. This is the one edge the user is told to watch. */
static void
test_red_starts_at_minus_three(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, powf(10.0f, -3.5f / 20.0f));
    fill(r.a_right, N, 0.0f);
    run_seconds(&r, 1.5);
    const int below = band_of(level_p);
    rig_free(&r);

    Rig r2 = rig_primed(d);
    fill(r2.a_left, N, powf(10.0f, -2.5f / 20.0f));
    fill(r2.a_right, N, 0.0f);
    run_seconds(&r2, 1.5);
    const int above = band_of(level_p);
    rig_free(&r2);

    check(below == BAND_YELLOW && above == BAND_RED,
          "red starts at -3 dBFS and not before");
}

/* The reported level is the peak, and the peak is the larger of the two
   channels - not their sum, their average, or the left one. */
static void
test_level_is_the_peak_of_the_pair(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.02f);       /* about -34 dBFS */
    fill(r.a_right, N, 0.5f);       /* about -6 dBFS */
    run_seconds(&r, 1.5);

    check(fabsf(level_p - db(0.5f)) < 0.5f,
          "level is the louder channel of the pair, not a mix");
    rig_free(&r);
}

/* Negative samples count. A peak meter that forgot fabsf() would read an
   inverted signal as silence. */
static void
test_level_uses_absolute_value(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, -0.5f);
    fill(r.a_right, N, -0.5f);
    run_seconds(&r, 1.5);

    check(fabsf(level_p - db(0.5f)) < 0.5f,
          "a negative-going signal is metered by its absolute value");
    rig_free(&r);
}

/* The meter steps once a second and holds in between. Checked from both ends:
   nothing before the second is up, and the held value afterwards. */
static void
test_peak_latches_once_a_second(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.5f);
    fill(r.a_right, N, 0.5f);

    /* 0.5 s in: the block is half done, so nothing has been latched yet. */
    run_seconds(&r, 0.5);
    const float early = level_p;

    /* Past the first latch. */
    run_seconds(&r, 0.6);
    const float latched = level_p;

    /* The signal drops to nothing, but the latched value must hold for the
       rest of the second it is describing. */
    silence(&r, N);
    r.d->run(r.h, N);
    const float held = level_p;

    check(early <= -89.0f, "nothing is reported before the first second is up");
    check(fabsf(latched - db(0.5f)) < 0.5f, "the peak is latched after a second");
    check(held == latched, "the latched peak holds rather than following the signal");
    rig_free(&r);
}

/* One loud sample in an otherwise quiet second is what a peak meter is for. */
static void
test_a_single_transient_is_caught(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.001f);
    fill(r.a_right, N, 0.001f);
    r.a_left[N / 2] = 0.5f;

    r.d->run(r.h, N);
    r.a_left[N / 2] = 0.001f;       /* one block only */
    run_seconds(&r, 1.1);

    check(fabsf(level_p - db(0.5f)) < 0.5f,
          "a single loud sample sets the second's peak");
    rig_free(&r);
}

/* The inactive pair is not metered. Otherwise the pedal reports whatever is
   loudest anywhere, which is not what it claims to do. */
static void
test_inactive_pair_is_ignored(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.01f);       /* -40 dBFS on A */
    fill(r.a_right, N, 0.01f);
    fill(r.b_left, N, 0.9f);        /* nearly full scale on B */
    fill(r.b_right, N, 0.9f);

    run_seconds(&r, 1.5);
    const float on_a = level_p;

    press(&r);
    run_seconds(&r, 3.5);           /* past the confirmation and a full block */
    const float on_b = level_p;

    check(fabsf(on_a - db(0.01f)) < 0.5f,
          "while A is selected the pedal meters A and ignores B");
    check(fabsf(on_b - db(0.9f)) < 0.5f,
          "after a press the pedal meters B and ignores A");
    rig_free(&r);
}

/* Metering is paused for the two-second confirmation, and a fresh block starts
   when it ends. A reading arriving early would be the wrong pair's. */
static void
test_press_pauses_metering(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.5f);
    fill(r.a_right, N, 0.5f);
    fill(r.b_left, N, 0.5f);
    fill(r.b_right, N, 0.5f);

    run_seconds(&r, 1.5);
    check(level_p > -89.0f, "the pedal is metering before the press");

    press(&r);
    check(level_p <= -89.0f, "the press clears the reading immediately");

    run_seconds(&r, 1.5);           /* still inside the 2 s window */
    check(level_p <= -89.0f, "nothing is metered during the confirmation");

    run_seconds(&r, 1.6);           /* window over, plus a full block */
    check(level_p > -89.0f, "metering resumes after the confirmation");
    rig_free(&r);
}

/* The block length comes from the host rate. A hardcoded 48000 would make a
   96 kHz host latch every half second. */
static void
test_block_follows_the_host_rate(const LV2_Descriptor* d)
{
    Rig r = rig_make(d, 96000.0);
    d->run(r.h, 0);
    fill(r.a_left, N, 0.5f);
    fill(r.a_right, N, 0.5f);

    /* 0.75 s of 96 kHz audio: 72000 frames, well past 48000 and short of one
       second at the real rate. */
    for (int i = 0; i < 15; i++) {
        d->run(r.h, N);
    }
    const float early = level_p;

    for (int i = 0; i < 8; i++) {
        d->run(r.h, N);
    }
    const float latched = level_p;

    check(early <= -89.0f, "at 96 kHz nothing latches after only 48000 frames");
    check(fabsf(latched - db(0.5f)) < 0.5f, "at 96 kHz the block is still a second");
    rig_free(&r);
}

/* level and active_pair are lv2:connectionOptional. A host that connects
   neither is within its rights, and run() must not dereference them. */
static void
test_optional_ports_may_be_null(const LV2_Descriptor* d)
{
    float* a_left = calloc(N, sizeof(float));
    float* a_right = calloc(N, sizeof(float));
    float* b_left = calloc(N, sizeof(float));
    float* b_right = calloc(N, sizeof(float));

    LV2_Handle h = d->instantiate(d, RATE, "", NULL);
    d->connect_port(h, 0, &select_p);
    d->connect_port(h, 1, NULL);
    d->connect_port(h, 2, NULL);
    d->connect_port(h, 3, a_left);
    d->connect_port(h, 4, a_right);
    d->connect_port(h, 5, b_left);
    d->connect_port(h, 6, b_right);
    d->activate(h);

    select_p = 0.0f;
    fill(a_left, N, 0.5f);
    fill(a_right, N, 0.5f);
    for (int i = 0; i < 15; i++) {
        d->run(h, N);
    }
    select_p = 1.0f;
    d->run(h, N);
    select_p = 0.0f;
    d->run(h, N);

    d->deactivate(h);
    d->cleanup(h);
    free(a_left);
    free(a_right);
    free(b_left);
    free(b_right);

    check(1, "run() survives level and active_pair being unconnected");
}

/* A zero-length block is legal and must not latch anything or advance the
   block counter past its end. */
static void
test_zero_length_block(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.5f);
    fill(r.a_right, N, 0.5f);

    for (int i = 0; i < 40; i++) {
        r.d->run(r.h, 0);
    }
    check(level_p <= -89.0f, "zero-length blocks meter nothing");

    run_seconds(&r, 1.1);
    check(fabsf(level_p - db(0.5f)) < 0.5f,
          "metering still works after a run of zero-length blocks");
    rig_free(&r);
}

/* activate() must put the pedal back on pair A with nothing latched, so a
   pedalboard reload does not come up mid-reading on the wrong pair. */
static void
test_activate_resets(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.5f);
    fill(r.a_right, N, 0.5f);
    run_seconds(&r, 1.5);
    press(&r);

    r.d->deactivate(r.h);
    r.d->activate(r.h);
    r.d->run(r.h, 0);
    r.d->run(r.h, N);

    check(active_pair_p == 1.0f, "activate() returns to pair A");
    check(level_p <= -89.0f, "activate() clears the latched peak");
    rig_free(&r);
}

/* deactivate() stops the LED thread; activate() must be able to start it
   again. A one-shot start would leave a reloaded pedalboard with a dark LED. */
static void
test_activate_deactivate_cycles(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);

    for (int i = 0; i < 5; i++) {
        r.d->deactivate(r.h);
        r.d->activate(r.h);
        r.d->run(r.h, 0);
        fill(r.a_left, N, 0.5f);
        fill(r.a_right, N, 0.5f);
        run_seconds(&r, 1.1);
    }

    check(fabsf(level_p - db(0.5f)) < 0.5f,
          "the pedal still meters after repeated activate/deactivate cycles");
    rig_free(&r);
}

/* cleanup() without a preceding deactivate() is legal for a host tearing
   everything down, and must still join the LED thread. */
static void
test_cleanup_without_deactivate(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    run_seconds(&r, 0.5);

    r.d->cleanup(r.h);
    free(r.a_left);
    free(r.a_right);
    free(r.b_left);
    free(r.b_right);

    check(1, "cleanup() without deactivate() does not hang or crash");
}

/* The HMI notification interface is what mod-host asks for by URI. Returning
   NULL for it means no LED, which is the whole pedal. */
static void
test_extension_data(const LV2_Descriptor* d)
{
    const void* hmi = d->extension_data("http://moddevices.com/ns/hmi#PluginNotification");
    const void* nope = d->extension_data("http://lv2plug.in/ns/ext/state#interface");

    check(hmi != NULL, "extension_data returns the HMI notification interface");
    check(nope == NULL, "extension_data returns NULL for anything else");
}

/* Nothing here has an audio output to check, so the only thing left to say
   about the inputs is that the plugin never writes to them. */
static void
test_inputs_are_not_written(const LV2_Descriptor* d)
{
    Rig r = rig_primed(d);
    fill(r.a_left, N, 0.5f);
    fill(r.a_right, N, 0.25f);
    fill(r.b_left, N, 0.125f);
    fill(r.b_right, N, 0.0625f);

    run_seconds(&r, 2.0);

    int clean = 1;
    for (uint32_t i = 0; i < N; i++) {
        if (r.a_left[i] != 0.5f || r.a_right[i] != 0.25f
            || r.b_left[i] != 0.125f || r.b_right[i] != 0.0625f) {
            clean = 0;
            break;
        }
    }
    check(clean, "the plugin never writes to its input buffers");
    rig_free(&r);
}

// --------------------------------------------------------------------------

int
main(int argc, char** argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: test-dsp <rainbow_meter.so>\n");
        return 2;
    }

    void* lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }

    const LV2_Descriptor* (*get)(uint32_t) = dlsym(lib, "lv2_descriptor");
    if (!get) { fprintf(stderr, "no lv2_descriptor in %s\n", argv[1]); return 2; }

    uint32_t n = 0;
    while (get(n)) n++;

    printf("Driving %s:\n", argv[1]);
    check(n == 1, "binary exports exactly 1 plugin");

    const LV2_Descriptor* d = find(get, RAINBOW_METER_URI);
    check(d != NULL, "descriptor present");
    if (!d) { printf("\nFAILURES\n"); return 1; }

    test_starts_on_pair_a(d);
    test_high_at_startup_is_not_a_press(d);
    test_press_toggles_pair(d);
    test_held_switch_is_one_press(d);
    test_band_ladder(d);
    test_red_starts_at_minus_three(d);
    test_level_is_the_peak_of_the_pair(d);
    test_level_uses_absolute_value(d);
    test_peak_latches_once_a_second(d);
    test_a_single_transient_is_caught(d);
    test_inactive_pair_is_ignored(d);
    test_press_pauses_metering(d);
    test_block_follows_the_host_rate(d);
    test_optional_ports_may_be_null(d);
    test_zero_length_block(d);
    test_activate_resets(d);
    test_activate_deactivate_cycles(d);
    test_cleanup_without_deactivate(d);
    test_extension_data(d);
    test_inputs_are_not_written(d);

    printf("\n%s\n", failures ? "FAILURES" : "all checks passed");
    return failures ? 1 : 0;
}
