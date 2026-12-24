// What the crash dialog shows and copies when a title's runtime ends with an error.
#pragma once
#include <QDateTime>
#include <QIODevice>
#include <QString>
#include <QVariantMap>

// What to tell the player about an error: a plain sentence for a crash or a graphics failure, the reason in a
// "fatal [thread]: reason" line, else the whole error. The report keeps the error itself.
QString crash_cause(const QString &error);
// The title the console software refused to start, as fatal names it in runtime/kernel.cpp, in lower case, or
// empty. A running title can ask for another, so it need not be the one that stopped.
QString refused_title(const QString &error);
// The title in the kernel's line about a launch it ended the run for (prepare in runtime/kernel.cpp), in lower
// case, or empty.
QString uncompiled_title(const QString &line);
// The file a runtime's "report: <path>" line names, when it is a crash report. A dump's report is not:
// the runtime goes on after it.
QString crash_report_file(const QString &line);
// The title a crash report file names on its "title <16 hex digits>," line, in lower case, or empty.
QString crash_title_id(const QString &report_text);
// That title, from the file at this path.
QString crash_report_title(const QString &path);
// The next line of the runtime's standard error, and once it has ended also what it left without a newline.
bool runtime_line(QIODevice &errors, bool ended, QByteArray &line);
// Text to paste into a bug report. settings holds the Preferences values. Paths under home start with ~, so
// the report doesn't name the user.
QString crash_report(const QString &title, const QString &title_id, const QString &error, const QString &report_path,
                     const QVariantMap &settings, const QDateTime &when, const QString &home);
