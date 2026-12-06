# T2 watchdog-handoff candidate probe

This is a **Debug-only, test-policy-only candidate image** for the T2 loader
handoff gate. It is linked at Bank A's normal application origin so a signed
test package can be installed by the actual loader transaction. It is not a
normal application, does not touch Flash, and is not included in a production
build.

The probe's earliest Pico runtime initializer samples the RP2350 watchdog's
remaining time before ordinary SDK startup; `main` samples it again. The
loader's direct handoff marker in scratch word 0 must be present and both
samples must show a positive, decreasing value no greater than the loader's
4-second load. The probe deliberately does **not** call `watchdog_enable()` or
`watchdog_update()`: the SDK stores the latter's reload value in each image's
BSS, so calling it in a newly-started candidate would write zero rather than
adopt the loader's timer. It also does not interpret `watchdog_caused_reboot()`:
that flag describes the reset that started the loader and remains set across
the loader's direct candidate jump.

After taking both samples, it explicitly enables CPU interrupts (the loader
masked them before its direct reset-vector jump), initializes USB and waits at
most 500 ms for enumeration before it prints the trace. It then deliberately
starves the watchdog. In the real T2 transaction the watchdog reset returns to
the loader in `LAUNCH_CONSUMED`, not to this candidate: the loader must report
the reset cause, restore the authenticated Bank-B known-good image, and enter
BOOTSEL.

Before starvation, the fixture stores a fixed 256-byte `T2HP` trace page at
Bank C manifest offset `0xf57200`: exactly 512 bytes after the manifest start,
outside its first 320 signed bytes. The fixture first requires all 256 bytes to
be erased (`0xff`), does a single page program without erase, then read-backs
the page. It records early/main/post-SDK remaining counts, loader handoff
magic, flags and an FNV-1a checksum. A non-erased or failed page is refused and
the fixture returns to BOOTSEL; it never clears/reuses the page. This is an
explicit test-only diagnostic fixture, not a production persistence region.

The little-endian page wire layout is fixed for the fixture: `u32` magic
`0x50483254` (`T2HP`), version `1`, early count, main count, post-SDK count,
handoff magic, flags, 224 reserved `0xff` bytes, then the FNV-1a checksum over
the preceding 252 bytes. The trace consumer must reject any other magic,
version, non-`0xff` reserved tail, or checksum mismatch.

Build only with the explicit Debug policy provider already used by the test
loader; this keeps the fixture from being accidentally built into a provisioned
loader:

```powershell
rtk proxy C:/msys64/mingw64/bin/cmake.exe -DCMAKE_PROJECT_INCLUDE:FILEPATH=E:/Projects/RP2040_OPCUA_Server/static/tests/ota_boot_handoff_probe/hook.cmake -DOTA_BOOT_HANDOFF_PROBE:BOOL=ON -DOTA_BUILD_BOOTLOADER:BOOL=ON -DOTA_BOOT_POLICY_TEST_PROVIDER:FILEPATH=E:/path/to/test-policy.c -DCMAKE_BUILD_TYPE:STRING=Debug -DFIRMWARE_DRIVER_PACK:STRING=base -DPICO_BOARD:STRING=waveshare_core2350b_16mb_psram8mb -S E:/Projects/RP2040_OPCUA_Server -B build/v060-ota-handoff-probe -G Ninja
rtk proxy C:/msys64/mingw64/bin/cmake.exe --build build/v060-ota-handoff-probe --target v060_ota_boot_handoff_probe
```

Sign the resulting `v060_ota_boot_handoff_probe.bin` with the same explicit
test key and compatibility identity as that policy provider, stage it as the
candidate, and request the normal T2 launch transaction. Capture the candidate
`pre_sdk_remaining_us`/`post_sdk_remaining_us` and `PASS` lines, then the
loader's watchdog-reset/restore output and automatic BOOTSEL return. This is a
watchdog-reset test, not a power-cut test; no power interruption is used or
claimed here.
