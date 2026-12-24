#include "crashreport.h"
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

QString crash_cause(const QString &error) {
    // gx2::vk::Error ends its message with one of Vulkan's codes.
    static const QRegularExpression graphics(R"( returned VkResult -(\d+)$)");
    switch (graphics.match(error).captured(1).toInt()) {
    case 1: return QStringLiteral("This PC ran out of memory. Close other programs, then start the game again.");
    case 2:
        return QStringLiteral("The graphics card ran out of memory. Close other programs or lower Internal resolution in the "
                              "Graphics settings, then start the game again.");
    case 4:
        return QStringLiteral("The graphics driver stopped responding. Start the game again. If it keeps happening, update the "
                              "driver or lower Internal resolution in the Graphics settings.");
    }
    // A fatal error that names an address or a machine word is one of the program, not of the setup.
    static const QRegularExpression address(R"((?<![\w/.-])(0x[0-9A-Fa-f]+|[0-9A-Fa-f]{8})(?![\w/-]|\.\w))");
    if (error.startsWith("crash [") || error.startsWith("The runtime ") ||
        (error.startsWith("fatal [") && !error.contains("OSFatal: ") && address.match(error).hasMatch()))
        return QStringLiteral("The game crashed. Starting it again often helps. If it keeps happening, copy the details into a bug report.");
    if (graphics.match(error).hasMatch())
        return QStringLiteral("The graphics driver reported an error. Update the driver, then start the game again. If it keeps "
                              "happening, copy the details into a bug report.");
    // rpx_source.cpp's message, which gives the paths it tried.
    if (error.contains(" needs the decrypted fw.img body: "))
        return QStringLiteral("Cafe cannot use your console's firmware file. It may be missing, replaced or unreadable. Choose it again on the Storage page.");
    static const QRegularExpression line(R"(^fatal \[[^\]]*\]: (.*)$)");
    const auto match = line.match(error);
    return match.hasMatch() ? match.captured(1) : error;
}

QString refused_title(const QString &error) {
    static const QRegularExpression line(R"(^MCP refuses to launch ([0-9A-Fa-f]{16}): )");
    return line.match(crash_cause(error)).captured(1).toLower();
}

QString uncompiled_title(const QString &line) {
    static const QRegularExpression launch(R"(kernel: cannot launch ([0-9A-Fa-f]{16}): no recompiled program)");
    return launch.match(line).captured(1).toLower();
}

QString crash_report_file(const QString &line) {
    if (!line.startsWith("report: ")) return {};
    const QString path = line.mid(8).trimmed();
    return QFileInfo(path).fileName().startsWith("recomp-crash-") ? path : QString();
}

QString crash_title_id(const QString &report_text) {
    static const QRegularExpression line(R"(^title ([0-9A-Fa-f]{16}),)", QRegularExpression::MultilineOption);
    return line.match(report_text).captured(1).toLower();
}

QString crash_report_title(const QString &path) {
    QFile file(path);
    // A line of the runtime's says where the report is. Opening a pipe that nothing writes to never returns.
    return QFileInfo(path).isFile() && file.open(QIODevice::ReadOnly) ? crash_title_id(QString::fromUtf8(file.read(4096))) : QString();
}

bool runtime_line(QIODevice &errors, bool ended, QByteArray &line) {
    // The game writes there too. A longer line comes in parts, so that one without an end is not kept.
    constexpr qsizetype kLongest = 65536;
    if (!errors.canReadLine() && errors.bytesAvailable() < kLongest && !(ended && errors.bytesAvailable())) return false;
    line = errors.readLine(kLongest);
    return true;
}

QString crash_report(const QString &title, const QString &title_id, const QString &error, const QString &report_path,
                     const QVariantMap &settings, const QDateTime &when, const QString &home) {
    // Matches either separator, but not a name that only starts like home's last part (alicea, alice.other).
    QStringList parts;
    for (const QString &part : QString(home).replace('\\', '/').split('/', Qt::SkipEmptyParts))
        parts << QRegularExpression::escape(part);
    const QString lead = home.startsWith('/') || home.startsWith('\\') ? "[/\\\\]" : "";
    const QRegularExpression under(lead + parts.join("[/\\\\]") + "(?![\\w-]|\\.[\\w-])", QRegularExpression::CaseInsensitiveOption);
    const auto shorten = [&](QString text) { return parts.isEmpty() ? text : text.replace(under, "~"); };
    QString name = title.isEmpty() ? QStringLiteral("The game") : title;
    if (!title_id.isEmpty()) name += " (" + title_id + ")";
    QString text = name + " stopped\nError: " + shorten(error) + "\n";
    if (!report_path.isEmpty()) text += "Report: " + shorten(report_path) + "\n";
    text += QStringLiteral("Renderer: %1, %2x internal resolution\n")
                .arg(settings.value("rendererMode").toInt() ? "Performance" : "Accurate")
                .arg(settings.value("resolutionScale").toDouble());
    return text + "Time: " + when.toString(Qt::ISODate) + "\n";
}
