#pragma once

#include "ManualDns.h"

#include <QJsonObject>
#include <QObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>

class QProcess;

class DnsCache : public QObject
{
    Q_OBJECT

public:
    explicit DnsCache(QObject* parent);
    ~DnsCache() override;

    bool enabled() const { return m_enabled; }
    void setEnabled(bool enabled);
    bool available() const { return !m_key.isEmpty() && !m_zones.isEmpty() && (!m_servers.isEmpty() || m_manual->ready()); }
    bool busy() const { return m_job != nullptr; }
    QString status() const { return m_status; }

    void start(const QString& profileKey, const QString& zones, const QString& servers, int tunnel);
    ManualDns* manual() const { return m_manual; }
    void stop();
    void refresh();
    void recheck();
    void clear(const QString& profileKey);

    static QString profileKey(const QString& profile, const QString& gateway);

signals:
    void changed();
    void failed(const QString& detail, bool manual);

private:
    void update(bool manual, bool force = false);
    bool prepareScript();
    QString cachePath(const QString& key) const;
    QJsonObject request(const QString& action, const QString& key = {}) const;
    void launch(const QJsonObject& input, bool manual);
    void finish(QProcess* process, const QString& action, bool manual, bool success);
    void cancel();
    void removeOverrides();

    ManualDns* m_manual;
    bool m_refreshPending = false;
    QTimer m_timer;
    QTemporaryDir m_scriptDirectory;
    QProcess* m_job = nullptr;
    QString m_script;
    QString m_key;
    QStringList m_zones;
    QStringList m_servers;
    QJsonObject m_attempts;
    QString m_status;
    bool m_enabled = false;
    bool m_hostsMayHaveChanged = false;
};
