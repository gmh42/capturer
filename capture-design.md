# Desktop capture design

## Flow and boundaries

`CaptureBackend` exposes a name and a timed `capture_frame()` returning a shared, immutable `IFrameInfo`, or
null on timeout. Errors are exceptions. `CapturePipeline` owns a backend and `ImageProcessorDispatcher`, keeps
the previous frame, and processes actual source dimensions; it has no display-server-specific branches.
`DesktopCaptureSource` adapts its timed `DesktopFrame` acquisition to that interface. Both the sample and viewer
use the same source factory and pipeline.

The factory makes the platform decision once: explicit X11 or portal, or automatic selection using
`XDG_SESSION_TYPE`, then `WAYLAND_DISPLAY`. A requested but unavailable source fails explicitly; a cancelled
portal request never causes a silent X11 capture. The PipeWire benchmark uses the same source but measures
acquisition directly rather than running the differencer.

## Source capabilities

| Source | Acquisition | Frame memory | Selection / cursor |
| --- | --- | --- | --- |
| X11 | XDamage-driven XCB MIT-SHM image capture of the root window, copied and converted to RGBA | CPU | Entire root window; cursor not included |
| Portal | ScreenCast portal provides a restricted PipeWire remote and stream | Negotiated CPU or dma-buf | User selects one monitor; embedded cursor when advertised, otherwise hidden |

X11 requires MIT-SHM and XDamage and reports errors when either is unavailable or shared memory cannot attach;
there is no polling or XGetImage fallback. XShm uses a reusable System V shared segment and refreshes it when
root geometry changes. The first frame is immediate; subsequent frames wait for root-window damage or geometry
events, coalescing pending notifications and clearing damage before capture to rearm delivery. A timeout produces
no frame. There is no fixed frame-rate cap; XDamage is not a vertical-sync signal and can report changes faster
or slower than display refresh. Direct rendering or compositor paths that do not report root-window damage may
not trigger capture. Common 32-bit X11 images use a fast conversion path; other formats use per-pixel conversion.
The X11 server and client must be able to share the segment. Capture uses XCB checked requests and replies,
so connection failures and attachment errors are reported as exceptions without a process-global Xlib handler.

The portal uses CreateSession, SelectSources, Start and OpenPipeWireRemote. Request signals are subscribed before
the method call; cancellation, timeout, D-Bus failure and session closure are errors. The session owns the remote
fd and is closed on destruction. `pipewire-serial` is preferred where supplied; older portals use the node ID.
Portal `size` is in compositor coordinates and is not assumed to be the pixel size: PipeWire's negotiated
format determines actual frame dimensions. The portal also works on X11 only where a ScreenCast backend exists.

PipeWire requests compatible Vulkan format/modifier pairs where available and also offers CPU buffers. CPU pixels
are copied before their producer buffer is returned. A dma-buf frame owns a duplicated fd and holds a lease on
the PipeWire buffer; outstanding frames and GPU results keep that lease until reads finish. Buffer removal
invalidates only the corresponding lease generation. Buffer layouts, chunk bounds and format negotiation are
validated; errors are not returned as empty frames. See [differencer.md](differencer.md) for GPU details.

## Processing and constraints

The dispatcher chooses the first processor that accepts the current frame. The viewer registers Vulkan first in
auto mode, then CPU; explicit CPU and Vulkan modes register only the requested processor. Vulkan imports compatible
single-plane RGB dma-bufs or uploads CPU RGB frames. CPU processing does not map dma-bufs, so an unsupported
dma-buf produces an error in the applications rather than silently downloading it.

Vulkan uses the selected device rather than matching the compositor's GPU. Multi-GPU imports, YUV dma-bufs,
cursor metadata, multi-monitor selection and a GPU-copy fallback are not implemented. Capturing an XWayland root
does not provide the Wayland desktop. Format renegotiation updates subsequent frame dimensions; portal closure
is surfaced to the caller, and automatic session recreation is not implemented. Portal behavior and dma-buf modifiers/synchronization vary by desktop,
driver and kernel and need live testing on each supported configuration.

## Verification

The unit suite covers timed pipeline acquisition, frame/lease ownership, CPU upload against the CPU reference,
and dma-buf processing where supported. When Xvfb is available at configuration time, an isolated X11 test checks
initial capture, idle timeouts, rapid and delayed damage, 24-bit and 16-bit pixel conversion, missing extensions,
and server disconnection both before capture and while waiting for damage.
The portal test runs against a mock on a private D-Bus session and covers
early responses, cursor capability selection, stream serials, close, and cancellation. Build each source in
isolation with `CAPTURER_ENABLE_X11=OFF` or `CAPTURER_ENABLE_PORTAL=OFF`. For release validation, exercise live
X11 and Wayland desktops, both CPU and Vulkan modes, resize/disconnect, and multiple GPU/compositor combinations.
With Xvfb installed and the test target built, run
`sh tests/run_x11_capture_tests.sh "$(command -v Xvfb)" build/capturer_x11_tests --benchmark` for a synthetic
2560x1440 XShm capture-rate measurement. This excludes real-compositor readback and downstream processing.
