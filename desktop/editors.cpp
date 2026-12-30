#include "editors.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSplitter>
#include <QTabWidget>
#include <QVBoxLayout>

using O = QJsonObject;
using Options = QList<QPair<QVariant, QString>>;

QJsonObject blankObject(const QJsonArray &fields)
{
    O o;
    for (const QJsonValue &v : fields) {
        const O f = v.toObject();
        const QString t = f["type"].toString();
        o[f["name"].toString()] = t == "object" ? QJsonValue(blankObject(f["fields"].toArray())) : t == "array" || t == "integers" ? QJsonValue(QJsonArray()) : f["default"];
    }
    return o;
}

QJsonArray fieldsAt(const O &schema, const QStringList &path)
{
    QJsonArray a = schema[path.value(0)].toArray();
    for (int i = 1; i < path.size(); i++) for (const QJsonValue &v : a) if (v.toObject()["name"].toString() == path[i]) { a = v.toObject()["fields"].toArray(); break; }
    return a;
}

/* ------------------------------------------------------------- the forms */

static Field text(const QString &k, const QString &l, const QString &ph = {}) { Field f; f.key = k; f.label = l; f.placeholder = ph; return f; }
static Field typed(Field::Type t, const QString &k, const QString &l, const QString &ph = {}) { Field f = text(k, l, ph); f.type = t; return f; }
static Field choice(const QString &k, const QString &l, const Options &o) { Field f = text(k, l); f.type = Field::Enum; f.options = o; return f; }
static Field with(Field f, std::function<bool(const O &)> when, std::function<QString(const O &)> hint = {}) { f.when = std::move(when); f.hint = std::move(hint); return f; }
static Field hinted(Field f, const QString &h) { f.hint = [h](const O &) { return h; }; return f; }
static QString s(const O &o, const char *k) { return o[QLatin1String(k)].toString(); }

static QString kindOf(const O &o)
{
    const QString t = s(o, "type"), u = s(o, "url");
    if (t != "auto") return t;
    static const QRegularExpression re("^([a-z]+):", QRegularExpression::CaseInsensitiveOption), m3u("\\.m3u8?(\\?|$)", QRegularExpression::CaseInsensitiveOption), mpd("\\.mpd(\\?|$)", QRegularExpression::CaseInsensitiveOption);
    const QString c = re.match(u).captured(1).toLower();
    if (c == "http" || c == "https") return m3u.match(u).hasMatch() ? "hls" : mpd.match(u).hasMatch() ? "dash" : "http";
    return c == "rtsps" ? "rtsp" : c == "rtmps" ? "rtmp" : c;
}
static std::function<bool(const O &)> is(const QStringList &k) { return [k](const O &o) { return k.contains(kindOf(o)); }; }

static const Options &keyModes()
{
    static const Options o = { { "none", QObject::tr("None") }, { "biss1", QObject::tr("BISS mode 1 (DVB-CSA)") }, { "biss2", QObject::tr("BISS 2 mode 1 (DVB-CISSA)") }, { "biss2e", QObject::tr("BISS 2 mode E") },
        { "csa2", QObject::tr("DVB-CSA2, fixed keys") }, { "csa3", QObject::tr("DVB-CSA3, fixed keys") }, { "cissa", QObject::tr("DVB-CISSA, fixed keys") }, { "aes-cbc", QObject::tr("AES-CBC, fixed keys") } };
    return o;
}

static QList<Field> keyFields(bool sending, bool csa3)
{
    auto used = [](const O &o) { return s(o, "mode") != "none"; };
    auto two = [](const O &o) { return QStringList{ "csa2", "csa3", "cissa", "aes-cbc" }.contains(s(o, "mode")); };
    QList<Field> l;
    l << with(choice("mode", QObject::tr("Method"), keyModes()), {}, [csa3](const O &o) { return s(o, "mode") == "csa3" && !csa3 ? QObject::tr("Needs a licensed cipher module, see the settings") : QString(); });
    l << with(text("even_key", QObject::tr("Key (even)")), used, [](const O &o) {
        static const QHash<QString, QString> h = { { "biss1", QObject::tr("12 digits, or 16 with checksums") }, { "biss2", QObject::tr("32 digits") }, { "biss2e", QObject::tr("32 digits: the encrypted session word") }, { "csa2", QObject::tr("16 digits") }, { "csa3", QObject::tr("32 digits") }, { "cissa", QObject::tr("32 digits") }, { "aes-cbc", QObject::tr("32 or 64 digits") } };
        return h.value(s(o, "mode")); });
    l << with(text("odd_key", QObject::tr("Key (odd)")), two, [sending](const O &) { return sending ? QObject::tr("Optional; with it the keys take turns") : QObject::tr("If it differs from the even one"); });
    l << with(text("injected_id", QObject::tr("Injected ID")), [](const O &o) { return s(o, "mode") == "biss2e"; });
    l << with(text("iv", QObject::tr("Initialisation vector"), QObject::tr("32 digits; empty means zero")), [](const O &o) { return s(o, "mode") == "aes-cbc"; });
    l << with(choice("residue", QObject::tr("Rest of a payload"), { { "clear", QObject::tr("Stays clear") }, { "cts", QObject::tr("Residual block termination") } }), [](const O &o) { return s(o, "mode") == "aes-cbc"; });
    if (sending) {
        l << with(typed(Field::Int, "crypto_period_s", QObject::tr("Change keys every (s)")), [two](const O &o) { return two(o) && !s(o, "odd_key").isEmpty(); });
        l << with(choice("scramble", QObject::tr("Scramble"), { { "all", QObject::tr("All streams") }, { "audio_video", QObject::tr("Video and audio") }, { "video", QObject::tr("Video only") }, { "audio", QObject::tr("Audio only") } }), used);
    }
    return l;
}

