#include "spectrum.h"

#include <math.h>
#include <string.h>

static uint32_t read_le(const uint8_t *data, size_t width) {
    uint32_t value = 0;
    for (size_t i = 0; i < width; i++) {
        value |= (uint32_t)data[i] << (8 * i);
    }
    return value;
}

static bool decode_runs(const uint8_t *data, size_t length, struct rc_spectrum *spectrum) {
    uint32_t previous = 0;
    size_t channel = 0;

    while (length >= 2) {
        uint32_t run = read_le(data, 2);
        data += 2;
        length -= 2;

        size_t count = run >> 4;
        uint32_t encoding = run & 15;
        // Encoding 0 is a zero run, 1 is absolute, and 2–5 are signed deltas.
        if (encoding > 5 || count > RC_SPECTRUM_MAX_CHANNELS - channel) {
            return false;
        }
        size_t width = encoding > 1 ? encoding - 1 : encoding;
        if (width * count > length) {
            return false;
        }

        for (size_t i = 0; i < count; i++) {
            uint32_t raw = read_le(data, width);
            int64_t value = raw;
            if (encoding >= 2) {
                unsigned bits = 8 * (unsigned)width;
                int64_t delta = raw;
                if (raw & (UINT32_C(1) << (bits - 1))) {
                    delta -= INT64_C(1) << bits;
                }
                value = previous + delta;
            }
            if (value < 0 || value > UINT32_MAX) {
                return false;
            }
            previous = (uint32_t)value;
            spectrum->counts[channel++] = previous;
            data += width;
            length -= width;
        }
    }

    spectrum->channels = channel;
    return length == 0;
}

bool rc_decode_spectrum(const uint8_t *data, size_t length, int version, struct rc_spectrum *spectrum) {
    const size_t header_length = 16;
    if (length < header_length || (version != 0 && version != 1)) {
        return false;
    }

    struct rc_spectrum decoded = {0};
    decoded.duration_seconds = read_le(data, 4);
    for (size_t i = 0; i < 3; i++) {
        uint32_t encoded = read_le(data + 4 + i * 4, 4);
        memcpy(&decoded.calibration[i], &encoded, sizeof(encoded));
        if (!isfinite(decoded.calibration[i])) {
            return false;
        }
    }
    data += header_length;
    length -= header_length;

    if (version == 1) {
        if (!decode_runs(data, length, &decoded)) {
            return false;
        }
    } else {
        if (length % 4 != 0 || length / 4 > RC_SPECTRUM_MAX_CHANNELS) {
            return false;
        }
        decoded.channels = length / 4;
        for (size_t i = 0; i < decoded.channels; i++) {
            decoded.counts[i] = read_le(data + i * 4, 4);
        }
    }
    if (decoded.channels < 2) {
        return false;
    }

    *spectrum = decoded;
    return true;
}
