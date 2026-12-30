#include "mainwindow.h"
#include "tsremux/tsremux.h"

#include <QAction>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDateTimeEdit>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenuBar>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTableWidget>
#include <QTabWidget>
#include <QToolBar>
#include <QUrl>
#include <QVBoxLayout>

using O = QJsonObject;
static QString s(const O &o, const char *k) { return o[QLatin1String(k)].toString(); }
static QString n(const O &o, const char *k) { return QLocale(QLocale::English).toString(qint64(o[QLatin1String(k)].toDouble())).replace(',', QChar(0x202F)); }
static QString enc(const QString &t) { return QString::fromLatin1(QUrl::toPercentEncoding(t)); }
static QString when(const QString &iso) { return QLocale().toString(QDateTime::fromString(iso, Qt::ISODate).toLocalTime(), "yyyy-MM-dd HH:mm:ss"); }

Mark inputMark(const O &i, QString *t)
{
    if (!i["enabled"].toBool()) { *t = QObject::tr("Off"); return Mark::Off; }
    if (!i["receiving"].toBool()) { *t = QObject::tr("No signal"); return Mark::Bad; }
    if (i["prio1"].toInt()) { *t = QObject::tr("Errors"); return Mark::Bad; }
    if (i["active_source"].toInt()) { *t = QObject::tr("On backup %1").arg(i["active_source"].toInt()); return Mark::Warn; }
    if (i["prio2"].toInt()) { *t = QObject::tr("Warnings"); return Mark::Warn; }
    *t = QObject::tr("Receiving");
    return Mark::Good;
}

Mark outputMark(const O &o, QString *t)
{
    if (!o["enabled"].toBool()) { *t = QObject::tr("Off"); return Mark::Off; }
    if (o["overflow"].toBool()) { *t = QObject::tr("Overflow"); return Mark::Bad; }
    if (!o["destinations_ok"].toBool()) { *t = QObject::tr("Not delivered"); return Mark::Bad; }
    if (!s(o, "problem").isEmpty()) { *t = QObject::tr("Incomplete"); return Mark::Warn; }
    if (o["destinations"].toArray().isEmpty()) { *t = QObject::tr("No destination"); return Mark::Warn; }
    if (o["prio1"].toInt()) { *t = QObject::tr("Errors in stream"); return Mark::Warn; }
    *t = QObject::tr("Sending");
    return Mark::Good;
}

/* ------------------------------------------------------ inputs, outputs */

ChannelPage::ChannelPage(MainWindow *w, bool input) : m_win(w), m_input(input)
{
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(0, 0, 0, 0);
    auto *bar = new QToolBar;
    bar->setToolButtonStyle(Qt::ToolButtonTextOnly);
    connect(bar->addAction(tr("Add")), &QAction::triggered, this, [this] { edit(true); });
    auto need = [&](const QString &t, auto fn) { QAction *a = bar->addAction(t); connect(a, &QAction::triggered, this, fn); a->setEnabled(false); m_need << a; return a; };
    need(tr("Edit"), [this] { edit(false); });
    need(tr("On or off"), [this] {
        const QString id = current();
        for (const QJsonValue &x : m_win->status()[m_input ? "inputs" : "outputs"].toArray())
            if (s(x.toObject(), "id") == id) m_win->backend()->send("PATCH", QString("/api/%1/%2").arg(m_input ? "inputs" : "outputs", id), O{ { "enabled", !x.toObject()["enabled"].toBool() } }, [this](const Answer &a) { if (!a.ok()) m_win->fail(a.error()); m_win->poll(); });
    });
    need(tr("Delete"), [this] { remove(); });
    bar->addSeparator();
    need(tr("Reset counters"), [this] { m_win->backend()->send("POST", QString("/api/%1/%2/reset").arg(m_input ? "inputs" : "outputs", current()), {}, [this](const Answer &a) { if (a.ok()) m_win->note(tr("Counters set to zero")); else m_win->fail(a.error()); }); });
    v->addWidget(bar);
    m_list = makeTree(input ? QStringList{ tr("Input"), tr("State"), tr("Address"), tr("Services"), tr("CC errors"), tr("Bit rate"), tr("Last minute") }
                            : QStringList{ tr("Output"), tr("State"), tr("Destinations"), tr("Services"), tr("Used"), tr("Bit rate"), tr("Last minute") }, { 3, 4, 5 });
    m_list->setItemDelegateForColumn(6, new SparkDelegate(m_list));
    m_tabs = new QTabWidget;
    m_chart = new RateChart;
    m_ends = makeTree(input ? QStringList{ tr("Source"), tr("State"), tr("Bit rate"), tr("Packet"), tr("Jitter"), tr("Clock"), tr("RTP lost") } : QStringList{ tr("Destination"), tr("State"), tr("Sent"), tr("Errors"), tr("Viewers") }, input ? QList<int>{ 2, 3, 4, 5, 6 } : QList<int>{ 2, 3, 4 });
    m_ends->setMaximumHeight(130);
    if (input) m_ends->setToolTip(tr("Double click a source to switch to it"));
    connect(m_ends, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *i, int) {
        if (!m_input) return;
        m_win->backend()->send("POST", "/api/inputs/" + current() + "/switch", O{ { "source", m_ends->indexOfTopLevelItem(i) } }, [this](const Answer &a) { if (!a.ok()) m_win->fail(a.error()); });
    });
    auto *sum = new QWidget;
    auto *sv = new QVBoxLayout(sum);
    sv->addWidget(m_chart, 1);
    sv->addWidget(m_ends);
    m_services = makeTree({ tr("Service and streams"), tr("No. or PID"), input ? tr("Type") : tr("From"), tr("Language"), tr("Bit rate") }, { 1, 4 });
    m_services->setRootIsDecorated(true);
    m_pids = makeTree({ tr("PID"), tr("Content"), tr("Service"), tr("Bit rate"), tr("Packets"), tr("CC errors"), tr("PCR interval"), tr("PCR accuracy"), tr("Scrambled") }, { 0, 2, 3, 4, 5, 6, 7 });
    m_tr = makeTree({ tr("No."), tr("Check"), tr("State"), tr("Count"), tr("Last") }, { 3 });
    m_tables = makeTree({ tr("Table"), tr("Value") });
    m_tables->setRootIsDecorated(true);
    m_events = makeTree({ tr("Time"), tr("Level"), tr("Event") });
    m_tabs->addTab(sum, tr("Signal"));
    m_tabs->addTab(m_services, tr("Services"));
    m_tabs->addTab(m_pids, tr("PIDs"));
    m_tabs->addTab(m_tr, "TR 101 290");
    m_tabs->addTab(m_tables, tr("Tables"));
    m_tabs->addTab(m_events, tr("Events"));
    auto *split = new QSplitter(Qt::Vertical);
    split->addWidget(m_list);
    split->addWidget(m_tabs);
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 3);
    v->addWidget(split, 1);
    connect(m_list, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *i) {
        for (QAction *a : m_need) a->setEnabled(i);
        for (QTreeWidget *t : { m_services, m_pids, m_tr, m_tables, m_ends, m_events }) t->clear();
        m_tablesOf.clear();
        refresh();
    });
    connect(m_list, &QTreeWidget::itemDoubleClicked, this, [this] { edit(false); });
    connect(m_tabs, &QTabWidget::currentChanged, this, [this] { m_tablesOf.clear(); refresh(); });
}