static QWidget *scrolled(QWidget *w)
{
    auto *a = new QScrollArea;
    a->setWidgetResizable(true);
    a->setFrameShape(QFrame::NoFrame);
    a->setWidget(w);
    return a;
}
static QWidget *stacked(const QList<QWidget *> &l)
{
    auto *w = new QWidget;
    auto *v = new QVBoxLayout(w);
    for (QWidget *x : l) v->addWidget(x);
    v->addStretch(1);
    return w;
}
static QLabel *heading(const QString &t) { auto *l = new QLabel(t); QFont f = l->font(); f.setBold(true); l->setFont(f); return l; }

/* ---------------------------------------------------------------- common */

EditorDialog::EditorDialog(const Context &c, const QString &kind, const QString &id, QWidget *parent) : QDialog(parent), m_ctx(c), m_kind(kind), m_id(id)
{
    auto *v = new QVBoxLayout(this);
    m_tabs = new QTabWidget;
    m_err = new QLabel;
    m_err->setWordWrap(true);
    m_err->setTextFormat(Qt::PlainText);
    m_err->setStyleSheet("color: #dc3c3d;");
    m_err->hide();
    auto *b = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    v->addWidget(m_tabs, 1);
    v->addWidget(m_err);
    v->addWidget(b);
    connect(b, &QDialogButtonBox::accepted, this, &EditorDialog::saveNow);
    connect(b, &QDialogButtonBox::rejected, this, &QDialog::reject);
    resize(900, 640);
    setAttribute(Qt::WA_DeleteOnClose);
}

void EditorDialog::saveNow()
{
    const O o = collect();
    if (!valid()) { m_err->setText(tr("Some values cannot be used; they are marked.")); m_err->show(); return; }
    setEnabled(false);
    m_ctx.backend->send(m_id.isEmpty() ? "POST" : "PUT", "/api/" + m_kind + (m_id.isEmpty() ? QString() : "/" + m_id), o, [this](const Answer &a) {
        setEnabled(true);
        if (!a.ok()) { m_err->setText(a.error()); m_err->show(); return; }
        emit saved(a.json.toObject()["id"].toString());
        accept();
    });
}

/* ----------------------------------------------------------------- input */

