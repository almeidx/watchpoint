# Watchpoint

A fast, native task manager for Linux, modelled on the Windows Task Manager: apps and processes with their CPU, memory, disk and GPU usage. C++23 and Qt 6 Widgets.

## Install (Arch-based distributions)

```sh
cd packaging && makepkg -si
```

## Build

Requires Qt 6, CMake, Ninja and a C++23 compiler.

```sh
cmake -S . -B build -G Ninja
cmake --build build
./build/watchpoint
```

Disk and GPU usage of processes you don't own is read by `watchpoint-helper`, which the package installs with the `cap_sys_ptrace` and `cap_dac_read_search` capabilities. Without them, the Disk column stays empty for those processes.

## License

[Apache License 2.0](LICENSE)