QString ChannelPage::current() const { return m_list->currentItem() ? m_list->currentItem()->data(0, Qt::UserRole).toString() : QString(); }
void ChannelPage::select(const QString &id) { for (int i = 0; i < m_list->topLevelItemCount(); i++) if (m_list->topLevelItem(i)->data(0, Qt::UserRole).toString() == id) m_list->setCurrentItem(m_list->topLevelItem(i)); }
void ChannelPage::clear() { for (QTreeWidget *t : { m_list, m_services, m_pids, m_tr, m_tables, m_ends, m_events }) t->clear(); m_chart->setValues({}); m_busy = false; }

void ChannelPage::refresh()
{
    const char *kind = m_input ? "inputs" : "outputs";
    QList<QStringList> rows;
    QStringList keys;
    QList<O> objs;
    for (const QJsonValue &x : m_win->status()[QLatin1String(kind)].toArray()) {
        const O o = x.toObject();
        objs << o;
        keys << s(o, "id");
        QStringList ends;
        for (const QJsonValue &d : o[m_input ? "sources" : "destinations"].toArray()) ends << s(d.toObject(), "url");
        if (m_input) rows << QStringList{ s(o, "name"), QString(), ends.value(o["active_source"].toInt()), QString::number(o["programs"].toArray().size()), n(o, "cc_errors"), rateText(o["bitrate"].toDouble()) };
        else rows << QStringList{ s(o, "name"), QString(), ends.join("  "), s(o, "mode") == "remux" ? QString::number(o["services"].toArray().size()) : tr("all"),
                                  s(o, "rate_mode") == "cbr" && o["configured_bitrate"].toDouble() > 0 ? QString("%1 %").arg(qRound(o["payload_bitrate"].toDouble() * 100 / o["configured_bitrate"].toDouble())) : QString(), rateText(o["bitrate"].toDouble()) };
        rows.last()[1] = " ";
    }
    fillTree(m_list, rows, keys, [&](QTreeWidgetItem *w, int i) {
        QString t;
        const Mark m = m_input ? inputMark(objs[i], &t) : outputMark(objs[i], &t);
        setMark(w, 1, m, t);
        w->setData(6, SparkDelegate::SparkRole, QVariant::fromValue(m_win->history((m_input ? "in:" : "out:") + keys[i])));
    });
    const QString id = current();
    if (id.isEmpty()) { if (m_list->topLevelItemCount()) m_list->setCurrentItem(m_list->topLevelItem(0)); return; }
    m_chart->setValues(m_win->history((m_input ? "in:" : "out:") + id));
    if (!isVisible() || m_busy) return;
    if (m_tabs->currentWidget() == m_tables) { if (m_tablesOf != id) tables(); return; }
    if (m_tabs->currentWidget() == m_events) {
        m_win->backend()->get("/api/events", [this, id](const Answer &a) {
            if (id != current()) return;
            const QJsonArray l = a.json.toArray();
            QList<QStringList> r;
            QStringList k;
            for (int i = int(l.size()) - 1; i >= 0; i--) { const O e = l[i].toObject(); r << QStringList{ when(s(e, "time")), s(e, "level"), s(e, "text") }; k << QString::number(qint64(e["seq"].toDouble())); }
            fillTree(m_events, r, k);
        }, "limit=200&source=" + enc(id));
        return;
    }
    m_busy = true;
    m_win->backend()->get(QString("/api/%1/%2/status").arg(kind, id), [this, id](const Answer &a) { m_busy = false; if (a.ok() && id == current()) detail(a.json.toObject()); });
}

