#pragma once

#include <QObject>
#include <QHostAddress>
#include <QMap>
#include <QTimer>
#include <QUrl>
#include <QStringList>

class QDnsLookup;
class QNetworkAccessManager;
class QNetworkReply;

class ConnectionCheck : public QObject
{
    Q_OBJECT

public:
    explicit ConnectionCheck(QObject* parent);
    ~ConnectionCheck() override;

    void start(const QUrl& gateway, const QUrl& site, const QString& dns, const QString& zones,
        int tunnelInterface, const QStringList& savedNames = {});
    void cancel();
    bool busy() const { return m_busy; }
    QString report() const;
    QString details() const;
    static bool inZone(const QString& name, const QStringList& zones);
    static bool viaTunnel(const QHostAddress& address, int tunnel);

    static int tunnelInterface(const QString& ip, const QString& ip6);
    static QStringList networkAddresses(int excludedInterface);
    static bool hasTunnelDnsRoute(const QString& dns, int interfaceIndex);

signals:
    void changed();

private:
    enum Stage { GatewayDns, VpnDns, SiteDns, Route, Web, StageCount };

    void setResult(Stage stage, const QString& result);
    void lookupSystem(const QUrl& endpoint, Stage stage, bool probe, int tunnel);
    void lookupVpnDns(const QString& name, const QList<QHostAddress>& servers, int index = 0);
    void probeEndpoint(QUrl endpoint);
    void stopProbes();

    QNetworkAccessManager* m_network;
    QNetworkReply* m_reply = nullptr;
    QList<QDnsLookup*> m_lookups;
    QStringList m_details;
    QString m_site;
    QStringList m_systemIps;
    QStringList m_siteAnswers;
    QMap<QString, QString> m_dnsResults;
    int m_remaining = 0;
    int m_answered = 0;
    int m_http = 0;
    bool m_systemOk = false;
    bool m_vpnRoute = false;
    bool m_siteQueried = false;
    QList<int> m_hostLookups;
    QTimer m_deadline;
    QStringList m_results;
    bool m_busy = false;
    bool m_probingSite = false;
    quint64 m_generation = 0;
};
