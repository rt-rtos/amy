// FILTER_COMB is the one filter with memory longer than a block, so the checks
// here are the ones the biquads never needed: the line's lifetime, what a new
// note finds in it, and an osc that must outlive several silent blocks.  Plus
// the headroom bound its runner relies on, and its tuning.
//
// Build/run with `make ctest`.

#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "amy.h"

static int failures = 0;

#define CHECK(cond, fmt, ...) do {                                        \
    if (cond) { printf("  ok   " fmt "\n", ##__VA_ARGS__); }              \
    else { printf("  FAIL " fmt "\n", ##__VA_ARGS__); failures++; }       \
} while (0)

void delay_ms(uint32_t ms) { (void)ms; }

static void restart(void) {
    amy_stop();
    amy_config_t c = amy_default_config();
    c.features.startup_bleep = 0;
    amy_start(c);
}

static float render_peak(void) {
    int16_t *buf = amy_simple_fill_buffer();
    float peak = 0;
    for (int i = 0; i < AMY_BLOCK_SIZE * AMY_NCHANS; ++i)
        peak = MAX(peak, fabsf(buf[i] / 32768.0f));
    return peak;
}

static float render_peak_of(int blocks) {
    float peak = 0;
    for (int b = 0; b < blocks; ++b) peak = MAX(peak, render_peak());
    return peak;
}

static void send(const char *message) { amy_add_message((char *)message); }

// Drive the filter on its own with a full-scale square at the comb's pitch,
// the input that lines up best with its echoes.  Returns the largest output.
static float drive_filter(float freq, float resonance, float sweep_octaves, float sweep_hz, int blocks) {
    restart();
    send("v0w1G7");
    render_peak();
    SAMPLE block[AMY_BLOCK_SIZE];
    float peak = 0, phase = 0;
    for (int b = 0; b < blocks; ++b) {
        float t = (float)b * AMY_BLOCK_SIZE / AMY_SAMPLE_RATE;
        float f = freq * exp2f(sweep_octaves * sinf(2 * (float)M_PI * sweep_hz * t));
        msynth[0]->filter_logfreq = logfreq_of_freq(f);
        msynth[0]->resonance = resonance;
        for (int i = 0; i < AMY_BLOCK_SIZE; ++i) {
            block[i] = (phase < 0.5f) ? F2S(1.0f) : F2S(-1.0f);
            phase += f / AMY_SAMPLE_RATE;
            phase -= floorf(phase);
        }
        filter_process(block, 0, F2S(1.0f));
        for (int i = 0; i < AMY_BLOCK_SIZE; ++i) peak = MAX(peak, fabsf(S2F(block[i])));
    }
    return peak;
}

static void test_headroom(void) {
    printf("full-scale input on the peaks stays within 1 / sqrt(1 - fb) = 10\n");
    static const float freqs[] = { 65.5f, 110.0f, 440.0f, 1760.0f };
    for (int i = 0; i < 4; ++i) {
        float held = drive_filter(freqs[i], 16.0f, 0, 0, 2000);
        CHECK(held > 5.0f && held < 10.01f, "%.1f Hz held: %.2f", (double)freqs[i], (double)held);
        float slow = drive_filter(freqs[i], 16.0f, 1.0f, 0.2f, 2000);
        float fast = drive_filter(freqs[i], 16.0f, 2.0f, 20.0f, 2000);
        CHECK(slow < 10.01f && fast < 10.01f, "%.1f Hz swept: %.2f slow, %.2f fast",
              (double)freqs[i], (double)slow, (double)fast);
    }
}

// Pitch of the ring left by a click, from the spacing of its autocorrelation peak.
static float ring_cents(int note) {
    restart();
    char message[80];
    snprintf(message, sizeof message, "V10v0w5G7R8F440,1A0,1,40,0,0,0n%dl1", note);
    send(message);
    render_peak_of(20);
    static float x[8192 + 1024];
    int n = 0;
    while (n < 8192 + 1024) {
        int16_t *buf = amy_simple_fill_buffer();
        for (int i = 0; i < AMY_BLOCK_SIZE && n < 8192 + 1024; ++i) x[n++] = buf[i * AMY_NCHANS];
    }
    float expected = AMY_SAMPLE_RATE / freq_for_midi_note(note);
    float r[5];
    int best = 0, lag0 = (int)(expected + 0.5f) - 2;
    for (int k = 0; k < 5; ++k) {
        double sum = 0;
        for (int i = 0; i < 8192; ++i) sum += (double)x[i] * x[i + lag0 + k];
        r[k] = (float)sum;
        if (r[k] > r[best]) best = k;
    }
    if (best == 0 || best == 4) return 1000;
    float offset = 0.5f * (r[best - 1] - r[best + 1]) / (r[best - 1] - 2 * r[best] + r[best + 1]);
    return 1200 * log2f(expected / (lag0 + best + offset));
}

static void test_tuning(void) {
    printf("a key-tracked comb rings at the note\n");
    static const int notes[] = { 36, 45, 57, 69 };
    for (int i = 0; i < 4; ++i) {
        float cents = ring_cents(notes[i]);
        CHECK(fabsf(cents) < 3, "note %d: %.2f cents", notes[i], (double)cents);
    }
}

static void test_short_burst(void) {
    printf("sound in the line is reported through silent blocks\n");
    restart();
    send("v0w1G7");
    render_peak();
    msynth[0]->filter_logfreq = MIN_FILTER_LOGFREQ;
    msynth[0]->resonance = 8.0f;
    SAMPLE block[AMY_BLOCK_SIZE] = {0};
    block[0] = F2S(1.0f);
    int silent = 0, dropped = 0;
    bool stopped = false;
    for (int b = 0; b < 100; ++b) {
        SAMPLE reported = filter_process(block, 0, (b == 0) ? F2S(1.0f) : 0);
        float peak = 0;
        for (int i = 0; i < AMY_BLOCK_SIZE; ++i) peak = MAX(peak, fabsf(S2F(block[i])));
        if (peak < AMP_THRESH) ++silent;
        // Reported as silent, and then there was more.
        else if (stopped) ++dropped;
        if (reported < F2S(AMP_THRESH)) stopped = true;
        memset(block, 0, sizeof block);
    }
    CHECK(silent > 10 && dropped == 0, "%d of 100 blocks silent, sound in %d after a silent report", silent, dropped);

    printf("a released osc plays on until its line is quiet\n");
    restart();
    send("V10v0w5G7R8F66A0,1,40,0,0,0l1");
    float peak = render_peak_of(4);
    send("v0l0");
    render_peak_of(40);
    float later = render_peak_of(8);
    CHECK(synth[0]->status == SYNTH_AUDIBLE && later > 0.05f * peak, "still ringing: %.4f after %.4f",
          (double)later, (double)peak);
    int blocks = 0;
    while (synth[0]->status == SYNTH_AUDIBLE && blocks < 5000) { render_peak(); ++blocks; }
    CHECK(blocks < 5000, "stopped %d blocks later", blocks);
}

static void test_note_on(void) {
    printf("a note-on starts with an empty line\n");
    restart();
    send("v0w5G7R16F220A0,1,40,0,0,0l1");
    float ringing = render_peak_of(20);
    // An inaudible note: whatever is heard now is the old ring.
    send("v0a0,0l1");
    render_peak();
    float after = render_peak_of(8);
    CHECK(after < 0.01f * ringing, "%.5f after the note-on, %.4f before", (double)after, (double)ringing);
}

static void test_lifetime(void) {
    printf("the line belongs to the osc\n");
    restart();
    send("v0w1f220l1");
    render_peak();
    CHECK(synth[0]->comb == NULL, "no line without the filter type");
    send("v0G7F220R4");
    render_peak();
    osc_comb_t *comb = synth[0]->comb;
    CHECK(comb != NULL, "allocated on the type change, on a sounding osc");
    send("v0A0,0,10,1,10,0.9,10,0.8,10,0.7,10,0.6,10,0.5,100,0");
    CHECK(render_peak_of(20) > 0 && synth[0]->comb == comb, "kept when the breakpoints grow");
    send("v0w6b0.99l1");
    CHECK(render_peak_of(4) > 0 && synth[0]->ks_ring != NULL && synth[0]->comb == comb, "beside a KS ring");
    // As after a failed allocation.
    free(synth[0]->comb);
    synth[0]->comb = NULL;
    float unfiltered = render_peak_of(4);
    CHECK(unfiltered > 0 && synth[0]->filter_type == FILTER_COMB, "without a line the osc plays unfiltered");
    send("v0G0");
    send("v0G7");
    render_peak();
    CHECK(synth[0]->comb != NULL, "and setting the type again retries");
    reset_osc(0);
    CHECK(synth[0]->comb == NULL, "freed by a reset");
}

static void test_ranges(void) {
    printf("any filter_freq and resonance\n");
    restart();
    send("v0w5G7l1");
    render_peak();
    static const float values[] = { -1e9f, -99.0f, -3.0f, 0, 3.0f, 5.5f, 20.0f, 1e9f, NAN };
    static const float resonances[] = { -5.0f, 0, 0.51f, 8.0f, 16.0f, 1e9f, NAN };
    SAMPLE block[AMY_BLOCK_SIZE];
    float peak = 0;
    srand(1);
    for (int b = 0; b < 4000; ++b) {
        msynth[0]->filter_logfreq = values[rand() % 9];
        msynth[0]->resonance = resonances[rand() % 7];
        for (int i = 0; i < AMY_BLOCK_SIZE; ++i) block[i] = F2S(2.0f * rand() / RAND_MAX - 1.0f);
        filter_process(block, 0, F2S(1.0f));
        for (int i = 0; i < AMY_BLOCK_SIZE; ++i) peak = MAX(peak, fabsf(S2F(block[i])));
    }
    // fb changes here too, so the bound is the input gain of one block over the loss of another.
    CHECK(peak > 0 && peak < 100.0f, "peak %.2f", (double)peak);
}

int main(void) {
    test_headroom();
    test_tuning();
    test_short_burst();
    test_note_on();
    test_lifetime();
    test_ranges();
    if (failures) { printf("%d FAILURES\n", failures); return 1; }
    printf("all ok\n");
    return 0;
}
