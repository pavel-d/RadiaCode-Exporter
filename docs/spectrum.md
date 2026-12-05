# USB gamma spectrum

Set `spectrum_enabled = true` in the `[exporter]` section of the configuration.
The exporter uses the same USB connection as the scalar poll and reads
`VS.SPEC_ACCUM` approximately once a minute. Spectrum polling never resets the
detector's dose or spectrum.

| Prometheus metric                             | Meaning                                                                                                                  |
| --------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------ |
| `radiacode_spectrum_channel_counts`           | Accumulated counts for one channel. `channel` is the zero-based channel index and `energy_kev` is its calibrated energy. |
| `radiacode_spectrum_overflow_counts`          | The final hardware underflow/overflow bin, which has no calibrated energy.                                               |
| `radiacode_spectrum_duration_seconds`         | Detector acquisition duration for this spectrum.                                                                         |
| `radiacode_spectrum_sample_timestamp_seconds` | Unix timestamp of the last successful spectrum read.                                                                     |

Spectrum counts are gauges because a device reset can decrease them. Prometheus
receives one series per calibrated channel and no series for individual events.
The exporter omits spectrum metrics until the first valid read and after a
spectrum read failure or USB disconnect.

The [USB protocol guide][protocol] describes the virtual-string transport. The
[Python decoder][decoder] documents the spectrum payload and the uncompressed
and compressed formats used here. The detector's calibration maps channel
`x` to energy as `a0 + a1 × x + a2 × x²`. The
[RadiaCode Observatory collector][observatory] documents the final hardware bin.
Run `make check` to exercise both formats and malformed payload handling using
synthetic fixtures.

[protocol]: https://open-red.es/wp-content/uploads/2025/02/RadiacodeDataProtocolGuide.pdf
[decoder]: https://github.com/cdump/radiacode/blob/0.4.0/src/radiacode/decoders/spectrum.py
[observatory]: https://github.com/unixfg/radiacode
