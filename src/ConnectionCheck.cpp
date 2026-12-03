#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "ConnectionCheck.h"

#include <QDnsLookup>
#include <QHostInfo>
#include <QNetworkAccessManager>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>

#include <algorithm>

namespace {
QList<QHostAddress> dnsServers(const QString& dns)
{
    QList<QHostAddress> addresses;
    for (const QString& entry : dns.split(QRegularExpression(QStringLiteral("[,;\\s]+")), Qt::SkipEmptyParts)) {
        QHostAddress address(entry);
        if (!address.isNull()) {
            addresses.append(address);
        }
    }
    return addresses;
}

int addressInterface(const QHostAddress& address)
{
    if (address.isNull()) {
        return 0;
    }
    for (const auto& adapter : QNetworkInterface::allInterfaces()) {
        if (!adapter.flags().testFlag(QNetworkInterface::IsUp)) {
            continue;
        }
        for (const auto& entry : adapter.addressEntries()) {
            if (entry.ip().isEqual(address)) {
                return adapter.index();
            }
        }
    }
    return 0;
}

int routeInterface(const QHostAddress& address)
{
    sockaddr_in ipv4{};
    sockaddr_in6 ipv6{};
    const bool isV4 = address.protocol() == QAbstractSocket::IPv4Protocol;
    if (isV4) {
        ipv4.sin_family = AF_INET;
        ipv4.sin_port = htons(443);
        ipv4.sin_addr.s_addr = htonl(address.toIPv4Address());
    } else if (address.protocol() == QAbstractSocket::IPv6Protocol) {
        ipv6.sin6_family = AF_INET6;
        ipv6.sin6_port = htons(443);
        const auto bytes = address.toIPv6Address();
        std::copy(std::begin(bytes.c), std::end(bytes.c), ipv6.sin6_addr.s6_addr);
        bool numeric = false;
        ipv6.sin6_scope_id = address.scopeId().toUInt(&numeric);
        if (!numeric && !address.scopeId().isEmpty()) {
            ipv6.sin6_scope_id = QNetworkInterface::interfaceIndexFromName(address.scopeId());
        }
    } else {
        return 0;
    }

#ifdef Q_OS_WIN
    SOCKADDR_INET destination{};
    if (isV4) {
        destination.Ipv4 = ipv4;
    } else {
        destination.Ipv6 = ipv6;
    }
    MIB_IPFORWARD_ROW2 route{};
    SOCKADDR_INET source{};
    return GetBestRoute2(nullptr, 0, nullptr, &destination, 0, &route, &source) == NO_ERROR
        ? int(route.InterfaceIndex) : 0;
#else
    // Connecting a UDP socket selects a source address without sending data.
    const int fd = socket(isV4 ? AF_INET : AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return 0;
    }
    const auto* destination = isV4 ? reinterpret_cast<const sockaddr*>(&ipv4)
                                   : reinterpret_cast<const sockaddr*>(&ipv6);
    const auto size = isV4 ? sizeof ipv4 : sizeof ipv6;
    sockaddr_storage source{};
    socklen_t length = sizeof source;
    const bool found = ::connect(fd, destination, size) == 0
        && getsockname(fd, reinterpret_cast<sockaddr*>(&source), &length) == 0;
    close(fd);
    return found ? addressInterface(QHostAddress(reinterpret_cast<const sockaddr*>(&source))) : 0;
#endif
}
}

ConnectionCheck::ConnectionCheck(QObject* parent)
    : QObject(parent)
    , m_network(new QNetworkAccessManager(this))
{
    m_network->setProxy(QNetworkProxy::NoProxy);
    m_deadline.setSingleShot(true);
    connect(&m_deadline, &QTimer::timeout, this, [this] {
        stopProbes();
        for (QString& result : m_results) {
            if (result.isEmpty()) {
                result = tr("Timed out");
            }
        }
        m_busy = false;
        emit changed();
    });
}

ConnectionCheck::~ConnectionCheck()
{
    stopProbes();
}

int ConnectionCheck::tunnelInterface(const QString& ip, const QString& ip6)
{
    const int ipv4 = addressInterface(QHostAddress(ip.section(QLatin1Char('/'), 0, 0)));
    return ipv4 > 0 ? ipv4 : addressInterface(QHostAddress(ip6.section(QLatin1Char('/'), 0, 0)));
}

QStringList ConnectionCheck::networkAddresses(int excludedInterface)
{
    QStringList addresses;
    for (const auto& adapter : QNetworkInterface::allInterfaces()) {
        const auto flags = adapter.flags();
        if (adapter.index() == excludedInterface || flags.testFlag(QNetworkInterface::IsLoopBack)
            || !flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning)) {
            continue;
        }
        for (const auto& entry : adapter.addressEntries()) {
            if (!entry.ip().isLinkLocal() && !entry.ip().isNull()) {
                addresses.append(QString::number(adapter.index()) + QLatin1Char('/') + entry.ip().toString());
            }
        }
    }
    addresses.sort();
    return addresses;
}

bool ConnectionCheck::hasTunnelDnsRoute(const QString& dns, int interfaceIndex)
{
    const auto servers = dnsServers(dns);
    return interfaceIndex > 0 && std::any_of(servers.cbegin(), servers.cend(),
        [interfaceIndex](const QHostAddress& address) { return routeInterface(address) == interfaceIndex; });
}

