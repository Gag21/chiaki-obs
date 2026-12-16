# chiaki-obs — Direct PS5/PS4 Remote Play OBS Plugin

`chiaki-obs` is an OBS Studio source plugin fork of `chiaki-ng` that connects directly to a PlayStation 5 (or PS4) over Remote Play using `chiaki-lib`, decodes the video/audio stream with FFmpeg + Opus, and feeds uncompressed frames directly into OBS Studio (`obs_source_output_video` / `obs_source_output_audio`).

## Features
- **No Window/Display Capture overhead**: Eliminates desktop compositor frame-pacing jitter, DPI scaling, and RGB→YUV→RGB re-conversion.
- **Lossless stream capture**: Passes decoded `I420` / `NV12` / `P010` (10-bit HDR) / `I010` video frames and 16-bit PCM audio directly into OBS's pipeline.
- **Bit-exact hardware & multi-threaded CPU decoding**: Dynamically probes and shows only compatible FFmpeg decoders (`cuda`, `vulkan`, `d3d11va`, `d3d12va`, `dxva2`, plus multi-threaded `Software (CPU YUV)`) with 10-bit HDR (`BT.2020 PQ`/`HLG` `P010`/`I010`) metadata preserved.
- **Quality Lock & Live Settings Updates**: Dedicated options to disable dynamic bitrate downgrade, configure max reported packet loss tolerance (`%`), and disable startup resolution auto-downgrade — non-session settings and decoder switches apply live without disconnecting your PS5/PS4.
- **Auto-Reconnect & Lowest-Latency Audio Mode**: Configurable automatic reconnect after unexpected drops/errors, plus an optional lowest-latency audio mode (1-frame jitter buffer + unbuffered/decoupled OBS sync, allowing A/V desync for minimal delay).
- **One-click Windows `chiaki-ng` Import & DualSense Mode**: Imports pairing keys, codec, resolution, FPS, bitrate, and discovers console IP from an existing `chiaki-ng` installation; supports DualSense mode toggle and hover (`?`) tooltips on all settings.
- **Optional raw bitstream dump**: Simultaneously saves the raw H.265/HEVC or H.264 Annex-B video stream from the PS5 to disk without re-encoding.
- **Built-in Discovery & Pairing**: Discover your PS5/PS4 on the LAN and register it with an 8-digit Remote Play PIN directly inside OBS Source Properties.

## Building

### Linux (Ubuntu / Debian)
```bash
sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config \
  libobs-dev libavcodec-dev libavutil-dev libavformat-dev \
  libopus-dev libjson-c-dev libminiupnpc-dev libevent-dev \
  libcurl4-openssl-dev libssl-dev python3-protobuf protobuf-compiler

cmake -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCHIAKI_ENABLE_TESTS=OFF \
  -DCHIAKI_ENABLE_CLI=OFF \
  -DCHIAKI_ENABLE_GUI=OFF \
  -DCHIAKI_ENABLE_STEAMDECK_NATIVE=OFF \
  -DCHIAKI_ENABLE_STEAM_SHORTCUT=OFF \
  -DCHIAKI_ENABLE_OBS_PLUGIN=ON \
  -DCHIAKI_USE_SYSTEM_CURL=OFF

cmake --build build --target chiaki-obs
```
For user-local OBS install on Linux:
```bash
mkdir -p ~/.config/obs-studio/plugins/chiaki-obs/bin/64bit ~/.config/obs-studio/plugins/chiaki-obs/data
cp build/obs-plugin/chiaki-obs.so ~/.config/obs-studio/plugins/chiaki-obs/bin/64bit/
cp -r obs-plugin/data/. ~/.config/obs-studio/plugins/chiaki-obs/data/
```

### Windows
Requires `libobs` (from OBS Studio SDK), FFmpeg (`avcodec`, `avutil`), `opus`, `json-c`, `miniupnpc`, `libevent`, `curl`, `openssl`, and `python3-protobuf`:
```powershell
cmake -B build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCHIAKI_ENABLE_TESTS=OFF `
  -DCHIAKI_ENABLE_CLI=OFF `
  -DCHIAKI_ENABLE_GUI=OFF `
  -DCHIAKI_ENABLE_STEAMDECK_NATIVE=OFF `
  -DCHIAKI_ENABLE_STEAM_SHORTCUT=OFF `
  -DCHIAKI_ENABLE_OBS_PLUGIN=ON
cmake --build build --target chiaki-obs
```
Copy `chiaki-obs.dll` (and its dependent `avcodec-63.dll`, `avutil-61.dll`, `swresample-7.dll`, `libwinpthread-1.dll` if not statically linked) into `C:\ProgramData\obs-studio\plugins\chiaki-obs\` and `obs-plugin/data/` into `C:\ProgramData\obs-studio\plugins\chiaki-obs\data\`.

## Usage in OBS Studio
1. Add a new source → **PlayStation Remote Play (chiaki-obs)**.
2. If you already have `chiaki-ng` configured on Windows, click **Import Settings from chiaki-ng** to automatically pull your saved PS5/PS4 registration keys, codec, resolution, FPS, bitrate, and discover your console's LAN IP.
3. Otherwise:
   - Click **Discover PS5/PS4 on LAN** (or enter your console's IP).
   - Enter your **PSN Account ID (Base64)** and the **8-Digit Remote Play PIN** from PS5 *Settings → System → Remote Play → Link Device*, then click **Pair / Register Console**.
4. Choose **1080p**, **60 fps** (or **30 fps** for 30 fps games), **H.265 / HEVC (PS5)** or **H.265 / HEVC HDR (10-bit)**, set a high bitrate (`30,000`–`150,000` kbps at 30 fps or up to `200,000` kbps at 60 fps on Gigabit Ethernet), and pick a compatible decoder (**CUDA / NVDEC**, **Vulkan Video**, or **Software (CPU YUV)** with `Auto` threads).
5. Click **Connect / Reconnect**.
