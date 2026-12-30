#pragma once
#include "backend.h"
#include "editors.h"
#include "widgets.h"
#include <QHash>
#include <QMainWindow>
#include <QTimer>

class QComboBox;
class QLabel;
class QListWidget;
class QStackedWidget;
class QTableWidget;
class QTabWidget;
class QToolBar;

// The list of the inputs or outputs and, below it, everything about the selected one.
class ChannelPage : public QWidget {
    Q_OBJECT
public:
    ChannelPage(class MainWindow *w, bool input);
    void refresh();
    void clear();
    QString current() const;
    void select(const QString &id);
private:
    void edit(bool isNew);
    void remove();
    void detail(const QJsonObject &o);
    void tables();
    MainWindow *m_win;
    bool m_input;
    QTreeWidget *m_list, *m_services, *m_pids, *m_tr, *m_tables, *m_ends, *m_events;
    QTabWidget *m_tabs;
    RateChart *m_chart;
    QList<QAction *> m_need;
    QString m_tablesOf;
    bool m_busy = false;
};

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow();
    ~MainWindow() override;
    bool openLocal();
    void connectRemote();
    Backend *backend() const { return m_backend; }
    Context context() const { return { m_backend, m_schema, m_status }; }
    const QJsonObject &status() const { return m_status; }
    QVector<double> history(const QString &key) const { return m_hist.value(key); }
    void poll();
    void fail(const QString &text);
    void note(const QString &text);
protected:
    void closeEvent(QCloseEvent *e) override;
private:
    void use(Backend *b);
    void apply(const QJsonObject &o);
    void routing();
    void guide();
    void guideEvents();
    void events();
    QWidget *overviewPage();
    QWidget *routingPage();
    QWidget *guidePage();
    QWidget *eventsPage();
    Backend *m_backend = nullptr;
    QJsonObject m_schema, m_status;
    QHash<QString, QVector<double>> m_hist;
    QTimer m_timer;
    bool m_waiting = false;
    QListWidget *m_nav;
    QStackedWidget *m_pages;
    ChannelPage *m_in, *m_out;
    QLabel *m_tiles[6], *m_where;
    RateChart *m_sumIn, *m_sumOut;
    QTableWidget *m_matrix;
    QString m_matrixSig;
    QTreeWidget *m_chans, *m_guide, *m_log;
    QComboBox *m_level;
    qint64 m_lastEvent = -1;
};

Mark inputMark(const QJsonObject &i, QString *text);
Mark outputMark(const QJsonObject &o, QString *text);
