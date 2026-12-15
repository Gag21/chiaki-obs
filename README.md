# chiaki-obs (`obs-chiaki-ng`)

Direct PlayStation 5 & PlayStation 4 Remote Play capture plugin for **OBS Studio**, forked from [`chiaki-ng`](https://github.com/chiaki-ng/chiaki-ng).

Instead of capturing a separate Remote Play window (which adds desktop compositor frame-pacing jitter, DPI scaling, and color conversion), **`obs-chiaki-ng`** connects directly to your console from inside OBS and feeds decoded YUV (`I420`, `NV12`, `I010`, `P010` with 10-bit BT.2020 PQ/HLG HDR metadata) + 16-bit PCM audio straight into OBS, with optional raw `.h265`/`.h264` Annex-B bitstream recording.

## Highlights
- **Direct PS5 / PS4 capture source** (`PlayStation Remote Play (chiaki-ng)`) with built-in LAN discovery, 8-digit PIN pairing, and one-click **Import Settings from chiaki-ng** on Windows.
- **Bit-exact compatible decoder probing** (`CUDA / NVDEC`, `Vulkan Video`, `D3D11VA`, `D3D12VA`, `DXVA2`, plus multi-threaded `Software (CPU YUV)`).
- **Quality-lock controls** to disable dynamic bitrate and startup resolution auto-downgrade.
- **Hover (`?`) help tooltips** on every setting in OBS Source Properties and optional DualSense mode + raw Annex-B dump.

---

## Installation from Release Builds

Download the archive for your OS from [**GitHub Releases**](https://github.com/Gag21/chiaki-obs/releases).

### Windows (OBS Studio 30+ / 33+)
1. Download `obs-chiaki-ng-v*-windows-x86_64.zip` from Releases.
2. Extract the archive so `obs-chiaki-ng.dll`, its bundled FFmpeg/pthread DLLs, and `data\` live inside OBS's system plugin folder:
   ```text
   C:\ProgramData\obs-studio\plugins\obs-chiaki-ng\
   ├── obs-chiaki-ng.dll
   ├── avcodec-63.dll
   ├── avutil-61.dll
   ├── swresample-7.dll
   ├── libwinpthread-1.dll
   └── data\
       └── locale\
   ```
   *(If `C:\ProgramData\obs-studio\plugins` does not exist yet, create it. Do not install into `%APPDATA%\obs-studio\plugins` on OBS 33+, as third-party plugins load from `ProgramData`.)*
3. Restart OBS Studio, click **+** under **Sources**, and choose **PlayStation Remote Play (chiaki-ng)**.

### Linux (x86_64)
1. Download `obs-chiaki-ng-linux-x86_64.tar.gz` from Releases (or build with `-DCHIAKI_ENABLE_OBS_PLUGIN=ON` per [`obs-plugin/README.md`](obs-plugin/README.md)).
2. Extract into your OBS plugins directory (archive contains `obs-chiaki-ng/bin/64bit/obs-chiaki-ng.so` and `obs-chiaki-ng/data/`):
   ```bash
   mkdir -p ~/.config/obs-studio/plugins
   tar -xzf obs-chiaki-ng-linux-x86_64.tar.gz -C ~/.config/obs-studio/plugins
   ```
3. Restart OBS Studio and add **PlayStation Remote Play (chiaki-ng)**.

---

## Quick Setup
1. **Existing `chiaki-ng` users (Windows):** Click **Import Settings from chiaki-ng** at the top of the source properties to pull your saved keys, codec, resolution, FPS, bitrate, and discover your console's IP.
2. **Fresh setup:** Click **Discover PS5/PS4 on LAN** (or enter Console IP), enter your Base64 PSN Account ID and the 8-digit code from **Settings → System → Remote Play → Link Device**, then click **Pair / Register Console**.
3. Pick a compatible decoder (**CUDA / NVDEC** or **Vulkan Video** for lowest CPU load, or **Software (CPU YUV)** with `Auto` threads — all compatible decoders output bit-exact frames) and click **Connect / Reconnect**.

---

## Credits & License
Forked from [**chiaki-ng**](https://github.com/chiaki-ng/chiaki-ng) under `LicenseRef-AGPL-3.0-only-OpenSSL`. Not affiliated with or endorsed by Sony Interactive Entertainment LLC.
