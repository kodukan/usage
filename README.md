# usage

A tiny CLI tool that prints GPU and system statistics, similar to `nvidia-smi`. By default the statistics are printed once; `--loop` repeats them until interrupted.

Target output (one summary line):

```text
GPU 9% 11 W 50 C | VRAM 563 MiB (4%) | CPU 12% | RAM 4574 MiB (14%) | steamwebhelper.exe 375 MiB (1%)
```

- **GPU:** utilization, power draw in watts, and temperature. NVIDIA GPUs via NVML, AMD GPUs via the kernel driver's sysfs interface on Linux and via the AMD Display Library on Windows, Intel GPUs via sysfs on Linux. The vendor libraries are loaded dynamically at runtime; no GPU SDK is needed to build or run. When no supported GPU is found, the GPU fields show `N/A`.
- **VRAM:** used video memory in MiB, with the percentage of total.
- **CPU:** total processor utilization in percent.
- **RAM:** used system memory in MiB, with the percentage of total.
- **Process:** the process currently using the most RAM (working set), with its share of total physical RAM.

## Status

Scaffold in progress, built incrementally:

- With `--loop`, the monitor runs: one line per interval (2 seconds by default, `--interval` to change); stop it with Ctrl+C (or Ctrl+Break).
- System stats are implemented for Windows, Linux, and macOS: CPU %, RAM usage, and the top RAM-using process.
- NVIDIA GPU and VRAM stats are implemented through NVML, which is loaded dynamically at runtime (Windows and Linux). macOS has no NVIDIA driver support, so the GPU fields are `N/A` there.
- AMD GPU stats are implemented on Linux through the kernel driver's sysfs interface (`gpu_busy_percent`, VRAM, hwmon temperature and power).
- AMD GPU stats are implemented on Windows through the AMD Display Library (ADL), which is loaded dynamically at runtime from the display driver. ADL's PMLog sensor table carries no memory-usage sensor, so VRAM stays `N/A` on AMD Windows.
- Intel GPU stats (VRAM, hwmon temperature and power) are implemented on Linux for cards driven by `i915`, which covers integrated GPUs and Arc cards. Intel utilization stays `N/A`: mainline i915 offers no unprivileged utilization source — its per-engine sysfs nodes are scheduling knobs only, RC6 residency is debugfs-only, the drm-i915 PMU needs `CAP_PERFMON` for system-wide access, and the per-process fdinfo counters are owner-only.
- Command-line flags are implemented: `-l`/`--loop` repeats the output, `-i`/`--interval` sets the refresh seconds, plus `-h`/`--help` and `-v`/`--version`. Without `--loop` the statistics print once, like plain `nvidia-smi`.

## Platforms

Windows, Linux, and macOS. Builds with clang on all three.

## Build

Requirements:

- clang with the lld linker.

```text
clang cli.c system.c sysfs.c gpu_nvml.c gpu_amd.c gpu_intel.c usage.c -o usage.exe @compile_flags.txt    (Windows)
clang cli.c system.c sysfs.c gpu_nvml.c gpu_amd.c gpu_intel.c usage.c -o usage @compile_flags.txt        (Linux, macOS)
```

## Usage

```text
usage                   print the statistics once
usage -l                repeat every two seconds until interrupted
usage -l -i 5           repeat every five seconds until interrupted
usage --interval 10 -l  the same, with long-form options
usage -h, --help        show the help text
usage -v, --version     show the version
```

## Files

- `usage.c`: main entry point, GPU vendor dispatcher, output formatting, and the signal and sleep glue.
- `cli.c`, `cli.h`: command-line parsing, help text, and version.
- `system.c`, `system.h`: CPU, RAM, and top-process statistics for Windows, Linux, and macOS.
- `sysfs.c`, `sysfs.h`: sysfs helpers shared by the Linux GPU collectors.
- `gpu.h`: the shared GPU result type and the vendor entry points.
- `gpu_nvml.c`: NVIDIA statistics through the dynamically loaded NVML library.
- `gpu_amd.c`: AMD statistics through the kernel driver's sysfs interface on Linux and through the AMD Display Library on Windows.
- `gpu_intel.c`: Intel statistics through the i915 sysfs interface on Linux.
- `compile_flags.txt`: clang flags (the default base from the project notes).
- `deps/nvml.h`: vendored NVIDIA Management Library header, used to call the dynamically loaded NVML library.
- `deps/adl.h`: minimal transcription of the AMD Display Library declarations, used to call the dynamically loaded ADL library on Windows.

## Future plans

- AMD VRAM on Windows: ADL's PMLog table has no memory sensor, so it would come from DXGI (total) and PDH (used).
- Intel GPU utilization via the drm-i915 PMU (intel_gpu_top style), which would work when the tool runs with `CAP_PERFMON` and show `N/A` otherwise; mainline i915 has no unprivileged source for it.
- Intel GPU support for the newer `xe` kernel driver and on Windows.

## License

See [LICENSE](LICENSE).
