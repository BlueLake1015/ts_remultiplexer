#include "widgets.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QVBoxLayout>
#include <cmath>

/* ----------------------------------------------------------------- text */

QString rateText(double b)
{
    if (b <= 0) return "0";
    if (b >= 1e9) return QString::number(b / 1e9, 'f', 2) + " Gbit/s";
    if (b >= 1e6) return QString::number(b / 1e6, 'f', b >= 1e8 ? 0 : 2) + " Mbit/s";
    return QString::number(b / 1e3, 'f', b >= 1e5 ? 0 : 1) + " kbit/s";
}

QString hexText(int n, int digits) { return "0x" + QString::number(n, 16).toUpper().rightJustified(digits, '0'); }

int parsePid(const QString &s, bool *ok)
{
    const QString t = s.trimmed();
    const int v = t.startsWith("0x", Qt::CaseInsensitive) ? t.mid(2).toInt(ok, 16) : t.toInt(ok, 10);
    if (*ok && (v < 0 || v > 8191)) *ok = false;
    return v;
}

QIcon markIcon(Mark m)
{
    static QHash<int, QIcon> cache;
    QIcon &i = cache[int(m)];
    if (!i.isNull()) return i;
    static const QColor c[] = { QColor(0x0a, 0xac, 0x23), QColor(0xfb, 0xb3, 0x15), QColor(0xdc, 0x3c, 0x3d), QColor(0x8a, 0x8f, 0x96) };
    static const char *const sign[] = { "\xE2\x9C\x93", "!", "\xC3\x97", "\xE2\x80\x93" };
    for (int s : { 16, 32 }) {
        QPixmap p(s, s);
        p.fill(Qt::transparent);
        QPainter q(&p);
        q.setRenderHint(QPainter::Antialiasing);
        q.setPen(Qt::NoPen);
        q.setBrush(c[int(m)]);
        q.drawEllipse(QRectF(1, 1, s - 2, s - 2));
        QFont f = q.font();
        f.setPixelSize(s * 11 / 16);
        f.setBold(true);
        q.setFont(f);
        q.setPen(m == Mark::Warn ? QColor(0x19, 0x19, 0x19) : Qt::white);
        q.drawText(QRect(0, 0, s, s), Qt::AlignCenter, QString::fromUtf8(sign[int(m)]));
        i.addPixmap(p);
    }
    return i;
}

void setMark(QTreeWidgetItem *i, int col, Mark m, const QString &text) { i->setIcon(col, markIcon(m)); i->setText(col, text); }

QTreeWidget *makeTree(const QStringList &columns, const QList<int> &right)
{
    auto *t = new QTreeWidget;
    t->setHeaderLabels(columns);
    t->setRootIsDecorated(false);
    t->setAlternatingRowColors(true);
    t->setUniformRowHeights(true);
    t->setAllColumnsShowFocus(true);
    t->header()->setStretchLastSection(true);
    for (int c : right) t->headerItem()->setTextAlignment(c, Qt::AlignRight | Qt::AlignVCenter);
    t->setProperty("right", QVariant::fromValue(right));
    return t;
}

void fillTree(QTreeWidget *t, const QList<QStringList> &rows, const QStringList &keys, const std::function<void(QTreeWidgetItem *, int)> &more)
{
    const bool first = t->topLevelItemCount() == 0;
    const QList<int> right = t->property("right").value<QList<int>>();
    QHash<QString, QTreeWidgetItem *> have;
    for (int i = 0; i < t->topLevelItemCount(); i++) have.insert(t->topLevelItem(i)->data(0, Qt::UserRole).toString(), t->topLevelItem(i));
    for (int i = 0; i < rows.size(); i++) {
        QTreeWidgetItem *w = have.take(keys[i]);
        if (!w) {
            w = new QTreeWidgetItem;
            w->setData(0, Qt::UserRole, keys[i]);
            for (int c : right) w->setTextAlignment(c, Qt::AlignRight | Qt::AlignVCenter);
            t->insertTopLevelItem(qMin(i, t->topLevelItemCount()), w);
        } else if (t->indexOfTopLevelItem(w) != i) {
            const bool sel = w == t->currentItem();
            QSignalBlocker b(t);
            t->takeTopLevelItem(t->indexOfTopLevelItem(w));
            t->insertTopLevelItem(i, w);
            if (sel) t->setCurrentItem(w);
        }
        for (int c = 0; c < rows[i].size(); c++) if (w->text(c) != rows[i][c]) w->setText(c, rows[i][c]);
        if (more) more(w, i);
    }
    qDeleteAll(have);
    /* columns grow with their contents, but do not jump back */
    for (int c = 0; c + 1 < t->columnCount() && !rows.isEmpty(); c++) {
        const int was = t->columnWidth(c);
        t->resizeColumnToContents(c);
        const int now = qMin(t->columnWidth(c) + 8, 420);
        t->setColumnWidth(c, first ? now : qMax(was, now));
    }
}

