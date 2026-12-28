# OnePlus 9 Pro (lemonadep / SM8350 / Adreno 660) — M3 + M4 Hardware GPU Acceleration

Verified on real OnePlus 9 Pro hardware (`v32`, iOS 16.7.16):
- **M3 (Adreno 660 21/21 Steps Online)**:
  - Stock OnePlus 9 Pro firmware (`a660_gmu.bin`, `a660_sqe.fw`, `a660_zap.mdt/.b02`) authenticated by TrustZone at `pil_gpu_region@8b51a000`.
  - GMU HFI v2 up, GX 3D core at 676 MHz, SMMU Context 0 & 1 zero faults, `HKGPU` IOService online.
- **M4 (Mesa 25.0.7 `FD660` + `libhackios-gl.dylib`)**:
  - `sweet_amfi.c` registered as `"AMFI"` with `0x5a`/`0x60` dyld policy allow-all.
  - `kern_exec.c` injects `DYLD_INSERT_LIBRARIES=/hackios/lib/libhackios-gl.dylib` + `GALLIUM_DRIVER=freedreno` into `backboardd` when `gpu=1`.
  - `SweetSurface.cpp`: converts `b3a8`/`w30r` to single-plane `BGRA`, returns `kIOReturnUnsupported` for `sel 6/7`, and supports `IOSurfaceAddress` wrapped client memory (app icons).
  - `SweetFramebuffer.cpp`: decoupled async `presentThread`, `MiniIOSurfaceDrawn` GPU fence sync, dynamic VSync, live FPS HUD.
  - Boot-args: `gpu=1 gpu_recover=1 gpu_exact=0 glblit=0 glwait=0 adreno_delay=1 sweetfb_hz=60`.