void ChannelPage::detail(const O &o)
{
    QList<QStringList> r;
    QStringList k;
    QList<O> objs;
    if (m_input) {
        int i = 0;
        for (const QJsonValue &x : o["sources"].toArray()) {
            const O e = x.toObject();
            const bool rx = e["receiving"].toBool();
            r << QStringList{ s(e, "url"), " ", rx ? rateText(e["bitrate"].toDouble()) : QString(), QString("%1 B").arg(e["packet_size"].toInt()), e.contains("jitter_ms") ? QString::number(e["jitter_ms"].toDouble(), 'f', 2) + " ms" : QString(), e.contains("clock_offset_ppm") ? QString::number(e["clock_offset_ppm"].toDouble(), 'f', 1) + " ppm" : QString(), e.contains("rtp_received") ? n(e, "rtp_lost") : QString() };
            k << QString::number(i++);
            objs << e;
        }
        const int act = o["active_source"].toInt();
        fillTree(m_ends, r, k, [&](QTreeWidgetItem *w, int j) { const O &e = objs[j]; setMark(w, 1, e["receiving"].toBool() ? Mark::Good : s(e, "state") == "error" ? Mark::Bad : s(e, "state") == "idle" ? Mark::Off : Mark::Warn, (j == act ? tr("in use: ") : QString()) + (s(e, "info").isEmpty() ? s(e, "state") : s(e, "info"))); });
    } else {
        for (const QJsonValue &x : o["destinations"].toArray()) {
            const O e = x.toObject();
            r << QStringList{ s(e, "url"), " ", QString::number(e["bytes"].toDouble() / 1048576, 'f', 1) + " MB", n(e, "errors"), e.contains("viewers") ? n(e, "viewers") : QString() };
            k << QString::number(k.size());
            objs << e;
        }
        fillTree(m_ends, r, k, [&](QTreeWidgetItem *w, int j) { const O &e = objs[j]; if (!e["enabled"].toBool()) setMark(w, 1, Mark::Off, tr("Off")); else setMark(w, 1, e["ok"].toBool() ? Mark::Good : Mark::Bad, s(e, "info")); });
    }
    /* services with their streams */
    r.clear(); k.clear(); objs.clear();
    const bool own = !m_input && s(o, "mode") == "remux";
    for (const QJsonValue &x : (own ? o["services"] : o["programs"]).toArray()) {
        const O g = x.toObject();
        objs << g;
        k << QString::number(g["sid"].toInt());
        r << QStringList{ s(g, "name").isEmpty() ? tr("Service %1").arg(g["sid"].toInt()) : s(g, "name"), QString::number(g["sid"].toInt()), own ? s(g, "input") + ", " + QString::number(g["program"].toInt()) + (s(g, "scrambling") != "none" ? tr(", scrambled: ") + s(g, "scrambling") : QString()) : s(g, "provider"), QString(), own ? QString() : rateText(g["bitrate"].toDouble()) };
    }
    fillTree(m_services, r, k, [&](QTreeWidgetItem *w, int j) {
        const QJsonArray l = objs[j]["streams"].toArray();
        while (w->childCount() > l.size()) delete w->takeChild(w->childCount() - 1);
        for (int c = 0; c < l.size(); c++) {
            const O e = l[c].toObject();
            QTreeWidgetItem *q = c < w->childCount() ? w->child(c) : new QTreeWidgetItem(w);
            q->setText(0, s(e, "codec") + (!own && e["pid"] == objs[j]["pcr_pid"] ? tr(", PCR") : QString()));
            q->setText(1, own ? QString("%1 %2 %3").arg(e["pid"].toInt()).arg(QChar(0x2192)).arg(e["out"].toInt()) : QString::number(e["pid"].toInt()));
            q->setText(2, own ? QString() : hexText(e["type"].toInt(), 2));
            q->setText(3, s(e, "lang"));
            q->setText(4, own ? QString() : rateText(e["bitrate"].toDouble()) + (e["scrambled"].toBool() ? tr(", scrambled") : QString()));
            for (int col : { 1, 4 }) q->setTextAlignment(col, Qt::AlignRight | Qt::AlignVCenter);
        }
        if (!w->data(1, Qt::UserRole).toBool()) { w->setExpanded(true); w->setData(1, Qt::UserRole, true); }
    });
    /* PIDs */
    r.clear(); k.clear();
    for (const QJsonValue &x : o["pids"].toArray()) {
        const O e = x.toObject();
        k << QString::number(e["pid"].toInt());
        r << QStringList{ k.last(), s(e, "content") + (s(e, "lang").isEmpty() ? QString() : " (" + s(e, "lang") + ")"), e["sid"].toInt() ? QString::number(e["sid"].toInt()) : QString(), rateText(e["bitrate"].toDouble()), n(e, "packets"), n(e, "cc_errors"),
                          e["pcr"].toBool() ? QString::number(e["pcr_interval_ms"].toDouble(), 'f', 1) + " ms" : QString(), e.contains("pcr_accuracy_ns") ? QString::number(e["pcr_accuracy_ns"].toInt()) + " ns" : QString(), e["scrambled"].toBool() ? tr("yes") : QString() };
    }
    fillTree(m_pids, r, k, [&](QTreeWidgetItem *w, int j) { w->setToolTip(0, hexText(k[j].toInt())); });
    /* TR 101 290 */
    r.clear(); k.clear(); objs.clear();
    for (const QJsonValue &x : o["tr101290"].toArray()) {
        const O e = x.toObject();
        objs << e;
        k << s(e, "no");
        r << QStringList{ s(e, "no"), s(e, "name").replace('_', ' '), " ", n(e, "count"), e["count"].toInt() ? tr("%1 s ago: %2").arg(e["ago_ms"].toDouble() / 1000, 0, 'f', 0).arg(s(e, "detail")) : QString() };
    }
    fillTree(m_tr, r, k, [&](QTreeWidgetItem *w, int j) { const O &e = objs[j]; if (e["active"].toBool()) setMark(w, 2, e["priority"].toInt() == 1 ? Mark::Bad : Mark::Warn, tr("Active")); else if (e["count"].toInt()) setMark(w, 2, Mark::Off, tr("Occurred")); else setMark(w, 2, Mark::Good, tr("Good")); });
}

