# NekoDrop for MT7925 and FastConnect 7800

This unofficial Windows fork builds on [NekoDrop 3.7.1](https://github.com/zheznanohana/nekodrop/releases/tag/v3.7.1) and the [upstream build update](https://github.com/zheznanohana/nekodrop/commit/dec6afa91fa29d5f5bfeb723ff98e04c0861ddca). The [original 3.5.1 branch](https://github.com/3esmit/nekodrop/tree/fix/mt7925-n1-discovery) preserves the December 18 MT7925 source and test.

## Changes on December 26, 2026

| Hardware | Changes and evidence |
| --- | --- |
| MediaTek MT7925 | The MediaTek radio uses QoS frames for AWDL discovery and short replies. The original 3.5.1 build received a file from an iPhone 17 Pro. The port passed five offline radio tests on 3.7.1. |
| Qualcomm FastConnect 7800, WCN7850 `17CB:1107`, subsystem `E0FB105B` | The driver INF, service, installer, radio and recovery tools recognize this exact board. The firmware must contain a matching board record. The [hardware tests](docs/WCN7850.md) covered on-demand startup, two-way transfers with an MT7925 PC and an iPhone, and return to the Windows driver. One additional iPhone did not work. |

The setup wizard identifies the fork, offers Brazilian Portuguese and leaves the MCP option unchecked. Its English fallback avoids selecting Chinese on systems without a matching translation. Upstream releases and updates can replace the modified binaries.

## Using the Qualcomm radio

1. Keep Ethernet available. An AirDrop session uses the Wi-Fi card exclusively. Windows gets the card back after the session. This board supports on-demand mode only.
2. Open **NekoDrop → Send**. On an unlocked iPhone, select **AirDrop → Everyone for 10 Minutes** and open the AirDrop picker on a disposable file.
3. Try a transfer in each direction. Confirm both files open. Close the Send panel and check that normal Windows Wi-Fi returns after the idle timeout.
4. If the card fails to return, use the NekoDrop Wi-Fi recovery shortcut. Recovery stops and disables the service. See [the recovery script](installer/restore.ps1) before re-enabling the service.

## Building from source

Use a clean x64 Windows checkout with Visual Studio C++ Build Tools, Windows SDK and WDK, Rust, Python, CMake, Ninja and Inno Setup 6 with Brazilian Portuguese language support. Follow the [upstream build instructions](docs/HOW-IT-WORKS.md#building-from-source) for the complete prerequisites.

```powershell
.\scripts\fetch-deps.ps1
.\scripts\build-installer.ps1 -ClientBackend rust -BundleFirmware
ctest --test-dir build/mtradio --output-on-failure
.\build\qcaradio\qcaradio_selftest.exe --fw-dir .\build\qcaradio\firmware
cargo test --locked --manifest-path rust/Cargo.toml -p nekodrop-service --lib qca_wcn7850
py -3 scripts/card_lab.py check
```

The local test installer used the [upstream 3.7.1 Windows package](https://github.com/zheznanohana/nekodrop/releases/tag/v3.7.1) for unchanged components, including the desktop client. The GitHub asset digest was checked before extraction. The Rust engine, both modified radios, register proxy, catalogs and setup were built locally. The two target radios' firmware files were included and checked against the pinned hashes. All 76 packaged files matched staging. A fresh full build can differ.

The installers are unsigned local builds. Installation requires Windows administrator approval and makes system changes, including local driver signing trust, driver packages, a service and firewall rules. Source and test results are published here. The checksums identify the local installers.

| Local build | SHA-256 |
| --- | --- |
| 3.5.1 MT7925 N1 | `D62301EA589A64065631D4D30FCE881265026B89CDA48344AAC1C3575326D3A8` |
| 3.7.1 MT7925 and WCN7850 | `CA7CAA6AC0EE36916DC382A4FFDB7DFBC53C01DEC2D3DB354844532B88311A3D` |