InputEditor::InputEditor(const Context &c, const O &o, bool isNew, QWidget *parent) : EditorDialog(c, "inputs", isNew ? QString() : s(o, "id"), parent), m_obj(o)
{
    setWindowTitle(isNew ? tr("New input") : tr("Edit %1").arg(s(o, "name")));
    QList<Field> g = { text("name", tr("Name")) };
    if (isNew) g << text("id", tr("Identifier"), tr("Given automatically"));
    g << typed(Field::Bool, "enabled", tr("In operation")) << hinted(typed(Field::Int, "buffer_packets", tr("Buffer (packets)")), tr("More for very high bit rates or long delays"));
    m_general = new Form(g);

    m_src = new Form({
        with(text("url", tr("Address"), "udp://239.1.1.1:5000"), {}, [](const O &x) {
            static const QHash<QString, QString> h = { { "udp", tr("udp://group:port, udp://source@group:port for one sender, udp://:port for unicast") }, { "rtp", "rtp://group:port" }, { "rtsp", "rtsp://user:password@host/path" }, { "rtmp", "rtmp://host/application/stream" },
                { "hls", tr("HLS playlist") }, { "dash", tr("MPEG-DASH manifest") }, { "http", tr("Transport stream over HTTP") }, { "file", tr("A file on the machine of the engine, played in a loop: file:///path") } };
            return h.value(kindOf(x), tr("udp, rtp, rtsp, rtmp, http(s) with .m3u8 or .mpd, file")); }),
        choice("type", tr("Kind"), { { "auto", tr("By the address") }, { "udp", "UDP" }, { "rtp", "RTP" }, { "rtsp", "RTSP" }, { "rtmp", "RTMP" }, { "hls", "HLS" }, { "dash", "MPEG-DASH" }, { "http", tr("HTTP transport stream") }, { "file", tr("File") } }),
        with(text("interface", tr("Network interface"), tr("Chosen by the system")), is({ "udp", "rtp", "rtsp" })),
        with(choice("transport", tr("RTSP transport"), { { "auto", tr("TCP, else UDP") }, { "tcp", "TCP" }, { "udp", "UDP" } }), is({ "rtsp" })),
        with(typed(Field::Bool, "listen", tr("Wait for a publisher")), is({ "rtmp" })),
        with(typed(Field::Int, "jitter_ms", tr("Wait for late packets (ms)")), is({ "rtp", "rtsp", "udp" })),
        [] { Field f = typed(Field::Int, "max_bandwidth", tr("Highest bit rate (kbit/s)"), tr("No limit")); f.scale = 1000; f.when = is({ "hls", "dash" }); return f; }(),
        with(text("user_agent", tr("User agent")), is({ "hls", "dash", "http" })),
        with(typed(Field::Area, "headers", tr("More HTTP headers"), tr("Name: value, one a line")), is({ "hls", "dash", "http" })),
        with(typed(Field::Bool, "verify_tls", tr("Check the certificate")), [](const O &x) { return s(x, "url").contains(QRegularExpression("^(https|rtsps|rtmps):")); }) });
    m_red = new Form({ choice("standby", tr("Backups"), { { "hot", tr("Always received (hot)") }, { "cold", tr("Connected when needed (cold)") } }), typed(Field::Int, "loss_ms", tr("Switch after a loss of (ms)")),
        typed(Field::Bool, "switch_on_errors", tr("Also switch on errors of the first priority")), typed(Field::Bool, "revert", tr("Return to the preferred source")),
        with(typed(Field::Int, "revert_s", tr("Return when it was good for (s)")), [](const O &x) { return x["revert"].toBool(); }) });
    const QJsonArray sf = fieldsAt(c.schema, { "input", "sources" }), kf = fieldsAt(c.schema, { "input", "descramble" });
    m_sources = new ListEditor([](const O &x, int i) { return (i ? tr("Backup %1").arg(i) : tr("Primary")) + "\n" + s(x, "url"); }, m_src, [this](const O &x) { m_src->setObject(x); }, [this](const O &) { return m_src->object(); }, [sf] { return blankObject(sf); });
    m_sources->setMinimum(1);
    m_des = new Form(QList<Field>{ typed(Field::Int, "program", tr("Service number"), tr("All")) } + keyFields(false, !s(c.status, "csa3").isEmpty()));
    m_keys = new ListEditor([](const O &x, int) { return x["program"].toInt() ? tr("Service %1").arg(x["program"].toInt()) : tr("All services"); }, m_des, [this](const O &x) { m_des->setObject(x); }, [this](const O &) { return m_des->object(); },
        [kf] { O x = blankObject(kf); x["mode"] = "biss1"; return x; });
    connect(m_src, &Form::changed, m_sources, &ListEditor::retitle);
    connect(m_des, &Form::changed, m_keys, &ListEditor::retitle);
    m_tabs->addTab(stacked({ heading(tr("General")), m_general, heading(tr("Redundancy")), m_red }), tr("General"));
    m_tabs->insertTab(0, m_sources, tr("Sources"));
    m_tabs->addTab(m_keys, tr("Descrambling"));
    m_tabs->setCurrentIndex(0);
    m_general->setObject(o);
    m_red->setObject(o);
    m_sources->setArray(o["sources"].toArray());
    m_keys->setArray(o["descramble"].toArray());
    m_red->setEnabled(m_sources->count() > 1);
    connect(m_sources, &ListEditor::countChanged, this, [this] { m_red->setEnabled(m_sources->count() > 1); });
}

static void merge(O &to, const Form *f, const QStringList &keys) { for (const QString &k : keys) to[k] = f->object()[k]; }

QJsonObject InputEditor::collect()
{
    O o = m_obj;
    merge(o, m_general, { "name", "id", "enabled", "buffer_packets" });
    merge(o, m_red, { "standby", "loss_ms", "switch_on_errors", "revert", "revert_s" });
    o["sources"] = m_sources->array();
    o["descramble"] = m_keys->array();
    return o;
}
bool InputEditor::valid() const { return m_general->valid() && m_red->valid() && m_src->valid() && m_des->valid(); }

/* ---------------------------------------------------------------- output */

