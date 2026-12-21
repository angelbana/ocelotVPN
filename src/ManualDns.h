#pragma once

#include <QStringList>
#include <QJsonArray>
#include <QMap>
#include <QObject>

class QSslSocket;

// One editor per active VPN session. Never import trust from the clipboard.
class ManualDns final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString saved READ saved NOTIFY changed)
    Q_PROPERTY(QString result READ result NOTIFY changed)
    Q_PROPERTY(QString verified READ verified NOTIFY changed)
    Q_PROPERTY(bool checking READ checking NOTIFY changed)
    Q_PROPERTY(bool ready READ ready NOTIFY changed)

public:
    explicit ManualDns(QObject* parent);
    void open(const QString& path, const QStringList& zones, int tunnel);
    void close();
    QString saved() const;
    QString result() const { return m_message; }
    QString verified() const;
    bool checking() const { return !m_pending.isEmpty(); }
    bool ready() const { return !m_path.isEmpty() && m_tunnel > 0 && !m_zones.isEmpty(); }
    QJsonArray overrides() const;
    QStringList names() const { return m_saved.keys(); }

    Q_INVOKABLE void reset();
    Q_INVOKABLE void check(const QString& input);
    Q_INVOKABLE bool save(const QString& input);

signals:
    void changed();
    void savedChanged();

private:
    using Entries = QMap<QString, QString>;
    static QString format(const Entries& entries);
    bool parse(const QString& text, Entries& entries);
    void finish(QSslSocket* socket, const QString& name, const QString& ip, const QString& error);

    QString m_path;
    QStringList m_zones;
    int m_tunnel = 0;
    Entries m_saved;
    Entries m_verified;
    QList<QSslSocket*> m_pending;
    QString m_message;
};
