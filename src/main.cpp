#include "mainwindow.h"

#include <QApplication>
#include <QIcon>

int main(int argc, char *argv[])
{
    using namespace Qt::StringLiterals;

    QApplication app(argc, argv);
    QApplication::setApplicationName(u"watchpoint"_s);
    QApplication::setApplicationDisplayName(u"Watchpoint"_s);
    QApplication::setOrganizationName(u"watchpoint"_s);
    QApplication::setApplicationVersion(QStringLiteral(WATCHPOINT_VERSION));
    QGuiApplication::setDesktopFileName(u"watchpoint"_s);
    QApplication::setWindowIcon(QIcon::fromTheme(u"utilities-system-monitor"_s));

    wp::MainWindow window;
    window.show();
    return app.exec();
}
