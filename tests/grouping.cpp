// Which application or service each process is listed under. Every test describes a machine: its
// desktop entries, installed programs and process tree, as recorded from a real one. The Collector
// samples it from a directory laid out like /proc, so all of the matching runs as it does in the
// application.
//
// Run: cmake -S . -B build -G Ninja -DWATCHPOINT_TESTS=ON && cmake --build build --target grouping-test && ctest --test-dir build

#include "collector.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

// Expected in place of a name: a group of its own, named after its first process.
constexpr std::string_view kUnidentified = "(unidentified)";

struct Process {
    pid_t pid;
    pid_t parent; // kManager: started by systemd, or detached
    std::string unit;
    std::string exe; // empty: unreadable, as for a process that is not dumpable
    std::string arguments;
    std::string expected;
    std::string comm; // default: the file name of `exe`
    wp::Section section = wp::Section::Apps;
    uid_t uid = ::getuid();
};

constexpr pid_t kManager = 800;

// "$R" in paths, commands and desktop entries stands for the root of the machine.
class Machine {
public:
    explicit Machine(std::string test) : test_(std::move(test))
    {
        std::string pattern = (fs::temp_directory_path() / "watchpoint-test-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) {
            std::perror("mkdtemp");
            std::exit(2);
        }
        root_ = pattern;
        ::setenv("HOME", expand("$R/home").c_str(), 1);
        ::setenv("XDG_DATA_HOME", expand("$R/home/.local/share").c_str(), 1);
        ::setenv("XDG_CONFIG_HOME", expand("$R/home/.config").c_str(), 1);
        ::setenv("XDG_DATA_DIRS", expand("$R/usr/share").c_str(), 1);
        ::setenv("XDG_CONFIG_DIRS", expand("$R/etc/xdg").c_str(), 1);
        ::setenv("XDG_RUNTIME_DIR", expand("$R/run").c_str(), 1);
        ::setenv("PATH", expand("$R/usr/local/bin:$R/usr/bin").c_str(), 1);
        ::setenv("LC_ALL", "C", 1);
        ::setenv("XDG_CURRENT_DESKTOP", "KDE", 1);
        fs::create_directories(root_ / "proc");
        process(
            {.pid = kManager, .parent = 1, .unit = "init.scope", .exe = "/usr/lib/systemd/systemd", .section = wp::Section::Background});
    }
    ~Machine()
    {
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }
    Machine(const Machine &) = delete;
    Machine &operator=(const Machine &) = delete;

    void desktopEntry(const std::string &id, const std::string &keys) { desktopFile("$R/usr/share/applications/" + id, keys); }
    void userDesktopEntry(const std::string &id, const std::string &keys) { desktopFile("$R/home/.local/share/applications/" + id, keys); }
    void autostartEntry(const std::string &id, const std::string &keys) { desktopFile("$R/home/.config/autostart/" + id, keys); }

    void file(const std::string &path, const std::string &content = {})
    {
        const fs::path target = expand(path);
        fs::create_directories(target.parent_path());
        std::ofstream(target) << expand(content);
    }
    void link(const std::string &path, const std::string &to)
    {
        const fs::path target = expand(path);
        fs::create_directories(target.parent_path());
        fs::create_symlink(expand(to), target);
    }

    // `unit` is in the user's app.slice, or a whole cgroup path when it starts with '/'.
    void process(Process p)
    {
        const fs::path dir = root_ / "proc" / std::to_string(p.pid);
        fs::create_directories(dir);
        const std::string uid = std::to_string(p.uid);
        const std::string manager = "/user.slice/user-" + uid + ".slice/user@" + uid + ".service/";
        const std::string cgroup = p.unit.starts_with('/') ? p.unit : manager + (p.unit == "init.scope" ? "" : "app.slice/") + p.unit;
        const std::string exe = expand(p.exe);
        if (p.comm.empty())
            p.comm = exe.substr(exe.rfind('/') + 1);

        std::string arguments = exe.empty() ? p.comm : exe;
        if (!p.arguments.empty())
            arguments += ' ' + expand(p.arguments);
        for (char &c : arguments)
            c = c == ' ' ? '\0' : c;
        std::ofstream(dir / "cmdline") << arguments << '\0';
        std::ofstream(dir / "cgroup") << "0::" << cgroup << '\n';
        std::ofstream(dir / "status") << "Name:\t" << p.comm << "\nUid:\t" << uid << '\t' << uid << '\t' << uid << '\t' << uid << '\n';
        // pid (comm) state ppid pgrp session tty tpgid flags, 4 faults, 4 times, priority nice threads itrealvalue starttime vsize rss
        std::ofstream(dir / "stat") << p.pid << " (" << p.comm.substr(0, 15) << ") S " << p.parent << " 0 0 0 0 0 0 0 0 0 0 0 0 0 20 0 1 0 "
                                    << ++started_ << " 0 0\n";
        if (!exe.empty())
            fs::create_symlink(exe, dir / "exe");
        processes_.push_back(std::move(p));
    }

