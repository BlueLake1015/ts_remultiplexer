// The walk of --pictures: uses the program like a person would and saves what is seen.
#include "mainwindow.h"
#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QLineEdit>
#include <QListWidget>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTimer>
#include <cstdio>

static QList<std::function<void()>> steps;
static int failures = 0;
static void expect(bool ok, const char *what) { std::printf("%s: %s\n", ok ? "ok" : "FAILED", what); std::fflush(stdout); failures += !ok; }

void walk(MainWindow *w, const QString &dir)
{
    QDir().mkpath(dir);
    auto shot = [=](QWidget *x, const QString &n) { x->grab().save(dir + "/" + n + ".png"); };
    auto *nav = w->findChild<QListWidget *>();
    auto page = [=](int i, const QString &n) { steps << [=] { nav->setCurrentRow(i); } << [] {} << [=] { shot(w, n); }; };
    auto dialog = [] { return qobject_cast<QDialog *>(QApplication::activeModalWidget()); };
    auto trigger = [=](int p, const QString &t) { auto *cp = w->findChild<QStackedWidget *>()->widget(p); for (QAction *a : cp->findChildren<QAction *>()) if (a->text() == t) { a->trigger(); return; } expect(false, "an action is missing"); };
    steps << [] {} << [] {};
    steps << [=] { nav->setCurrentRow(1); trigger(1, "Add"); };
    steps << [=] { QDialog *d = dialog(); expect(d, "the dialog for a new input opens"); if (!d) return; d->findChild<QLineEdit *>("url")->setText(qEnvironmentVariable("SRC1")); d->findChild<QLineEdit *>("name")->setText("Test input"); shot(d, "dialog-input"); emit d->findChild<QDialogButtonBox *>()->accepted(); };
    steps << [] {} << [] {} << [] {} << [] {};
    steps << [=] { expect(!dialog(), "the input is saved"); expect(w->status()["inputs"].toArray().size() == 1 && w->status()["inputs"].toArray()[0].toObject()["receiving"].toBool(), "the input receives"); };
    steps << [=] { nav->setCurrentRow(2); trigger(2, "Add"); } << [] {};
    steps << [=] {
        QDialog *d = dialog();
        expect(d, "the dialog for a new output opens");
        if (!d) return;
        QTreeWidget *av = nullptr;
        for (QTreeWidget *t : d->findChildren<QTreeWidget *>()) if (t->topLevelItemCount() && t->topLevelItem(0)->childCount()) av = t;
        expect(av, "the services of the input are listed");
        d->findChild<QTabWidget *>()->setCurrentIndex(1);
        if (av) emit av->itemDoubleClicked(av->topLevelItem(0)->child(0), 0);
        for (QLineEdit *e : d->findChildren<QLineEdit *>("url")) e->setText(qEnvironmentVariable("DST"));
        shot(d, "dialog-output");
        d->findChild<QTabWidget *>()->setCurrentIndex(2);
        shot(d, "dialog-output-destinations");
        emit d->findChild<QDialogButtonBox *>()->accepted();
    };
    steps << [] {} << [] {} << [] {} << [] {};
    steps << [=] { const QJsonArray o = w->status()["outputs"].toArray(); expect(o.size() == 1 && o[0].toObject()["services"].toArray().size() == 1 && o[0].toObject()["bitrate"].toDouble() > 1e6 && o[0].toObject()["destinations_ok"].toBool(), "the output sends"); };
    page(0, "overview");
    page(1, "inputs");
    for (int t = 1; t < 6; t++) steps << [=] { w->findChild<QStackedWidget *>()->widget(1)->findChild<QTabWidget *>()->setCurrentIndex(t); } << [] {} << [=] { shot(w, QString("inputs-%1").arg(t)); };
    page(2, "outputs");
    page(3, "routing");
    page(4, "guide");
    page(5, "events");
    const QStringList remote = qEnvironmentVariable("REMOTE").split(','); // address, user, password of a service
    if (remote.size() == 3) {
        steps << [=] { w->connectRemote(); } << [=] {
            QDialog *d = dialog();
            expect(d, "the dialog for a connection opens");
            if (!d) return;
            const QList<QLineEdit *> l = d->findChildren<QLineEdit *>();
            for (int i = 0; i < 3; i++) l[i]->setText(remote[i]);
            emit d->findChild<QDialogButtonBox *>()->accepted();
        };
        steps << [] {} << [] {} << [] {} << [=] { expect(w->backend() && !w->backend()->local() && w->status().contains("version"), "the service answers"); shot(w, "remote"); };
    }
    steps << [] { std::printf("%d failures\n", failures); std::fflush(stdout); QApplication::exit(failures ? 1 : 0); };
    auto *t = new QTimer(w);
    QObject::connect(t, &QTimer::timeout, w, [] { if (!steps.isEmpty()) steps.takeFirst()(); });
    t->start(700);
}
