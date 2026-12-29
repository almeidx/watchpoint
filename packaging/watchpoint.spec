Name:           watchpoint
# Version, Release and the changelog are updated by .github/scripts/bump-version.sh when a release is prepared.
Version:        1.0.5
Release:        1%{?dist}
Summary:        Fast, native task manager for Linux
License:        Apache-2.0
URL:            https://github.com/almeidx/watchpoint
Source:         %{url}/archive/v%{version_no_tilde}/%{name}-%{version_no_tilde}.tar.gz

BuildRequires:  cmake
BuildRequires:  gcc-c++
BuildRequires:  cmake(Qt6Widgets)
BuildRequires:  cmake(Qt6DBus)
BuildRequires:  desktop-file-utils
# Owns the hicolor directories the icons install into.
Requires:       hicolor-icon-theme
# pkexec, to end processes owned by other users; authentication to start and stop services
Recommends:     polkit

%description
Watchpoint shows the apps and processes on the system with their CPU, memory,
disk and GPU usage, modelled on the Windows Task Manager.

%prep
%autosetup -n %{name}-%{version_no_tilde}

%build
%cmake
%cmake_build

%install
%cmake_install

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/%{name}.desktop

%files
%license LICENSE
%doc README.md
%{_bindir}/%{name}
%dir %{_libexecdir}/%{name}
# Reads the disk and GPU counters of processes the unprivileged GUI cannot inspect.
%caps(cap_sys_ptrace,cap_dac_read_search=ep) %{_libexecdir}/%{name}/%{name}-helper
%{_datadir}/applications/%{name}.desktop
%{_datadir}/icons/hicolor/*/apps/%{name}.png
%{_datadir}/icons/hicolor/*/apps/%{name}.svg

%changelog
* Tue Dec 29 2026 almeidx - 1.0.5-1
- Update to 1.0.5

* Tue Dec 29 2026 almeidx - 1.0.4-1
- Update to 1.0.4

* Mon Dec 28 2026 almeidx - 1.0.3-1
- Update to 1.0.3

* Fri Dec 18 2026 almeidx - 1.0.2-1
- Update to 1.0.2

* Sat Dec 12 2026 almeidx - 1.0.1-1
- Update to 1.0.1

* Mon Dec 07 2026 almeidx - 1.0.0-1
- Update to 1.0.0

* Mon Nov 23 2026 almeidx - 0.1.1~alpha.5-1
- Update to 0.1.1-alpha.5

* Tue Nov 17 2026 almeidx - 0.1.1~alpha.4-1
- Update to 0.1.1-alpha.4

* Mon Nov 16 2026 almeidx - 0.1.1~alpha.3-1
- Update to 0.1.1-alpha.3

* Wed Nov 04 2026 almeidx - 0.1.1~alpha.2-1
- Update to 0.1.1-alpha.2

* Sat Oct 10 2026 almeidx - 0.1.1~alpha.1-1
- Update to 0.1.1-alpha.1

* Thu Oct 08 2026 almeidx - 0.1.0-1
- Initial package