    // Prints what differs from the expected groups; whether nothing did.
    bool check() const
    {
        wp::Collector collector((root_ / "proc").c_str());
        wp::Snapshot snapshot;
        collector.collect(snapshot, {.gpu = false}, true);

        std::map<uint32_t, wp::GroupInfo> groups;
        for (const wp::GroupInfo &group : snapshot.groups)
            groups[group.id] = group;
        std::map<std::string, std::set<uint32_t>> rows; // by expected name
        bool ok = true;
        const auto fail = [&](const std::string &message) {
            if (std::exchange(ok, false))
                std::println("FAIL {}", test_);
            std::println("     {}", message);
        };
        for (const Process &expected : processes_) {
            const wp::ProcessSample *sample = nullptr;
            for (const wp::ProcessSample &candidate : snapshot.processes)
                sample = candidate.pid == expected.pid ? &candidate : sample;
            const std::string process = std::to_string(expected.pid) + ' ' + expected.comm;
            if (!sample) {
                fail(process + ": not listed");
                continue;
            }
            if (sample->section != expected.section)
                fail(process + ": in section " + std::to_string(static_cast<int>(sample->section)));
            if (expected.expected.empty())
                continue;
            const std::string name = groups[sample->group].name.empty() ? std::string(kUnidentified) : groups[sample->group].name;
            if (name != expected.expected)
                fail(process + ": under \"" + name + "\" instead of \"" + expected.expected + '"');
            else if (name != kUnidentified)
                rows[name].insert(sample->group);
        }
        for (const auto &[name, ids] : rows) {
            if (ids.size() > 1)
                fail('"' + name + "\" is listed " + std::to_string(ids.size()) + " times");
        }
        return ok;
    }

private:
    std::string expand(std::string text) const
    {
        for (size_t at = 0; (at = text.find("$R", at)) != std::string::npos;)
            text.replace(at, 2, root_.string());
        return text;
    }
    void desktopFile(const std::string &path, const std::string &keys)
    {
        file(path + ".desktop", "[Desktop Entry]\nType=Application\n" + keys + '\n');
    }

    std::string test_;
    fs::path root_;
    std::vector<Process> processes_;
    int started_ = 0; // each process starts after the previous one
};

// A launcher that starts applications inside its own unit, itself started by the desktop.
constexpr const char *kLauncherUnit = "app-vicinae@autostart.service";

