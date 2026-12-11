// Tests for the bus dynamics example (examples/AMY_dynamics, docs/dynamics.md):
// the static curve, the knee, attack and release times, the sidechain key,
// the note-keyed duck and gate, velocity scaling, a duck keyed by the
// sequencer, the latency_ms lead, and bit-exact bypass. A probe wraps the
// example's bus hook and keeps every bus block before and after it, so each
// gain is measured, not inferred.
//
// Build/run with `make ctest`.

#include <stdio.h>
#include <string.h>
#include <math.h>
#include "amy.h"
#include "amy_dynamics.h"

void delay_ms(uint32_t ms) { (void)ms; }

static int failures = 0;
#define CHECK(cond, fmt, ...) do {                                        \
    if (cond) printf("  ok   " fmt "\n", ##__VA_ARGS__);                  \
    else { printf("  FAIL " fmt "\n", ##__VA_ARGS__); failures++; }       \
} while (0)

#define NS (AMY_NCHANS * AMY_BLOCK_SIZE)
#define SUB 32
#define NSUB (AMY_BLOCK_SIZE / SUB)
#define SUB_MS (SUB * 1000.0 / AMY_SAMPLE_RATE)

static void (*inner)(uint16_t, SAMPLE *, uint16_t);
static SAMPLE pre[DYN_BUSES][NS], post[DYN_BUSES][NS];

static void probe(uint16_t bus, SAMPLE *buf, uint16_t len) {
    static SAMPLE *ptr[DYN_BUSES];
    if (bus < DYN_BUSES) { memcpy(pre[bus], buf, sizeof(pre[bus])); ptr[bus] = buf; }
    inner(bus, buf, len);
    if (bus == amy_global.highest_bus)
        for (int b = 0; b <= bus && b < DYN_BUSES; b++) memcpy(post[b], ptr[b], sizeof(post[b]));
}

// Blocks in which triggers reached the CV hook.
static uint32_t hit_blocks[8];
static int hits;
static void cv_probe(uint8_t channel, float volts) {
    if (channel == DYN_TRIGGER_CV && volts > 0 && hits < 8) hit_blocks[hits++] = amy_global.total_blocks;
    dyn_cv_output(channel, volts);
}

static void restart(void) {
    amy_stop();
    amy_config_t c = amy_default_config();
    c.features.startup_bleep = 0;
    c.features.default_synths = 0;
    c.features.chorus = 0;
    c.features.reverb = 0;
    c.features.echo = 0;
    dyn_install(&c);
    inner = c.amy_external_bus_postprocess_hook;
    c.amy_external_bus_postprocess_hook = probe;
    c.amy_external_cv_output_hook = cv_probe;
    hits = 0;
    amy_start(c);
    for (int b = 0; b < DYN_BUSES; b++) dyn_set_comp(b, NULL);
    dyn_set_duck(NULL);
}

static void wire(const char *s) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", s);
    amy_add_message(buf);
}

static void render(int blocks) { for (int i = 0; i < blocks; i++) amy_simple_fill_buffer(); }

// Gain of sub-block s of the last block on bus b, dB: power ratio post/pre.
static double sub_gain_db(int b, int s) {
    double ep = 0, eq = 0;
    for (int c = 0; c < AMY_NCHANS; c++)
        for (int i = 0; i < SUB; i++) {
            double x = S2F(pre[b][c * AMY_BLOCK_SIZE + s * SUB + i]);
            double y = S2F(post[b][c * AMY_BLOCK_SIZE + s * SUB + i]);
            ep += x * x; eq += y * y;
        }
    return ep > 0 ? 10.0 * log10(eq / ep) : 0.0;
}

static double block_gain_db(int b) {
    double g = 0;
    for (int s = 0; s < NSUB; s++) g += sub_gain_db(b, s);
    return g / NSUB;
}

// Peak level of bus b's last block before the dynamics, dB re 1.0.
static double pre_level_db(int b) {
    double m = 0;
    for (int i = 0; i < NS; i++) { double a = fabs(S2F(pre[b][i])); if (a > m) m = a; }
    return 20.0 * log10(m);
}

static int same_block(int b) { return memcmp(pre[b], post[b], sizeof(pre[b])) == 0; }

// Per-sub-block gain trajectory of bus b over the next `blocks` blocks.
#define TRAJ_MAX 4096
static double traj[TRAJ_MAX];
static int trajectory(int b, int blocks) {
    int n = 0;
    for (int k = 0; k < blocks; k++) {
        render(1);
        for (int s = 0; s < NSUB && n < TRAJ_MAX; s++) traj[n++] = sub_gain_db(b, s);
    }
    return n;
}

// First sub-block index from `from` on at which traj crosses `level` (going in
// `dir`, -1 down / +1 up).
static int crossing(int from, int n, double level, int dir) {
    for (int i = from < 0 ? n : from; i < n; i++)
        if ((dir < 0 && traj[i] <= level) || (dir > 0 && traj[i] >= level)) return i;
    return -1;
}

static dyn_comp_t comp_defaults(void) {
    dyn_comp_t p = { .threshold_db = -18, .ratio = 4, .knee_db = 0, .attack_ms = 5,
                     .release_ms = 100, .makeup_db = 0, .key_bus = -1 };
    return p;
}

// ---- tests ---------------------------------------------------------------

static double tone_level;   // dB, the test tone on bus 0

static void test_bypass(void) {
    printf("bypass\n");
    restart();
    wire("v0w0f3000a0.3y0l1");
    wire("v1w0f2000a0.3y1l1");
    render(20);
    tone_level = pre_level_db(0);
    printf("  (tone on bus 0 peaks at %.2f dB)\n", tone_level);
    CHECK(amy_global.highest_bus == 1, "two buses rendering (highest_bus %d)", amy_global.highest_bus);
    CHECK(same_block(0) && same_block(1), "every stage off: both blocks bit-exact");
}

static void test_static_curve(void) {
    printf("compressor static curve\n");
    float ratios[] = { 4, 2, 0 };
    for (int i = 0; i < 3; i++) {
        restart();
        wire("v0w0f3000a0.3y0l1");
        render(4);
        dyn_comp_t p = comp_defaults();
        p.ratio = ratios[i];
        dyn_set_comp(0, &p);
        render(60);
        double L = pre_level_db(0);
        double slope = ratios[i] >= 1 ? 1.0 / ratios[i] - 1.0 : -1.0;
        double want = (L - p.threshold_db) * slope;
        double got = block_gain_db(0);
        CHECK(fabs(got - want) < 0.5, "ratio %g: gain %.2f dB, curve says %.2f (meter %.2f)",
              ratios[i], got, want, dyn_comp_reduction_db(0));
    }
}

static void test_knee(void) {
    printf("compressor soft knee\n");
    restart();
    wire("v0w0f3000a0.3y0l1");
    render(4);
    dyn_comp_t p = comp_defaults();
    p.threshold_db = (float)tone_level;   // the tone sits exactly on the threshold
    p.knee_db = 6;
    dyn_set_comp(0, &p);
    render(60);
    double want = (1.0 / 4 - 1.0) * 6.0 / 8.0;   // slope * knee / 8 at the threshold
    double got = block_gain_db(0);
    CHECK(fabs(got - want) < 0.25, "at the threshold: %.2f dB, curve says %.2f", got, want);
    p.knee_db = 0;
    dyn_set_comp(0, &p);
    render(60);
    got = block_gain_db(0);
    CHECK(fabs(got) < 0.25, "hard knee at the threshold: %.2f dB", got);
}

static void test_makeup(void) {
    printf("compressor makeup\n");
    restart();
    wire("v0w0f3000a0.1y0l1");
    render(4);
    dyn_comp_t p = comp_defaults();
    p.threshold_db = 0;   // nothing reaches it
    p.makeup_db = 6;
    dyn_set_comp(0, &p);
    render(20);
    double got = block_gain_db(0);
    CHECK(fabs(got - 6.0) < 0.2, "below threshold, +6 dB makeup: %.2f dB", got);
}

static void test_attack(void) {
    printf("compressor attack time\n");
    restart();
    dyn_comp_t p = comp_defaults();
    p.threshold_db = -30;
    p.ratio = 0;
    p.attack_ms = 10;
    p.release_ms = 200;
    dyn_set_comp(0, &p);
    render(4);
    wire("v0w0f3000a0.3y0l1");
    int n = trajectory(0, 40);
    double final = traj[n - 1];
    int on = crossing(0, n, -0.05, -1);
    int at90 = crossing(on, n, 0.9 * final, -1);
    double ms = (at90 - on) * SUB_MS;
    CHECK(on >= 0 && fabs(ms - 10.0) < 1.5, "90 %% of %.1f dB reduction in %.1f ms (set 10)", final, ms);
}

static void test_sidechain_and_release(void) {
    printf("sidechain key and release time\n");
    restart();
    wire("v0w0f3000a0.05y0l1");   // quiet: below the threshold on its own
    wire("v1w0f2000a0.3y1l1");    // the key
    render(4);
    dyn_comp_t p = comp_defaults();
    p.threshold_db = -24;
    p.key_bus = 1;
    p.release_ms = 150;
    dyn_set_comp(0, &p);
    render(60);
    double key = pre_level_db(1);
    double want = (key - p.threshold_db) * (1.0 / 4 - 1.0);
    double got = block_gain_db(0);
    CHECK(pre_level_db(0) < p.threshold_db, "bus 0 alone is under the threshold (%.1f dB)", pre_level_db(0));
    CHECK(fabs(got - want) < 0.5, "bus 0 follows bus 1's level: %.2f dB, curve on the key says %.2f", got, want);
    CHECK(same_block(1), "the key bus itself is untouched");
    wire("v1l0");                 // key off
    int n = trajectory(0, 60);
    int start = crossing(0, n, got + 0.05, +1);    // first sub-block moving up
    int at90 = crossing(start, n, 0.1 * got, +1);
    double ms = (at90 - start) * SUB_MS;
    CHECK(start >= 0 && fabs(ms - 150.0) < 6.0, "back 90 %% of the way in %.1f ms (set 150)", ms);
}

static void trigger(int synth, float vel) {
    char buf[64];
    snprintf(buf, sizeof(buf), "i%dn36l%.3f", synth, vel);
    wire(buf);
}

static void setup_duck(dyn_duck_t *d) {
    restart();
    char w[32];
    dyn_trigger_wire(w, 2);
    wire(w);                      // synth 2: no voices, a note output only
    wire("v0w0f3000a0.3y0l1");
    wire("v1w0f2000a0.3y1l1");
    render(4);
    dyn_set_duck(d);
    render(10);
}

static void test_duck(void) {
    printf("duck\n");
    dyn_duck_t d = { .depth_db = 9, .attack_ms = 5, .hold_ms = 20, .release_ms = 200,
                     .bus_mask = 1u << 0, .gate = 0, .velocity = 0 };
    setup_duck(&d);
    CHECK(fabs(block_gain_db(0)) < 0.01, "no hit yet: bus 0 at unity (%.3f dB)", block_gain_db(0));
    trigger(2, 1.0f);
    int n = trajectory(0, 80);
    int on = crossing(0, n, -0.05, -1);
    int deep = crossing(on, n, -8.95, -1);
    double att_ms = (deep - on) * SUB_MS;
    CHECK(on == 0, "the hit lands in the first block after the note (sub-block %d)", on);
    CHECK(deep >= 0 && fabs(att_ms - 5.0) < 1.0, "reaches -9 dB in %.1f ms (attack 5)", att_ms);
    double min = 0;
    for (int i = 0; i < n; i++) if (traj[i] < min) min = traj[i];
    CHECK(min > -9.15, "never deeper than the depth (%.2f dB)", min);
    int hold_end = crossing(deep, n, -8.95, +1);   // first move back up
    double held = (hold_end - deep) * SUB_MS;
    CHECK(fabs(held - 20.0) < 2.0, "held %.1f ms (hold 20)", held);
    int rel = crossing(hold_end, n, -0.9, +1);
    double rel_ms = (rel - hold_end) * SUB_MS;
    CHECK(fabs(rel_ms - 200.0) < 8.0, "90 %% back in %.1f ms (release 200)", rel_ms);
    CHECK(same_block(1), "bus 1 (not in the mask) untouched");
}

static void test_velocity(void) {
    printf("duck velocity\n");
    dyn_duck_t d = { .depth_db = 9, .attack_ms = 5, .hold_ms = 20, .release_ms = 200,
                     .bus_mask = 1u << 0, .gate = 0, .velocity = 1 };
    setup_duck(&d);
    trigger(2, 0.5f);
    int n = trajectory(0, 10);
    double min = 0;
    for (int i = 0; i < n; i++) if (traj[i] < min) min = traj[i];
    double want = -9.0 * 64 / 127;   // velocity 0.5 arrives as 64
    CHECK(fabs(min - want) < 0.2, "half velocity: %.2f dB deep, want %.2f", min, want);
}

static void test_gate(void) {
    printf("gate\n");
    dyn_duck_t d = { .depth_db = 12, .attack_ms = 2, .hold_ms = 30, .release_ms = 100,
                     .bus_mask = 1u << 0, .gate = 1, .velocity = 0 };
    setup_duck(&d);
    CHECK(fabs(block_gain_db(0) + 12.0) < 0.1, "between hits: bus 0 at %.2f dB (floor -12)", block_gain_db(0));
    trigger(2, 1.0f);
    int n = trajectory(0, 60);
    double max = -100;
    for (int i = 0; i < n; i++) if (traj[i] > max) max = traj[i];
    CHECK(fabs(max) < 0.15, "a hit opens it to %.2f dB", max);
    CHECK(fabs(traj[n - 1] + 12.0) < 0.3, "closed again after the release: %.2f dB", traj[n - 1]);
    dyn_set_duck(NULL);
    render(2);
    CHECK(same_block(0), "gate off: bus 0 back to bit-exact unity");
}

// The CV hook runs when the note event is added; with latency_ms set, the
// note plays that much later, so the duck leads it. Pins down the caveat in
// the guide.
static void test_latency_lead(void) {
    printf("latency_ms: the trigger leads the note\n");
    restart();
    char w[32];
    wire("i2K0iv1");
    wire("i2iy1");
    dyn_trigger_wire(w, 2);
    wire(w);
    wire("v120w0f3000a0.3y0l1");
    wire("N100");                 // latency_ms 100
    render(4);
    dyn_duck_t d = { .depth_db = 9, .attack_ms = 5, .hold_ms = 20, .release_ms = 200,
                     .bus_mask = 1u << 0, .gate = 0, .velocity = 0 };
    dyn_set_duck(&d);
    render(2);
    trigger(2, 1.0f);
    uint32_t duck_block = UINT32_MAX, sound_block = UINT32_MAX;
    for (int k = 0; k < 100 && sound_block == UINT32_MAX; k++) {
        render(1);
        uint32_t blk = amy_global.total_blocks - 1;
        if (duck_block == UINT32_MAX && sub_gain_db(0, NSUB - 1) < -0.05) duck_block = blk;
        if (pre_level_db(1) > -90) sound_block = blk;
    }
    double lead_ms = ((double)sound_block - (double)duck_block) * AMY_BLOCK_SIZE * 1000.0 / AMY_SAMPLE_RATE;
    CHECK(fabs(lead_ms - 100.0) <= 1000.0 * AMY_BLOCK_SIZE / AMY_SAMPLE_RATE,
          "duck leads the note by %.1f ms (latency 100, block %.1f ms)",
          lead_ms, 1000.0 * AMY_BLOCK_SIZE / AMY_SAMPLE_RATE);
}

static void test_sequenced_hit(void) {
    printf("duck keyed by AMY's own sequencer\n");
    restart();
    char w[32];
    wire("i2K0iv1");              // synth 2 plays a Juno voice...
    wire("i2iy1");                // ...on bus 1
    dyn_trigger_wire(w, 2);
    wire(w);                      // ...and its note-ons are the trigger
    wire("v120w0f3000a0.3y0l1");  // the ducked tone on bus 0
    render(4);
    dyn_duck_t d = { .depth_db = 9, .attack_ms = 5, .hold_ms = 20, .release_ms = 200,
                     .bus_mask = 1u << 0, .gate = 0, .velocity = 0 };
    dyn_set_duck(&d);
    render(2);
    wire("H0,48,7i2n48l1");       // every quarter note
    // Blocks where bus 0 starts to duck, and where bus 1 first sounds.
    uint32_t ducks[8], sound_block = UINT32_MAX;
    int nducks = 0;
    double prev = 0;
    for (int k = 0; k < 400 && nducks < 2; k++) {
        render(1);
        uint32_t blk = amy_global.total_blocks - 1;   // the block just rendered
        double g = sub_gain_db(0, NSUB - 1);
        if (g < -0.05 && prev >= -0.05) ducks[nducks++] = blk;
        prev = g;
        if (sound_block == UINT32_MAX && pre_level_db(1) > -90) sound_block = blk;
    }
    CHECK(hits >= 2 && nducks == 2, "two sequenced hits (%d) and two ducks (%d)", hits, nducks);
    if (hits >= 2 && nducks == 2) {
        CHECK(ducks[0] == hit_blocks[0] && sound_block == hit_blocks[0],
              "first hit: CV, duck and drum all in block %u (duck %u, sound %u)",
              (unsigned)hit_blocks[0], (unsigned)ducks[0], (unsigned)sound_block);
        CHECK(ducks[1] == hit_blocks[1], "second hit, on the tick grid: duck in its block %u (duck %u)",
              (unsigned)hit_blocks[1], (unsigned)ducks[1]);
    }
    wire("H0,0,7");
}

static void test_install_resets(void) {
    printf("dyn_install resets every stage\n");
    dyn_duck_t d = { .depth_db = 9, .attack_ms = 5, .hold_ms = 500, .release_ms = 2000,
                     .bus_mask = 1u << 0, .gate = 0, .velocity = 0 };
    setup_duck(&d);
    trigger(2, 1.0f);
    render(4);
    CHECK(block_gain_db(0) < -8.0, "ducked before the restart (%.2f dB)", block_gain_db(0));
    // Restart without publishing any setting: only dyn_install runs.
    amy_stop();
    amy_config_t c = amy_default_config();
    c.features.startup_bleep = 0;
    c.features.default_synths = 0;
    c.features.chorus = 0;
    c.features.reverb = 0;
    c.features.echo = 0;
    dyn_install(&c);
    inner = c.amy_external_bus_postprocess_hook;
    c.amy_external_bus_postprocess_hook = probe;
    amy_start(c);
    wire("v0w0f3000a0.3y0l1");
    render(1);
    CHECK(same_block(0), "first block after dyn_install: bus 0 bit-exact, no stage or envelope left over");
}

static void test_ratio_below_one(void) {
    printf("ratio below 1\n");
    restart();
    wire("v0w0f3000a0.3y0l1");
    render(4);
    dyn_comp_t p = comp_defaults();
    p.ratio = 0.5f;
    dyn_set_comp(0, &p);
    render(30);
    CHECK(fabs(block_gain_db(0)) < 0.01, "ratio 0.5 acts as 1:1 (%.3f dB)", block_gain_db(0));
}

static void test_off_returns(void) {
    printf("turning a compressor off\n");
    restart();
    wire("v0w0f3000a0.3y0l1");
    dyn_comp_t p = comp_defaults();
    dyn_set_comp(0, &p);
    render(30);
    CHECK(block_gain_db(0) < -1.0, "on: reducing (%.2f dB)", block_gain_db(0));
    dyn_set_comp(0, NULL);
    render(1);
    render(1);
    CHECK(same_block(0), "one block after off: bit-exact");
    CHECK(dyn_comp_reduction_db(0) == 0.0f, "meter reads 0");
}

int main(void) {
    printf("SAMPLE is %s, block %d, %d Hz\n",
#ifdef AMY_USE_FIXEDPOINT
           "fixed point",
#else
           "float",
#endif
           AMY_BLOCK_SIZE, AMY_SAMPLE_RATE);
    test_bypass();
    test_static_curve();
    test_knee();
    test_makeup();
    test_attack();
    test_sidechain_and_release();
    test_duck();
    test_velocity();
    test_gate();
    test_sequenced_hit();
    test_latency_lead();
    test_install_resets();
    test_ratio_below_one();
    test_off_returns();
    amy_stop();
    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
