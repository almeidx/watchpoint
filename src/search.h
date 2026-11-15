#pragma once

// The search box's text as the lists apply it: a case-insensitive substring of a row's texts, or the
// row's PID when the text is a number.

#include <QString>

#include <sys/types.h>

namespace wp {

struct Search {
    QString text;  // trimmed
    pid_t pid = 0; // > 0 when the text is a PID

    static Search parse(const QString &input)
    {
        Search search{input.trimmed()};
        bool ok = false;
        const int pid = search.text.toInt(&ok);
        if (ok && pid > 0)
            search.pid = pid;
        return search;
    }

    bool empty() const { return text.isEmpty(); }
    bool matches(const QString &s) const { return s.contains(text, Qt::CaseInsensitive); }
    bool matchesPid(pid_t p) const { return pid > 0 && p == pid; }
    bool operator==(const Search &) const = default;
};

} // namespace wp
