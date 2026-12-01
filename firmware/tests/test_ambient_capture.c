#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "ambient_capture.h"
#include "wake_vad.h"
#include "foreground_speech.h"

static void check_quiet_wake(void)
{
    enum { COUNT = 2400 };
    int16_t hold[COUNT];
    wake_vad_t vad = {0};
    unsigned rms = 99;
    for (unsigned i = 0; i < COUNT; ++i) hold[i] = 1900 + (i % 2 ? 9 : -9);
    assert(!wake_vad_detect(&vad, hold, COUNT, true, &rms) && rms < 15);
    assert(!wake_vad_detect(&vad, hold, COUNT, false, &rms));
    for (unsigned i = 0; i < COUNT; ++i)
        hold[i] = 1900 + (int)(150 * sinf(2 * 3.14159265f * 400 * i / 24000));
    // A low-level steady tone in the observed empty-table range cannot open a table.
    assert(!wake_vad_detect(&vad, hold, COUNT, false, &rms) && rms < 120);
    for (unsigned i = 0; i < COUNT; ++i)
        hold[i] = (int)(1500 * sinf(2 * 3.14159265f * 25 * i / 24000));
    assert(!wake_vad_detect(&vad, hold, COUNT, false, &rms));
    for (unsigned i = 0; i < COUNT; ++i) hold[i] = i == 700 ? 1400 : 0;
    assert(!wake_vad_detect(&vad, hold, COUNT, false, &rms));
    // Sustained broadband noise initially crossing the absolute floor is
    // incorporated into the background within two estimation windows.
    for (unsigned i = 0; i < COUNT; ++i) hold[i] = i % 2 ? 120 : -120;
    for (int i = 0; i < 49; ++i) wake_vad_detect(&vad, hold, COUNT, false, &rms);
    assert(!wake_vad_detect(&vad, hold, COUNT, false, &rms));
}

static unsigned count_standby_voice(unsigned gain, bool speaking)
{
    enum { COUNT = 2400 };
    wake_vad_t vad = {0};
    int16_t pcm[COUNT];
    uint32_t random = 3197;
    unsigned voiced = 0;
    for (unsigned block = 0; block < 40; ++block) {
        for (unsigned i = 0; i < COUNT; ++i) {
            random = random * 1664525u + 1013904223u;
            int noise = (int)(random >> 24) - 128;
            // Periodic broadband bursts, a fan starting, and two short desk knocks.
            int value = (block % 18 < 9 ? noise : noise * 3 / 2);
            float phase = 2.0f * 3.14159265f * i / 24000.0f;
            if (block >= 12) value += (int)(145 * sinf(phase * 540));
            if ((block == 17 || block == 33) && i < 350) value += (int)(550 * sinf(phase * 290));
            if (speaking && block >= 8 && block < 30) {
                // A syllable envelope with varying level and gaps above the same room noise.
                float envelope = sinf(3.14159265f * (block % 3 * COUNT + i) / (3.0f * COUNT));
                value += (int)(970 * envelope * envelope * sinf(phase * 470));
            }
            pcm[i] = (int16_t)(value * (int)gain);
        }
        unsigned rms;
        if (wake_vad_detect(&vad, pcm, COUNT, block < 3, &rms)) ++voiced;
    }
    return voiced;
}

static void check_active_conversation(void)
{
    enum { FRAMES = 2400 };
    int16_t samples[FRAMES];
    wake_vad_t room = {0};
    speech_onset_t onset = {0};
    uint32_t seed = 1;
    unsigned starts = 0;
    for (unsigned block = 0; block < 65; ++block) {
        bool calibrating = block < 8;
        bool speech = block >= 16 && block < 40 && !(block >= 24 && block < 28);
        for (unsigned i = 0; i < FRAMES; ++i) {
            seed = seed * 1664525u + 1013904223u;
            int background = ((int)(seed >> 24) - 128) * 10; // Many blocks exceed old RMS 671.
            float phase = 2.0f * 3.14159265f * 400 * i / 24000;
            samples[i] = (int16_t)(background + ((speech || block == 12 || block == 56)
                                                 ? (int)(7800 * sinf(phase)) : 0));
        }
        unsigned rms;
        bool voice = room_vad_detect(&room, samples, FRAMES, calibrating, onset.speaking, &rms);
        if (!calibrating && speech_onset_update(&onset, voice)) {
            assert(block >= 16 && block <= 18); // Preserve first syllable, then notify once.
            ++starts;
        }
        if (block >= 18 && block < 40) assert(onset.speaking); // 400 ms pause and sustained vowel.
    }
    assert(starts == 1 && !onset.speaking);
}