/* ----------------------------------------------------------------- form */

Form::Form(const QList<Field> &fields, QWidget *parent) : QWidget(parent), m_fields(fields)
{
    m_lay = new QFormLayout(this);
    m_lay->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    for (const Field &f : fields) {
        QWidget *w = nullptr;
        const QString key = f.key;
        auto bad = [this, key](QWidget *e, bool b) {
            if (b) m_bad.insert(key); else m_bad.remove(key);
            e->setStyleSheet(b ? "border: 1px solid #dc3c3d;" : "");
        };
        if (f.type == Field::Bool) {
            auto *c = new QCheckBox(f.label);
            connect(c, &QCheckBox::toggled, this, [=](bool on) { store(key, on); });
            w = c;
        } else if (f.type == Field::Enum) {
            auto *c = new QComboBox;
            for (const auto &o : f.options) c->addItem(o.second, o.first);
            connect(c, &QComboBox::currentIndexChanged, this, [=](int i) { if (i >= 0) store(key, QJsonValue::fromVariant(c->itemData(i))); });
            w = c;
        } else if (f.type == Field::Area) {
            auto *e = new QPlainTextEdit;
            e->setPlaceholderText(f.placeholder);
            e->setFixedHeight(70);
            e->setTabChangesFocus(true);
            connect(e, &QPlainTextEdit::textChanged, this, [=] { store(key, e->toPlainText()); });
            w = e;
        } else {
            auto *e = new QLineEdit;
            e->setPlaceholderText(f.placeholder);
            if (f.type == Field::Secret) e->setEchoMode(QLineEdit::Password);
            const Field ff = f;
            connect(e, &QLineEdit::textChanged, this, [=](const QString &t) {
                if (m_loading) return;
                if (ff.type == Field::Text || ff.type == Field::Secret) { store(key, t); return; }
                bool ok = true;
                if (ff.type == Field::Pids) {
                    QJsonArray a;
                    for (const QString &s : t.split(QRegularExpression("[\\s,;]+"), Qt::SkipEmptyParts)) { bool k; a.append(parsePid(s, &k)); ok = ok && k; }
                    bad(e, !ok);
                    if (ok) store(key, a);
                } else {
                    double v = 0;
                    if (t.trimmed().isEmpty()) ok = !ff.placeholder.isNull();
                    else if (ff.type == Field::Pid) v = parsePid(t, &ok);
                    else v = t.toDouble(&ok) * ff.scale;
                    bad(e, !ok);
                    if (ok) store(key, qint64(std::llround(v)));
                }
            });
            w = e;
        }
        w->setObjectName(key);
        m_edit.insert(key, w);
        auto *box = new QWidget;
        auto *v = new QVBoxLayout(box);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(2);
        v->addWidget(w);
        if (f.hint) {
            auto *h = new QLabel;
            h->setWordWrap(true);
            QPalette p = h->palette();
            QColor c = p.color(QPalette::WindowText);
            c.setAlpha(165);
            p.setColor(QPalette::WindowText, c);
            h->setPalette(p);
            v->addWidget(h);
            m_hint.insert(key, h);
        }
        auto *l = new QLabel(f.type == Field::Bool ? QString() : f.label);
        l->setBuddy(w);
        m_lay->addRow(l, box);
    }
}

void Form::store(const QString &key, const QJsonValue &v)
{
    if (m_loading) return;
    m_obj[key] = v;
    refresh();
    emit changed();
}

void Form::refresh()
{
    for (int i = 0; i < m_fields.size(); i++) {
        const Field &f = m_fields[i];
        const bool show = !f.when || f.when(m_obj);
        m_lay->itemAt(i, QFormLayout::LabelRole)->widget()->setVisible(show);
        m_lay->itemAt(i, QFormLayout::FieldRole)->widget()->setVisible(show);
        if (QLabel *h = m_hint.value(f.key)) { const QString t = f.hint(m_obj); h->setText(t); h->setVisible(show && !t.isEmpty()); }
    }
}

