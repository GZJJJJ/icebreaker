#pragma once

#include <stddef.h>
#include <stdint.h>

// IMA ADPCM, high nibble first as emitted by Python's audioop.lin2adpcm.
static inline void ima_decode(const uint8_t *data, size_t samples, int predictor, int index, int16_t *pcm)
{
    static const int step_size[] = {
        7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,
        97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,
        724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,
        3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,
        15289,16818,18500,20350,22385,24623,27086,29794,32767
    };
    static const int adjust[] = {-1,-1,-1,-1,2,4,6,8};
    for (size_t i = 0; i < samples; ++i) {
        int code = i % 2 == 0 ? data[i / 2] >> 4 : data[i / 2] & 15;
        int step = step_size[index];
        int delta = step >> 3;
        if (code & 4) delta += step;
        if (code & 2) delta += step >> 1;
        if (code & 1) delta += step >> 2;
        predictor += code & 8 ? -delta : delta;
        if (predictor < -32768) predictor = -32768;
        if (predictor > 32767) predictor = 32767;
        pcm[i] = (int16_t)predictor;
        index += adjust[code & 7];
        if (index < 0) index = 0;
        if (index > 88) index = 88;
    }
}
