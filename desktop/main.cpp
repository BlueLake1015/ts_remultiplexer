#include "mainwindow.h"
#include <QApplication>
#include <QCommandLineParser>
#include <QPainter>
#include <QPainterPath>
#include <QTimer>

void walk(MainWindow *w, const QString &dir); // selftest.cpp

static QIcon icon()
{
    QIcon i;
    for (int s : { 16, 24, 32, 48, 64, 128, 256 }) {
        QPixmap p(s, s);
        p.fill(Qt::transparent);
        QPainter q(&p);
        q.setRenderHint(QPainter::Antialiasing);
        q.scale(s / 32.0, s / 32.0);
        q.setPen(Qt::NoPen);
        q.setBrush(QColor(0x25, 0x7d, 0xe0));
        q.drawRoundedRect(QRectF(0, 0, 32, 32), 7, 7);
        QPainterPath a;
        a.moveTo(6, 9); a.lineTo(12, 9); a.lineTo(20, 23); a.lineTo(26, 23);
        a.moveTo(6, 23); a.lineTo(12, 23); a.lineTo(15, 18);
        a.moveTo(17, 14); a.lineTo(20, 9); a.lineTo(26, 9);
        q.setBrush(Qt::NoBrush);
        q.setPen(QPen(Qt::white, 2.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        q.drawPath(a);
        i.addPixmap(p);
    }
    return i;
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName("tsremux");
    QCoreApplication::setApplicationName("tsremux-desktop");
    QGuiApplication::setApplicationDisplayName("TS Remultiplexer");
    QApplication::setWindowIcon(icon());
    QCommandLineParser p;
    p.setApplicationDescription(QObject::tr("MPEG-2 transport stream remultiplexer"));
    p.addHelpOption();
    p.addOption({ "connect", QObject::tr("Start with the connection to a service instead of the engine of this program.") });
    p.addOption({ "pictures", QObject::tr("For tests: goes through all pages, saves a picture of each in <directory> and ends."), "directory" });
    p.process(app);
    MainWindow w;
    w.show();
    if (p.isSet("connect")) QTimer::singleShot(0, &w, &MainWindow::connectRemote);
    else QTimer::singleShot(0, &w, &MainWindow::openLocal);

    if (p.isSet("pictures")) walk(&w, p.value("pictures"));
    return QApplication::exec();
}