OutputEditor::OutputEditor(const Context &c, const O &o, bool isNew, QWidget *parent) : EditorDialog(c, "outputs", isNew ? QString() : s(o, "id"), parent), m_obj(o)
{
    setWindowTitle(isNew ? tr("New output") : tr("Edit %1").arg(s(o, "name")));
    Options ins;
    for (const QJsonValue &i : c.status["inputs"].toArray()) ins << qMakePair(QVariant(s(i.toObject(), "id")), s(i.toObject(), "name"));
    Options insOr = ins;
    insOr.prepend(qMakePair(QVariant(QString()), tr("(none)")));

    /* general */
    QList<Field> g = { text("name", tr("Name")) };
    if (isNew) g << text("id", tr("Identifier"), tr("Given automatically"));
    Field br = typed(Field::Int, "bitrate", "Mbit/s", "");
    br.placeholder = tr("No limit");
    br.scale = 1e6;
    br.hint = [](const O &x) { return s(x, "rate_mode") == "cbr" ? tr("Filled up with null packets") : tr("Peak; empty for no limit"); };
    g << typed(Field::Bool, "enabled", tr("In operation")) << choice("mode", tr("Kind"), { { "remux", tr("New stream from services") }, { "passthrough", tr("A whole input as it is") } })
      << choice("rate_mode", tr("Bit rate"), { { "cbr", tr("Constant (CBR)") }, { "vbr", tr("Variable (VBR)") } }) << br;
    m_general = new Form(g);
    m_ident = new Form({ typed(Field::Int, "tsid", tr("Transport stream ID")), typed(Field::Int, "onid", tr("Original network ID")), typed(Field::Int, "network_id", tr("Network ID")), text("network_name", tr("Network name")) });
    m_timing = new Form({ hinted(typed(Field::Int, "delay_ms", tr("Delay (ms)")), tr("Takes up jitter of the network")), typed(Field::Bool, "pcr_restamp", tr("Correct the PCR")),
        with(typed(Field::Int, "pcr_interval_ms", tr("Own PCR after (ms)")), [](const O &x) { return x["pcr_restamp"].toBool(); }) });
    m_tabs->addTab(scrolled(stacked({ m_general, heading(tr("Identity")), m_ident, heading(tr("Timing")), m_timing })), tr("General"));

    /* services */
    m_avail = makeTree({ tr("Services of the inputs"), tr("No.") });
    m_avail->setRootIsDecorated(true);
    for (const QJsonValue &v : c.status["inputs"].toArray()) {
        const O i = v.toObject();
        auto *t = new QTreeWidgetItem(m_avail, { s(i, "name") });
        t->setData(0, Qt::UserRole, s(i, "id"));
        for (const QJsonValue &p : i["programs"].toArray()) {
            const int sid = p.toObject()["sid"].toInt();
            const QString n = s(p.toObject(), "name");
            auto *q = new QTreeWidgetItem(t, { n.isEmpty() ? tr("Service %1").arg(sid) : n, QString::number(sid) });
            q->setData(0, Qt::UserRole, s(i, "id"));
            q->setData(1, Qt::UserRole, sid);
        }
        t->setExpanded(true);
    }
    m_avail->resizeColumnToContents(0);
    m_svc = new Form({ typed(Field::Bool, "enabled", tr("In operation")), typed(Field::Int, "sid", tr("Service number"), tr("As in the input")), text("name", tr("Name"), tr("As in the input")), text("provider", tr("Provider"), tr("As in the input")), typed(Field::Int, "lcn", tr("Channel number (LCN)"), tr("None")) });
    m_streams = makeTree({ tr("PID"), tr("Stream"), tr("PIDs in the output") });
    m_streams->setEditTriggers(QAbstractItemView::NoEditTriggers);
    connect(m_streams, &QTreeWidget::itemDoubleClicked, m_streams, [this](QTreeWidgetItem *i, int) { m_streams->editItem(i, 2); });
    m_streams->setToolTip(tr("Double click to give one or more PIDs, separated by commas; empty means automatic"));
    m_svcMore = new Form({ typed(Field::Bool, "other_streams", tr("Take streams that appear later")), typed(Field::Pid, "pmt_pid", tr("PID of the PMT"), tr("Automatic")), typed(Field::Int, "service_type", tr("Service type"), tr("As in the input")),
        choice("ca", tr("Conditional access of the input"), { { "auto", tr("Kept, unless keys are used here") }, { "pass", tr("Kept") }, { "strip", tr("Taken out") } }) });
    m_epg = new Form({ choice("epg", tr("Events"), { { "input", tr("From the input") }, { "channel", tr("From a guide channel") }, { "off", tr("None") } }), with(text("epg_channel", tr("Guide channel")), [](const O &x) { return s(x, "epg") == "channel"; }) });
    m_scr = new Form(keyFields(true, !s(c.status, "csa3").isEmpty()));
    auto *st = new QTabWidget;
    st->addTab(stacked({ m_svc }), tr("Service"));
    auto *sw = new QWidget;
    auto *sv = new QVBoxLayout(sw);
    sv->addWidget(m_streams, 1);
    sv->addWidget(m_svcMore);
    st->addTab(sw, tr("Streams and PIDs"));
    st->addTab(stacked({ m_epg }), tr("Programme guide"));
    st->addTab(stacked({ m_scr }), tr("Scrambling"));
    QHash<QString, QString> names;
    for (const auto &i : ins) names.insert(i.first.toString(), i.second);
    m_services = new ListEditor([=](const O &x, int) {
            QString n = s(x, "name");
            if (n.isEmpty()) for (const QJsonValue &i : c.status["inputs"].toArray()) if (s(i.toObject(), "id") == s(x, "input")) for (const QJsonValue &p : i.toObject()["programs"].toArray()) if (p.toObject()["sid"] == x["program"]) n = s(p.toObject(), "name");
            if (n.isEmpty()) n = x["program"].toInt() ? tr("Service %1").arg(x["program"].toInt()) : tr("First service");
            return n + "\n" + tr("from %1").arg(names.value(s(x, "input"), s(x, "input"))) + (x["scrambling"].toObject()["mode"].toString("none") != "none" ? tr(", scrambled") : QString());
        }, st, [this](const O &x) { m_svc->setObject(x); m_svcMore->setObject(x); m_epg->setObject(x); m_scr->setObject(x["scrambling"].toObject()); loadStreams(x); },
        [this](const O &x) { return saveService(x); }, {});
    for (Form *f : { m_svc, m_scr }) connect(f, &Form::changed, m_services, &ListEditor::retitle);
    const QJsonArray svcFields = fieldsAt(c.schema, { "output", "services" });
    auto *add = new QPushButton(tr("Add to the output"));
    auto put = [=](QTreeWidgetItem *i) {
        if (!i) return;
        O x = blankObject(svcFields);
        x["input"] = i->data(0, Qt::UserRole).toString();
        x["program"] = i->data(1, Qt::UserRole).toInt();
        if (!i->parent() && i->childCount()) { for (int k = 0; k < i->childCount(); k++) { O y = x; y["program"] = i->child(k)->data(1, Qt::UserRole).toInt(); m_services->append(y); } }
        else m_services->append(x);
    };
    connect(add, &QPushButton::clicked, this, [=] { put(m_avail->currentItem()); });
    connect(m_avail, &QTreeWidget::itemDoubleClicked, this, [=](QTreeWidgetItem *i, int) { if (i->parent()) put(i); });
    m_avail->setExpandsOnDoubleClick(true);
    auto *left = new QWidget;
    auto *lv = new QVBoxLayout(left);
    lv->setContentsMargins(0, 0, 0, 0);
    lv->addWidget(m_avail, 1);
    lv->addWidget(add);
    auto *split = new QSplitter;
    split->addWidget(left);
    split->addWidget(m_services);
    split->setStretchFactor(0, 1);
    split->setStretchFactor(1, 3);
    m_remux = split;
    m_pass = new Form({ choice("input", tr("Input"), insOr), typed(Field::Pids, "drop_pids", tr("PIDs to leave out"), tr("None")) });
    m_through = stacked({ m_pass });
    auto *both = new QWidget;
    auto *bv = new QVBoxLayout(both);
    bv->addWidget(m_remux, 1);
    bv->addWidget(m_through);
    m_tabs->addTab(both, tr("Services"));

    /* destinations */
    const O srv = c.status["servers"].toObject();
    auto port = [srv](const char *n) { return srv[QLatin1String(n)].toObject()["port"].toInt(); };
    const int prtsp = port("rtsp"), prtmp = port("rtmp"), pmedia = port("media");
    m_dst = new Form({
        with(text("url", tr("Address"), "udp://239.1.1.1:5000"), {}, [=](const O &x) {
            const QString k = kindOf(x);
            const bool l = x["listen"].toBool();
            if (k == "udp" || k == "rtp") return QString("%1://group-or-host:port").arg(k);
            if (k == "rtsp") return l ? tr("Viewers use rtsp://this-machine:%1/path").arg(prtsp) : tr("rtsp://host/path of a media server");
            if (k == "rtmp") return l ? tr("Viewers use rtmp://this-machine:%1/application/stream").arg(prtmp) : QString("rtmp://host/application/stream");
            if (k == "hls") return tr("hls://name; viewers use http://this-machine:%1/hls/name/index.m3u8").arg(pmedia);
            if (k == "dash") return tr("dash://name; viewers use http://this-machine:%1/dash/name/manifest.mpd").arg(pmedia);
            if (k == "file") return tr("A file on the machine of the engine: file:///path");
            return tr("udp, rtp, rtsp, rtmp, hls, dash, file"); }),
        typed(Field::Bool, "enabled", tr("In operation")), with(typed(Field::Bool, "listen", tr("Serve viewers instead of sending")), is({ "rtsp", "rtmp" })),
        with(text("interface", tr("Network interface"), tr("Chosen by the system")), is({ "udp", "rtp" })), with(choice("packet_size", tr("Packet size"), { { 188, tr("188 bytes") }, { 204, tr("204 bytes") } }), is({ "udp", "rtp", "rtsp", "file" })),
        with(typed(Field::Bool, "reed_solomon", tr("Reed-Solomon parity in the 16 extra bytes")), [](const O &x) { return x["packet_size"].toInt() == 204; }),
        with(typed(Field::Int, "packets_per_datagram", tr("Packets per datagram")), is({ "udp", "rtp", "rtsp" })), with(typed(Field::Int, "ttl", tr("Time to live")), is({ "udp", "rtp" })), with(typed(Field::Int, "dscp", "DSCP"), is({ "udp", "rtp" })),
        with(typed(Field::Int, "source_port", tr("Source port"), tr("Any")), is({ "udp", "rtp" })), with(typed(Field::Bool, "loopback", tr("Also to programs on this machine")), is({ "udp", "rtp" })),
        with(typed(Field::Int, "program", tr("Service number"), tr("The first one")), is({ "rtmp", "hls", "dash" })), with(typed(Field::Int, "segment_ms", tr("Segment length (ms)")), is({ "hls", "dash" })), with(typed(Field::Int, "segments", tr("Segments in the list")), is({ "hls", "dash" })),
        with(text("directory", tr("Also write into the directory")), is({ "hls", "dash" })), with(typed(Field::Bool, "verify_tls", tr("Check the certificate")), [](const O &x) { return s(x, "url").contains(QRegularExpression("^(rtsps|rtmps):")); }) });
    const QJsonArray df = fieldsAt(c.schema, { "output", "destinations" });
    m_dests = new ListEditor([](const O &x, int) { return kindOf(x).toUpper() + "\n" + s(x, "url"); }, m_dst, [this](const O &x) { m_dst->setObject(x); }, [this](const O &) { return m_dst->object(); }, [df] { return blankObject(df); });
    connect(m_dst, &Form::changed, m_dests, &ListEditor::retitle);
    m_tabs->addTab(m_dests, tr("Destinations"));

    /* tables */
    const Options pass = { { "regenerate", tr("Made anew") }, { "pass", tr("Passed from an input") }, { "off", tr("Left out") } };
    m_psi = new Form({ choice("sdt", tr("SDT: service names"), pass), choice("nit", tr("NIT: network"), pass), choice("eit", tr("EIT: programme guide"), pass), choice("tdt", tr("TDT: time"), pass), choice("bat", tr("BAT: bouquets"), { { "off", tr("Left out") }, { "pass", tr("Passed from an input") } }),
        with(choice("si_input", tr("Passed tables come from"), [&] { Options x = ins; x.prepend(qMakePair(QVariant(QString()), tr("The first service"))); return x; }()), [](const O &x) { for (const char *k : { "sdt", "nit", "eit", "tdt", "bat" }) if (s(x, k) == "pass") return true; return false; }),
        with(typed(Field::Int, "eit_schedule_days", tr("Days in the guide")), [](const O &x) { return s(x, "eit") == "regenerate"; }) });
    m_psi2 = new Form({ typed(Field::Int, "pat_ms", tr("PAT every (ms)")), typed(Field::Int, "pmt_ms", tr("PMT every (ms)")), typed(Field::Int, "sdt_ms", tr("SDT every (ms)")), typed(Field::Int, "nit_ms", tr("NIT every (ms)")), typed(Field::Int, "eit_pf_ms", tr("Present and following every (ms)")), typed(Field::Int, "eit_schedule_ms", tr("Schedule every (ms)")), typed(Field::Int, "tdt_ms", tr("TDT every (ms)")),
        text("tot_country", tr("Country of the time zone"), tr("No TOT; three letters, for example DEU")), typed(Field::Int, "tot_offset_min", tr("Offset from UTC (min)")) });
    m_nit = new Form({ typed(Field::Area, "nit_descriptors", tr("Descriptors in the NIT"), tr("Hexadecimal, for example a delivery system descriptor")) });
    m_tabs->addTab(scrolled(stacked({ m_psi, heading(tr("Repetition and time zone")), m_psi2, m_nit })), tr("Tables"));

    /* single PIDs, injected tables */
    m_pid = new Form({ choice("input", tr("Input"), ins), typed(Field::Pid, "pid", tr("PID in the input")), hinted(typed(Field::Pids, "out", tr("PIDs in the output"), QString("")), tr("Several make copies")) });
    const QString firstInput = ins.isEmpty() ? QString() : ins.first().first.toString();
    m_pids = new ListEditor([](const O &x, int) { return tr("PID %1").arg(x["pid"].toInt()); }, m_pid, [this](const O &x) { m_pid->setObject(x); }, [this](const O &) { return m_pid->object(); }, [firstInput] { return O{ { "input", firstInput }, { "pid", 0 }, { "out", QJsonArray() } }; });
    connect(m_pid, &Form::changed, m_pids, &ListEditor::retitle);
    m_tabs->addTab(m_pids, tr("Single PIDs"));
    m_inj = new Form({ text("name", tr("Name")), typed(Field::Pid, "pid", tr("PID")), typed(Field::Int, "interval_ms", tr("Every (ms)")), typed(Field::Bool, "enabled", tr("In operation")), text("file", tr("File with sections")), typed(Field::Area, "data", tr("Or sections"), tr("Hexadecimal digits")) });
    const QJsonArray jf = fieldsAt(c.schema, { "output", "inject" });
    m_injects = new ListEditor([](const O &x, int) { return s(x, "name").isEmpty() ? tr("Table") : s(x, "name"); }, m_inj, [this](const O &x) { m_inj->setObject(x); }, [this](const O &) { return m_inj->object(); }, [jf] { return blankObject(jf); });
    connect(m_inj, &Form::changed, m_injects, &ListEditor::retitle);
    m_spool = new Form({ hinted(text("spool_directory", tr("Directory with tables to spool")), tr("Each file is sent again and again: 0x0fa0_500_name.bin goes to PID 0x0fa0 every 500 ms.")) });
    auto *iw = new QWidget;
    auto *iv = new QVBoxLayout(iw);
    iv->addWidget(m_injects, 1);
    iv->addWidget(m_spool);
    m_tabs->addTab(iw, tr("Injected tables"));

    /* fill in */
    for (Form *f : { m_general, m_ident, m_timing, m_pass, m_nit, m_spool }) f->setObject(o);
    m_psi->setObject(o["psi"].toObject());
    m_psi2->setObject(o["psi"].toObject());
    m_services->setArray(o["services"].toArray());
    m_dests->setArray(o["destinations"].toArray());
    m_pids->setArray(o["pids"].toArray());
    m_injects->setArray(o["inject"].toArray());
    auto kind = [this] { const bool r = s(m_general->object(), "mode") == "remux"; m_remux->setVisible(r); m_through->setVisible(!r); m_tabs->setTabEnabled(3, r); m_tabs->setTabEnabled(4, r); };
    connect(m_general, &Form::changed, this, kind);
    kind();
    for (const auto &i : ins) c.backend->get("/api/inputs/" + i.first.toString() + "/status", [this, p = QPointer<OutputEditor>(this), id = i.first.toString()](const Answer &a) {
        if (!p || !a.ok()) return;
        m_details.insert(id, a.json.toObject());
        if (m_loaded.startsWith(id + "/")) m_loaded.clear(), m_services->retitle(), loadStreams(m_svcMore->object());
    });
}

