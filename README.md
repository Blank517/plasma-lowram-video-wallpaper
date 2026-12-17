# plasma-lowram-video-wallpaper

A native **C++20 / Qt 6** video wallpaper plugin for **KDE Plasma 6** designed for minimal RAM, CPU, and GPU overhead while keeping desktop icons visible on top of the video.

## Key Features

- **Single Shared Hardware Decoder (`SharedVideoDecoder`):** Decodes a video **once** via FFmpeg **Vulkan Video** (`AV_HWDEVICE_TYPE_VULKAN` — H.265/HEVC 10-bit, VP9, AV1, H.264) and shares the decoded frames across all monitors.
- **Zero-Copy Vulkan → OpenGL Presentation:** Uses a 3-slot `VkImage` ring backed by `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT` imported once per monitor into Qt Quick's OpenGL SceneGraph via `GL_EXT_memory_object_fd` (`glImportMemoryFdEXT` + `glTexStorageMem2DEXT`) and `QRhiTexture::createFrom`. Per-frame rendering on each monitor is a zero-copy texture pointer swap.
- **10-bit P010/P016 & 8-bit NV12 BT.709 Shader:** Custom Qt 6 RHI `.qsb` shader converting `R16`/`RG16` (10-bit) and `R8`/`RG8` (8-bit) directly on the GPU without banding.
- **Seamless Loop without Stutter:** Loops short video files cleanly by offsetting monotonic PTS across wraps without flushing the hardware decoder.
- **Native Per-Screen Auto-Pause & Active-Monitor Refresh Capping:** Uses `org.kde.taskmanager` to pause individual screens when a maximized or fullscreen window is present. Automatically caps decode pacing to the highest refresh rate among *active* monitors, and puts the decode thread to sleep (`0%` CPU/NVDEC) when all screens are covered.
- **Dynamic Sync Multiplier Dropdown (`Framerate sync`):** Automatically lists exact integer divisors of each monitor's refresh rate (e.g., `180 / 90 / 60 / 45 / 36 / 30...` on 180 Hz; `144 / 72 / 48 / 36...` on 144 Hz) while preserving 1.0× playback speed, and enables `AVDISCARD_NONREF` when running at `≤ 1/4` native framerate.

## Requirements

- KDE Plasma 6 (Wayland / X11 with Qt 6 OpenGL RHI)
- `g++` (C++20), `pkg-config`, Qt 6 development headers (`Qt6Quick`, `Qt6Qml`, `Qt6Gui`, `Qt6Core`, `moc`, `qsb`)
- FFmpeg development libraries (`libavformat`, `libavcodec`, `libavutil`) with Vulkan Video support
- Vulkan loader/headers (`vulkan`) and OpenGL driver supporting `GL_EXT_memory_object_fd`

## Build & Install (User-Space, No `sudo` Required)

```bash
make install
```

This builds `liblowramvideo.so` and the `.qsb` shaders and installs the Plasma wallpaper package into:
`~/.local/share/plasma/wallpapers/custom.lowram.video/`

Then restart `plasmashell` (or log out/in) and select **Low-RAM Video Wallpaper** in **Configure Desktop and Wallpaper**:

```bash
systemctl --user restart plasma-plasmashell
```

## License

GPL-3.0