static void addTree(QTreeWidgetItem *up, const QString &key, const QJsonValue &v)
{
    auto *i = new QTreeWidgetItem(up, { key });
    if (v.isObject()) { const O o = v.toObject(); for (auto it = o.begin(); it != o.end(); ++it) addTree(i, it.key(), it.value()); }
    else if (v.isArray()) {
        i->setText(1, QString::number(v.toArray().size()));
        int c = 0;
        for (const QJsonValue &x : v.toArray()) { const O o = x.toObject(); QString t = QString::number(c++); for (const char *f : { "name", "codec", "id", "sid", "program", "tsid" }) if (o.contains(QLatin1String(f))) { t = o[QLatin1String(f)].isString() ? s(o, f) : QString::number(o[QLatin1String(f)].toInt()); break; } if (!s(o, "text").isEmpty()) t += ": " + s(o, "text"); addTree(i, t, x); }
    } else if (v.isDouble()) i->setText(1, QString("%1 (%2)").arg(qint64(v.toDouble())).arg(hexText(int(v.toDouble()))));
    else i->setText(1, v.isBool() ? (v.toBool() ? QObject::tr("yes") : QObject::tr("no")) : v.toString());
}

void ChannelPage::tables()
{
    const QString id = current();
    m_tablesOf = id;
    m_win->backend()->get(QString("/api/%1/%2/tables").arg(m_input ? "inputs" : "outputs", id), [this, id](const Answer &a) {
        if (id != current() || !a.ok()) return;
        m_tables->clear();
        for (const QJsonValue &v : a.json.toObject()["tables"].toArray()) {
            const O t = v.toObject();
            auto *i = new QTreeWidgetItem(m_tables, { tr("%1, PID %2").arg(s(t, "table")).arg(t["pid"].toInt()), t.contains("ext") ? tr("id %1, version %2, section %3 of %4, every %5 ms").arg(t["ext"].toInt()).arg(t["version"].toInt()).arg(t["section"].toInt()).arg(t["last_section"].toInt()).arg(t["interval_ms"].toInt()) : QString() });
            for (auto it = t.begin(); it != t.end(); ++it) addTree(i, it.key(), it.value());
        }
        m_tables->setColumnWidth(0, 320);
    });
}

void ChannelPage::edit(bool isNew)
{
    if (!m_win->backend()) return;
    const Context c = m_win->context();
    auto open = [this, c, isNew](const O &o) {
        EditorDialog *d = m_input ? static_cast<EditorDialog *>(new InputEditor(c, o, isNew, m_win)) : new OutputEditor(c, o, isNew, m_win);
        connect(d, &EditorDialog::saved, this, [this](const QString &id) { m_win->note(tr("Saved")); m_win->poll(); QTimer::singleShot(600, this, [this, id] { select(id); }); });
        d->open();
    };
    if (isNew) {
        O o = blankObject(c.schema[m_input ? "input" : "output"].toArray());
        const QString l = m_input ? "sources" : "destinations";
        o[l] = QJsonArray{ blankObject(fieldsAt(c.schema, { m_input ? "input" : "output", l })) };
        open(o);
    } else if (!current().isEmpty()) m_win->backend()->get(QString("/api/%1/%2").arg(m_input ? "inputs" : "outputs", current()), [this, open](const Answer &a) { if (a.ok()) open(a.json.toObject()); else m_win->fail(a.error()); });
}

void ChannelPage::remove()
{
    const QString id = current();
    if (id.isEmpty() || QMessageBox::question(this, tr("Delete"), tr("Delete %1? This cannot be undone.").arg(m_list->currentItem()->text(0))) != QMessageBox::Yes) return;
    m_win->backend()->send("DELETE", QString("/api/%1/%2").arg(m_input ? "inputs" : "outputs", id), {}, [this](const Answer &a) { if (!a.ok()) m_win->fail(a.error()); m_win->poll(); });
}

/* ---------------------------------------------------------- main window */