void ConnectionCheck::start(const QUrl& gateway, const QUrl& site, const QString& dns,
    const QString& zones, int tunnel)
{
    stopProbes();
    m_network->clearConnectionCache();
    m_results = QStringList(StageCount, QString());
    m_probingSite = !site.isEmpty();
    m_busy = true;
    m_deadline.start(15000);
    emit changed();

    lookupSystem(gateway, GatewayDns, site.isEmpty(), tunnel);
    if (site.isEmpty()) {
        setResult(SiteDns, tr("No site selected"));
    } else {
        lookupSystem(site, SiteDns, true, tunnel);
    }

    const auto servers = dnsServers(dns);
    const auto zoneList = zones.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (QString zone : zoneList) {
        zone = zone.trimmed();
        if (zone.startsWith(QLatin1Char('.'))) {
            zone.removeFirst();
        }
        if (!zone.isEmpty() && !servers.isEmpty()) {
            lookupVpnDns(zone.endsWith(QLatin1Char('.')) ? zone : zone + QLatin1Char('.'), servers);
            return;
        }
    }
    setResult(VpnDns, tr("No DNS zone supplied by the tunnel"));
}

void ConnectionCheck::lookupSystem(const QUrl& endpoint, Stage stage, bool probe, int tunnel)
{
    const auto resolved = [this, generation = m_generation, endpoint, stage, probe, tunnel](const QHostInfo& info) {
        if (generation != m_generation) {
            return;
        }
        const auto addresses = info.addresses();
        const bool ok = info.error() == QHostInfo::NoError && !addresses.isEmpty();
        setResult(stage, ok ? tr("Address found") : tr("Could not resolve the name"));
        if (!probe) {
            return;
        }
        if (!ok) {
            setResult(Route, tr("No address to check"));
            setResult(Web, tr("Skipped because the name did not resolve"));
            return;
        }
        bool throughVpn = false;
        bool outsideVpn = false;
        for (const auto& address : addresses) {
            const int index = routeInterface(address);
            throughVpn |= index > 0 && index == tunnel;
            outsideVpn |= index > 0 && index != tunnel;
        }
        setResult(Route, throughVpn && outsideVpn ? tr("Depends on the destination IP")
            : throughVpn ? tr("Through the VPN")
            : outsideVpn ? tr("Outside the VPN") : tr("No route found"));
        probeEndpoint(endpoint);
    };
    m_hostLookups.append(QHostInfo::lookupHost(endpoint.host(), this, resolved));
}

void ConnectionCheck::lookupVpnDns(const QString& name, const QList<QHostAddress>& servers, int index)
{
    auto* lookup = new QDnsLookup(QDnsLookup::NS, name, servers.at(index), this);
    m_dnsLookup = lookup;
    connect(lookup, &QDnsLookup::finished, this, [this, lookup, name, servers, index] {
        m_dnsLookup = nullptr;
        const auto error = lookup->error();
        lookup->deleteLater();
        if (error == QDnsLookup::NoError || error == QDnsLookup::NotFoundError) {
            setResult(VpnDns, tr("The DNS server responded"));
        } else if (error == QDnsLookup::ServerFailureError || error == QDnsLookup::ServerRefusedError) {
            setResult(VpnDns, tr("The DNS server rejected or could not answer the query"));
        } else if (index + 1 < servers.size()) {
            lookupVpnDns(name, servers, index + 1);
        } else {
            setResult(VpnDns, tr("The DNS servers could not answer"));
        }
    });
    QTimer::singleShot(4000, lookup, [lookup] { lookup->abort(); });
    lookup->lookup();
}

void ConnectionCheck::probeEndpoint(QUrl endpoint)
{
    endpoint.setPath(QStringLiteral("/"));
    endpoint.setQuery(QString());
    endpoint.setFragment(QString());
    QNetworkRequest request(endpoint);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setTransferTimeout(8000);
    auto* reply = m_network->head(request);
    m_reply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        m_reply = nullptr;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto error = reply->error();
        reply->deleteLater();
        if (status > 0) {
            setResult(Web, tr("Server replied with HTTP %1").arg(status));
        } else {
            setResult(Web, error == QNetworkReply::SslHandshakeFailedError ? tr("TLS handshake failed")
                                                                          : tr("Could not reach the server"));
        }
    });
}

void ConnectionCheck::setResult(Stage stage, const QString& result)
{
    m_results[stage] = result;
    m_busy = m_results.contains(QString());
    if (!m_busy) {
        m_deadline.stop();
    }
    emit changed();
}

void ConnectionCheck::stopProbes()
{
    ++m_generation;
    m_deadline.stop();
    for (int id : m_hostLookups) {
        QHostInfo::abortHostLookup(id);
    }
    m_hostLookups.clear();
    if (m_dnsLookup) {
        disconnect(m_dnsLookup, nullptr, this, nullptr);
        m_dnsLookup->abort();
        m_dnsLookup->deleteLater();
        m_dnsLookup = nullptr;
    }
    if (m_reply) {
        disconnect(m_reply, nullptr, this, nullptr);
        m_reply->abort();
        m_reply->deleteLater();
        m_reply = nullptr;
    }
}

void ConnectionCheck::cancel()
{
    stopProbes();
    m_results.clear();
    m_busy = false;
    emit changed();
}

QString ConnectionCheck::report() const
{
    if (m_results.isEmpty()) {
        return {};
    }
    const QStringList labels{tr("Gateway DNS"), tr("VPN DNS"), tr("Site DNS"),
        m_probingSite ? tr("Route to the site") : tr("Route to the gateway"),
        m_probingSite ? tr("Direct HTTP(S) to the site") : tr("Direct HTTP(S) to the gateway")};
    QStringList lines;
    for (int i = 0; i < labels.size(); ++i) {
        lines.append(labels.at(i) + QStringLiteral(" — ")
            + (m_results.at(i).isEmpty() ? tr("Checking…") : m_results.at(i)));
    }
    return lines.join(QLatin1Char('\n'));
}
