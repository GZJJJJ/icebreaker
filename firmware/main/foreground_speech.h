#pragma once

#include "wake_vad.h"
#include "ambient_capture.h"

typedef struct {
    uint16_t sorted[AMBIENT_MAX_CHUNKS];
    unsigned count;
} foreground_levels_t;

// Keep voiced 100 ms high-pass RMS values only. An isolated peak can raise
// the 85th percentile estimate by at most 15%.
static inline void foreground_add(foreground_levels_t *levels, unsigned rms)
{
    if (levels->count >= AMBIENT_MAX_CHUNKS) return;
    unsigned i = levels->count++;
    while (i && levels->sorted[i - 1] > rms) {
        levels->sorted[i] = levels->sorted[i - 1];
        --i;
    }
    levels->sorted[i] = (uint16_t)rms;
}

static inline unsigned foreground_reference(const foreground_levels_t *levels)
{
    if (levels->count < 8) return 0;
    unsigned p85 = levels->sorted[(levels->count - 1) * 85 / 100];
    unsigned near_peak = levels->sorted[levels->count - 1] * 85u / 100;
    if (near_peak < p85) return p85;
    unsigned limit = p85 * 115u / 100;
    return near_peak < limit ? near_peak : limit;
}

typedef struct {
    speech_onset_t onset;
    unsigned quiet_voice_history;
} foreground_turn_t;

// Count ordinary speech after two of three blocks. A quieter speaker can
// claim a turn after eight of ten blocks, including short syllable gaps.
static inline bool foreground_update(foreground_turn_t *turn, bool room_voice,
                                     unsigned rms, unsigned reference, bool *voice)
{
    bool strong = room_voice && rms * 100 >= reference * 74;
    *voice = room_voice && rms * 100 >= reference * (turn->onset.speaking ? 50 : 60);
    unsigned history = ((turn->quiet_voice_history << 1) | (unsigned)*voice) & 1023;
    turn->quiet_voice_history = history;
    turn->onset.recent = ((turn->onset.recent << 1) | (unsigned)strong) & 7;
    if (*voice) turn->onset.quiet = 0;
    else if (turn->onset.quiet < AMBIENT_QUIET_CHUNKS) ++turn->onset.quiet;
    if (turn->onset.quiet >= AMBIENT_QUIET_CHUNKS) turn->onset.speaking = false;
    if (!turn->onset.speaking && *voice &&
        ((strong && (turn->onset.recent & (turn->onset.recent - 1))) ||
         __builtin_popcount(history) >= 8)) {
        turn->onset.speaking = true;
        return true;
    }
    return false;
}
