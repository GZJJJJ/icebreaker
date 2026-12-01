#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <math.h>

// 24 kHz mono, 100 ms reads. Automatic conversations retain this room estimate.
typedef struct {
    unsigned noise;
    unsigned previous;
    unsigned modulation_hold;
} wake_vad_t;

static inline bool room_vad_detect(wake_vad_t *state, const int16_t *pcm, size_t count,
                                   bool warming_up, bool talking, unsigned *rms)
{
    *rms = 0;
    if (!count) return false;
    // Relative margin follows the board's microphone gain and current room level.
    unsigned threshold = talking ? state->noise + state->noise / 2 + 15 :
                                   state->noise * 2 + state->noise / 4 + 20;
    if (threshold < 96) threshold = 96;
    int32_t low_q8 = (int32_t)pcm[0] * 256;
    int64_t sum = 0;
    uint64_t total = 0, filtered = 0, band_block = 0;
    uint64_t quietest = UINT64_MAX, loudest = 0;
    unsigned strong = 0;
    for (size_t i = 0; i < count; ++i) {
        // Subtract a ~190 Hz low pass to suppress DC and microphone rumble.
        low_q8 += ((int32_t)pcm[i] * 256 - low_q8) / 20;
        int32_t high = pcm[i] - low_q8 / 256;
        band_block += (uint64_t)((int64_t)high * high);
        sum += pcm[i];
        total += (int32_t)pcm[i] * pcm[i];
        if ((i + 1) % 480 == 0 || i + 1 == count) {
            size_t n = i % 480 + 1;
            if (band_block >= (uint64_t)threshold * threshold * n) ++strong;
            uint64_t energy = band_block / n;
            if (energy < quietest) quietest = energy;
            if (energy > loudest) loudest = energy;
            filtered += band_block;
            band_block = 0;
        }
    }
    *rms = (unsigned)sqrtf((float)filtered / count);
    uint64_t centered = total - (uint64_t)(sum * sum / (int64_t)count);
    // Speech has syllable onsets/offsets. A stationary fan can be loud in the same band.
    bool modulated = loudest > quietest * 2 ||
        (state->previous && (*rms * 2 > state->previous * 3 || state->previous * 2 > *rms * 3));
    bool candidate = strong >= 2 && filtered * 10 >= centered;
    // Keep strong sustained syllables once the onset is confirmed. Quiet
    // blocks below the relative threshold still delimit the utterance.
    bool voice = candidate && (modulated || state->modulation_hold || talking);
    if (warming_up) {
        state->noise = *rms;
        state->modulation_hold = 0;
    } else {
        if (candidate && modulated) state->modulation_hold = 2;
        else if (state->modulation_hold) --state->modulation_hold;
        if (!voice || *rms < state->noise)
            state->noise = (7 * state->noise + *rms + 4) / 8;
    }
    state->previous = *rms;
    return !warming_up && voice;
}

static inline bool wake_vad_detect(wake_vad_t *state, const int16_t *pcm, size_t count,
                                   bool warming_up, unsigned *rms)
{
    return room_vad_detect(state, pcm, count, warming_up, false, rms);
}

typedef struct {
    unsigned recent, quiet;
    bool speaking;
} speech_onset_t;

// The first voiced block is already in the PCM buffer. Delay announcing an
// interrupt until two of the last three blocks show speech.
static inline bool speech_onset_update(speech_onset_t *onset, bool voice)
{
    onset->recent = ((onset->recent << 1) | (unsigned)voice) & 7u;
    if (voice) onset->quiet = 0;
    else if (onset->quiet < 8) ++onset->quiet;
    if (onset->quiet == 8) onset->speaking = false;
    if (!onset->speaking && voice && (onset->recent & (onset->recent - 1))) {
        onset->speaking = true;
        return true;
    }
    return false;
}
