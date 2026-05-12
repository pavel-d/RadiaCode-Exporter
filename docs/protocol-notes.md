# Protocol Notes

These notes describe the parts of the RadiaCode USB behavior used by Radicode-Exporter.

## USB interface

The RadiaCode 103 appears on Linux as a vendor-specific USB device, not as a serial port.

Typical USB information:

```text
VID:PID = 0483:f123
Interface class = 255, vendor specific
OUT endpoint = 0x01, bulk
IN endpoint  = 0x81, bulk
```

## Request frame

The exporter sends request frames in this general shape:

```text
uint32_le body_length
uint16_le command
uint8     reserved_zero
uint8     sequence
bytes     payload
```

## Response frame

Responses use a similar body-length prefix:

```text
uint32_le body_length
uint16_le command
uint8     reserved_zero
uint8     sequence
bytes     response_payload
```

The exporter reads all USB continuation packets for large responses, especially `VS.DATA_BUF`.

## Live data source

Live measurement values are read from:

```text
RD_VIRT_STRING VS.DATA_BUF
```

The DATA_BUF payload is a sequence of records. The parser walks them in order instead of byte-scanning.

Important record types:

```text
eid=0,gid=0  RealTimeData
eid=0,gid=1  RawData
eid=0,gid=2  DoseRateDB
eid=0,gid=3  RareData
eid=1,gid=1  Sample group, skip exact size
eid=1,gid=2  Sample group, skip exact size
eid=1,gid=3  Sample group, skip exact size
```

## Unit conversion

RadiaCode reports dose rate and dose in roentgen-based units in these records.

```text
dose_rate_usvh = dose_rate_R_per_h * 10000
dose_usv       = dose_R * 10000
cpm            = cps * 60
```

## Why startup flushing exists

If a previous exporter process is killed while reading a large DATA_BUF response, Linux may still have stale USB RX packets queued. Radicode-Exporter drains pending input at open and after protocol errors to prevent stale data from poisoning the next command.
