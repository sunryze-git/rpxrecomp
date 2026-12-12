#include "logs.h"
#include <QCoreApplication>
#include <QTemporaryFile>
#include <cassert>
#include <unistd.h>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QTemporaryFile output;
    assert(output.open());
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(output.handle(), STDERR_FILENO) >= 0);
    qunsetenv("CAFE_STDERR_FD");
    LogModel model;
    const QByteArray lines = QByteArray("before quit\n").repeated(1500);
    int copy;
    {
        LogCapture capture;
        assert(qEnvironmentVariableIsSet("CAFE_STDERR_FD"));
        copy = dup(STDERR_FILENO);
        assert(copy >= 0);
        assert(write(STDERR_FILENO, lines.data(), lines.size()) == lines.size());
    }
    close(copy);
    assert(!qEnvironmentVariableIsSet("CAFE_STDERR_FD"));
    assert(write(STDERR_FILENO, "after quit\n", 11) == 11);
    assert(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);
    QCoreApplication::processEvents();
    assert(model.rowCount() == 1500);
    assert(model.data(model.index(1499), LogModel::TextRole) == "before quit");
    assert(output.seek(0));
    assert(output.readAll() == lines + "after quit\n");
}