void addLauncher(Machine &m)
{
    m.desktopEntry("vicinae", "Name=Vicinae\nExec=vicinae toggle");
    m.process({.pid = 900, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/vicinae", .expected = "Vicinae"});
}

void unitNamedAfterDesktopFile(Machine &m)
{
    m.desktopEntry("org.kde.kate", "Name=Kate\nExec=kate %U");
    m.desktopEntry("cachy-update-tray", "Name=Cachy-Update\nExec=cachy-update --tray");
    m.process({.pid = 1000, .parent = kManager, .unit = "app-org.kde.kate@1f.service", .exe = "$R/usr/bin/kate", .expected = "Kate"});
    m.process({.pid = 1001, .parent = 1000, .unit = "app-org.kde.kate@1f.service", .exe = "$R/usr/bin/clangd", .expected = "Kate"});
    m.process({.pid = 1002, .parent = kManager, .unit = "app-gnome-org.kde.kate-1002.scope", .exe = "$R/usr/bin/kate", .expected = "Kate"});
    m.process({.pid = 1003,
               .parent = kManager,
               .unit = "app-cachy\\x2dupdate\\x2dtray@autostart.service",
               .exe = "$R/usr/bin/bash",
               .expected = "Cachy-Update"});
}

void unitNamedAfterProgram(Machine &m)
{
    m.desktopEntry("org.kde.dolphin", "Name=Dolphin\nExec=dolphin %u");
    m.process({.pid = 1000, .parent = kManager, .unit = "app-dolphin@2c.service", .exe = "$R/usr/bin/dolphin", .expected = "Dolphin"});
}

void unitExtendingDesktopFileId(Machine &m)
{
    m.userDesktopEntry("so.stencil.tern", "Name=Tern\nExec=\"$R/home/.local/bin/tern\"\nStartupWMClass=so.stencil.tern");
    m.userDesktopEntry("so.stencil.tern.url", "Name=Tern\nExec=\"$R/home/.local/bin/tern\" --open-url %u\nNoDisplay=true");
    const std::string tern = "$R/home/.local/bin/tern";
    const std::string daemon = "app-so.stencil.tern.daemon-1000.scope";
    m.process({.pid = 1000, .parent = kManager, .unit = daemon, .exe = tern, .arguments = "daemon", .expected = "Tern"});
    m.process({.pid = 1001, .parent = 1000, .unit = daemon, .exe = "$R/usr/bin/fish", .expected = "Tern"});
    m.process({.pid = 1002, .parent = 1001, .unit = daemon, .exe = "$R/usr/bin/vim", .expected = "Tern"});
    m.process({.pid = 1003, .parent = kManager, .unit = "app-so.stencil.tern.url@8c.service", .exe = tern, .expected = "Tern"});
}

// The scope is named after the window class; the helpers stay in the launcher's unit.
void electronInScopeNamedAfterWindowClass(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("obsidian", "Name=Obsidian\nExec=$R/usr/bin/obsidian %U\nStartupWMClass=md.obsidian.Obsidian");
    const std::string electron = "$R/usr/lib/electron43/electron";
    m.process({.pid = 1000,
               .parent = kManager,
               .unit = "app-md.obsidian.Obsidian.slice/app-md.obsidian.Obsidian-1000.scope",
               .exe = electron,
               .arguments = "$R/usr/lib/obsidian/app.asar",
               .expected = "Obsidian"});
    m.process({.pid = 1001, .parent = 1000, .unit = kLauncherUnit, .exe = electron, .arguments = "--type=zygote", .expected = "Obsidian"});
    m.process(
        {.pid = 1002, .parent = 1001, .unit = kLauncherUnit, .exe = electron, .arguments = "--type=gpu-process", .expected = "Obsidian"});
}

// Chromium's default scope name says nothing about the application, and the process is not dumpable.
void electronInDefaultScope(Machine &m)
{
    m.desktopEntry("bitwarden", "Name=Bitwarden\nExec=bitwarden-desktop %u\nStartupWMClass=Bitwarden");
    m.desktopEntry("io.podman_desktop.PodmanDesktop", "Name=Podman Desktop\nExec=podman-desktop %U\nStartupWMClass=podman-desktop");
    const std::string unit = "app-bitwarden@autostart.service";
    m.process({.pid = 1000,
               .parent = kManager,
               .unit = "app-org.chromium.Chromium.slice/app-org.chromium.Chromium-1000.scope",
               .exe = "",
               .arguments = "$R/usr/lib/bitwarden/app.asar",
               .expected = "Bitwarden",
               .comm = "electron"});
    m.process(
        {.pid = 1001, .parent = 1000, .unit = unit, .exe = "", .arguments = "--type=zygote", .expected = "Bitwarden", .comm = "electron"});
    m.process(
        {.pid = 1002, .parent = 1001, .unit = unit, .exe = "", .arguments = "--type=zygote", .expected = "Bitwarden", .comm = "electron"});
    m.process({.pid = 1100,
               .parent = kManager,
               .unit = "app-org.chromium.Chromium-1100.scope",
               .exe = "$R/usr/lib/electron44/electron",
               .arguments = "$R/usr/lib/podman-desktop/resources/app.asar",
               .expected = "Podman Desktop"});
}

// The desktop entry runs a link to a wrapper, next to a program of another name.
void browserInDefaultScope(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("helium", "Name=Helium Browser\nExec=helium-browser %U");
    m.userDesktopEntry("helium-app", "Name=Some web app\nExec=$R/opt/helium-browser-bin/helium-wrapper --app-id=x");
    m.file("$R/opt/helium-browser-bin/helium-wrapper");
    m.link("$R/usr/bin/helium-browser", "$R/opt/helium-browser-bin/helium-wrapper");
    const std::string scope = "app-org.chromium.Chromium-1000.scope";
    const std::string helium = "$R/opt/helium-browser-bin/helium";
    m.process({.pid = 1000, .parent = kManager, .unit = scope, .exe = helium, .expected = "Helium Browser"});
    m.process({.pid = 1001, .parent = 1000, .unit = scope, .exe = "$R/usr/bin/cat", .expected = "Helium Browser"});
    m.process({.pid = 1002, .parent = 1000, .unit = scope, .exe = helium, .arguments = "--type=zygote", .expected = "Helium Browser"});
    m.process({.pid = 1003,
               .parent = kManager,
               .unit = kLauncherUnit,
               .exe = "$R/opt/helium-browser-bin/helium_crashpad_handler",
               .expected = "Helium Browser"});
}

// The program has the name the desktop entry runs, but that is a wrapper elsewhere.
void wrappedBrowserInDefaultScope(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("brave-browser", "Name=Brave\nExec=brave %U\nStartupWMClass=brave-browser");
    m.file("$R/usr/bin/brave");
    const std::string brave = "$R/opt/brave-bin/brave";
    m.process({.pid = 1000, .parent = kManager, .unit = "app-org.chromium.Chromium-1000.scope", .exe = brave, .expected = "Brave"});
    m.process({.pid = 1001, .parent = 1000, .unit = kLauncherUnit, .exe = brave, .arguments = "--type=zygote", .expected = "Brave"});
}

// Two entries of one application declare the scope's name as their window class.
void sharedWindowClass(Machine &m)
{
    m.desktopEntry("vscodium", "Name=VSCodium\nExec=$R/usr/bin/codium %F\nStartupWMClass=codium");
    m.desktopEntry("vscodium-wayland",
                   "Name=VSCodium - Wayland\nExec=$R/usr/bin/codium --ozone-platform=wayland %F\nStartupWMClass=codium");
    m.process(
        {.pid = 1000, .parent = kManager, .unit = "app-codium-1000.scope", .exe = "$R/usr/share/vscodium/codium", .expected = "VSCodium"});
}

// The shared runtime is given a script of an application that is not packed in an archive.
void unpackedElectronApplication(Machine &m)
{
    m.desktopEntry("cursor", "Name=Cursor\nExec=$R/usr/share/cursor/cursor %F\nStartupWMClass=Cursor");
    m.file("$R/usr/share/cursor/cursor");
    const std::string electron = "$R/usr/lib/electron40/electron";
    const std::string scope = "app-org.chromium.Chromium-1000.scope";
    m.process({.pid = 1000,
               .parent = kManager,
               .unit = scope,
               .exe = electron,
               .arguments = "$R/usr/share/cursor/resources/app/cursor.mjs",
               .expected = "Cursor"});
    m.process({.pid = 1001, .parent = 1000, .unit = scope, .exe = electron, .arguments = "--type=utility", .expected = "Cursor"});
}

// The application moved itself into a scope; its helpers and crash handler are still where it started.
void helpersLeftInLauncherUnit(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("com.anthropic.Claude", "Name=Claude\nExec=claude-desktop %U");
    const std::string claude = "$R/usr/lib/claude-desktop/claude-desktop";
    m.process({.pid = 1000, .parent = kManager, .unit = "app-com.anthropic.Claude-1000.scope", .exe = claude, .expected = "Claude"});
    m.process({.pid = 1001, .parent = 1000, .unit = kLauncherUnit, .exe = claude, .arguments = "--type=zygote", .expected = "Claude"});
    m.process({.pid = 1002,
               .parent = kManager,
               .unit = kLauncherUnit,
               .exe = "$R/usr/lib/claude-desktop/chrome_crashpad_handler",
               .expected = "Claude"});
}

void applicationInLauncherUnit(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("watchpoint", "Name=Watchpoint\nExec=watchpoint");
    m.process({.pid = 901, .parent = 900, .unit = kLauncherUnit, .exe = "$R/usr/lib/vicinae/node", .expected = "Vicinae"});
    m.process({.pid = 1000, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/watchpoint", .expected = "Watchpoint"});
    m.process(
        {.pid = 1001, .parent = 1000, .unit = kLauncherUnit, .exe = "$R/usr/lib/watchpoint/watchpoint-helper", .expected = "Watchpoint"});
    m.process({.pid = 1100, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/unknown", .expected = "Vicinae"});
}

// Started by a launcher: the process is named after the interpreter, or its name is cut off.
void scriptsInLauncherUnit(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("calibre-gui", "Name=Calibre\nExec=calibre --detach %U");
    m.desktopEntry("steam", "Name=Steam\nExec=$R/usr/bin/steam %U");
    m.desktopEntry("org.remmina.Remmina", "Name=Remmina\nExec=remmina-file-wrapper %U");
    m.desktopEntry("java", "Name=Java Policy\nExec=java -version");
    m.desktopEntry("script", "Name=Some script\nExec=python3 $R/opt/script.py");
    const std::string python = "$R/usr/bin/python3.14";
    const std::string bash = "$R/usr/bin/bash";
    m.process({.pid = 1000,
               .parent = kManager,
               .unit = kLauncherUnit,
               .exe = python,
               .arguments = "$R/usr/bin/calibre --detach",
               .expected = "Calibre",
               .comm = "python3"});
    m.process({.pid = 1100,
               .parent = kManager,
               .unit = kLauncherUnit,
               .exe = bash,
               .arguments = "$R/home/.local/share/Steam/steam.sh",
               .expected = "Steam"});
    m.process({.pid = 1101, .parent = 1100, .unit = kLauncherUnit, .exe = "$R/home/.local/share/Steam/steam", .expected = "Steam"});
    m.process({.pid = 1200,
               .parent = kManager,
               .unit = kLauncherUnit,
               .exe = bash,
               .arguments = "$R/usr/bin/remmina-file-wrapper",
               .expected = "Remmina",
               .comm = "remmina-file-wr"});
    m.process({.pid = 1300, .parent = kManager, .unit = kLauncherUnit, .exe = python, .arguments = "-m calibre", .expected = "Vicinae"});
    m.process({.pid = 1400, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/lib/jvm/bin/java", .expected = "Vicinae"});
    m.process(
        {.pid = 1500, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/less", .arguments = "calibre", .expected = "Vicinae"});
}

// One program with several names, and several programs with one name.
void sharedProgramsInLauncherUnit(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("vim", "Name=Vim\nExec=vim %F");
    m.desktopEntry("gvim", "Name=GVim\nExec=gvim -f %F");
    m.process({.pid = 1000, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/vim", .expected = "GVim", .comm = "gvim"});
    for (const std::string version : {"11", "27"}) {
        const std::string console = "$R/usr/lib/jvm/java-" + version + "/bin/jconsole";
        m.desktopEntry("jconsole-java" + version, "Name=Java " + version + " Console\nExec=" + console);
        m.file(console);
        m.process({.pid = std::stoi(version),
                   .parent = kManager,
                   .unit = kLauncherUnit,
                   .exe = console,
                   .expected = "Java " + version + " Console"});
    }
}

void entriesForOtherDesktops(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("kdesystemsettings", "Name=KDE System Settings\nExec=systemsettings\nNotShowIn=KDE;");
    m.desktopEntry("systemsettings", "Name=System Settings\nExec=systemsettings\nOnlyShowIn=KDE;");
    m.desktopEntry("org.gnome.Settings", "Name=Settings\nExec=settings\nOnlyShowIn=GNOME;Unity;");
    m.process({.pid = 1000, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/systemsettings", .expected = "System Settings"});
    m.process({.pid = 1100, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/settings", .expected = "Vicinae"});
}

void kioWorkers(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("org.kde.dolphin", "Name=Dolphin\nExec=dolphin %u");
    const auto worker = [&](pid_t pid, const std::string &socket, const std::string &expected) {
        m.process({.pid = pid,
                   .parent = kManager,
                   .unit = kLauncherUnit,
                   .exe = "$R/usr/lib/kf6/kioworker",
                   .arguments = "$R/usr/lib/qt6/plugins/kf6/kio/thumbnail.so thumbnail local:/run/user/1000/" + socket,
                   .expected = expected});
    };
    worker(1000, "dolphinWhVcmm.3.kioworker.socket", "Dolphin");
    worker(1001, "unknownWhVcmm.1.kioworker.socket", "Vicinae");
    worker(1002, "x.1.kioworker.socket", "Vicinae");
}

// A hidden copy under another id, and the user's own copy of one of them with an added option.
void duplicateDesktopEntries(Machine &m)
{
    m.desktopEntry("google-chrome", "Name=Google Chrome\nName[pt]=Google Chrome PT\nExec=$R/usr/bin/google-chrome-stable %U");
    m.desktopEntry("com.google.Chrome", "Name=Google Chrome\nExec=$R/usr/bin/google-chrome-stable %U\nNoDisplay=true");
    m.userDesktopEntry("google-chrome", "Name=Google Chrome\nExec=$R/usr/bin/google-chrome-stable --enable-features=x %U");
    const std::string chrome = "$R/opt/google/chrome/chrome";
    m.process({.pid = 1000, .parent = kManager, .unit = "app-com.google.Chrome-1000.scope", .exe = chrome, .expected = "Google Chrome"});
    m.process({.pid = 1001,
               .parent = kManager,
               .unit = "app-google\\x2dchrome@3a.service",
               .exe = "$R/opt/google/chrome/chrome_crashpad_handler",
               .expected = "Google Chrome"});
}

void flatpakScopes(Machine &m)
{
    m.desktopEntry("org.first.Player", "Name=Player\nExec=flatpak run org.first.Player");
    m.desktopEntry("org.second.Player", "Name=Other Player\nExec=flatpak run org.second.Player");
    m.process({.pid = 1000,
               .parent = kManager,
               .unit = "app-flatpak-org.first.Player-1000.scope",
               .exe = "/usr/bin/bwrap",
               .expected = "Player"});
    m.process({.pid = 1001,
               .parent = kManager,
               .unit = "app-flatpak-org.second.Player-1001.scope",
               .exe = "/usr/bin/bwrap",
               .expected = "Other Player"});
}

// Each tab has a scope of its own; what runs in it belongs to the terminal, installed or not.
void terminalTabs(Machine &m)
{
    m.desktopEntry("com.mitchellh.ghostty", "Name=Ghostty\nExec=$R/usr/bin/ghostty --gtk-single-instance=true");
    m.desktopEntry("vim", "Name=Vim\nExec=vim %F\nTerminal=true");
    const std::string tab = "app-ghostty-surface-transient-1001.scope";
    m.process({.pid = 1000,
               .parent = kManager,
               .unit = "app-com.mitchellh.ghostty@4b.service",
               .exe = "$R/usr/bin/ghostty",
               .expected = "Ghostty"});
    m.process({.pid = 1001, .parent = 1000, .unit = tab, .exe = "$R/usr/bin/fish", .expected = "Ghostty"});
    m.process({.pid = 1002, .parent = 1001, .unit = tab, .exe = "$R/usr/bin/vim", .expected = "Ghostty"});
}

void desktopServices(Machine &m)
{
    m.desktopEntry("org.kde.plasmashell", "Name=Plasma\nExec=plasmashell");
    m.desktopEntry("org.kde.kwrite", "Name=KWrite\nExec=kwrite %U");
    const std::string unit = "plasma-plasmashell.service";
    m.process({.pid = 1000, .parent = kManager, .unit = unit, .exe = "$R/usr/bin/plasmashell", .section = wp::Section::Background});
    m.process({.pid = 1001, .parent = kManager, .unit = unit, .exe = "$R/usr/bin/kwrite", .expected = "KWrite"}); // started by the first
    m.process({.pid = 1100,
               .parent = 1,
               .unit = "/system.slice/sshd.service",
               .exe = "$R/usr/bin/sshd",
               .section = wp::Section::System,
               .uid = ::getuid() + 1});
}

// Nothing tells these apart from each other or from their neighbours: never guess a name.
void unidentifiable(Machine &m)
{
    addLauncher(m);
    m.desktopEntry("first", "Name=First\nExec=$R/opt/suite/first\nStartupWMClass=suite");
    m.desktopEntry("second", "Name=Second\nExec=$R/opt/suite/second --option\nStartupWMClass=Suite");
    m.file("$R/opt/suite/first");
    m.file("$R/opt/suite/second");
    m.process({.pid = 1000,
               .parent = kManager,
               .unit = "app-org.chromium.Chromium-1000.scope",
               .exe = "$R/usr/lib/electron44/electron",
               .arguments = "$R/usr/lib/unknown/app.asar",
               .expected = std::string(kUnidentified)});
    m.process({.pid = 1100,
               .parent = kManager,
               .unit = "app-org.chromium.Chromium-1100.scope",
               .exe = "$R/opt/suite/helper",
               .expected = std::string(kUnidentified)});
    m.process(
        {.pid = 1200, .parent = kManager, .unit = "app-suite-1200.scope", .exe = "$R/usr/bin/x", .expected = std::string(kUnidentified)});
    m.process({.pid = 1300, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/opt/suite/helper", .expected = "Vicinae"});
    m.process({.pid = 1400, .parent = kManager, .unit = kLauncherUnit, .exe = "$R/usr/bin/first-helper", .expected = "Vicinae"});
}

void steamGame(Machine &m)
{
    m.desktopEntry("steam", "Name=Steam\nExec=$R/usr/bin/steam %U");
    m.file("$R/home/.local/share/Steam/steamapps/appmanifest_620.acf",
           "\"AppState\"\n{\n\t\"appid\"\t\t\"620\"\n\t\"name\"\t\t\"Portal 2\"\n}\n");
    const std::string unit = "app-steam@5d.service";
    const std::string steam = "$R/home/.local/share/Steam/ubuntu12_32/";
    m.process({.pid = 1000, .parent = kManager, .unit = unit, .exe = steam + "steam", .expected = "Steam"});
    m.process({.pid = 1001,
               .parent = 1000,
               .unit = unit,
               .exe = steam + "reaper",
               .arguments = "SteamLaunch AppId=620 -- portal2",
               .expected = "Portal 2"});
    m.process({.pid = 1002, .parent = 1001, .unit = unit, .exe = "$R/home/portal2_linux", .expected = "Portal 2"});
}

struct Test {
    const char *name;
    void (*describe)(Machine &);
};

constexpr Test kTests[] = {
    {"unit named after the desktop file", unitNamedAfterDesktopFile},
    {"unit named after the program", unitNamedAfterProgram},
    {"unit extending the desktop file's id", unitExtendingDesktopFileId},
    {"Electron in a scope named after its window class", electronInScopeNamedAfterWindowClass},
    {"Electron in Chromium's default scope", electronInDefaultScope},
    {"browser in Chromium's default scope", browserInDefaultScope},
    {"wrapped browser in Chromium's default scope", wrappedBrowserInDefaultScope},
    {"window class shared by two entries", sharedWindowClass},
    {"unpacked Electron application", unpackedElectronApplication},
    {"helpers left in the launcher's unit", helpersLeftInLauncherUnit},
    {"application in the launcher's unit", applicationInLauncherUnit},
    {"scripts in the launcher's unit", scriptsInLauncherUnit},
    {"shared programs in the launcher's unit", sharedProgramsInLauncherUnit},
    {"desktop entries for other desktops", entriesForOtherDesktops},
    {"KIO workers", kioWorkers},
    {"duplicate desktop entries", duplicateDesktopEntries},
    {"Flatpak scopes", flatpakScopes},
    {"terminal tabs", terminalTabs},
    {"desktop and system services", desktopServices},
    {"unidentifiable processes", unidentifiable},
    {"Steam game", steamGame},
};

} // namespace

int main()
try {
    size_t failed = 0;
    for (const Test &test : kTests) {
        Machine machine(test.name);
        test.describe(machine);
        failed += machine.check() ? 0 : 1;
    }
    std::println("{} of {} tests passed", std::size(kTests) - failed, std::size(kTests));
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
} catch (const std::exception &e) {
    std::fputs(e.what(), stderr);
    return 2;
}
