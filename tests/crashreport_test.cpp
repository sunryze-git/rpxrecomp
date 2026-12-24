#include "crashreport.h"
#include <QBuffer>
#include <QFile>
#include <QTemporaryDir>
#include <QTimeZone>
#include <cassert>
#include <sys/stat.h>
#include <unistd.h>

int main() {
    // A crash is explained in words, whatever the signal and address, and so is a graphics failure.
    const QString crashed = crash_cause("crash [GX2]: read from guest address 00000000, which is not mapped");
    assert(crashed.startsWith("The game crashed.") && crash_cause("The runtime exited with code 3.") == crashed);
    assert(crash_cause("crash [GX2]: allocate guest image returned VkResult -2").startsWith("The graphics card ran out of memory."));
    assert(crash_cause("fatal [host]: cannot start the console: create device returned VkResult -4")
               .startsWith("The graphics driver stopped responding."));
    assert(crash_cause("crash [GX2]: create image returned VkResult -13") == crashed);
    assert(crash_cause("fatal [host]: cannot start the console: create device returned VkResult -13")
               .startsWith("The graphics driver reported an error."));
    // So is a fatal error of the program, but not one that names a file, a title or the game's own reason.
    for (const char *text : {"trap at 1234ABCD (r3=12345678 r4=\"?\" r5=\"?\")", "system call 0x1C00 at 01000000 is not implemented",
                             "IOSU MCP at 0x05001234 jumps to 0x00000000, which the recompiler did not find"})
        assert(crash_cause(QString("fatal [GX2]: ") + text) == crashed);
    for (const char *text : {"cannot open /games/0005000E/deadbeef.so", "OSFatal: error 12345678", "cannot load deadbeef.so"})
        assert(crash_cause(QString("fatal [host]: ") + text) == text);
    assert(crash_cause("fatal [host]: /iosu/iosu.so needs the decrypted fw.img body: no original file with SHA-256 00. Choose it")
               .contains("Choose it again on the Storage page."));
    // A fatal error's cause is the reason after the thread. Any other message stands as it is.
    assert(crash_cause("fatal [host]: cannot open root.so") == "cannot open root.so");
    assert(crash_cause("Failed to start") == "Failed to start");
    assert(crash_cause("") == "");
    assert(refused_title("fatal [host]: MCP refuses to launch 000500001000ABCD: -5") == "000500001000abcd");
    assert(refused_title("fatal [host]: cannot open root.so").isEmpty());

    assert(uncompiled_title("[main] kernel: cannot launch 000500001000ABCD: no recompiled program\n") == "000500001000abcd");
    assert(uncompiled_title("[main] kernel: cannot open 000500301001010A: no recompiled program").isEmpty());

    const QDateTime when(QDate(2026, 12, 21), QTime(12, 30, 5), QTimeZone::UTC);
    const QString report = crash_report("Some Game", "0005000010101234", "crash [GX2]: SIGSEGV reading 0x10",
                                        "/out/recomp-crash-1.txt", {{"rendererMode", 1}, {"resolutionScale", 1.5}}, when, "/home/alice");
    assert(report == "Some Game (0005000010101234) stopped\n"
                     "Error: crash [GX2]: SIGSEGV reading 0x10\n"
                     "Report: /out/recomp-crash-1.txt\n"
                     "Renderer: Performance, 1.5x internal resolution\n"
                     "Time: 2026-12-21T12:30:05Z\n");

    // The report leaves out the name, report file and ID when it has none of them.
    const QString bare = crash_report("", "", "The runtime crashed.", "", {{"rendererMode", 0}, {"resolutionScale", 1.0}}, when, "/home/alice");
    assert(bare == "The game stopped\n"
                   "Error: The runtime crashed.\n"
                   "Renderer: Accurate, 1x internal resolution\n"
                   "Time: 2026-12-21T12:30:05Z\n");

    // Paths under home start with ~, and a longer name that only starts like home stays as it is.
    const QString home = crash_report("Some Game", "", "fatal [host]: /home/alice/cafe/root: cannot open",
                                      "/home/alice/out/recomp-crash-2.txt", {{"rendererMode", 1}, {"resolutionScale", 1.0}},
                                      when, "/home/alice/");
    assert(home.contains("Error: fatal [host]: ~/cafe/root: cannot open\n"));
    assert(home.contains("Report: ~/out/recomp-crash-2.txt\n") && !home.contains("alice"));
    const QString other = crash_report("", "", "/home/alicea/x", "", {}, when, "/home/alice");
    assert(other.contains("Error: /home/alicea/x\n"));
    // Home itself followed by punctuation is shortened too, and so is a Windows path with either separator.
    assert(crash_report("", "", "fatal [host]: /home/alice: Permission denied", "", {}, when, "/home/alice")
               .contains("Error: fatal [host]: ~: Permission denied\n"));
    const QString windows = crash_report("", "", "fatal [host]: C:\\Users\\alice\\game: missing",
                                         "C:/Users/alice/out/recomp-crash-3.txt", {}, when, "C:/Users/alice");
    assert(windows.contains("Error: fatal [host]: ~\\game: missing\n") && windows.contains("Report: ~/out/recomp-crash-3.txt\n"));
    assert(!windows.contains("alice"));

    // A sentence can end right after home, but alice.other is another name.
    assert(crash_report("", "", "cannot write /home/alice.", "", {}, when, "/home/alice").contains("Error: cannot write ~.\n"));
    assert(crash_report("", "", "/home/alice.other/x", "", {}, when, "/home/alice").contains("Error: /home/alice.other/x\n"));

    // Only a crash's report counts: the runtime goes on after a dump.
    assert(crash_report_file("report: build/run-output/recomp-crash-20261221-1-42.txt\n") ==
           "build/run-output/recomp-crash-20261221-1-42.txt");
    assert(crash_report_file("report: build/run-output/recomp-dump-20261221-1-42.txt").isEmpty());
    assert(crash_report_file("crash [GX2]: SIGSEGV").isEmpty());

    // The report file's header names the title that crashed.
    assert(crash_title_id("\ncrash [GX2]: SIGSEGV\ntitle 0005000010176900, pid 42, 20261221-120000\n") == "0005000010176900");
    assert(crash_title_id("crash [GX2]: SIGSEGV\npid 42, 20261221-120000\n").isEmpty());

    // The runtime's standard error carries what the game writes. A line without an end comes in parts.
    QByteArray text = "one\n" + QByteArray(200000, 'x') + "\ntwo\nrest";
    QBuffer errors(&text);
    assert(errors.open(QIODevice::ReadOnly));
    QByteArray line, all;
    qsizetype longest = 0;
    while (runtime_line(errors, false, line)) {
        longest = qMax(longest, line.size());
        all += line;
    }
    assert(longest <= 65536 && all == text.chopped(4));
    // What stays without a newline is read once the runtime has ended, or when it grows too long.
    assert(runtime_line(errors, true, line) && line == "rest" && !runtime_line(errors, true, line));
    QByteArray endless(200000, 'y');
    QBuffer flood(&endless);
    assert(flood.open(QIODevice::ReadOnly));
    qsizetype taken = 0;
    while (runtime_line(flood, false, line)) {
        assert(line.size() <= 65536);
        taken += line.size();
    }
    assert(endless.size() - taken < 65536);

    // The report's path comes from the same lines, so only a plain file is read.
    QTemporaryDir scratch;
    const QString plain = scratch.filePath("recomp-crash-1.txt"), pipe = scratch.filePath("recomp-crash-2.txt");
    QFile file(plain);
    assert(file.open(QIODevice::WriteOnly) && file.write("title 0005000010176900, pid 42\n") > 0);
    file.close();
    assert(crash_report_title(plain) == "0005000010176900");
    assert(mkfifo(QFile::encodeName(pipe).constData(), 0600) == 0);
    alarm(10); // reading a pipe that nothing writes to would never end
    assert(crash_report_title(pipe).isEmpty() && crash_report_title(scratch.path()).isEmpty());
}
