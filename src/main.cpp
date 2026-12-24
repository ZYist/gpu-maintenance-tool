#include "ui/MainWindow.h"

#include <QApplication>
#include <cstdio>

int main(int argc, char* argv[])
{
    QStringList arguments;
    for (int i = 0; i < argc; ++i)
        arguments << QString::fromLocal8Bit(argv[i]);
    QApplication app(argc, argv);
    auto window = createDefaultWindow(arguments);
    if (!window)
    {
        std::fputs("Invalid arguments\n", stderr);
        return 2;
    }
    return app.exec();
}
