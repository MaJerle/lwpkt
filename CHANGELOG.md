# Changelog

## Develop

## v2.2.0

- **Behavior change:** `lwpkt_write` without TX ringbuffer returns `lwpktERR` (was `lwpktERRMEM`),
  `lwpkt_read` and `lwpkt_process` without RX ringbuffer return `lwpktERR` (was `lwpktWAITDATA`)
- **Requires LwRB v3.4.0 or newer**: `lwpkt_read` uses the new `lwrb_read_byte` API. Bundled LwRB updated to v3.4.0
- PlatformIO: LwRB is now declared as a dependency in `library.json` and installed automatically
- Add `lwpkt_write_inplace` to build a packet around data already in the user buffer, without copying it
- Add `lwpkt_get_max_header_size` and `lwpkt_get_max_footer_size` to size the buffer for `lwpkt_write_inplace`
- TX and RX ringbuffers are optional in `lwpkt_init`: pass `NULL` when not needed
  (TX for in-place write only, RX for a transmit-only instance)
- `lwpkt_read` copies the payload from the RX ringbuffer in one block instead of byte by byte
- Fix non-extended address and command bytes in `lwpkt_write`, which were only correct on little-endian CPUs
- Fix undefined behavior (signed integer overflow) when receiving CRC-32 and extended address/command values
- Add golden test vectors (`tests/vectors/`) shared by the C and Python tests; C tests now run with UBSan

## v2.1.0

- Improve the code stability
- Improve the CRC computation performance

## v2.0.0

- **Breaking (Python):** `rx_process()` now raises typed exceptions (`LwPKTError` and subclasses)
  on malformed input, instead of silently discarding or printing to console
- Publish Python implementation to PyPI as `lwpkt` (`pip install lwpkt`)
- Add continuation-byte limits to variable-length fields (`len`, address, `cmd`, `flags`) in both
  C and Python, rejecting corrupted/malicious streams instead of parsing them unbounded
- Add missing `NULL`-instance checks across setter functions and `lwpkt_write`
- Update bundled LwRB to latest version
- Add GCC CMake preset for native builds

## v1.5.1

- Fix the platformio library package description

## v1.5.0

- Fix the platformio library package description
- Add the `lwpkt_set_arg` and `lwpkt_get_arg` functions for custom user arguments

## v1.4.1

- Fix the parameter check for write operation

## v1.4.0

- Add python file prototype.
- Add support for `CRC-32` with `LWPKT_CFG_CRC32` option
- Add support for extended command length (variable length), configurable through `LWPKT_CFG_CMD_EXTENDED`
- Rework library CMake with removed INTERFACE type, replaced by static library
- Added config flags `LWPKT_OFF`, `LWPKT_ON_STATIC` and `LWPKT_ON_DYNAMIC`

## v1.3.0

- Split CMakeLists.txt files between library and executable
- Change license year to 2022
- Add `.clang-format` draft
- Change license year to 2023
- Add memory overflow check
- Add more events for pre and post write & read operations
- Add more recent version of LwRB
- Fix compilation error if CRC mode is disabled
- Add support for dynamic configuration, to support multiple LwPKT instances in one project
- Add flags support to allow customer user flags in packet

## v1.2.0

- Added support for events on packet ready, read or write operation
- Add `library.json` for platform.io

## v1.1.0

- Added support for variable length for address fields

## v1.0.1

- Added sphinx documentation to the repository
- Improved code documentation for doxygen compliancy

## v1.0.0

- First stable release
