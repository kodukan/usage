# usage

A tiny, single-file CLI tool that prints GPU and system statistics in an endless loop, similar to `nvidia-smi`, with a few extras.

Target output (one summary line every two seconds):

```text
GPU 9% 11 W 50 C | VRAM 563 MiB (4%) | CPU 12% | RAM 4574 MiB (14%) | steamwebhelper.exe 375 MiB (1%)
```

- **GPU:** utilization, power draw in watts, and temperature. NVIDIA GPUs via NVML, which is loaded dynamically at runtime, and AMD GPUs on Linux via the kernel driver's sysfs interface. No GPU SDK is needed to build or run. When no supported GPU is found, the GPU fields show `N/A`.
- **VRAM:** used video memory in MiB, with the percentage of total.
- **CPU:** total processor utilization in percent.
- **RAM:** used system memory in MiB, with the percentage of total.
- **Process:** the process currently using the most RAM (working set), with its share of total physical RAM.

## Status

Scaffold in progress, built incrementally:

- The monitor loop runs: one line every 2 seconds; stop it with Ctrl+C (or Ctrl+Break).
- System stats are implemented for Windows, Linux, and macOS: CPU %, RAM usage, and the top RAM-using process.
- NVIDIA GPU and VRAM stats are implemented through NVML, which is loaded dynamically at runtime (Windows and Linux). macOS has no NVIDIA driver support, so the GPU fields are `N/A` there.
- AMD GPU stats are implemented on Linux through the kernel driver's sysfs interface (`gpu_busy_percent`, VRAM, hwmon temperature and power). AMD on Windows and Intel GPU support are not implemented yet.
- Running `usage` with any argument prints the help text (a stopgap until real flags are designed).

## Platforms

Windows, Linux, and macOS. Builds with clang on all three.

## Build

Requirements:

- clang with the lld linker.

```text
clang usage.c -o usage.exe @compile_flags.txt    (Windows)
clang usage.c -o usage @compile_flags.txt        (Linux, macOS)
```

## Files

- `usage.c`: the entire tool.
- `compile_flags.txt`: clang flags (the default base from the project notes).
- `deps/nvml.h`: vendored NVIDIA Management Library header, used to call the dynamically loaded NVML library.

## Future plans

- AMD GPU support on Windows.
- Intel GPU support.

## License

See [LICENSE](LICENSE).
