# SimpleAMDMic

EFI-injectable macOS kernel extension (`com.kangmus.SimpleAMDMic`) that dynamically links and loads `AMDMicrophone.kext` (AMD ACP DMIC `1022:15e2`) at runtime with **Full SIP enabled** (`csr-active-config = 00000000`), without installing anything in `/Library/Extensions/`.

## Key Features
- **Full SIP compatible:** Inject directly from OpenCore `EFI/OC/Kexts/`.
- **Zero Lilu multiroute hooks:** Uses a background kernel thread waiting for SystemKC (`IOAudioFamily` + `IOPCIFamily`), preventing Lilu short-jump conflicts with `SimpleHDA.kext`.
- **Native Mic Mute (F4 / CoreAudio `'mute'`):** Embeds patched `AMDMicrophone.kext` with `IOAudioToggleControl::createMuteControl` support (fixes `ReYogaSMC` *"Microphone toggle failed"*).

- **Clean Audio DSP (v1.0.2):** Embedded `AMDMicrophone` includes DMA wrap timestamp fix, true dual-DMIC stereo (no comb-filtering/chopping expander), and per-channel 80 Hz DC/rumble high-pass filter.

## Usage
1. Copy `Prebuilt/SimpleAMDMic.kext` to `EFI/OC/Kexts/`.
2. Enable it in `config.plist` after `Lilu.kext` (and `SimpleHDA.kext`).
3. Tested on Lenovo ThinkPad P14s Gen 1 AMD (Ryzen 7 PRO 4750U) running macOS 26.7.3 (Tahoe) with Full SIP.

## Build
Requires Apple Command Line Tools plus sibling checkouts of `MacKernelSDK`, `Lilu`, `xnu-kxld`, and `AMDMicrophone.kext`:
```bash
KEXT_DEV_DIR=/path/to/deps python3 build.py
```

## Credits
- [qhuyduong/AMDMicrophone](https://github.com/qhuyduong/AMDMicrophone)
- [Acidanthera/Lilu](https://github.com/acidanthera/Lilu) & `MacKernelSDK`
- Apple XNU `kxld` & `SimpleHDA` dynamic linking approach