MainWindow::MainWindow()
{
    setWindowTitle("TS Remultiplexer");
    m_nav = new QListWidget;
    m_nav->setFixedWidth(170);
    m_nav->setFrameShape(QFrame::NoFrame);
    m_nav->addItems({ tr("Overview"), tr("Inputs"), tr("Outputs"), tr("Routing"), tr("Programme guide"), tr("Events") });
    for (int i = 0; i < m_nav->count(); i++) m_nav->item(i)->setSizeHint({ 0, 32 });
    m_pages = new QStackedWidget;
    m_in = new ChannelPage(this, true);
    m_out = new ChannelPage(this, false);
    m_pages->addWidget(overviewPage());
    m_pages->addWidget(m_in);
    m_pages->addWidget(m_out);
    m_pages->addWidget(routingPage());
    m_pages->addWidget(guidePage());
    m_pages->addWidget(eventsPage());
    auto *centre = new QWidget;
    auto *row = new QHBoxLayout(centre);
    row->setContentsMargins(0, 0, 6, 0);
    row->addWidget(m_nav);
    row->addWidget(m_pages, 1);
    setCentralWidget(centre);
    connect(m_nav, &QListWidget::currentRowChanged, this, [this](int i) { m_pages->setCurrentIndex(i); m_lastEvent = -1; m_matrixSig.clear(); if (i == 4) guide(); poll(); });
    m_nav->setCurrentRow(0);

    QMenu *f = menuBar()->addMenu(tr("&File"));
    f->addAction(tr("&Connect to a service ..."), this, &MainWindow::connectRemote);
    f->addAction(tr("Use the engine of this &program"), this, [this] { if (!m_backend || !m_backend->local()) openLocal(); });
    f->addSeparator();
    f->addAction(tr("Save a &backup ..."), this, [this] {
        const QString p = QFileDialog::getSaveFileName(this, tr("Backup"), "tsremux-config.json", "JSON (*.json)");
        if (p.isEmpty() || !m_backend) return;
        m_backend->get("/api/config", [this, p](const Answer &a) { QFile q(p); if (a.ok() && q.open(QIODevice::WriteOnly) && q.write(a.raw) == a.raw.size()) { q.setPermissions(QFile::ReadOwner | QFile::WriteOwner); note(tr("The backup contains the keys: keep it in a safe place.")); } else fail(a.ok() ? q.errorString() : a.error()); }, "secrets=1");
    });
    f->addAction(tr("&Restore a backup ..."), this, [this] {
        const QString p = QFileDialog::getOpenFileName(this, tr("Restore"), {}, "JSON (*.json)");
        QFile q(p);
        if (p.isEmpty() || !m_backend) return;
        if (!q.open(QIODevice::ReadOnly)) { fail(q.errorString()); return; }
        if (QMessageBox::question(this, tr("Restore"), tr("All present channels are replaced by those of the file. Go on?")) != QMessageBox::Yes) return;
        m_backend->request("PUT", "/api/config", {}, q.readAll(), [this](const Answer &a) { if (a.ok()) note(tr("Replaced")); else fail(a.error()); poll(); });
    });
    f->addSeparator();
    f->addAction(tr("&Quit"), QKeySequence::Quit, this, &QWidget::close);
    QMenu *t = menuBar()->addMenu(tr("&Engine"));
    t->addAction(tr("&Settings ..."), this, [this] { if (m_backend) m_backend->get("/api/system", [this](const Answer &a) { if (a.ok()) (new SettingsDialog(context(), a.json.toObject(), this))->open(); else fail(a.error()); }); });
    QAction *web = t->addAction(tr("&Administer this program in a web browser, too"));
    web->setCheckable(true);
    web->setChecked(QSettings().value("web", false).toBool());
    connect(web, &QAction::triggered, this, [this, web](bool on) {
        if (on) {
            bool ok;
            const QString p = QInputDialog::getText(this, tr("Web administration"), tr("Password for the user \"admin\" (at least 8 characters):"), QLineEdit::Password, {}, &ok);
            if (!ok || p.size() < 8) { web->setChecked(false); if (ok) fail(tr("The password is too short.")); return; }
            if (m_backend && m_backend->local()) m_backend->send("POST", "/api/users", O{ { "name", "admin" }, { "role", "admin" }, { "password", p } }, [this, p](const Answer &a) { if (a.status == 409) m_backend->send("PUT", "/api/users/admin", O{ { "password", p } }, {}); else if (!a.ok()) fail(a.error()); });
        }
        QSettings().setValue("web", on);
        QMessageBox::information(this, tr("Web administration"), tr("This takes effect at the next start of the program."));
    });
    menuBar()->addMenu(tr("&Help"))->addAction(tr("&About"), this, [this] { QMessageBox::about(this, "TS Remultiplexer", tr("<b>TS Remultiplexer %1</b><p>Remultiplexing of MPEG-2 transport streams with monitoring by ETSI TR 101 290.").arg(tsr_version())); });
    m_where = new QLabel;
    statusBar()->addPermanentWidget(m_where);
    connect(&m_timer, &QTimer::timeout, this, &MainWindow::poll);
    m_timer.start(1000);
    resize(1180, 760);
    restoreGeometry(QSettings().value("geometry").toByteArray());
}

MainWindow::~MainWindow() { delete m_backend; }

void MainWindow::fail(const QString &t) { auto *m = new QMessageBox(QMessageBox::Warning, windowTitle(), t, QMessageBox::Ok, this); m->setTextFormat(Qt::PlainText); m->setAttribute(Qt::WA_DeleteOnClose); m->open(); }
void MainWindow::note(const QString &t) { statusBar()->showMessage(t, 6000); }

void MainWindow::use(Backend *b)
{
    delete m_backend;
    m_backend = b;
    m_hist.clear();
    m_status = {};
    m_waiting = false;
    m_lastEvent = -1;
    m_in->clear();
    m_out->clear();
    b->get("/api/schema", [this](const Answer &a) { m_schema = a.json.toObject(); });
    poll();
}

bool MainWindow::openLocal()
{
    const QString d = qEnvironmentVariable("TSREMUX_DATA", QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation));
    QString err;
    Backend *b = LocalBackend::open(QDir::toNativeSeparators(d), QSettings().value("web", false).toBool(), &err, this);
    if (!b) { fail(tr("The engine does not start: %1").arg(err)); return false; }
    use(b);
    return true;
}

