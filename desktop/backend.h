// Requests to an engine: the one inside this program, or that of a service.
#pragma once
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QObject>
#include <QThreadPool>
#include <functional>

struct engine;

struct Answer {
    int status = 0;
    QByteArray raw;
    QJsonValue json;
    bool ok() const { return status >= 200 && status < 300; }
    QString error() const;
};

class Backend : public QObject {
    Q_OBJECT
public:
    using Done = std::function<void(const Answer &)>;
    explicit Backend(QObject *parent) : QObject(parent) {}
    // Never blocks; done is called in the thread of the program's windows.
    virtual void request(const QString &method, const QString &path, const QString &query, const QByteArray &body, Done done) = 0;
    void get(const QString &path, Done done, const QString &query = {}) { request("GET", path, query, {}, std::move(done)); }
    void send(const QString &method, const QString &path, const QJsonObject &body, Done done) { request(method, path, {}, QJsonDocument(body).toJson(QJsonDocument::Compact), std::move(done)); }
    virtual QString title() const = 0;
    virtual bool local() const = 0;
};

class LocalBackend : public Backend {
    Q_OBJECT
public:
    // Returns nullptr and a message when the engine does not start.
    static LocalBackend *open(const QString &dir, bool web, QString *error, QObject *parent);
    ~LocalBackend() override;
    void request(const QString &method, const QString &path, const QString &query, const QByteArray &body, Done done) override;
    QString title() const override { return tr("this computer"); }
    bool local() const override { return true; }
private:
    explicit LocalBackend(engine *e, QObject *parent);
    engine *m_engine;
    QThreadPool m_pool; // one thread: requests are carried out in their order
};

class RemoteBackend : public Backend {
    Q_OBJECT
public:
    RemoteBackend(const QString &base, QObject *parent) : Backend(parent), m_base(base) {}
    void login(const QString &user, const QString &password, std::function<void(const QString &error)> done);
    void request(const QString &method, const QString &path, const QString &query, const QByteArray &body, Done done) override;
    QString title() const override { return m_base; }
    bool local() const override { return false; }
    // The certificate the user agreed to, by its SHA-256 digest.
    void trust(const QByteArray &digest) { m_trusted = digest; }
    QByteArray offered() const { return m_offered; }
private:
    void watch(QNetworkReply *r);
    QString m_base;
    QByteArray m_token, m_trusted, m_offered;
    QNetworkAccessManager m_net;
};