static void check_measured_foreground(void)
{
    foreground_levels_t levels = {0};
    const unsigned phrase[] = {1030, 1130, 1190, 1280, 1300, 1400, 1460, 1487,
                               1495, 1507, 1520, 1590, 1603, 1629, 1663, 32000};
    for (unsigned i = 0; i < sizeof(phrase)/sizeof(phrase[0]); ++i)
        foreground_add(&levels, phrase[i]);
    unsigned reference = foreground_reference(&levels);
    assert(reference >= 1500 && reference <= 1900); // Single clipped impulse cannot set gain.
    levels = (foreground_levels_t){0};
    for (unsigned i = 0; i + 1 < sizeof(phrase)/sizeof(phrase[0]); ++i)
        foreground_add(&levels, phrase[i]);
    reference = foreground_reference(&levels);
    assert(reference >= 1450 && reference <= 1629);

    foreground_turn_t turn = {0};
    bool accepted;
    for (unsigned i = 0; i < 60; ++i) {
        // Deliberately treat all of the measured room noise as room-VAD positive.
        unsigned noise[] = {360, 580, 790, 601, 450, 760};
        assert(!foreground_update(&turn, true, noise[i%6], reference, &accepted));
        assert(!accepted && !turn.onset.speaking); // No ASR, interrupt or offer suppression.
    }
    assert(!foreground_update(&turn, true, 1500, reference, &accepted) && accepted);
    assert(foreground_update(&turn, true, 1630, reference, &accepted) && turn.onset.speaking);
    for (unsigned i = 0; i < 7; ++i)
        assert(!foreground_update(&turn, false, 500, reference, &accepted) && turn.onset.speaking);
    assert(!foreground_update(&turn, true, 1480, reference, &accepted) && accepted && turn.onset.speaking);
    for (unsigned i = 0; i < AMBIENT_QUIET_CHUNKS; ++i) foreground_update(&turn, true, 650, reference, &accepted);
    assert(!turn.onset.speaking);
    // A quieter person at ~65% of the original speaker earns the floor with
    // sustained speech; one weakly modulated noise block is insufficient.
    for (unsigned i = 0; i < 7; ++i)
        assert(!foreground_update(&turn, true, reference * 65 / 100, reference, &accepted) && accepted);
    assert(foreground_update(&turn, true, reference * 65 / 100, reference, &accepted));
}

int main(void)
{
    check_quiet_wake();
    check_active_conversation();
    check_measured_foreground();
    // The extra 24 dB of microphone gain raises speech AND background levels about 16x.
    for (unsigned gain = 1; gain <= 16; gain *= 16) {
        assert(count_standby_voice(gain, false) < 8);
        assert(count_standby_voice(gain, true) >= 8);
    }
    ambient_capture_t *capture = calloc(1, sizeof(*capture));
    assert(capture != NULL);
    int16_t pcm[AMBIENT_CHUNK_SAMPLES] = {123};
    for (unsigned i = 0; i < 1000; ++i) {
        assert(ambient_capture_push(capture, pcm, false) == 0);
    }
    assert(capture->chunks == AMBIENT_PRE_CHUNKS && !capture->active);
    assert(ambient_capture_push(capture, pcm, true) == AMBIENT_STARTED);
    for (unsigned i = 1; i < 4; ++i) assert(ambient_capture_push(capture, pcm, true) == 0);
    for (unsigned i = 1; i < AMBIENT_QUIET_CHUNKS; ++i) assert(ambient_capture_push(capture, pcm, false) == 0);
    assert(ambient_capture_push(capture, pcm, false) == AMBIENT_READY);
    assert(capture->chunks == AMBIENT_PRE_CHUNKS + 4); // Trailing silence excluded.
    ambient_capture_reset(capture);
    assert(capture->chunks == 0 && capture->pcm[0] == 0);
    ambient_capture_push(capture, pcm, true);
    for (unsigned i = 0; i < AMBIENT_QUIET_CHUNKS; ++i) assert(ambient_capture_push(capture, pcm, false) == 0);
    assert(!capture->active && capture->chunks == 0); // Brief noise discarded.
    for (unsigned i = 0; i < AMBIENT_MAX_CHUNKS; ++i) {
        const unsigned result = ambient_capture_push(capture, pcm, true);
        assert(result == (i == 0 ? AMBIENT_STARTED :
                          i == AMBIENT_MAX_CHUNKS - 1 ? AMBIENT_READY : 0));
    }
    assert(capture->chunks == AMBIENT_MAX_CHUNKS);
    ambient_capture_reset(capture);
    for (unsigned i = 0; i < 40; ++i) {
        const unsigned result = ambient_capture_push_limited(capture, pcm, true, 40);
        assert(result == (i == 0 ? AMBIENT_STARTED : i == 39 ? AMBIENT_READY : 0));
    }
    assert(capture->chunks * AMBIENT_CHUNK_SAMPLES * sizeof(int16_t) == 128000);
    ambient_capture_reset(capture);
    for (unsigned i = 0; i < 100; ++i) assert(!ambient_capture_push_limited(capture, pcm, false, 40));
    free(capture);
    puts("PASS: silence, preroll, segmentation, noise rejection, four-second wake and eight-second active windows");
    return 0;
}
