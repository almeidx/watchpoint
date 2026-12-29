#include "apps.h"

#include "paths.h"
#include "procfs.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <functional>
#include <unordered_set>
#include <utility>

namespace wp {
namespace {

constexpr auto npos = std::string_view::npos;

// Transient app units are named at random (a scope per terminal tab or launch), so their cache
// entries would accumulate for the life of the process.
constexpr size_t kMaxCachedUnits = 4096; // dropped all at once; any unit is re-derived on demand

std::string envOr(const char *name, std::string fallback)
{
    const char *value = std::getenv(name);
    return value && *value ? std::string(value) : std::move(fallback);
}

std::vector<std::string> splitList(std::string_view list)
{
    std::vector<std::string> out;
    while (!list.empty()) {
        const size_t colon = list.find(':');
        const std::string_view item(list.data(), colon == npos ? list.size() : colon);
        if (!item.empty())
            out.emplace_back(item);
        list.remove_prefix(colon == npos ? list.size() : colon + 1);
    }
    return out;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

// Calls f(key, value) for the "key=value" lines of one [group] of a desktop entry or unit file.
template<class F>
void forEachEntry(std::string_view text, std::string_view group, F &&f)
{
    bool inGroup = false;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view line = trim(text.substr(0, nl));
        text.remove_prefix(nl == npos ? text.size() : nl + 1);
        if (line.empty() || line.front() == '#' || line.front() == ';')
            continue;
        if (line.front() == '[') {
            inGroup = line.size() == group.size() + 2 && line.back() == ']' && line.substr(1, group.size()) == group;
            continue;
        }
        const size_t eq = line.find('=');
        if (inGroup && eq != npos)
            f(trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
}

// systemd unit-name escaping: "\x2d" stands for '-'.
std::string unescapeUnit(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned value;
        if (s[i] == '\\' && i + 3 < s.size() && s[i + 1] == 'x') {
            const auto [end, ec] = std::from_chars(s.data() + i + 2, s.data() + i + 4, value, 16);
            if (ec == std::errc{} && end == s.data() + i + 4) {
                out.push_back(static_cast<char>(value));
                i += 3;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

struct CgroupInfo {
    std::string_view unit;       // innermost .service/.scope
    bool userManager = false;    // below user@<uid>.service
    std::optional<uid_t> sliceUid;
};

CgroupInfo parseCgroup(std::string_view path)
{
    CgroupInfo info;
    while (!path.empty()) {
        const size_t slash = path.find('/');
        const std::string_view part = path.substr(0, slash);
        path.remove_prefix(slash == npos ? path.size() : slash + 1);
        if (part.starts_with("user-") && part.ends_with(".slice")) {
            uid_t uid;
            const auto [end, ec] = std::from_chars(part.data() + 5, part.data() + part.size() - 6, uid);
            if (ec == std::errc{} && end == part.data() + part.size() - 6)
                info.sliceUid = uid;
        } else if (part.starts_with("user@") && part.ends_with(".service")) {
            info.userManager = true;
        } else if (part.ends_with(".service") || part.ends_with(".scope")) {
            info.unit = part;
        }
    }
    return info;
}

struct AppUnitName {
    std::vector<std::string> ids; // desktop-file id candidates, most likely first
    std::string launcher;         // first dash-separated component, when there are several
};

// Parses the name of an XDG application unit:
//   app[-<launcher>]-<ApplicationID>[@<RANDOM>].service
//   app[-<launcher>]-<ApplicationID>-<RANDOM>.scope
// Dashes inside the id are escaped as \x2d, so plain dashes separate the components.
AppUnitName parseAppUnit(std::string_view unit)
{
    unit.remove_prefix(4); // "app-"
    if (unit.ends_with(".service")) {
        unit.remove_suffix(8);
        unit = unit.substr(0, unit.find('@'));
    } else if (unit.ends_with(".scope")) {
        unit.remove_suffix(6);
        if (const size_t dash = unit.rfind('-'); dash != npos)
            unit = unit.substr(0, dash);
    } else {
        return {};
    }
    std::vector<std::string_view> parts;
    for (std::string_view rest = unit; !rest.empty();) {
        const size_t dash = rest.find('-');
        parts.push_back(rest.substr(0, dash));
        rest.remove_prefix(dash == npos ? rest.size() : dash + 1);
    }
    if (parts.empty() || parts.front().empty())
        return {};
    const auto join = [&](size_t from) {
        std::string joined;
        for (size_t i = from; i < parts.size(); ++i) {
            if (i > from)
                joined += '-';
            joined += parts[i];
        }
        return unescapeUnit(joined);
    };
    if (parts.size() == 1)
        return {{unescapeUnit(parts[0])}, {}};
    return {{join(1), join(0)}, unescapeUnit(parts[0])};
}

std::string lowercase(std::string_view s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The arguments of a desktop-entry Exec value: the string escapes (\s \n \t \r \\) and the
// argument quoting ("...", with \" \` \$ \\ inside) of the Desktop Entry Specification.
std::vector<std::string> execArguments(std::string_view exec)
{
    std::vector<std::string> args;
    std::string current;
    bool quoted = false;
    bool started = false;
    for (size_t i = 0; i < exec.size(); ++i) {
        char c = exec[i];
        if (c == '\\' && i + 1 < exec.size()) {
            c = exec[++i];
            c = c == 's' ? ' ' : c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
        } else if (c == '"') {
            quoted = !quoted;
            started = true;
            continue;
        } else if (c == ' ' && !quoted) {
            if (started)
                args.push_back(std::exchange(current, {}));
            started = false;
            continue;
        }
        current.push_back(c);
        started = true;
    }
    if (started)
        args.push_back(std::move(current));
    return args;
}

std::string_view directoryOf(std::string_view path)
{
    return path.substr(0, std::min(path.rfind('/'), path.size()));
}

bool isFieldCode(std::string_view arg)
{
    return arg.size() == 2 && arg[0] == '%' && arg[1] != '%';
}

// Index of the program in the arguments of an Exec value, after any "env [NAME=value]...";
// args.size() when there is none.
size_t programIndex(const std::vector<std::string> &args)
{
    size_t i = 0;
    if (!args.empty() && paths::baseName(args.front()) == "env") {
        for (i = 1; i < args.size() && args[i].find('=') != std::string::npos; ++i) {}
    }
    return i;
}

// Programs that run a script named by their first argument, and others that run something else: a
// process named after one of them says nothing about which application it belongs to.
constexpr std::array<std::string_view, 9> kInterpreters = {"sh", "bash", "dash", "zsh", "fish", "python", "perl", "ruby", "node"};
constexpr std::array<std::string_view, 7> kIndirectPrograms = {
    "java", "electron", "flatpak", "xdg-open", "gio", "gtk-launch", "kioclient",
};

// Whether `program` is one of `programs`, with or without a version: "python3.14".
template<size_t N>
bool isOneOf(std::string_view program, const std::array<std::string_view, N> &programs)
{
    program = program.substr(0, program.find_last_not_of("0123456789.") + 1);
    return std::find(programs.begin(), programs.end(), program) != programs.end();
}

// Directories holding the programs of many applications, besides those in PATH.
constexpr std::array<std::string_view, 5> kSharedDirectories = {"/usr/bin", "/usr/sbin", "/usr/lib", "/usr/lib64", "/usr/libexec"};

struct PathDirectory {
    std::string path;
    procfs::Fd fd; // kept open while the index is built, as every program is looked up
};

std::vector<PathDirectory> openPath()
{
    std::vector<PathDirectory> out;
    for (std::string &dir : splitList(envOr("PATH", "/usr/local/bin:/usr/bin"))) {
        if (procfs::Fd fd(::open(dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)); fd)
            out.push_back({std::move(dir), std::move(fd)});
    }
    return out;
}

// The file behind `program`, a path or a name looked up in `path`, when it is installed in a
// directory of its application's own; empty otherwise.
std::string ownInstalledFile(const std::string &program, const std::vector<PathDirectory> &path)
{
    std::string file;
    if (program.starts_with('/')) {
        file = paths::realPath(program);
    } else {
        for (const PathDirectory &dir : path) {
            char target;
            if (::readlinkat(dir.fd.get(), program.c_str(), &target, 1) > 0)
                file = paths::realPath(dir.path + '/' + program);
            else if (errno == ENOENT)
                continue;
            break; // found, but in a shared directory unless it is a link
        }
    }
    const std::string_view directory = directoryOf(file);
    if (std::find(kSharedDirectories.begin(), kSharedDirectories.end(), directory) != kSharedDirectories.end()
        || std::any_of(path.begin(), path.end(), [&](const PathDirectory &dir) { return dir.path == directory; }))
        return {};
    return file;
}

int64_t modificationTime(const std::string &dir)
{
    struct stat st{};
    if (::stat(dir.c_str(), &st) != 0)
        return -1;
    return static_cast<int64_t>(st.st_mtim.tv_sec) * 1'000'000'000 + st.st_mtim.tv_nsec;
}

// Calls f(value) for each `"key" "value"` pair in Valve's KeyValues (VDF) text.
template<class F>
void forEachVdfValue(std::string_view text, std::string_view key, F &&f)
{
    std::string token;
    bool expectValue = false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{' || text[i] == '}') {
            expectValue = false;
            continue;
        }
        if (text[i] != '"')
            continue;
        token.clear();
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size())
                ++i;
            token.push_back(text[i]);
        }
        if (expectValue)
            f(token);
        expectValue = !expectValue && token == key;
    }
}

} // namespace

AppRegistry::AppRegistry() : uid_(::getuid()), home_(envOr("HOME", {})), scratch_(64 * 1024)
{
    const std::string dataHome = envOr("XDG_DATA_HOME", home_ + "/.local/share");
    const std::string configHome = envOr("XDG_CONFIG_HOME", home_ + "/.config");
    const std::string runtime = envOr("XDG_RUNTIME_DIR", "/run/user/" + std::to_string(uid_));

    appDirs_.push_back(dataHome + "/applications");
    for (const std::string &dir : splitList(envOr("XDG_DATA_DIRS", "/usr/local/share:/usr/share")))
        appDirs_.push_back(dir + "/applications");
    autostartDirs_.push_back(configHome + "/autostart");
    for (const std::string &dir : splitList(envOr("XDG_CONFIG_DIRS", "/etc/xdg")))
        autostartDirs_.push_back(dir + "/autostart");

    userUnitDirs_ = {configHome + "/systemd/user", "/etc/systemd/user",        runtime + "/systemd/transient", runtime + "/systemd/user",
                     "/run/systemd/user",          dataHome + "/systemd/user", "/usr/local/lib/systemd/user",  "/usr/lib/systemd/user"};
    systemUnitDirs_ = {"/etc/systemd/system", "/run/systemd/transient", "/run/systemd/system", "/usr/local/lib/systemd/system",
                       "/usr/lib/systemd/system"};

    desktops_ = splitList(envOr("XDG_CURRENT_DESKTOP", {}));

    std::string locale = envOr("LC_ALL", envOr("LC_MESSAGES", envOr("LANG", {})));
    locale = locale.substr(0, locale.find_first_of(".@"));
    if (!locale.empty() && locale != "C" && locale != "POSIX") {
        nameKeys_.push_back("Name[" + locale + ']');
        if (const size_t underscore = locale.find('_'); underscore != std::string::npos)
            nameKeys_.push_back("Name[" + locale.substr(0, underscore) + ']');
    }
}

AppRegistry::Placement AppRegistry::place(std::string_view cgroupPath, uid_t uid)
{
    const CgroupInfo cgroup = parseCgroup(cgroupPath);
    size_t unit = 0;
    if (!cgroup.unit.empty()) // by its path, as the system and each user's manager name their units independently
        unit = std::hash<std::string_view>{}({cgroupPath.data(), cgroup.unit.data() + cgroup.unit.size()});
    const bool ours = uid == uid_ && (!cgroup.sliceUid || *cgroup.sliceUid == uid_);
    if (ours && cgroup.userManager && cgroup.unit.starts_with("app-")) {
        if (const UnitGroup app = appGroup(cgroup.unit); app.group)
            return {app.group, Section::Apps, app.tentative, false, unit};
    }
    const Section section = ours ? Section::Background : Section::System;
    if (cgroup.unit.empty())
        return {0, section};
    const bool manager = ours && cgroup.userManager && cgroup.unit == "init.scope";

    std::string key = "s:";
    key += static_cast<char>('0' + static_cast<int>(section));
    key += cgroup.userManager ? "u:" : "s:";
    key += cgroup.unit;
    if (const auto it = byKey_.find(key); it != byKey_.end())
        return {it->second, section, false, manager, unit};
    GroupInfo info;
    info.kind = GroupKind::Service;
    info.section = section;
    info.name = unitDescription(cgroup.unit, cgroup.userManager);
    return {intern(std::move(key), std::move(info)), section, false, manager, unit};
}

uint32_t AppRegistry::kernelGroup()
{
    if (const auto it = byKey_.find("k"); it != byKey_.end())
        return it->second;
    GroupInfo info;
    info.kind = GroupKind::Kernel;
    info.section = Section::System;
    return intern("k", std::move(info));
}

uint32_t AppRegistry::steamGame(uint32_t appId)
{
    const std::string id = std::to_string(appId);
    std::string key = "steam:" + id;
    if (const auto it = byKey_.find(key); it != byKey_.end())
        return it->second;
    GroupInfo info;
    info.kind = GroupKind::App;
    info.section = Section::Apps;
    info.name = steamGameName(appId);
    if (info.name.empty())
        info.name = "Steam app " + id;
    info.icon = "steam_icon_" + id;
    info.iconFallback = "steam";
    return intern(std::move(key), std::move(info), true);
}

bool AppRegistry::isApp(uint32_t group) const
{
    return group != 0 && groups_[group - 1].info.kind == GroupKind::App;
}

bool AppRegistry::isUnidentifiedApp(uint32_t group) const
{
    return isApp(group) && groups_[group - 1].info.name.empty();
}

bool AppRegistry::inheritedByChildren(uint32_t group) const
{
    return group != 0 && groups_[group - 1].processTree;
}

void AppRegistry::takeNew(std::vector<GroupInfo> &out)
{
    for (; delivered_ < groups_.size(); ++delivered_)
        out.push_back(groups_[delivered_].info);
}

uint32_t AppRegistry::intern(std::string key, GroupInfo info, bool processTree)
{
    info.id = static_cast<uint32_t>(groups_.size() + 1);
    groups_.push_back({std::move(info), processTree});
    byKey_.emplace(std::move(key), groups_.back().info.id);
    return groups_.back().info.id;
}

AppRegistry::UnitGroup AppRegistry::appGroup(std::string_view unit)
{
    std::string unitName(unit);
    if (const auto it = appUnits_.find(unitName); it != appUnits_.end())
        return it->second;

    const AppUnitName name = parseAppUnit(unit);
    UnitGroup result;
    for (const std::string &id : name.ids) {
        if (const DesktopEntry *entry = desktopEntry(id)) {
            result.group = applicationGroup(id, *entry);
            break;
        }
    }
    for (size_t i = 0; result.group == 0 && i < name.ids.size(); ++i) {
        const std::string id = desktopIdOfAppId(name.ids[i]);
        if (const DesktopEntry *entry = id.empty() ? nullptr : desktopEntry(id))
            result.group = applicationGroup(id, *entry);
    }
    if (result.group == 0 && !name.ids.empty()) {
        // Not named after a registered application: e.g. a unit named after the program it runs (as
        // KIO does: "app-<program>@<uuid>.service"), a terminal's per-tab scope, or the scope a
        // Chromium-based app moves itself into. Its processes join their parent's
        // application when there is one (see Collector); otherwise the installed application whose
        // id ends in an undotted id candidate ("app" -> org.example.App; dotted candidates such as
        // Chromium's default "org.chromium.Chromium" are left to the parent); otherwise the launcher
        // named in the unit, if that is an installed application; otherwise a group of their own,
        // named after its first process.
        result.tentative = true;
        for (const std::string &id : name.ids) {
            if (id.contains('.'))
                continue;
            const std::string alias = desktopIdWithSuffix(id);
            if (const DesktopEntry *entry = alias.empty() ? nullptr : desktopEntry(alias)) {
                result.group = applicationGroup(alias, *entry);
                break;
            }
        }
        if (result.group == 0 && !name.launcher.empty()) {
            std::string id = name.launcher;
            const DesktopEntry *entry = desktopEntry(id);
            if (!entry) {
                id = desktopIdWithSuffix(name.launcher);
                entry = id.empty() ? nullptr : desktopEntry(id);
            }
            if (entry)
                result.group = applicationGroup(id, *entry);
        }
        if (result.group == 0) {
            // Looked up first: after an eviction from appUnits_, a unit still running must get
            // back the group its processes are in.
            std::string key = "a?:" + unitName;
            if (const auto it = byKey_.find(key); it != byKey_.end()) {
                result.group = it->second;
            } else {
                GroupInfo info;
                info.kind = GroupKind::App;
                info.section = Section::Apps;
                info.icon = name.ids.front();
                result.group = intern(std::move(key), std::move(info));
            }
        }
    }
    if (appUnits_.size() >= kMaxCachedUnits)
        appUnits_.clear();
    appUnits_.emplace(std::move(unitName), result);
    return result;
}

uint32_t AppRegistry::applicationGroup(const std::string &id, const DesktopEntry &entry)
{
    std::string key = "a:" + (entry.identity.empty() ? id : entry.identity);
    if (const auto it = byKey_.find(key); it != byKey_.end())
        return it->second;
    GroupInfo info;
    info.kind = GroupKind::App;
    info.section = Section::Apps;
    info.name = entry.name;
    info.icon = entry.icon;
    return intern(std::move(key), std::move(info));
}

std::string AppRegistry::desktopIdWithSuffix(std::string_view name)
{
    const AppIndex &index = appIndex();
    const auto it = index.bySuffix.find(lowercase(name));
    return it != index.bySuffix.end() ? it->second : std::string();
}

std::string AppRegistry::desktopIdOfAppId(std::string_view appId)
{
    const AppIndex &index = appIndex();
    if (const auto it = index.byWindowClass.find(lowercase(appId)); it != index.byWindowClass.end() && !it->second.empty())
        return it->second;
    for (size_t dot = appId.rfind('.'); dot != npos; dot = appId.rfind('.')) {
        appId = appId.substr(0, dot);
        std::string id(appId);
        if (appId.contains('.') && desktopEntry(id))
            return id;
    }
    return {};
}

uint32_t AppRegistry::launchedApp(std::string_view exe, std::string_view name, std::string_view argument)
{
    const AppIndex &index = appIndex();
    if (const uint32_t group = programGroup(index.byFile, exe))
        return group;
    const std::string_view script = isOneOf(paths::baseName(exe), kInterpreters) ? paths::baseName(argument) : std::string_view();
    for (const std::string_view program : {name, paths::baseName(exe), script, script.substr(0, script.rfind('.'))}) {
        if (const uint32_t group = programGroup(index.byProgram, program))
            return group;
    }
    const std::string_view directory = directoryOf(exe);
    if (const uint32_t group = directoryGroup(index, directory))
        return group;
    return programGroup(index.byProgram, paths::baseName(directory));
}

uint32_t AppRegistry::directoryGroup(const AppIndex &index, std::string_view directory)
{
    const auto it = index.byDirectory.find(std::string(directory));
    return it != index.byDirectory.end() ? programGroup(index.byFile, it->second) : 0;
}

uint32_t AppRegistry::electronApp(std::string_view path)
{
    const size_t resources = path.find("/resources/app");
    const std::string name(paths::baseName(resources != npos ? path.substr(0, resources) : directoryOf(path)));
    if (const DesktopEntry *entry = desktopEntry(name))
        return applicationGroup(name, *entry);
    return programGroup(appIndex().byProgram, name);
}

uint32_t AppRegistry::kioWorkerApp(std::string_view socket)
{
    constexpr size_t kRandom = 6;
    std::string_view name = paths::baseName(socket);
    name = name.substr(0, name.find('.'));
    return name.size() > kRandom ? programGroup(appIndex().byProgram, name.substr(0, name.size() - kRandom)) : 0;
}

uint32_t AppRegistry::programGroup(const AppIndex::Programs &programs, std::string_view program)
{
    if (program.empty())
        return 0;
    const auto it = programs.find(std::string(program));
    if (it == programs.end() || it->second.ambiguous)
        return 0;
    const DesktopEntry *entry = desktopEntry(it->second.id);
    return entry ? applicationGroup(it->second.id, *entry) : 0;
}

const AppRegistry::AppIndex &AppRegistry::appIndex()
{
    std::vector<int64_t> mtimes;
    mtimes.reserve(appDirs_.size());
    for (const std::string &dir : appDirs_)
        mtimes.push_back(modificationTime(dir));
    if (appIndex_ && appIndex_->mtimes == mtimes)
        return *appIndex_;

    AppIndex &index = appIndex_.emplace();
    index.mtimes = std::move(mtimes);
    std::erase_if(desktopEntries_, [](const auto &entry) { return !entry.second; }); // may be installed now
    const std::vector<PathDirectory> path = openPath();
    const auto add = [](AppIndex::Programs &programs, std::string program, const std::string &id, std::string command, uint32_t arguments) {
        const auto [it, inserted] = programs.try_emplace(std::move(program));
        AppIndex::Program &entry = it->second;
        if (inserted || arguments < entry.arguments) {
            entry = {id, std::move(command), arguments, false};
        } else if (arguments == entry.arguments && entry.id != id) {
            // Entries running the same command are duplicates of one application (e.g. one
            // installed by the app and one by the user): the smallest id, as readdir order varies.
            if (command != entry.command)
                entry.ambiguous = true;
            else if (id < entry.id)
                entry.id = id;
        }
    };
    std::unordered_set<std::string> seen; // an id is defined by the first directory that has it
    for (const std::string &dir : appDirs_) {
        DIR *listing = ::opendir(dir.c_str());
        if (!listing)
            continue;
        while (const dirent *file = ::readdir(listing)) {
            const std::string_view fileName = file->d_name;
            if (!fileName.ends_with(".desktop"))
                continue;
            std::string id(fileName.substr(0, fileName.size() - 8));
            if (!seen.insert(id).second)
                continue;
            bool application = false;
            bool hidden = false;
            std::string windowClass;
            std::vector<std::string> args;
            forEachEntry(readText(dir + '/' + std::string(fileName)), "Desktop Entry", [&](std::string_view key, std::string_view value) {
                if (key == "Type")
                    application = value == "Application";
                else if (key == "NoDisplay" || key == "Hidden")
                    hidden = hidden || value == "true";
                else if (key == "OnlyShowIn")
                    hidden = hidden || (!desktops_.empty() && !namesCurrentDesktop(value));
                else if (key == "NotShowIn")
                    hidden = hidden || namesCurrentDesktop(value);
                else if (key == "StartupWMClass")
                    windowClass = lowercase(value);
                else if (key == "Exec")
                    args = execArguments(value);
            });
            if (!application || hidden)
                continue;

            if (!windowClass.empty()) {
                const auto [it, inserted] = index.byWindowClass.try_emplace(std::move(windowClass), id);
                if (!inserted)
                    it->second.clear(); // several applications declare it
            }

            if (const size_t dot = id.rfind('.'); dot != std::string::npos && dot + 1 < id.size()) {
                const auto [it, inserted] = index.bySuffix.try_emplace(lowercase(std::string_view(id).substr(dot + 1)), id);
                if (!inserted && it->second != id)
                    it->second.clear(); // several applications end in it
            }

            const size_t first = programIndex(args);
            if (first == args.size())
                continue;
            const std::string_view program = paths::baseName(args[first]);
            if (program.empty() || isOneOf(program, kInterpreters) || isOneOf(program, kIndirectPrograms))
                continue;
            uint32_t arguments = 0;
            std::string options;
            for (size_t i = first + 1; i < args.size(); ++i) {
                if (!isFieldCode(args[i])) {
                    ++arguments;
                    options += '\0';
                    options += args[i];
                }
            }
            if (std::string file = ownInstalledFile(args[first], path); !file.empty()) {
                const auto [it, inserted] = index.byDirectory.try_emplace(std::string(directoryOf(file)), file);
                if (!inserted && it->second != file)
                    it->second.clear(); // several programs are installed in it
                add(index.byFile, std::move(file), id, options, arguments);
            }
            add(index.byProgram, std::string(program), id, args[first] + options, arguments);
        }
        ::closedir(listing);
    }
    return index;
}

bool AppRegistry::namesCurrentDesktop(std::string_view list) const
{
    while (!list.empty()) {
        const size_t end = list.find(';');
        if (std::find(desktops_.begin(), desktops_.end(), list.substr(0, end)) != desktops_.end())
            return true;
        list.remove_prefix(end == npos ? list.size() : end + 1);
    }
    return false;
}

const AppRegistry::DesktopEntry *AppRegistry::desktopEntry(const std::string &id)
{
    auto [it, inserted] = desktopEntries_.try_emplace(id);
    if (inserted && !id.empty() && id.find('/') == std::string::npos) {
        const auto lookup = [&](const std::vector<std::string> &dirs) {
            for (const std::string &dir : dirs) {
                const std::string_view text = readText(dir + '/' + id + ".desktop");
                if (text.empty())
                    continue;
                it->second = parseDesktopEntry(text);
                if (it->second)
                    return true;
            }
            return false;
        };
        if (!lookup(appDirs_))
            lookup(autostartDirs_);
    }
    return it->second ? &*it->second : nullptr;
}

std::optional<AppRegistry::DesktopEntry> AppRegistry::parseDesktopEntry(std::string_view text) const
{
    DesktopEntry entry;
    std::string_view plainName;
    std::string_view exec;
    size_t nameRank = SIZE_MAX; // index into nameKeys_; nameKeys_.size() for the plain Name
    forEachEntry(text, "Desktop Entry", [&](std::string_view key, std::string_view value) {
        if (key == "Icon") {
            entry.icon = value;
        } else if (key == "Exec") {
            exec = value;
        } else if (key == "Name") {
            plainName = value;
            if (nameRank > nameKeys_.size()) {
                entry.name = value;
                nameRank = nameKeys_.size();
            }
        } else if (key.starts_with("Name[")) {
            for (size_t i = 0; i < nameKeys_.size() && i < nameRank; ++i) {
                if (key == nameKeys_[i]) {
                    entry.name = value;
                    nameRank = i;
                }
            }
        }
    });
    if (entry.name.empty())
        return std::nullopt;
    const std::vector<std::string> args = execArguments(exec);
    const size_t program = programIndex(args);
    if (!plainName.empty() && program < args.size()) {
        entry.identity = plainName;
        entry.identity += '\0';
        entry.identity += paths::baseName(args[program]);
        for (size_t i = program + 1; i < args.size(); ++i) {
            if (!args[i].starts_with('-') && !isFieldCode(args[i])) {
                entry.identity += '\0';
                entry.identity += args[i];
            }
        }
    }
    return entry;
}

std::string AppRegistry::unitDescription(std::string_view unit, bool userManager)
{
    const std::string name(unit);
    std::string instance;
    std::string templateName;
    const size_t at = unit.find('@');
    const size_t dot = unit.rfind('.');
    if (at != npos && dot != npos && dot > at) {
        instance = unescapeUnit(unit.substr(at + 1, dot - at - 1));
        templateName = std::string(unit.substr(0, at + 1)) + std::string(unit.substr(dot));
    }
    for (const std::string *file : {&name, static_cast<const std::string *>(&templateName)}) {
        if (file->empty())
            continue;
        for (const std::string &dir : userManager ? userUnitDirs_ : systemUnitDirs_) {
            const std::string_view text = readText(dir + '/' + *file);
            if (text.empty())
                continue;
            std::string description;
            forEachEntry(text, "Unit", [&](std::string_view key, std::string_view value) {
                if (key == "Description")
                    description = value;
            });
            std::string expanded;
            for (size_t i = 0; i < description.size(); ++i) {
                if (description[i] == '%' && i + 1 < description.size() && (description[i + 1] == 'i' || description[i + 1] == 'I')) {
                    expanded += instance;
                    ++i;
                } else {
                    expanded += description[i];
                }
            }
            return expanded;
        }
    }
    return {};
}

std::string AppRegistry::steamGameName(uint32_t appId)
{
    if (!steamLibraries_) {
        std::vector<std::string> libraries;
        const auto add = [&](const std::string &dir) {
            std::string path = paths::realPath(dir);
            if (!path.empty() && std::find(libraries.begin(), libraries.end(), path) == libraries.end())
                libraries.push_back(std::move(path));
        };
        for (const char *root : {"/.local/share/Steam", "/.steam/steam", "/.var/app/com.valvesoftware.Steam/.local/share/Steam"}) {
            const std::string steamapps = home_ + root + "/steamapps";
            add(steamapps);
            const std::string_view folders = readText(steamapps + "/libraryfolders.vdf");
            std::vector<std::string> paths;
            forEachVdfValue(folders, "path", [&](const std::string &path) { paths.push_back(path + "/steamapps"); });
            for (const std::string &path : paths)
                add(path);
        }
        steamLibraries_ = std::move(libraries);
    }
    const std::string manifest = "/appmanifest_" + std::to_string(appId) + ".acf";
    std::string name;
    for (const std::string &library : *steamLibraries_) {
        forEachVdfValue(readText(library + manifest), "name", [&](const std::string &value) {
            if (name.empty())
                name = value;
        });
        if (!name.empty())
            break;
    }
    return name;
}

std::string_view AppRegistry::readText(const std::string &path)
{
    const ssize_t n = procfs::readFile(AT_FDCWD, path.c_str(), scratch_.data(), scratch_.size());
    return n > 0 ? std::string_view(scratch_.data(), static_cast<size_t>(n)) : std::string_view();
}

} // namespace wp
