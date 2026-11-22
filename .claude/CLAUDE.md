# Ozzy — USB Audio Driver Project

## Project
Cross-platform USB audio driver for Ploytec-based devices (Linux kernel module + macOS kext/dext).

## Reverse Engineering
This project involves ongoing reverse engineering of the Ploytec USB protocol. RE findings, open questions, and suspicions are maintained in `.claude/re/`:
- `ploytec_device_table.md` — all devices, init flow, class layout, PCM codecs, dispatch table
- `ploytec_bulk_devices.md` — USB High Speed flag and transfer type selection (isPloytecBulkDevice is really isPloytecHighSpeedDevice); output framing follows wMaxPacketSize (512 vs 964), not transfer type; transfers must be whole packets of the endpoint both ways (DB4: 20 frames out / 16 in), the official Windows driver's buffer settings on the wire, measured round trips, the DB4's own latency per rate (output ~140 frames beyond the USB board, input ~one converter) and why its clock anchors slip
- `ploytec_vendor_requests.md` — all known USB control requests ('I','V','A','B','M','T', etc.)
- `ploytec_vendor_request_I.md` — deep dive on vendor request 0x49 registers and bit fields
- `ploytec_midi.md` — MIDI framing: MIDI out in every PCM sub-packet paced to 2500 bytes/s (80% of 31250 baud) plus a control byte; MIDI in frames per rate (4 slots + control at <=48k, 2 or 1 at 96k)
- `device_inventory.md` — every device in Ploytec's driver and neighbouring DJ hardware: family (Xone protocol / bulk in + isoc out / other), channels, rates, Linux and macOS status, what Ozzy needs; findings and downloads in the investigation folder's `OEM_DRIVERS/`
- `esi_u168xt_cport.md` — ESI U168 XT panel settings: the three-state clock / inputs 15-16 selector, and the C-port (one byte per output sub-packet in the control byte after the MIDI slot) that bit-bangs the AK4358 DAC attenuators (+4/-10 dBu) and the AK4114 S/PDIF channel status
- `tascam_us366.md` — Tascam US-366 (0644:8041, #91): descriptors and the Windows driver on the wire: isochronous PCM both ways (alt 2, plain S24_3LE, 6 out / 4 in, fixed frames per microframe, no feedback), USB-MIDI packets on 0x83, the handshake with 'M'/'B' blocks and the S/PDIF 'A' writes; and the US-1200 (0644:8046): same descriptors, 6 in / 2 out with the host picking the mixer mode via the 'I' wIndex 0 write, one SET_CUR pair, the new 'T' level request, no S/PDIF
- `akai_eie_pro.md` — Akai EIE Pro (09E8:0010, #73): bulk in / isochronous out with a 3-byte feedback EP, 4x4 24-bit, MIDI on its own endpoints; what Ozzy would need
- `ploytec_sample_rates.md` — per-device rate/format table from the official plist (DB2 48k only, DB4 44.1–96k), SET_CUR sequence, endpoint bandwidth limits
- `device_settings.md` — plan for device settings (clock source, digital I/O, routing) through ALSA controls / CoreAudio properties with a shared model in `common/`, plus the official driver facts it needs; clock source, S/PDIF out mode, routing and the ESU1808 mirror pair implemented (untested on hardware), how they are built, what is open
- `open_questions.md` — unresolved questions and investigation leads

When new RE findings come up in conversation, update these files. Treat protocol definitions as evolving — flag anything that looks partially understood.

## Code Style
- C where we can, C++ where we must: `common/` and `engine/` are C; C++ only where a platform
  requires it (IOKit kext, CoreAudio HAL plugin internals)
- MIT license only (no GPL anywhere)
- Use `/* */` for method/function documentation
- Prefer structs and enums over #defines to make protocol code self-documenting
- Prefer zero-copy designs
