# BarelyMetalView

Stealth, zero-`ivshmem`, zero-socket, zero-kernel-driver display transport for the [**BarelyMetal**](https://github.com/xnqs/BarelyMetal) KVM/QEMU stack (**live-verified `0/84` in VMAware** on Windows 11 VFIO).

- **Protocol (`protocol/`):** Shared C11/C++20 ABI wire layout (`protocol.h` + `seqlock.hpp`) using a zero-static-string 192-bit `mix64` chunk invariant, automatic `2 MiB` (`MEM_LARGE_PAGES`) / `4 KiB` chunk support, single-page 2 MiB inline ring (`total_chunks == 1`) for encoded streams, quad-buffered frame seqlock, and odd/even `cursor_seq` seqlock.
- **Guest (`guest/` → `bmv-guest.exe`):** Captures the Windows desktop via **DXGI Desktop Duplication** (`--capture dxgi`, default), **Windows Graphics Capture** (`--capture wgc`, Win10 1903+/Win11 free-threaded, zero yellow border on Win11, automatic DXGI fallback on Secure Desktop), or opt-in **NVIDIA Framebuffer Capture** (`--capture nvfbc`, dynamic `NvFBC64.dll` loader for Quadro/RTX Workstation/GRID/vGPU with automatic DXGI fallback), supporting **Single-Page 2 MiB Hardware H.264/HEVC** via **direct native NVIDIA NVENC (`nvEncodeAPI64.dll`)** and **direct native AMD AMF (`amfrt64.dll`)** (direct BGRA texture input with zero `ID3D11VideoProcessor` pass, `ULTRA_LOW_LATENCY`, tight VBV, and Cyclic Intra-Refresh, plus automatic D3D11 VideoProcessor + Media Foundation HW MFT fallback for Intel QSV/older drivers), or **Raw NV12 / BGRA**, with immediate `ReleaseFrame()` + paced capture (zero 3D game jitter), independent hardware cursor plane (`COLOR`, `MONOCHROME`, `MASKED_COLOR`), adaptive `GetCursorPos()` thread (250 Hz desktop / 60 Hz hidden in-game), `PerMonitorV2` DPI manifest, and early-boot `LocalSystem` service (capturing Logon, Lock, `Ctrl+Alt+Del`, and UAC).
- **Host (`host/` → `bmv-host`):** Maps QEMU's shared guest RAM backing (`memfd` or `hugetlbfs`) strictly **`PROT_READ`**, discovers scattered chunks automatically (Pass 1: 2 MiB `< 1 ms`; Pass 2: 4 KiB `~40 ms`), decodes H.264/HEVC via **FFmpeg VA-API / NVDEC** (with low-latency CPU fallback) using in-order ring draining and **zero-copy VA-API → EGLImage DMA-BUF import** (`vaExportSurfaceHandle` → `eglCreateImageKHR` → `glEGLImageTargetTexture2DOES` on both Wayland & X11, `< 1%` host CPU), auto-heals 4 KiB page migrations without black flashes, and renders via SDL3 + OpenGL 3.3 Core (double-buffered PBO async uploads for raw/fallback paths, 1-frame-in-flight `GLsync` fence, single-pass hardware cursor XOR compositing, and an atmospheric dark-blue idle starfield with a `"Waiting for guest..."` HUD).

---

## Build Instructions

### 1. Linux Host Viewer (`bmv-host`) & Unit Tests
```bash
cmake -S . -B build-host-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-host-release
ctest --test-dir build-host-release --output-on-failure
```

With AddressSanitizer + UndefinedBehaviorSanitizer:
```bash
cmake -S . -B build-host -G Ninja -DBMV_ENABLE_SANITIZERS=ON
cmake --build build-host
ctest --test-dir build-host --output-on-failure
```

### 2. Windows Guest Producer (`bmv-guest.exe`) — Cross-Compile from Linux
Produces a compact, stripped, standalone `.exe` with zero MinGW runtime DLL dependencies and zero Winsock/network imports:
```bash
cmake -S . -B build-guest -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DBMV_BUILD_HOST=OFF -DBMV_BUILD_GUEST=ON -DBMV_BUILD_TESTS=OFF
cmake --build build-guest
# Output: build-guest/guest/bmv-guest.exe
```

---

## Quick Setup

### 1. Libvirt / QEMU Shared Guest RAM
No `ivshmem`, SPICE, or 1 GiB static hugepages are required. Add shared `memfd` backing to your libvirt domain XML:
```xml
<memoryBacking>
  <source type="memfd"/>
  <access mode="shared"/>
</memoryBacking>
```
*(Or with raw QEMU: `-object memory-backend-memfd,id=mem,size=16G,share=on -machine memory-backend=mem`, or `memory-backend-file` in `/dev/shm` / `/dev/hugepages` with `share=on`.)*

### 2. Windows Guest (`bmv-guest.exe`)

#### Recommended: Install as an Early-Boot `LocalSystem` Service (Captures Logon, Lock, `Ctrl+Alt+Del`, and UAC)
Copy `bmv-guest.exe` to a protected folder (e.g., `C:\Program Files\BarelyMetalView\bmv-guest.exe`) and run once from an **Administrator PowerShell**:
```powershell
# Recommended (single 2 MiB page HW encode — NVIDIA NVENC / AMD AMF / Intel QSV):
& "C:\Program Files\BarelyMetalView\bmv-guest.exe" --install-service --format hevc --bitrate 25 --gop 30
# Or raw uncompressed NV12:
& "C:\Program Files\BarelyMetalView\bmv-guest.exe" --install-service --format nv12
```
- Starts automatically at early Windows boot (`SERVICE_AUTO_START`) as `LocalSystem` (`BMVDisplaySvc`) and spawns a `SYSTEM` capture worker inside the active console session (`WTSGetActiveConsoleSessionId()`).
- Uses `OpenInputDesktop()` + `SetThreadDesktop()` to capture **User Selection / Logon**, **Lock Screen**, **`Ctrl+Alt+Del`**, and **UAC Secure Desktop** seamlessly while reusing the same `MemRing` (so **2 MiB `MEM_LARGE_PAGES`** stays pinned across desktop switches!).
- Automatically respawns across user logoff / Fast User Switching (`SERVICE_CONTROL_SESSIONCHANGE`).
- To stop and remove the service:
  ```powershell
  & "C:\Program Files\BarelyMetalView\bmv-guest.exe" --uninstall-service
  ```

#### Interactive Mode (Manual Testing)
No special privileges are required (`--pages auto` tries 2 MiB `MEM_LARGE_PAGES` if available, falling back to fragmentation-proof 4 KiB pages):
```powershell
.\bmv-guest.exe --format hevc
# Options:
#   --capture dxgi|wgc|nvfbc      Capture backend (default: dxgi; wgc/nvfbc auto-fallback to dxgi)
#   --format nv12|bgra|h264|hevc  Pixel/codec format (default: nv12)
#   --encoder auto|nvenc|amf|mf   HW encoder backend for h264/hevc (default: auto = native NVENC/AMF)
#   --preset p1..p7               Native NVENC/AMF quality preset (default: p3; p1=fastest, p7=highest)
#   --no-intra-refresh            Disable Cyclic Intra-Refresh (CIR) on native NVENC/AMF
#   --bitrate <mbps>              HW encode bitrate in Mbps for h264/hevc (default: 25)
#   --gop <frames>                HW encode IDR/CIR interval in frames (default: 30)
#   --max-fps <hz>                Cap capture FPS (default: 0 = display refresh rate)
#   --pages auto|2m|4k            Backing page size (default: auto)
#   --adapter <idx>               DXGI adapter index (default: 0)
#   --output <idx>                DXGI output index (default: 0)
#   --slots <2..4>                Ring buffer slots (default: 4)
#   --no-cursor                   Disable separate hardware cursor plane
#   --install-service             Install & start LocalSystem auto-start service
#   --uninstall-service           Stop & remove the Windows service
#   --service-name <name>         Custom service name (default: BMVDisplaySvc)
```

### 3. Linux Host Viewer (`bmv-host`)
```bash
./build-host-release/host/bmv-host --vm win11 --pin-core 0
# Options:
#   --vm <name>          Attach to libvirt domain's shared QEMU RAM backing
#   --pid <qemu-pid>     Attach to QEMU process's shared memfd/hugetlbfs FD
#   --file <path>        Map explicit QEMU memory-backend-file path (PROT_READ)
#   --fullscreen         Start in fullscreen (F11 / Alt+Enter toggles)
#   --borderless         Desktop-sized borderless window (Shift+F11; avoids X11 flip-queue lag)
#   --vsync              Enable GL swap interval 1 (default: 0)
#   --sw-decode          Force low-latency CPU decode for H.264/HEVC (default: VA-API / NVDEC)
#   --no-dmabuf          Disable VA-API -> EGLImage zero-copy DMA-BUF interop (use PBO upload)
#   --pin-core <cpu>     Pin host viewer thread to a housekeeping CPU core
```
Hotkeys (when `evdev` is ungrabbed): **`F11`** or **`Alt+Enter`** toggles fullscreen; **`Shift+F11`** toggles a desktop-sized borderless window; **`Ctrl+Q`** quits.
