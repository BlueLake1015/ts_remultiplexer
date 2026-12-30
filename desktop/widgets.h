// Forms on JSON objects, lists of such objects, a chart of bit rates, small helpers.
#pragma once
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QListWidget>
#include <QStyledItemDelegate>
#include <QTreeWidget>
#include <QVector>
#include <QWidget>
#include <functional>

class QFormLayout;
class QLabel;
class QPushButton;

struct Field {
    enum Type { Text, Int, Bool, Enum, Pid, Pids, Area, Secret };
    QString key, label;
    Type type = Text;
    QList<QPair<QVariant, QString>> options;             // Enum
    QString placeholder;                                 // Int, Pid: shown for 0
    std::function<QString(const QJsonObject &)> hint;
    std::function<bool(const QJsonObject &)> when;
    double scale = 1;                                    // Int: value = shown * scale
};

class Form : public QWidget {
    Q_OBJECT
public:
    explicit Form(const QList<Field> &fields, QWidget *parent = nullptr);
    void setObject(const QJsonObject &o);
    QJsonObject object() const { return m_obj; }
    bool valid() const { return m_bad.isEmpty(); }
    QWidget *editor(const QString &key) const { return m_edit.value(key); }
signals:
    void changed();
private:
    void store(const QString &key, const QJsonValue &v);
    void refresh();
    QList<Field> m_fields;
    QJsonObject m_obj;
    QHash<QString, QWidget *> m_edit;
    QHash<QString, QLabel *> m_hint;
    QSet<QString> m_bad;
    QFormLayout *m_lay;
    bool m_loading = false;
};

// A list on the left, the properties of the selected entry on the right.
class ListEditor : public QWidget {
    Q_OBJECT
public:
    ListEditor(std::function<QString(const QJsonObject &, int)> title, QWidget *body, std::function<void(const QJsonObject &)> load,
               std::function<QJsonObject(const QJsonObject &)> save, std::function<QJsonObject()> make, QWidget *parent = nullptr);
    void setArray(const QJsonArray &a);
    QJsonArray array();
    void append(const QJsonObject &o);
    void retitle();
    int count() const { return m_items.size(); }
    void setMinimum(int n) { m_min = n; }
signals:
    void countChanged();
private:
    void select(int row);
    void keep();
    void update();
    std::function<QString(const QJsonObject &, int)> m_title;
    std::function<void(const QJsonObject &)> m_load;
    std::function<QJsonObject(const QJsonObject &)> m_save;
    QList<QJsonObject> m_items;
    QListWidget *m_list;
    QWidget *m_body;
    QPushButton *m_del, *m_up, *m_down;
    int m_row = -1, m_min = 0;
};

class RateChart : public QWidget {
    Q_OBJECT
public:
    explicit RateChart(QWidget *parent = nullptr);
    void setValues(const QVector<double> &v) { m_v = v; QWidget::update(); }
    QSize sizeHint() const override { return {400, 130}; }
protected:
    void paintEvent(QPaintEvent *) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void leaveEvent(QEvent *) override { m_x = -1; QWidget::update(); }
private:
    QVector<double> m_v;
    int m_x = -1;
};

// Draws the values stored under SparkRole as a small line.
class SparkDelegate : public QStyledItemDelegate {
public:
    enum { SparkRole = Qt::UserRole + 7 };
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter *p, const QStyleOptionViewItem &o, const QModelIndex &i) const override;
};

QString rateText(double bits);
QString hexText(int n, int digits = 4);
enum class Mark { Good, Warn, Bad, Off };
QIcon markIcon(Mark m);
void setMark(QTreeWidgetItem *i, int column, Mark m, const QString &text);
int parsePid(const QString &s, bool *ok);
// Brings the rows of a list up to date without losing selection and position.
void fillTree(QTreeWidget *t, const QList<QStringList> &rows, const QStringList &keys, const std::function<void(QTreeWidgetItem *, int)> &more = {});
QTreeWidget *makeTree(const QStringList &columns, const QList<int> &right = {});
