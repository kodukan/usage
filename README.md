# usage

A tiny CLI tool that prints one summary line of GPU and system statistics,
similar to `nvidia-smi`, but for NVIDIA, AMD, and Intel GPUs:

```text
GPU 9% 11 W 50 C | VRAM 563 MiB (4%) | CPU 12% | RAM 4574 MiB (14%)
```

By default the statistics print once, like plain `nvidia-smi`; `--loop`
repeats them until interrupted. It is meant for a quick glance at GPU load —
for example while local models are running — not for the per-process view of
a task manager. Each field degrades to `N/A` on its own when its data source
is unavailable, and the tool reports the first supported GPU it finds
(NVIDIA, then AMD, then Intel).

- **GPU:** utilization, power draw in watts, and temperature.
- **VRAM:** used video memory in MiB, with the percentage of total.
- **CPU:** total processor utilization in percent.
- **RAM:** used system memory in MiB, with the percentage of total.

## GPU support

| Vendor | Windows | Linux | macOS |
| ------ | ------- | ----- | ----- |
| NVIDIA | NVML | NVML | — |
| AMD | ADL, D3DKMT, PDH | amdgpu sysfs | — |
| Intel | — | i915 and xe | — |

- **NVIDIA:** all fields come from NVML, which is loaded dynamically at
  runtime (`nvml.dll` on Windows, `libnvidia-ml.so` on Linux); no NVIDIA SDK
  is needed to build or run. macOS has no NVIDIA driver support, so the GPU
  fields are `N/A` there.
- **AMD:** on Linux, all fields come from the amdgpu kernel driver's sysfs
  interface. On Windows, the sensors (utilization, temperature, power) come
  from the AMD Display Library, and the VRAM figures from the DirectX
  graphics kernel (total) and the Performance Data Helper (used). All
  libraries load dynamically at runtime.
- **Intel:** Linux only, for cards driven by i915 or by its successor xe
  (the default driver on Meteor Lake and newer). Temperature, power, and VRAM
  come from the driver's sysfs interface; utilization comes from the
  driver's performance monitoring unit (PMU). The PMU events are system-wide
  and need `CAP_PERFMON` under the default `kernel.perf_event_paranoid=2`, so
  an unprivileged run shows Intel utilization as `N/A`; run the tool with
  `sudo` to get it. The remaining gaps degrade to `N/A` as well: i915
  integrated GPUs share system memory and expose no VRAM nodes, xe exposes
  no VRAM nodes at all, and xe's energy-derived power and package
  temperature exist only on Battlemage and DG2.

## Platforms

Windows, Linux, and macOS. Builds with clang on all three. macOS has no GPU
data source, so its GPU fields are always `N/A` there.

## Build

Requirements:

- clang, plus the lld linker on Windows and Linux. Apple's toolchain has no
  lld, so the macOS build drops that flag.
- on Windows, `rc.exe` from the Windows SDK, to embed the application icon.

```text
rc /fo usage.res usage.rc    (Windows only — compile the icon resource first)
clang cli.c system.c sysfs.c gpu_nvml.c gpu_amd.c gpu_intel.c usage.c usage.res -o usage.exe @compile_flags.txt    (Windows)
clang cli.c system.c sysfs.c gpu_nvml.c gpu_amd.c gpu_intel.c usage.c -o usage @compile_flags.txt        (Linux)
clang cli.c system.c sysfs.c gpu_nvml.c gpu_amd.c gpu_intel.c usage.c -o usage -O2 -std=c99 -Wall -Wextra -ffreestanding -flto -Ideps    (macOS)
```

The `rc` step and the `usage.res` argument are Windows-only; the Linux and
macOS builds are unchanged. Omit them to build the Windows exe without the
embedded icon.

GitHub Actions builds and smoke-tests all three platforms on every push.

## Usage

```text
usage                   print the statistics once
usage -l                repeat every two seconds until interrupted
usage -l -i 5           repeat every five seconds until interrupted
usage --interval 10 -l  the same, with long-form options
usage -h, --help        show the help text
usage -v, --version     show the version
```

The interval is a whole number of seconds between 1 and 3600 (default: 2).

## Files

- `usage.c`: main entry point, GPU vendor dispatcher, output formatting, and the signal and sleep glue.
- `cli.c`, `cli.h`: command-line parsing, help text, and version.
- `system.c`, `system.h`: CPU and RAM statistics for Windows, Linux, and macOS.
- `sysfs.c`, `sysfs.h`: sysfs helpers shared by the Linux GPU collectors.
- `gpu.h`: the shared GPU result type and the vendor entry points.
- `gpu_nvml.c`: NVIDIA statistics through the dynamically loaded NVML library.
- `gpu_amd.c`: AMD statistics through the kernel driver's sysfs interface on Linux and through the AMD Display Library, D3DKMT, and PDH on Windows.
- `gpu_intel.c`: Intel statistics through the i915 and xe sysfs interfaces and PMUs on Linux.
- `compile_flags.txt`: the clang flags used for the build.
- `usage.rc`: Windows resource script; embeds the application icon into the executable.
- `icons/`: the application icon in every format — SVG source, Windows `.ico`, macOS `.icns`, and a Linux PNG set.
- `deps/nvml.h`: vendored NVIDIA Management Library header, used to call the dynamically loaded NVML library.
- `deps/adl.h`: minimal transcription of the AMD Display Library declarations, used to call the dynamically loaded ADL library on Windows.
- `deps/d3dkmt.h`, `deps/pdh.h`: transcriptions of the DirectX graphics kernel and Performance Data Helper declarations behind the AMD VRAM figures on Windows.
- `deps/perf_event.h`, `deps/xe_drm.h`: transcriptions of the Linux perf event and xe DRM query ABI declarations behind the Intel collectors.

## License

See [LICENSE](LICENSE).