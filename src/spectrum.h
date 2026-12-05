#ifndef RADICODE_SPECTRUM_H
#define RADICODE_SPECTRUM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RC_SPECTRUM_MAX_CHANNELS 1024

struct rc_spectrum {
    uint32_t duration_seconds;
    float calibration[3];
    size_t channels;
    uint32_t counts[RC_SPECTRUM_MAX_CHANNELS];
};

bool rc_decode_spectrum(const uint8_t *data, size_t length, int version, struct rc_spectrum *spectrum);

#endif
