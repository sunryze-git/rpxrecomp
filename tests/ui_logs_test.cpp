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
    assert(model.rowCount() == 1500 && model.totalCount() == 1500 && model.errorCount() == 0);
    assert(model.data(model.index(1499), LogModel::TextRole) == "before quit");
    assert(output.seek(0));
    assert(output.readAll() == lines + "after quit\n");

    // Errors-only, text filter, formattedText(), and clear().
    {
        QTemporaryFile second;
        assert(second.open());
        int saved2 = dup(STDERR_FILENO);
        assert(saved2 >= 0 && dup2(second.handle(), STDERR_FILENO) >= 0);
        {
            LogCapture capture;
            const QByteArray sample = "info: vulkan ready\nerror: missing shader\nfatal: guest crash\n";
            assert(write(STDERR_FILENO, sample.data(), sample.size()) == sample.size());
        }
        assert(dup2(saved2, STDERR_FILENO) >= 0);
        close(saved2);
    }
    QCoreApplication::processEvents();
    assert(model.totalCount() == 1503 && model.errorCount() == 2 && model.rowCount() == 1503);

    model.setErrorsOnly(true);
    assert(model.rowCount() == 2);
    assert(model.data(model.index(0), LogModel::TextRole) == "error: missing shader");
    assert(model.data(model.index(1), LogModel::TextRole) == "fatal: guest crash");

    model.setFilter("SHADER");
    assert(model.rowCount() == 1);
    assert(model.formattedText().endsWith("  error: missing shader"));

    model.setErrorsOnly(false);
    model.setFilter("vulkan");
    assert(model.rowCount() == 1 && model.data(model.index(0), LogModel::TextRole) == "info: vulkan ready");

    // Live incoming lines while filtered and past the 2000-line cap update incrementally without modelReset.
    int resets = 0, inserts = 0, removes = 0;
    QObject::connect(&model, &QAbstractItemModel::modelReset, [&] { ++resets; });
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, [&] { ++inserts; });
    QObject::connect(&model, &QAbstractItemModel::rowsRemoved, [&] { ++removes; });
    model.setErrorsOnly(true);
    model.setFilter({});
    resets = inserts = removes = 0;
    {
        QTemporaryFile third;
        assert(third.open());
        int saved3 = dup(STDERR_FILENO);
        assert(saved3 >= 0 && dup2(third.handle(), STDERR_FILENO) >= 0);
        {
            LogCapture capture;
            const QByteArray bulk = QByteArray("noise line\n").repeated(600) + "error: live after cap\n";
            assert(write(STDERR_FILENO, bulk.data(), bulk.size()) == bulk.size());
        }
        assert(dup2(saved3, STDERR_FILENO) >= 0);
        close(saved3);
    }
    QCoreApplication::processEvents();
    assert(resets == 0 && inserts > 0 && model.totalCount() == 2000);
    assert(model.errorCount() == 3 && model.rowCount() == 3);
    assert(model.data(model.index(2), LogModel::TextRole) == "error: live after cap");

    model.clear();
    assert(model.rowCount() == 0 && model.totalCount() == 0 && model.errorCount() == 0);
}