void Form::setObject(const QJsonObject &o)
{
    m_loading = true;
    m_obj = o;
    m_bad.clear();
    for (const Field &f : m_fields) {
        QWidget *w = m_edit[f.key];
        const QJsonValue v = o.value(f.key);
        if (auto *c = qobject_cast<QCheckBox *>(w)) c->setChecked(v.toBool());
        else if (auto *c = qobject_cast<QComboBox *>(w)) {
            int i = -1;
            for (int k = 0; k < c->count(); k++) if (QJsonValue::fromVariant(c->itemData(k)) == v) i = k;
            c->setCurrentIndex(i);
        } else if (auto *e = qobject_cast<QPlainTextEdit *>(w)) e->setPlainText(v.toString());
        else if (auto *e = qobject_cast<QLineEdit *>(w)) {
            QString t;
            if (f.type == Field::Text || f.type == Field::Secret) t = v.toString();
            else if (f.type == Field::Pids) { QStringList l; for (const QJsonValue &x : v.toArray()) l << QString::number(x.toInt()); t = l.join(", "); }
            else if (v.toDouble() != 0 || f.placeholder.isNull()) t = QString::number(v.toDouble() / f.scale, 'g', 12);
            e->setText(t);
            e->setStyleSheet("");
        }
    }
    m_loading = false;
    refresh();
}

/* ---------------------------------------------------------- list editor */

ListEditor::ListEditor(std::function<QString(const QJsonObject &, int)> title, QWidget *body, std::function<void(const QJsonObject &)> load,
                       std::function<QJsonObject(const QJsonObject &)> save, std::function<QJsonObject()> make, QWidget *parent)
    : QWidget(parent), m_title(std::move(title)), m_load(std::move(load)), m_save(std::move(save)), m_body(body)
{
    auto *h = new QHBoxLayout(this);
    h->setContentsMargins(0, 0, 0, 0);
    auto *left = new QVBoxLayout, *right = new QVBoxLayout;
    m_list = new QListWidget;
    m_list->setMinimumWidth(170);
    left->addWidget(m_list);
    auto *row = new QHBoxLayout;
    auto *add = new QPushButton(tr("Add"));
    m_del = new QPushButton(tr("Remove"));
    m_up = new QPushButton(QString::fromUtf8("\xE2\x86\x91"));
    m_down = new QPushButton(QString::fromUtf8("\xE2\x86\x93"));
    m_up->setToolTip(tr("Move up"));
    m_down->setToolTip(tr("Move down"));
    for (QPushButton *b : { m_up, m_down }) b->setMaximumWidth(32);
    if (make) row->addWidget(add); else add->hide();
    for (QPushButton *b : { m_del, m_up, m_down }) row->addWidget(b);
    left->addLayout(row);
    right->addWidget(body);
    right->addStretch(1);
    h->addLayout(left, 1);
    h->addLayout(right, 3);
    connect(add, &QPushButton::clicked, this, [=] { append(make()); });
    connect(m_del, &QPushButton::clicked, this, [=] {
        if (m_row < 0) return;
        const int r = m_row;
        m_row = -1;
        m_items.removeAt(r);
        delete m_list->takeItem(r);
        select(qMin(r, int(m_items.size()) - 1));
        retitle();
        emit countChanged();
    });
    auto move = [=](int d) {
        keep();
        const int r = m_row, n = r + d;
        if (r < 0 || n < 0 || n >= m_items.size()) return;
        m_items.swapItemsAt(r, n);
        m_row = -1;
        retitle();
        m_list->setCurrentRow(n);
        select(n);
    };
    connect(m_up, &QPushButton::clicked, this, [=] { move(-1); });
    connect(m_down, &QPushButton::clicked, this, [=] { move(1); });
    connect(m_list, &QListWidget::currentRowChanged, this, &ListEditor::select);
    update();
}

void ListEditor::keep() { if (m_row >= 0 && m_row < m_items.size()) m_items[m_row] = m_save(m_items[m_row]); }

void ListEditor::select(int row)
{
    if (row == m_row) return;
    keep();
    m_row = row;
    if (row >= 0) { const QJsonObject o = m_items[row]; m_row = -1; m_load(o); m_row = row; }
    if (m_list->currentRow() != row) m_list->setCurrentRow(row);
    update();
}

void ListEditor::update()
{
    m_body->setVisible(m_row >= 0);
    m_del->setEnabled(m_row >= 0 && m_items.size() > m_min);
    m_up->setEnabled(m_row > 0);
    m_down->setEnabled(m_row >= 0 && m_row + 1 < m_items.size());
}

void ListEditor::retitle()
{
    keep();
    for (int i = 0; i < m_items.size(); i++) {
        if (i >= m_list->count()) m_list->addItem(QString());
        m_list->item(i)->setText(m_title(m_items[i], i));
    }
}