/* The streams of the service, with a tick for those that are taken. */
void OutputEditor::loadStreams(const O &v)
{
    m_streams->clear();
    m_loaded = s(v, "input") + "/" + QString::number(v["program"].toInt());
    QHash<int, O> cfg;
    for (const QJsonValue &x : v["streams"].toArray()) cfg.insert(x.toObject()["pid"].toInt(), x.toObject());
    auto row = [&](int pid, const QString &what) {
        auto *i = new QTreeWidgetItem(m_streams, { QString::number(pid), what });
        const O c = cfg.take(pid);
        QStringList out;
        for (const QJsonValue &x : c["out"].toArray()) out << QString::number(x.toInt());
        i->setText(2, out.join(", "));
        i->setFlags(i->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsEditable);
        i->setCheckState(0, (c.isEmpty() ? v["other_streams"].toBool() : c["enabled"].toBool()) ? Qt::Checked : Qt::Unchecked);
        i->setToolTip(0, hexText(pid));
        i->setData(0, Qt::UserRole, pid);
        i->setData(1, Qt::UserRole, i->checkState(0) == Qt::Checked);
        i->setData(2, Qt::UserRole, !c.isEmpty());
    };
    for (const QJsonValue &p : m_details.value(s(v, "input"))["programs"].toArray()) {
        const O g = p.toObject();
        if (v["program"].toInt() ? g["sid"] != v["program"] : g["streams"].toArray().isEmpty()) continue;
        for (const QJsonValue &e : g["streams"].toArray()) { const O x = e.toObject(); row(x["pid"].toInt(), s(x, "codec") + (s(x, "lang").isEmpty() ? QString() : " (" + s(x, "lang") + ")")); }
        break;
    }
    const QList<int> rest = cfg.keys();
    for (int pid : rest) row(pid, tr("not in the stream at present"));
    for (int c = 0; c < 2; c++) m_streams->resizeColumnToContents(c);
}

