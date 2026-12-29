# Changelog

All notable changes to this project will be documented in this file.

## [1.0.5] - 2026-12-29

- fix: identify more applications, and test how processes are grouped (#18)

## [1.0.4] - 2026-12-29

- fix: identify applications by the directory they are installed in
- refactor: check the application directories once per program lookup
- fix: identify applications whose unit is not named after their desktop entry

## [1.0.3] - 2026-12-28

- fix: match duplicate desktop entries whose options or translations differ
- fix: group processes of duplicate desktop entries as one application
- docs: keep specific applications out of the grouping comments
- fix: group an app's helpers with it when another app launched it

## [1.0.2] - 2026-12-18

- build: package for RHEL and Debian instead of Fedora (#9)
- docs: add light and dark screenshots to the README

## [1.0.1] - 2026-12-12

- feat: show the version in an About dialog (#7)

## [1.0.0] - 2026-12-07

- docs: skip the package repository on a Fedora release without packages yet
- ci: remove the manual package repository publish
- feat: publish the packages to a signed package repository
- fix: count swapped-out memory per process and show compressed RAM
- fix: attribute apps whose desktop entries duplicate one command
- feat: add Performance tab with resource graphs
- refactor: untangle /proc access, sampling options and column definitions
- chore: add url to PKGBUILD
- feat: add Services tab to control systemd services
- chore: improve README
- fix(release): handle any changelog header length
- feat(release): add preminor and premajor bumps
- fix(release): refuse prerelease bumps that would downgrade
- fix(release): include prerelease changes in stable release notes
- fix: group apps launched by program name with their desktop entry
- chore: add clang-tidy, fix its findings and check it in CI
- style: format with clang-format and check it in CI
- refactor: share realPath and baseName in src/paths.h
- perf: bound the app unit cache without regrouping running apps
- perf: only visit groups with running processes on each refresh
- fix: rpm Source URL and source directory for pre-releases
- fix: don't let watchpoint-helper inherit the GUI's file descriptors
- fix: read /proc/stat and /proc/diskstats whole on large systems
- fix: show processes that take over a hidden kernel thread's pid
- fix: prevent layout shift when sorting columns in the header
- feat: add processes tab
- fix: stale source-build installs, hicolor dependency and release flow
- feat: add custom icon
- fix: attribute apps launched from a launcher running as an app unit
- feat: add ci/cd
- chore: add rpm packaging
- first commit

## [0.1.1-alpha.5] - 2026-11-23

- fix: count swapped-out memory per process and show compressed RAM

## [0.1.1-alpha.4] - 2026-11-17

- fix: attribute apps whose desktop entries duplicate one command

## [0.1.1-alpha.3] - 2026-11-16

- feat: add Performance tab with resource graphs
- refactor: untangle /proc access, sampling options and column definitions
- chore: add url to PKGBUILD

## [0.1.1-alpha.2] - 2026-11-04

- feat: add Services tab to control systemd services
- chore: improve README
- fix(release): handle any changelog header length
- feat(release): add preminor and premajor bumps
- fix(release): refuse prerelease bumps that would downgrade
- fix(release): include prerelease changes in stable release notes

## [0.1.1-alpha.1] - 2026-10-10

- fix: group apps launched by program name with their desktop entry
- chore: add clang-tidy, fix its findings and check it in CI
- style: format with clang-format and check it in CI
- refactor: share realPath and baseName in src/paths.h
- perf: bound the app unit cache without regrouping running apps
- perf: only visit groups with running processes on each refresh
- fix: rpm Source URL and source directory for pre-releases
- fix: don't let watchpoint-helper inherit the GUI's file descriptors
- fix: read /proc/stat and /proc/diskstats whole on large systems
- fix: show processes that take over a hidden kernel thread's pid
- fix: prevent layout shift when sorting columns in the header
- feat: add processes tab
- fix: stale source-build installs, hicolor dependency and release flow
- feat: add custom icon
- fix: attribute apps launched from a launcher running as an app unit
- feat: add ci/cd
- chore: add rpm packaging
- first commit

