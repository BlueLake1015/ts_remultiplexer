#include "backend.h"
#include "tsremux/tsremux.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QNetworkReply>
#include <QPointer>
#include <QSslCertificate>
#include <QSslError>

QString Answer::error() const
{
    const QString e = json.toObject().value("error").toString();
    if (!e.isEmpty()) return e;
    return status ? QObject::tr("Error %1").arg(status) : QObject::tr("The service cannot be reached.");
}

static QJsonValue parse(const QByteArray &d)
{
    const QJsonDocument j = QJsonDocument::fromJson(d);
    return j.isArray() ? QJsonValue(j.array()) : j.isObject() ? QJsonValue(j.object()) : QJsonValue();
}

/* ---------------------------------------------------------------- local */

LocalBackend *LocalBackend::open(const QString &dir, bool web, QString *error, QObject *parent)
{
    const QByteArray d = dir.toUtf8();
    tsr_options o = {};
    o.data_dir = d.constData();
    o.serve_web = web;
    o.log_stderr = qEnvironmentVariableIsSet("TSREMUX_LOG");
    char err[512] = "";
    engine *e = tsr_open(&o, err, sizeof err);
    if (!e) { *error = QString::fromUtf8(err); return nullptr; }
    return new LocalBackend(e, parent);
}

LocalBackend::LocalBackend(engine *e, QObject *parent) : Backend(parent), m_engine(e) { m_pool.setMaxThreadCount(1); }

LocalBackend::~LocalBackend()
{
    m_pool.clear();
    m_pool.waitForDone();
    tsr_close(m_engine);
}

void LocalBackend::request(const QString &method, const QString &path, const QString &query, const QByteArray &body, Done done)
{
    QPointer<LocalBackend> self(this);
    engine *e = m_engine;
    m_pool.start([=] {
        Answer a;
        size_t n = 0;
        char *t = tsr_request(e, method.toUtf8(), path.toUtf8(), query.toUtf8(), body.constData(), size_t(body.size()), &a.status, &n);
        a.raw = QByteArray(t, qsizetype(n));
        tsr_free(t);
        a.json = parse(a.raw);
        if (self) QMetaObject::invokeMethod(self, [=] { if (done) done(a); }, Qt::QueuedConnection);
    });
}

/* --------------------------------------------------------------- remote */

void RemoteBackend::watch(QNetworkReply *r)
{
    connect(r, &QNetworkReply::sslErrors, this, [this, r](const QList<QSslError> &) {
        const QByteArray d = r->sslConfiguration().peerCertificate().digest(QCryptographicHash::Sha256).toHex();
        m_offered = d;
        if (!d.isEmpty() && d == m_trusted) r->ignoreSslErrors();
    });
}

void RemoteBackend::login(const QString &user, const QString &password, std::function<void(const QString &)> done)
{
    QNetworkRequest q(QUrl(m_base + "/api/login"));
    q.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    q.setTransferTimeout(10000);
    QNetworkReply *r = m_net.post(q, QJsonDocument(QJsonObject{{"user", user}, {"password", password}}).toJson());
    watch(r);
    connect(r, &QNetworkReply::finished, this, [this, r, done] {
        r->deleteLater();
        const QJsonObject o = parse(r->readAll()).toObject();
        m_token = o.value("token").toString().toLatin1();
        if (m_token.isEmpty()) done(o.contains("error") ? o.value("error").toString() : r->errorString());
        else done({});
    });
}

void RemoteBackend::request(const QString &method, const QString &path, const QString &query, const QByteArray &body, Done done)
{
    QUrl u(m_base + path);
    if (!query.isEmpty()) u.setQuery(query, QUrl::StrictMode);
    QNetworkRequest q(u);
    q.setRawHeader("Authorization", "Bearer " + m_token);
    q.setTransferTimeout(20000);
    if (!body.isEmpty()) q.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QNetworkReply *r = m_net.sendCustomRequest(q, method.toLatin1(), body);
    watch(r);
    connect(r, &QNetworkReply::finished, this, [r, done] {
        r->deleteLater();
        Answer a;
        a.status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        a.raw = r->readAll();
        a.json = parse(a.raw);
        if (done) done(a);
    });
}