QJsonObject OutputEditor::saveService(O o)
{
    merge(o, m_svc, { "enabled", "sid", "name", "provider", "lcn" });
    merge(o, m_svcMore, { "other_streams", "pmt_pid", "service_type", "ca" });
    merge(o, m_epg, { "epg", "epg_channel" });
    o["scrambling"] = m_scr->object();
    if (m_streams->topLevelItemCount()) { /* only what differs from the rule is written down */
        QJsonArray a;
        for (int i = 0; i < m_streams->topLevelItemCount(); i++) {
            QTreeWidgetItem *t = m_streams->topLevelItem(i);
            QJsonArray out;
            for (const QString &x : t->text(2).split(QRegularExpression("[\\s,;]+"), Qt::SkipEmptyParts)) { bool ok; const int p = parsePid(x, &ok); if (ok) out.append(p); }
            const bool on = t->checkState(0) == Qt::Checked;
            if (!out.isEmpty() || on != t->data(1, Qt::UserRole).toBool() || t->data(2, Qt::UserRole).toBool()) a.append(O{ { "pid", t->data(0, Qt::UserRole).toInt() }, { "enabled", on }, { "out", out } });
        }
        o["streams"] = a;
    }
    return o;
}

QJsonObject OutputEditor::collect()
{
    O o = m_obj;
    merge(o, m_general, { "name", "id", "enabled", "mode", "rate_mode", "bitrate" });
    merge(o, m_ident, { "tsid", "onid", "network_id", "network_name" });
    merge(o, m_timing, { "delay_ms", "pcr_restamp", "pcr_interval_ms" });
    merge(o, m_pass, { "input", "drop_pids" });
    merge(o, m_nit, { "nit_descriptors" });
    merge(o, m_spool, { "spool_directory" });
    O p = o["psi"].toObject();
    merge(p, m_psi, { "sdt", "nit", "eit", "tdt", "bat", "si_input", "eit_schedule_days" });
    merge(p, m_psi2, { "pat_ms", "pmt_ms", "sdt_ms", "nit_ms", "eit_pf_ms", "eit_schedule_ms", "tdt_ms", "tot_country", "tot_offset_min" });
    o["psi"] = p;
    o["services"] = m_services->array();
    o["destinations"] = m_dests->array();
    o["pids"] = m_pids->array();
    o["inject"] = m_injects->array();
    return o;
}

