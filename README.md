# Watchpoint

Fast, native task manager for Linux, modelled on the Windows Task Manager.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/screenshot-dark.png">
  <source media="(prefers-color-scheme: light)" srcset="assets/screenshot-light.png">
  <img src="assets/screenshot-light.png" alt="Watchpoint's Apps tab, with the usage of each running app" width="900">
</picture>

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

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/performance-dark.png">
  <source media="(prefers-color-scheme: light)" srcset="assets/performance-light.png">
  <img src="assets/performance-light.png" alt="Watchpoint's Performance tab, with the CPU history graph" width="960">
</picture>

## Install

On Arch Linux, RHEL 10, Debian 13 and Ubuntu 26.04, Watchpoint comes from a package repository and updates with the
rest of the system.

### 1. Add the repository

You only need to do this once. [My other apps](https://almeidx.dev/projects) come from the same repository.

```sh
# Arch
curl -fsSL https://pkgs.almeidx.dev/key.asc | sudo pacman-key --add -
sudo pacman-key --lsign-key E24E5216F8F7623055A806469D332CA71800DFB8
grep -q '^\[almeidx\]' /etc/pacman.conf ||
  printf '\n[almeidx]\nServer = https://pkgs.almeidx.dev/arch/$arch\n' | sudo tee -a /etc/pacman.conf
```

```sh
# RHEL 10, AlmaLinux 10, Rocky Linux 10
sudo tee /etc/yum.repos.d/almeidx.repo << 'EOF'
[almeidx]
name=almeidx
baseurl=https://pkgs.almeidx.dev/rpm/$basearch
gpgcheck=1
repo_gpgcheck=1
gpgkey=https://pkgs.almeidx.dev/key.asc
EOF
```

```sh
# Debian 13, Ubuntu 26.04
sudo install -d /etc/apt/keyrings
sudo curl -fsSL https://pkgs.almeidx.dev/key.asc -o /etc/apt/keyrings/almeidx.asc
echo "deb [signed-by=/etc/apt/keyrings/almeidx.asc] https://pkgs.almeidx.dev/apt stable main" |
  sudo tee /etc/apt/sources.list.d/almeidx.list
```

### 2. Install Watchpoint

```sh
# Arch
sudo pacman -Syu watchpoint
```

```sh
# RHEL 10, AlmaLinux 10, Rocky Linux 10
sudo dnf install watchpoint
```

```sh
# Debian 13, Ubuntu 26.04
sudo apt update && sudo apt install watchpoint
```

Arch is the main target. The RPM is built on AlmaLinux 10 and the Debian package on Debian 13; they install on newer
releases and get less testing.

## Build from source

Requires Qt 6, CMake, Ninja and a C++23 compiler.

```sh
# Arch
cd packaging && makepkg -sif

# RHEL 10, with the CRB repository enabled
sudo dnf install rpm-build 'dnf-command(builddep)'
sudo dnf builddep packaging/watchpoint.spec
rpmbuild -bb --build-in-place --define "_topdir $PWD/rpmbuild" packaging/watchpoint.spec
sudo dnf install ./rpmbuild/RPMS/*/watchpoint-[0-9]*.rpm

# Debian 13, Ubuntu 26.04
sudo apt install cmake ninja-build g++ file dpkg-dev qt6-base-dev
cmake -S . -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
(cd build && cpack -G DEB)
sudo apt install ./build/watchpoint_*.deb
```

## License

[Apache License 2.0](LICENSE)
