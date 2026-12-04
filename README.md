# capturer

A CMake-based C++ prototype for a desktop capture pipeline that is designed to support:

- pipewire-style capture backends
- GPU-ready frame staging with a Vulkan-facing abstraction
- a platform-neutral frame description (`IFrameInfo`) covering CPU and GPU-resident frames
- downstream processing through an interchangeable image processor interface (`IImageProcessor`)
- a tile-difference processor for change detection on 16x16 blocks
- an X11 MIT-SHM source and a portal/PipeWire source for desktop capture
- an optional SDL2 tile-difference viewer for live CPU or Vulkan processing
- Vulkan processing of dma-bufs without pixel copies, or CPU frames via upload

## Structure

- include/capturer/capture/pipewire_capture.hpp: capture backend and pipeline API
- include/capturer/frame/frame_info.hpp: `IFrameInfo`, pixel formats, plane layouts, `CpuFrame`/`GpuFrame`
- include/capturer/image_processing/image_processor.hpp: `IImageProcessor`, null and CPU processors, dispatcher
- include/capturer/image_processing/vulkan_tile_processor.hpp: Vulkan compute tile processor over imported or uploaded frames
- include/capturer/image_processing/tile_difference.hpp: reference tile-difference helper
- include/capturer/gpu/vulkan_runtime.hpp: Vulkan runtime abstraction for future GPU integration
- src/: implementation files for capture, pipeline, processors, and Vulkan runtime
- tests/: simple tests for the tile-difference logic and pipeline flow
- [capture-design.md](capture-design.md): capture architecture, lifetime and platform constraints

## Frames and processors

`IFrameInfo` describes a frame without exposing Vulkan or D3D types: width, height, `PixelFormat`
(RGBA8, BGRA8, RGBX8, BGRX8, ARGB8, NV12, I420, P010), per-plane offset/stride/size, colour space and range,
producer sequence and timestamp, and where the pixels live (`MemoryKind`: Cpu, DmaBuf, VulkanImage, D3D11Texture,
D3D12Resource). `describe(format)` reports plane count, components, bits per component and per pixel, alpha and
chroma subsampling. CPU frames expose `cpu_data()`; GPU frames expose a `GpuHandle` (dma-buf fds, DRM fourcc and
modifier, native handle, acquire fence) and close their fds on destruction.

An `IImageProcessor` declares the memory kinds and formats it accepts and processes a (previous, current) frame pair
into an `IProcessResult`, which may stay on the GPU until `tile_diff()` reads it back. `ImageProcessorDispatcher`
picks the first registered processor that accepts each frame and otherwise falls back to `NullImageProcessor`
(skip). It never copies between CPU and GPU memory; `fell_back()` reports a mismatch. Register the preferred backend
first:

```cpp
ImageProcessorDispatcher dispatcher;
dispatcher.add(std::make_unique<VulkanTileDifferenceProcessor>(runtime, 16));  // dma-buf or CPU frames
dispatcher.add(std::make_unique<CpuTileDifferenceProcessor>(16));              // CPU frames
auto result = dispatcher.process(previous, current);  // FramePtr = shared_ptr<const IFrameInfo>
```

The Vulkan processor imports compatible dma-bufs without pixel copies, or uploads supported CPU frames, and compares any two live frames. It is
described, with its limits and the buffer-lifetime rules, in [differencer.md](differencer.md).

## Build and test

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
./build/capturer_sample

# Capture PipeWire frames for three seconds and report capture FPS
./build/capturer_pipewire_benchmark

```

X11 capture requires XCB, XCB SHM, XCB Image and XCB Damage development files, and a local X server with MIT-SHM
and XDamage; failure is reported rather than falling back to polling or XGetImage. The first frame is captured
immediately; later frames are captured when the root window is damaged, with no fixed frame-rate cap.
The sample waits for two frames, so it can time out if the X11 desktop does not change.
Portal capture requires GIO, PipeWire and a working desktop portal ScreenCast backend. Vulkan, libdrm,
GBM and `glslangValidator` are needed for GPU processing. Configure `-DCAPTURER_ENABLE_X11=OFF` or
`-DCAPTURER_ENABLE_PORTAL=OFF` to disable either capture backend. CMake reports the backends it found.

### Live tile viewer

Install the SDL2 development package (e.g. `libsdl2-dev` on Debian/Ubuntu) before configuring.
When SDL2 is available, CMake builds `capturer_diff_viewer`:

```bash
./build/capturer_diff_viewer                          # select source and processor automatically
./build/capturer_diff_viewer --backend=cpu            # request CPU frames
./build/capturer_diff_viewer --backend=vulkan         # require Vulkan processing
./build/capturer_diff_viewer --source=x11 --backend=cpu
./build/capturer_diff_viewer --source=x11 --backend=vulkan
./build/capturer_diff_viewer --source=portal --backend=vulkan
```

The window shows one 4x4 red square for each changed 16x16 source tile, and black for unchanged
tiles. Its title shows the number of captured and processed frames per second, averaged over at least one
second; it falls to zero when no frames arrive. The first frame is entirely red. Close the window or press
Escape to exit. If the window itself is captured, its updates, including the FPS title, may cause further
changes in the display.

Automatic source selection uses `XDG_SESSION_TYPE` when set, then `WAYLAND_DISPLAY`: Wayland uses the
screen-cast portal; X11 uses XShm. `--source=portal` requests the portal in either session
(`--source=wayland` remains an alias). Availability on X11 depends on the desktop's portal backend.
The portal asks you to select a monitor; cancellation never falls back to X11.
CPU mode requests CPU buffers. Vulkan accepts supported CPU frames by uploading them, or compatible
single-plane dma-bufs without a pixel copy. Auto mode prefers Vulkan and falls back to CPU for CPU frames
when Vulkan cannot process them; it does not convert an unsupported dma-buf to CPU. Unsupported frames
produce an error. X11 captures the root window without a cursor, while the portal captures the selected
monitor and uses an advertised cursor mode. X11 root capture through XWayland does not capture the full
Wayland desktop; use the portal in a Wayland session.

XDamage notifications indicate drawing, not display refresh or vertical sync. Actual frame rate depends on
the X server, compositor, screen size and processing speed; an unchanged screen produces no new frames.

SDL is used only to display the backend-neutral tile result, leaving capture, processing, and the
display separate. This is a regular opaque window, not a desktop overlay. Transparent, click-through
overlays would need additional platform/compositor-specific work (especially on Wayland).
