// Dialogs that change an input, an output, the settings.
#pragma once
#include "backend.h"
#include "widgets.h"
#include <QDialog>

class QLabel;
class QTabWidget;

// What the dialogs need to know about the engine besides the object itself.
struct Context {
    Backend *backend;
    QJsonObject schema;   // /api/schema
    QJsonObject status;   // the last /api/status
};

QJsonObject blankObject(const QJsonArray &fields);                      // default values
QJsonArray fieldsAt(const QJsonObject &schema, const QStringList &path); // "output", "services", ...

class EditorDialog : public QDialog {
    Q_OBJECT
public:
    EditorDialog(const Context &c, const QString &kind, const QString &id, QWidget *parent);
signals:
    void saved(const QString &id);
protected:
    virtual QJsonObject collect() = 0;
    virtual bool valid() const = 0;
    void saveNow();
    Context m_ctx;
    QString m_kind, m_id;
    QTabWidget *m_tabs;
    QLabel *m_err;
};

class InputEditor : public EditorDialog {
    Q_OBJECT
public:
    InputEditor(const Context &c, const QJsonObject &o, bool isNew, QWidget *parent);
protected:
    QJsonObject collect() override;
    bool valid() const override;
private:
    QJsonObject m_obj;
    Form *m_general, *m_red, *m_src, *m_des;
    ListEditor *m_sources, *m_keys;
};

class OutputEditor : public EditorDialog {
    Q_OBJECT
public:
    OutputEditor(const Context &c, const QJsonObject &o, bool isNew, QWidget *parent);
protected:
    QJsonObject collect() override;
    bool valid() const override;
private:
    void loadStreams(const QJsonObject &service);
    QJsonObject saveService(QJsonObject o);
    QJsonObject m_obj;
    Form *m_general, *m_timing, *m_pass, *m_ident, *m_psi, *m_psi2, *m_nit, *m_spool, *m_svc, *m_svcMore, *m_epg, *m_scr, *m_pid, *m_inj, *m_dst;
    ListEditor *m_services, *m_pids, *m_injects, *m_dests;
    QTreeWidget *m_avail, *m_streams;
    QWidget *m_remux, *m_through;
    QHash<QString, QJsonObject> m_details; // status of the inputs
    QString m_loaded;                      // which service the stream list shows
};

class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    SettingsDialog(const Context &c, const QJsonObject &o, QWidget *parent);
private:
    Context m_ctx;
};
