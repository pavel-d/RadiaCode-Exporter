#include "spectrum.h"

#include <assert.h>

// 60 live seconds and calibration coefficients [1.0, 2.0, 0.0].
#define HEADER 60, 0, 0, 0, 0, 0, 0x80, 0x3f, 0, 0, 0, 0x40, 0, 0, 0, 0

int main(void) {
    const uint8_t legacy[] = {HEADER, 42, 0, 0, 0, 0, 1, 0, 0};
    const uint8_t compressed[] = {
        HEADER, 0x20, 0,          // Two zero counts.
        0x11,   0,    200,        // One absolute byte.
        0x22,   0,    0xff, 0x02, // Two signed one-byte deltas.
        0x13,   0,    0x00, 0xff, // One signed two-byte delta: -256 would underflow.
    };
    const uint8_t wide[] = {
        HEADER, 0x15, 0,    0x00, 0x00, 0x00, 0x01, // +16,777,216.
        0x14,   0,    0x00, 0x00, 0x80,             // -8,388,608.
        0x13,   0,    0x00, 0xff,                   // -256.
    };
    const uint8_t max_channels[] = {HEADER, 0x00, 0x40};
    const uint8_t too_many_channels[] = {HEADER, 0x10, 0x40};
    const uint8_t invalid_encoding[] = {HEADER, 0x16, 0};
    struct rc_spectrum result = {0};

    assert(rc_decode_spectrum(legacy, sizeof(legacy), 0, &result));
    assert(result.duration_seconds == 60);
    assert(result.calibration[0] == 1.0f && result.calibration[1] == 2.0f);
    assert(result.channels == 2 && result.counts[0] == 42 && result.counts[1] == 256);
    assert(!rc_decode_spectrum(legacy, sizeof(legacy) - 1, 0, &result));

    assert(rc_decode_spectrum(compressed, sizeof(compressed) - 4, 1, &result));
    assert(result.channels == 5 && result.counts[0] == 0 && result.counts[1] == 0);
    assert(result.counts[2] == 200 && result.counts[3] == 199 && result.counts[4] == 201);
    assert(!rc_decode_spectrum(compressed, sizeof(compressed), 1, &result));
    assert(!rc_decode_spectrum(compressed, sizeof(compressed) - 5, 1, &result));

    assert(rc_decode_spectrum(wide, sizeof(wide), 1, &result));
    assert(result.counts[0] == 16777216 && result.counts[1] == 8388608 && result.counts[2] == 8388352);
    assert(rc_decode_spectrum(max_channels, sizeof(max_channels), 1, &result));
    assert(result.channels == RC_SPECTRUM_MAX_CHANNELS);
    assert(!rc_decode_spectrum(too_many_channels, sizeof(too_many_channels), 1, &result));
    assert(!rc_decode_spectrum(invalid_encoding, sizeof(invalid_encoding), 1, &result));
    assert(!rc_decode_spectrum(legacy, sizeof(legacy), 2, &result));
}
