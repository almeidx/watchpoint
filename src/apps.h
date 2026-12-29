#pragma once

// Maps processes to the groups shown in the UI: desktop applications (systemd app-*.scope/.service
// units of the user's session, resolved through .desktop entries), Steam games, services and
// kernel threads. Runs on the sampler thread; all file lookups are cached.

#include "snapshot.h"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wp {

class AppRegistry {
public:
    AppRegistry();

    struct Placement {
        uint32_t group = 0;
        Section section = Section::System;
        // An application unit not named after an installed application (e.g. one named after its
        // program, or a terminal's per-tab scope): the process joins its parent's application when
        // there is one, before any application matched from the unit name.
        bool tentativeApp = false;
        // The unit of the user's service manager (systemd --user) itself: the parent of every
        // process that detached from the service that started it.
        bool userManager = false;
        size_t unit = 0; // identifies the systemd unit; 0: none
    };

    Placement place(std::string_view cgroupPath, uid_t uid);
    uint32_t kernelGroup();
    uint32_t steamGame(uint32_t appId);

    bool isApp(uint32_t group) const;
    // An application unit whose name matches no installed application.
    bool isUnidentifiedApp(uint32_t group) const;
    // Groups formed by a process tree (Steam games): children in the same cgroup inherit them.
    bool inheritedByChildren(uint32_t group) const;

    // The displayable installed application whose program is the file `exe`, or is named like the
    // process (`name`: a program with several names goes by the one it was started as), like `exe`,
    // or like `argument`, its first, when `exe` is an interpreter running that script; else the one
    // installed in the directory of `exe` or named like it, for an application's detached helpers
    // (Chromium's crash handler, installed next to the program). 0: none, or several applications
    // share that program.
    uint32_t launchedApp(std::string_view exe, std::string_view name, std::string_view argument);

    // The installed application whose desktop-file id or program is named like the directory of
    // `path`, what a shared Electron runtime was started with: "/usr/lib/app/app.asar",
    // "/usr/lib/app/resources/app.asar" or "/usr/lib/app/resources/app/main.js". 0: none.
    uint32_t electronApp(std::string_view path);

    // The application a KIO worker (KDE's file access) works for, by the socket it was given:
    // "<program><6 random characters>.<number>.kioworker.socket". 0: none.
    uint32_t kioWorkerApp(std::string_view socket);

    // Appends the groups created since the previous call.
    void takeNew(std::vector<GroupInfo> &out);

private:
    struct DesktopEntry {
        std::string name;
        std::string icon;
        // Untranslated name, program and arguments other than options: the same in every entry of
        // one application. Empty without a name or a program.
        std::string identity;
    };
    struct Group {
        GroupInfo info;
        bool processTree = false;
    };
    struct UnitGroup {
        uint32_t group = 0;
        bool tentative = false; // not a registered application, see Placement::tentativeApp
    };
    // The displayable applications (Type=Application, not NoDisplay or Hidden, nor for other
    // desktops only), by the names a process started from them goes by.
    struct AppIndex {
        struct Program {
            std::string id;
            std::string command;    // Exec without field codes (byFile: nor program), arguments separated by '\0'
            uint32_t arguments = 0; // in Exec, besides field codes: the plainest entry wins
            bool ambiguous = false; // another entry is as plain but runs another command: attributed to neither
        };
        using Programs = std::unordered_map<std::string, Program>;
        Programs byProgram;                                         // "app" -> org.example.App
        Programs byFile;                                            // "/opt/app/start" -> org.example.App
        std::unordered_map<std::string, std::string> byDirectory;   // "/opt/app" -> "/opt/app/start"; "": ambiguous
        std::unordered_map<std::string, std::string> bySuffix;      // "app" -> org.example.App; "": ambiguous
        std::unordered_map<std::string, std::string> byWindowClass; // lowercase StartupWMClass -> id; "": ambiguous
        std::vector<int64_t> mtimes;                                // of appDirs_ when built
    };

    uint32_t intern(std::string key, GroupInfo info, bool processTree = false);
    UnitGroup appGroup(std::string_view unit);
    // One group for all entries with the same identity: an application may install a duplicate
    // under another id, and have processes in units named after either. The user's copy of one of
    // them may add options.
    uint32_t applicationGroup(const std::string &id, const DesktopEntry &entry);
    // The group of the displayable application running `program`; 0: none, or several.
    uint32_t programGroup(const AppIndex::Programs &programs, std::string_view program);
    // The group of the only application installed in `directory`; 0: none, or several.
    uint32_t directoryGroup(const AppIndex &index, std::string_view directory);
    const DesktopEntry *desktopEntry(const std::string &id);
    // Whether an OnlyShowIn or NotShowIn list has the running desktop.
    bool namesCurrentDesktop(std::string_view list) const;
    // The installed reverse-DNS desktop-file id ending in ".<name>", e.g. "org.example.App".
    std::string desktopIdWithSuffix(std::string_view name);
    // The installed application that goes by `appId` without having a desktop file of that name: the
    // one declaring it as its StartupWMClass (Electron names an app's scope after its window's
    // application id), else the one whose id it extends ("org.example.App.daemon"). Empty: none.
    std::string desktopIdOfAppId(std::string_view appId);
    // Built on first use, rebuilt when an applications directory changed (apps installed or removed).
    const AppIndex &appIndex();
    std::optional<DesktopEntry> parseDesktopEntry(std::string_view text) const;
    std::string unitDescription(std::string_view unit, bool userManager);
    std::string steamGameName(uint32_t appId);
    // Reads a small file into the scratch buffer; the view stays valid until the next call.
    std::string_view readText(const std::string &path);

    uid_t uid_;
    std::string home_;
    std::vector<std::string> appDirs_;
    std::vector<std::string> autostartDirs_;
    std::vector<std::string> userUnitDirs_;
    std::vector<std::string> systemUnitDirs_;
    std::vector<std::string> nameKeys_; // "Name[de_DE]", "Name[de]": most specific first
    std::vector<std::string> desktops_; // of XDG_CURRENT_DESKTOP

    std::unordered_map<std::string, uint32_t> byKey_;
    std::vector<Group> groups_; // index: id - 1
    size_t delivered_ = 0;
    std::unordered_map<std::string, UnitGroup> appUnits_; // unit name -> group
    std::unordered_map<std::string, std::optional<DesktopEntry>> desktopEntries_;
    std::optional<AppIndex> appIndex_;
    std::optional<std::vector<std::string>> steamLibraries_;
    std::vector<char> scratch_;
};

} // namespace wp