void MainWindow::connectRemote()
{
    auto *d = new QDialog(this);
    d->setAttribute(Qt::WA_DeleteOnClose);
    d->setWindowTitle(tr("Connect to a service"));
    auto *l = new QFormLayout(d);
    auto *u = new QLineEdit(QSettings().value("remote", "http://localhost:8080").toString()), *n = new QLineEdit(QSettings().value("user", "admin").toString()), *p = new QLineEdit;
    p->setEchoMode(QLineEdit::Password);
    u->setMinimumWidth(280);
    auto *err = new QLabel;
    err->setTextFormat(Qt::PlainText);
    err->setWordWrap(true);
    err->setStyleSheet("color: #dc3c3d;");
    auto *b = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    b->button(QDialogButtonBox::Ok)->setText(tr("Connect"));
    l->addRow(tr("Address"), u);
    l->addRow(tr("User"), n);
    l->addRow(tr("Password"), p);
    l->addRow(err);
    l->addRow(b);
    p->setFocus();
    connect(b, &QDialogButtonBox::rejected, d, &QDialog::reject);
    connect(b, &QDialogButtonBox::accepted, d, [=] {
        QString a = u->text().trimmed();
        while (a.endsWith('/')) a.chop(1);
        if (!a.contains("://")) a.prepend("http://");
        auto *r = new RemoteBackend(a, this);
        const QByteArray known = QSettings().value("cert/" + QUrl(a).host()).toByteArray();
        r->trust(known);
        d->setEnabled(false);
        r->login(n->text(), p->text(), [=](const QString &e) {
            d->setEnabled(true);
            if (e.isEmpty()) { QSettings().setValue("remote", a); QSettings().setValue("user", n->text()); d->accept(); use(r); return; }
            const QByteArray c = r->offered();
            r->deleteLater();
            /* a certificate that no authority has signed: the user decides, and any change is noticed later */
            if (!c.isEmpty() && c != known && QMessageBox::warning(d, tr("Certificate"), tr("The certificate of the service is not trusted. Its SHA-256 fingerprint is\n\n%1\n\n%2Compare it with that of the service. Trust it?").arg(QString::fromLatin1(c), known.isEmpty() ? QString() : tr("It differs from the one you trusted before!\n\n")), QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes) {
                QSettings().setValue("cert/" + QUrl(a).host(), c);
                err->setText(tr("Trusted. Connect again."));
            } else err->setText(e);
        });
    });
    d->open();
}

void MainWindow::poll()
{
    if (!m_backend || m_waiting) return;
    m_waiting = true;
    m_backend->get("/api/status", [this](const Answer &a) {
        m_waiting = false;
        if (a.ok()) { apply(a.json.toObject()); return; }
        m_where->setText(a.status == 401 ? tr("The session has ended: connect again") : a.error());
        if (a.status == 401 && !m_backend->local()) { m_backend->deleteLater(); m_backend = nullptr; connectRemote(); }
    });
}

void MainWindow::apply(const O &o)
{
    m_status = o;
    double in = 0, out = 0;
    int ie = 0, io = 0, oe = 0, oo = 0;
    auto keep = [this](const QString &k, double v) { QVector<double> &h = m_hist[k]; h << v; if (h.size() > 180) h.removeFirst(); };
    for (const QJsonValue &v : o["inputs"].toArray()) { const O i = v.toObject(); keep("in:" + s(i, "id"), i["bitrate"].toDouble()); in += i["bitrate"].toDouble(); ie += i["enabled"].toBool(); io += i["enabled"].toBool() && i["receiving"].toBool(); }
    for (const QJsonValue &v : o["outputs"].toArray()) { const O i = v.toObject(); keep("out:" + s(i, "id"), i["bitrate"].toDouble()); out += i["bitrate"].toDouble(); oe += i["enabled"].toBool(); oo += i["enabled"].toBool() && i["destinations_ok"].toBool() && !i["overflow"].toBool(); }
    keep("in", in);
    keep("out", out);
    m_where->setText(tr("%1 on %2, version %3").arg(s(o, "name"), m_backend->title(), s(o, "version")));
    const QString v[6] = { tr("%1 of %2").arg(io).arg(ie), tr("%1 of %2").arg(oo).arg(oe), rateText(in), rateText(out), QString::number(o["cpu_percent"].toDouble(), 'f', 0) + " %", QString::number(o["worker_load_percent"].toDouble(), 'f', 1) + " %" };
    for (int i = 0; i < 6; i++) m_tiles[i]->setText(v[i]);
    m_sumIn->setValues(m_hist["in"]);
    m_sumOut->setValues(m_hist["out"]);
    switch (m_pages->currentIndex()) {
    case 1: m_in->refresh(); break;
    case 2: m_out->refresh(); break;
    case 3: routing(); break;
    case 5: events(); break;
    default: break;
    }
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    int run = 0;
    for (const QJsonValue &v : m_status["outputs"].toArray()) run += v.toObject()["enabled"].toBool();
    if (m_backend && m_backend->local() && run && !qEnvironmentVariableIsSet("TSREMUX_TEST")
        && QMessageBox::question(this, tr("Quit"), tr("%n output(s) of this program end with it. Quit?", nullptr, run)) != QMessageBox::Yes) { e->ignore(); return; }
    QSettings().setValue("geometry", saveGeometry());
    e->accept();
}

/* ---------------------------------------------------------------- pages */

QWidget *MainWindow::overviewPage()
{
    auto *w = new QWidget;
    auto *g = new QGridLayout(w);
    const QString l[6] = { tr("Inputs receiving"), tr("Outputs sending"), tr("Coming in"), tr("Going out"), tr("Processor (100 % is one core)"), tr("Busiest worker") };
    for (int i = 0; i < 6; i++) {
        auto *b = new QFrame;
        b->setFrameShape(QFrame::StyledPanel);
        auto *v = new QVBoxLayout(b);
        auto *t = new QLabel(l[i]);
        QPalette dim = t->palette();
        QColor c = dim.color(QPalette::WindowText);
        c.setAlpha(170);
        dim.setColor(QPalette::WindowText, c);
        t->setPalette(dim);
        m_tiles[i] = new QLabel(QString::fromUtf8("\xE2\x80\x93"));
        QFont f = m_tiles[i]->font();
        f.setPointSizeF(f.pointSizeF() * 1.7);
        f.setBold(true);
        m_tiles[i]->setFont(f);
        v->addWidget(t);
        v->addWidget(m_tiles[i]);
        g->addWidget(b, i / 3, i % 3);
    }
    m_sumIn = new RateChart;
    m_sumOut = new RateChart;
    g->addWidget(new QLabel(tr("All inputs, last three minutes")), 2, 0, 1, 3);
    g->addWidget(m_sumIn, 3, 0, 1, 3);
    g->addWidget(new QLabel(tr("All outputs, last three minutes")), 4, 0, 1, 3);
    g->addWidget(m_sumOut, 5, 0, 1, 3);
    g->setRowStretch(3, 1);
    g->setRowStretch(5, 1);
    return w;
}

QWidget *MainWindow::routingPage()
{
    auto *w = new QWidget;
    auto *v = new QVBoxLayout(w);
    v->addWidget(new QLabel(tr("Services of the inputs against the outputs. A mark puts the service into the output.")));
    m_matrix = new QTableWidget;
    m_matrix->setSelectionMode(QAbstractItemView::NoSelection);
    v->addWidget(m_matrix, 1);
    connect(m_matrix, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *i) {
        const bool on = i->checkState() == Qt::Checked;
        const QString out = m_matrix->horizontalHeaderItem(i->column())->data(Qt::UserRole).toString(), in = m_matrix->verticalHeaderItem(i->row())->data(Qt::UserRole).toString();
        const int sid = m_matrix->verticalHeaderItem(i->row())->data(Qt::UserRole + 1).toInt();
        const bool first = m_matrix->verticalHeaderItem(i->row())->data(Qt::UserRole + 2).toBool();
        m_backend->get("/api/outputs/" + out, [=](const Answer &a) {
            QJsonArray l;
            for (const QJsonValue &x : a.json.toObject()["services"].toArray()) { const O o = x.toObject(); if (!on && s(o, "input") == in && (o["program"].toInt() == sid || (first && !o["program"].toInt()))) continue; l.append(o); }
            if (on) { O o = blankObject(fieldsAt(m_schema, { "output", "services" })); o["input"] = in; o["program"] = sid; l.append(o); }
            m_backend->send("PATCH", "/api/outputs/" + out, O{ { "services", l } }, [this](const Answer &b) { m_matrixSig.clear(); if (!b.ok()) fail(b.error()); poll(); });
        });
    });
    return w;
}