void ListEditor::setArray(const QJsonArray &a)
{
    QSignalBlocker b(m_list);
    m_row = -1;
    m_items.clear();
    m_list->clear();
    for (const QJsonValue &v : a) m_items << v.toObject();
    retitle();
    select(m_items.isEmpty() ? -1 : 0);
    update();
}

void ListEditor::append(const QJsonObject &o)
{
    keep();
    m_items << o;
    retitle();
    select(int(m_items.size()) - 1);
    emit countChanged();
}

QJsonArray ListEditor::array() { keep(); QJsonArray a; for (const QJsonObject &o : m_items) a.append(o); return a; }

/* ---------------------------------------------------------------- charts */

static QColor accent(const QPalette &p) { return p.color(QPalette::Base).lightness() < 128 ? QColor(0x33, 0x8c, 0xed) : QColor(0x25, 0x7d, 0xe0); }

static void drawLine(QPainter *p, const QRectF &r, const QVector<double> &v, int n, double max, const QColor &c)
{
    if (v.size() < 2) return;
    QPainterPath path;
    for (int i = 0; i < v.size(); i++) {
        const QPointF q(r.right() - (v.size() - 1 - i) * r.width() / (n - 1), r.bottom() - v[i] / max * r.height());
        if (i) path.lineTo(q); else path.moveTo(q);
    }
    p->setRenderHint(QPainter::Antialiasing);
    p->setBrush(Qt::NoBrush);
    p->setPen(QPen(c, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p->drawPath(path);
}

RateChart::RateChart(QWidget *parent) : QWidget(parent) { setMouseTracking(true); setMinimumHeight(110); setAccessibleName(tr("Bit rate of the last three minutes")); }
void RateChart::mouseMoveEvent(QMouseEvent *e) { m_x = int(e->position().x()); QWidget::update(); }

void RateChart::paintEvent(QPaintEvent *)
{
    const int N = 180;
    QPainter p(this);
    p.fillRect(rect(), palette().base());
    const QRectF r = QRectF(rect()).adjusted(8, 8, -8, -8);
    double top = 1000;
    for (double v : m_v) top = qMax(top, v * 1.1);
    const double e = std::pow(10, std::floor(std::log10(top)));
    top = std::ceil(top / e * 2) / 2 * e;
    QColor grid = palette().color(QPalette::Text);
    grid.setAlpha(40);
    QColor dim = palette().color(QPalette::Text);
    dim.setAlpha(170);
    for (double f : { 0.0, 0.5, 1.0 }) {
        const double y = r.bottom() - f * r.height();
        p.setPen(QPen(grid, 1));
        p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
        if (f > 0) { p.setPen(dim); p.drawText(QRectF(r.left(), y + 1, 200, 18), Qt::AlignLeft | Qt::AlignTop, rateText(top * f)); }
    }
    drawLine(&p, r, m_v, N, top, accent(palette()));
    if (m_x >= r.left() && m_x <= r.right()) {
        const int back = qRound((r.right() - m_x) / r.width() * (N - 1)), i = int(m_v.size()) - 1 - back;
        if (i >= 0 && i < m_v.size()) {
            const double x = r.right() - back * r.width() / (N - 1);
            p.setPen(QPen(dim, 1));
            p.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
            const QString t = rateText(m_v[i]) + QString::fromUtf8(" \xC2\xB7 ") + (back ? tr("%1 s ago").arg(back) : tr("now"));
            QRectF b = p.fontMetrics().boundingRect(t);
            b.setSize(b.size() + QSizeF(12, 6));
            b.moveTopLeft({ x + 8 + b.width() > r.right() ? x - 8 - b.width() : x + 8, r.top() + 2 });
            p.setBrush(palette().toolTipBase());
            p.drawRoundedRect(b, 4, 4);
            p.setPen(palette().color(QPalette::ToolTipText));
            p.drawText(b, Qt::AlignCenter, t);
        }
    }
}

void SparkDelegate::paint(QPainter *p, const QStyleOptionViewItem &o, const QModelIndex &i) const
{
    QStyledItemDelegate::paint(p, o, i);
    const QVector<double> v = i.data(SparkRole).value<QVector<double>>().mid(qMax<qsizetype>(0, i.data(SparkRole).value<QVector<double>>().size() - 60));
    double max = 1;
    for (double x : v) max = qMax(max, x * 1.05);
    p->save();
    drawLine(p, QRectF(o.rect).adjusted(6, 4, -6, -4), v, 60, max, o.state & QStyle::State_Selected ? o.palette.color(QPalette::HighlightedText) : accent(o.palette));
    p->restore();
}
