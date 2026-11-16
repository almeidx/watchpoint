# Watchpoint

Fast, native task manager for Linux, modelled on the Windows Task Manager.

## Features

- **Apps** tab: processes grouped by app, split into apps, background and system processes.
- **Processes** tab: every process with PID, status, user and command line.
- **Performance** tab: history graphs and details for the CPU, memory, each disk, network adapter and GPU.
- **Services** tab: systemd system services with PID, description and status; start, stop and restart them.
- **CPU, memory, disk and GPU usage** per app and process, with totals in the column headers.
- **End task, kill, suspend and resume**, with an admin prompt for processes you don't own.
- **Search** by name, PID or command line.
- **Open file location** of a process.
- Adjustable update speed, selectable columns and optional kernel threads.

## Install

[Releases](https://github.com/almeidx/watchpoint/releases) have packages for Arch Linux and Fedora:

```sh
sudo pacman -U watchpoint-*-x86_64.pkg.tar.zst # Arch
sudo dnf install ./watchpoint-*.x86_64.rpm     # Fedora
```

## Build from source

Requires Qt 6, CMake, Ninja and a C++23 compiler.

```sh
# Arch
cd packaging && makepkg -sif

# Fedora
sudo dnf install rpm-build
sudo dnf builddep packaging/watchpoint.spec
rpmbuild -bb --build-in-place --define "_topdir $PWD/rpmbuild" packaging/watchpoint.spec
sudo dnf install ./rpmbuild/RPMS/*/watchpoint-[0-9]*.rpm
```

## License

[Apache License 2.0](LICENSE)