void MainWindow::routing()
{
    struct Row { QString in, name; int sid; bool first; };
    QList<Row> rows;
    QString sig;
    for (const QJsonValue &x : m_status["inputs"].toArray()) { bool first = true; for (const QJsonValue &p : x.toObject()["programs"].toArray()) { const O g = p.toObject(); rows << Row{ s(x.toObject(), "id"), (s(g, "name").isEmpty() ? tr("Service") : s(g, "name")) + QString(" (%1, %2)").arg(g["sid"].toInt()).arg(s(x.toObject(), "name")), g["sid"].toInt(), first }; first = false; } }
    const QJsonArray outs = m_status["outputs"].toArray();
    for (const Row &r : rows) sig += r.in + r.name + ";";
    for (const QJsonValue &x : outs) { sig += s(x.toObject(), "id") + s(x.toObject(), "name") + ":"; for (const QJsonValue &v : x.toObject()["services"].toArray()) sig += s(v.toObject(), "input") + QString::number(v.toObject()["program"].toInt()) + ","; }
    if (sig == m_matrixSig) return;
    m_matrixSig = sig;
    QSignalBlocker b(m_matrix);
    m_matrix->clear();
    m_matrix->setRowCount(int(rows.size()));
    m_matrix->setColumnCount(int(outs.size()));
    for (int r = 0; r < rows.size(); r++) { auto *h = new QTableWidgetItem(rows[r].name); h->setData(Qt::UserRole, rows[r].in); h->setData(Qt::UserRole + 1, rows[r].sid); h->setData(Qt::UserRole + 2, rows[r].first); m_matrix->setVerticalHeaderItem(r, h); }
    for (int c = 0; c < outs.size(); c++) {
        const O o = outs[c].toObject();
        auto *h = new QTableWidgetItem(s(o, "name"));
        h->setData(Qt::UserRole, s(o, "id"));
        m_matrix->setHorizontalHeaderItem(c, h);
        const bool pass = s(o, "mode") == "passthrough";
        for (int r = 0; r < rows.size(); r++) {
            bool on = pass;
            for (const QJsonValue &v : o["services"].toArray()) if (s(v.toObject(), "input") == rows[r].in && v.toObject()["program"].toInt() == rows[r].sid) on = true;
            auto *i = new QTableWidgetItem;
            i->setFlags(pass ? Qt::NoItemFlags : Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
            i->setCheckState(on ? Qt::Checked : Qt::Unchecked);
            m_matrix->setItem(r, c, i);
        }
    }
    m_matrix->resizeColumnsToContents();
}

QWidget *MainWindow::guidePage()
{
    auto *w = new QWidget;
    auto *v = new QVBoxLayout(w);
    auto *bar = new QToolBar;
    bar->setToolButtonStyle(Qt::ToolButtonTextOnly);
    bar->addAction(tr("Import XMLTV ..."), this, [this] {
        const QString p = QFileDialog::getOpenFileName(this, tr("Import XMLTV"), {}, "XMLTV (*.xml *.xmltv);;*");
        QFile f(p);
        if (p.isEmpty() || !m_backend) return;
        if (!f.open(QIODevice::ReadOnly)) { fail(f.errorString()); return; }
        m_backend->request("POST", "/api/epg/import", {}, f.readAll(), [this](const Answer &a) { if (a.ok()) note(tr("%1 events imported").arg(a.json.toObject()["events"].toInt())); else fail(a.error()); guide(); });
    });
    bar->addAction(tr("Add an event ..."), this, [this] {
        auto *d = new QDialog(this);
        d->setAttribute(Qt::WA_DeleteOnClose);
        d->setWindowTitle(tr("Add an event"));
        auto *l = new QFormLayout(d);
        const QString key = m_chans->currentItem() ? m_chans->currentItem()->data(0, Qt::UserRole).toString() : QString();
        auto *c = new QLineEdit(key.startsWith("ch:") ? key.mid(3) : QString()), *t = new QLineEdit, *sub = new QLineEdit, *lang = new QLineEdit("eng");
        auto *st = new QDateTimeEdit(QDateTime::currentDateTime());
        auto *len = new QSpinBox;
        auto *txt = new QPlainTextEdit;
        st->setCalendarPopup(true);
        len->setRange(1, 1440);
        len->setValue(60);
        l->addRow(tr("Channel"), c); l->addRow(tr("Start"), st); l->addRow(tr("Minutes"), len); l->addRow(tr("Title"), t); l->addRow(tr("Short text"), sub); l->addRow(tr("Language"), lang); l->addRow(tr("Description"), txt);
        auto *b = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        l->addRow(b);
        connect(b, &QDialogButtonBox::rejected, d, &QDialog::reject);
        connect(b, &QDialogButtonBox::accepted, d, [=] {
            m_backend->send("POST", "/api/epg/events", O{ { "channel", c->text() }, { "start", st->dateTime().toUTC().toString("yyyy-MM-ddTHH:mm:ssZ") }, { "duration", len->value() * 60 }, { "title", t->text() }, { "subtitle", sub->text() }, { "lang", lang->text() }, { "description", txt->toPlainText() } },
                            [=](const Answer &a) { if (a.ok()) { d->accept(); guide(); } else fail(a.error()); });
        });
        d->open();
    });
    bar->addAction(tr("Delete the event"), this, [this] {
        const QString key = m_chans->currentItem() ? m_chans->currentItem()->data(0, Qt::UserRole).toString() : QString();
        if (!key.startsWith("ch:") || !m_guide->currentItem()) { note(tr("Only events of guide channels can be deleted.")); return; }
        m_backend->request("DELETE", "/api/epg/events", "channel=" + enc(key.mid(3)) + "&id=" + m_guide->currentItem()->data(1, Qt::UserRole).toString(), {}, [this](const Answer &a) { if (!a.ok()) fail(a.error()); guide(); });
    });
    bar->addAction(tr("Refresh"), this, [this] { guide(); });
    v->addWidget(bar);
    m_chans = makeTree({ tr("Channel"), tr("Events"), tr("Until") }, { 1 });
    m_guide = makeTree({ tr("Start"), tr("Minutes"), tr("Event"), tr("Description") }, { 1 });
    auto *sp = new QSplitter;
    sp->addWidget(m_chans);
    sp->addWidget(m_guide);
    sp->setStretchFactor(0, 1);
    sp->setStretchFactor(1, 3);
    v->addWidget(sp, 1);
    connect(m_chans, &QTreeWidget::currentItemChanged, this, [this] { guideEvents(); });
    return w;
}

void MainWindow::guide()
{
    if (!m_backend) return;
    m_backend->get("/api/epg/channels", [this](const Answer &a) {
        QList<QStringList> r;
        QStringList k;
        for (const QJsonValue &v : a.json.toArray()) { const O c = v.toObject(); const bool own = s(c, "source") == "channel"; r << QStringList{ own ? (s(c, "name").isEmpty() ? s(c, "channel") : s(c, "name")) : tr("%1, service %2 (input)").arg(s(c, "input")).arg(c["sid"].toInt()), n(c, "events"), s(c, "last").isEmpty() ? QString() : when(s(c, "last")) }; k << s(c, "key"); }
        fillTree(m_chans, r, k);
        guideEvents();
    });
}

void MainWindow::guideEvents()
{
    if (!m_chans->currentItem()) { m_guide->clear(); return; }
    const QString key = m_chans->currentItem()->data(0, Qt::UserRole).toString();
    m_backend->get("/api/epg/events", [this](const Answer &a) {
        QList<QStringList> r;
        QStringList k, ids;
        for (const QJsonValue &v : a.json.toArray()) { const O e = v.toObject(); r << QStringList{ when(s(e, "start")), QString::number(e["duration"].toInt() / 60), s(e, "title"), s(e, "subtitle").isEmpty() ? s(e, "description").left(200) : s(e, "subtitle") }; k << s(e, "start"); ids << QString::number(e["id"].toInt()); }
        fillTree(m_guide, r, k, [&](QTreeWidgetItem *w, int i) { w->setData(1, Qt::UserRole, ids[i]); });
    }, "key=" + enc(key));
}

QWidget *MainWindow::eventsPage()
{
    auto *w = new QWidget;
    auto *v = new QVBoxLayout(w);
    m_level = new QComboBox;
    m_level->addItems({ tr("All events"), tr("Warnings and errors"), tr("Errors only") });
    m_level->setMaximumWidth(220);
    connect(m_level, &QComboBox::currentIndexChanged, this, [this] { m_lastEvent = -1; m_log->clear(); events(); });
    m_log = makeTree({ tr("Time"), tr("Level"), tr("Source"), tr("Event") });
    v->addWidget(m_level);
    v->addWidget(m_log, 1);
    return w;
}

void MainWindow::events()
{
    const qint64 seq = qint64(m_status["event_seq"].toDouble());
    if (!m_backend || seq == m_lastEvent) return;
    m_lastEvent = seq;
    m_backend->get("/api/events", [this](const Answer &a) {
        const QJsonArray l = a.json.toArray();
        QList<QStringList> r;
        QStringList k, lv;
        const int want = m_level->currentIndex();
        for (int i = int(l.size()) - 1; i >= 0; i--) {
            const O e = l[i].toObject();
            const QString x = s(e, "level");
            if ((want == 1 && x != "warning" && x != "error") || (want == 2 && x != "error")) continue;
            r << QStringList{ when(s(e, "time")), x, s(e, "source"), s(e, "text") };
            k << QString::number(qint64(e["seq"].toDouble()));
            lv << x;
        }
        fillTree(m_log, r, k, [&](QTreeWidgetItem *w, int i) { w->setIcon(1, markIcon(lv[i] == "error" ? Mark::Bad : lv[i] == "warning" ? Mark::Warn : lv[i] == "info" ? Mark::Good : Mark::Off)); });
    }, "limit=500");
}