bool OutputEditor::valid() const
{
    for (const Form *f : { m_general, m_timing, m_pass, m_ident, m_psi, m_psi2, m_svc, m_svcMore, m_scr, m_pid, m_inj, m_dst }) if (!f->valid()) return false;
    return true;
}

/* -------------------------------------------------------------- settings */

SettingsDialog::SettingsDialog(const Context &c, const O &o, QWidget *parent) : QDialog(parent), m_ctx(c)
{
    setWindowTitle(tr("Settings of the engine"));
    setAttribute(Qt::WA_DeleteOnClose);
    const QString mod = s(c.status, "csa3");
    auto *f = new Form({ text("name", tr("Name of this machine")), choice("log_level", tr("Messages"), { { "error", tr("Errors") }, { "warning", tr("Warnings") }, { "info", tr("Normal") }, { "debug", tr("Everything") } }),
        text("web_bind", tr("Address of the web administration")), typed(Field::Int, "web_port", tr("Port of the web administration")), text("web_certificate", tr("Certificate file for HTTPS"), tr("Without: plain HTTP")), text("web_private_key", tr("Private key file")),
        text("media_bind", tr("Address for viewers")), typed(Field::Int, "media_port", tr("Port for HLS and MPEG-DASH")), typed(Field::Int, "rtsp_port", tr("Port for RTSP")), typed(Field::Int, "rtmp_port", tr("Port for RTMP")), hinted(typed(Field::Int, "workers", tr("Output threads"), tr("By the processor")), tr("Takes effect after a restart")),
        hinted(text("csa3_module", tr("Cipher module for DVB-CSA3"), tr("None")), mod.isEmpty() ? tr("The algorithm is licensed by ETSI and not part of this program. The library of a licensee goes here.") : tr("Loaded: %1").arg(mod)) });
    f->setObject(o);
    auto *xf = new Form({ text("url", tr("Address or file")), typed(Field::Int, "refresh_hours", tr("Load again every (h)")) });
    auto *x = new ListEditor([](const O &v, int) { return s(v, "url").isEmpty() ? tr("New guide") : s(v, "url"); }, xf, [xf](const O &v) { xf->setObject(v); }, [xf](const O &) { return xf->object(); }, [] { return O{ { "url", "" }, { "refresh_hours", 12 } }; });
    connect(xf, &Form::changed, x, &ListEditor::retitle);
    x->setArray(o["xmltv"].toArray());
    auto *err = new QLabel;
    err->setTextFormat(Qt::PlainText);
    err->setStyleSheet("color: #dc3c3d;");
    auto *t = new QTabWidget;
    t->addTab(stacked({ f }), tr("Engine"));
    t->addTab(x, tr("XMLTV guides"));
    auto *b = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    auto *v = new QVBoxLayout(this);
    v->addWidget(t, 1);
    v->addWidget(err);
    v->addWidget(b);
    resize(680, 560);
    connect(b, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(b, &QDialogButtonBox::accepted, this, [=] {
        if (!f->valid() || !xf->valid()) { err->setText(tr("Some values cannot be used; they are marked.")); return; }
        O r = f->object();
        r["xmltv"] = x->array();
        m_ctx.backend->send("PUT", "/api/system", r, [=](const Answer &a) { if (a.ok()) accept(); else err->setText(a.error()); });
    });
}
