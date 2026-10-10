# Watchpoint

A native task manager for Linux, modelled on the Windows Task Manager, focused on performance.

## Install

[Releases](https://github.com/almeidx/watchpoint/releases) have x86_64 packages for Arch Linux and Fedora:

```sh
sudo pacman -U watchpoint-*-x86_64.pkg.tar.zst # Arch
sudo dnf install ./watchpoint-*.x86_64.rpm     # Fedora
```

### From source: Arch

```sh
cd packaging && makepkg -sif
```

### From source: Fedora

```sh
sudo dnf install rpm-build
sudo dnf builddep packaging/watchpoint.spec
rpmbuild -bb --build-in-place --define "_topdir $PWD/rpmbuild" packaging/watchpoint.spec
sudo dnf install ./rpmbuild/RPMS/*/watchpoint-[0-9]*.rpm
```

If already installed previously, first delete `rpmbuild` and use `dnf reinstall` instead.

## Build

Requires Qt 6, CMake, Ninja and a C++23 compiler.

```sh
cmake -S . -B build -G Ninja
cmake --build build
./build/watchpoint
```

Disk and GPU usage of processes you don't own is read by `watchpoint-helper`, which the package installs with the
`cap_sys_ptrace` and `cap_dac_read_search` capabilities. Without them, the Disk column stays empty for those processes.

### Development

Code is formatted with clang-format and checked with clang-tidy.

```sh
clang-format --dry-run --Werror src/*.cpp src/*.h helper/main.cpp
cmake --build build --target watchpoint_autogen
run-clang-tidy -p build -quiet '/(src|helper)/[^/]*$'
```

## License

[Apache License 2.0](LICENSE)
