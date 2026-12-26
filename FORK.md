# 3esmit | NekoDrop 3.5.1 for MT7925 and Apple N1

An unofficial Windows build based on [NekoDrop v3.5.1](https://github.com/zheznanohana/nekodrop/tree/v3.5.1). This branch preserves the four source files from the December 18, 2026 test. The [combined branch](https://github.com/3esmit/nekodrop/tree/support/mt7925-wcn7850) carries the fix forward and adds experimental support for a specific Qualcomm board.

## What changed on December 18, 2026

- `mtradio/src/radio_mt_main.cpp` and `mtradio/src/mt7925_discovery.h` send MT7925 discovery and short AWDL replies as QoS data. They preserve retry bytes and carry sequence numbers across station changes. Other chipsets retain their existing behavior.
- `mtradio/CMakeLists.txt` and `mtradio/tests/test_mt7925_discovery.cpp` add offline regression coverage.

The original test PC received a file from the iPhone 17 Pro. This result covers the original MT7925 build. It makes no claim about Qualcomm or other OEM boards.

## Rebuild and verify

Follow the upstream build prerequisites, then run the following from a Windows x64 checkout with the pinned dependencies prepared.

```powershell
.\scripts\build-installer.ps1 -ClientBackend rust -BundleFirmware
ctest --test-dir build/mtradio -R mt7925 --output-on-failure
```

The original unsigned installer has SHA-256 `D62301EA589A64065631D4D30FCE881265026B89CDA48344AAC1C3575326D3A8`. Its MediaTek executable has SHA-256 `58D74DD53182D1D8B918A19BB6D461B7B0CB429A3700936897D20E967D83775E`. Rebuilds can vary with timestamps and build tools. These hashes identify the recovered files only.

Installation changes driver selection, certificate trust, system services and firewall rules. Use the upstream recovery guide and keep a separate network connection available. An upstream update can replace the modified radio.
