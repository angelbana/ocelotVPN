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
#include <QElapsedTimer>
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

bool ConnectionCheck::viaTunnel(const QHostAddress& address, int tunnel)
{
    return tunnel > 0 && routeInterface(address) == tunnel;
}

bool ConnectionCheck::inZone(const QString& name, const QStringList& zones)
{
    for (QString zone : zones) {
        zone = zone.trimmed().toLower();
        if (zone.startsWith(QLatin1Char('.'))) {
            zone.removeFirst();
        }
        if (zone.endsWith(QLatin1Char('.'))) {
            zone.chop(1);
        }
        zone = QString::fromLatin1(QUrl::toAce(zone));
        if (!zone.isEmpty() && (name == zone || name.endsWith(QLatin1Char('.') + zone))) {
            return true;
        }
    }
    return false;
}

void ConnectionCheck::start(const QUrl& gateway, const QUrl& site, const QString& dns,
    const QString& zones, int tunnel, const QStringList& savedNames)
{
    stopProbes();
    m_network->clearConnectionCache();
    m_results = QStringList(StageCount, QString());
    m_probingSite = !site.isEmpty();
    m_site = QString::fromLatin1(QUrl::toAce(site.host())).toLower();
    if (m_site.endsWith(QLatin1Char('.'))) {
        m_site.chop(1);
    }
    m_details.clear();
    m_dnsResults.clear();
    m_systemIps.clear();
    m_siteAnswers.clear();
    m_remaining = m_answered = m_http = 0;
    m_systemOk = m_vpnRoute = m_siteQueried = false;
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
    if (servers.isEmpty()) {
        setResult(VpnDns, tr("No DNS server supplied by the VPN"));
        return;
    }
    const auto zoneList = zones.split(QLatin1Char(','), Qt::SkipEmptyParts);
    QStringList targets;
    for (const auto& entry : QStringList{m_site} + savedNames) {
        auto name = QString::fromLatin1(QUrl::toAce(entry)).toLower();
        if (name.endsWith(QLatin1Char('.'))) {
            name.chop(1);
        }
        if (!name.isEmpty() && QHostAddress(name).isNull() && !targets.contains(name)
            && (inZone(name, zoneList) || (zoneList.isEmpty() && name == m_site))) {
            targets.append(name);
            if (targets.size() == 32) {
                m_details.append(tr("Only the first 32 matching domains are checked."));
                break;
            }
        }
    }
    if (targets.isEmpty()) {
        setResult(VpnDns, tr("Skipped. Enter a domain in a VPN zone or add a work link."));
        return;
    }
    QList<QHostAddress> routed;
    for (const auto& server : servers) {
        const bool ok = viaTunnel(server, tunnel);
        m_details.append(tr("DNS %1 — %2").arg(server.toString(), ok ? tr("Through the VPN")
            : tr("No confirmed VPN route")));
        if (ok && !routed.contains(server)) {
            routed.append(server);
        }
    }
    if (routed.isEmpty()) {
        setResult(VpnDns, tr("No VPN route to the DNS servers. Check the tunnel routes."));
        return;
    }
    m_siteQueried = targets.contains(m_site);
    m_remaining = targets.size();
    for (const auto& name : targets) {
        lookupVpnDns(name, routed);
    }
}

void ConnectionCheck::lookupSystem(const QUrl& endpoint, Stage stage, bool probe, int tunnel)
{
    const auto resolved = [this, generation = m_generation, endpoint, stage, probe, tunnel](const QHostInfo& info) {
        if (generation != m_generation) {
            return;
        }
        const auto addresses = info.addresses();
        const bool ok = info.error() == QHostInfo::NoError && !addresses.isEmpty();
        if (stage == SiteDns) {
            m_systemOk = ok;
        }
        if (stage == SiteDns || !m_probingSite) {
            QStringList routes;
            for (const auto& address : addresses) {
                if (address.protocol() == QAbstractSocket::IPv4Protocol) {
                    m_systemIps.append(address.toString());
                }
                const int index = routeInterface(address);
                routes.append(address.toString() + QStringLiteral(" (") + (index <= 0 ? tr("No route found")
                    : index == tunnel ? tr("Through the VPN") : tr("Outside the VPN")) + QLatin1Char(')'));
            }
            m_details.append(tr("System lookup for %1 — %2").arg(endpoint.host(),
                ok ? routes.join(QStringLiteral(", ")) : tr("Could not resolve the name")));
        }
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
        m_vpnRoute = throughVpn && !outsideVpn;
        setResult(Route, throughVpn && outsideVpn ? tr("Depends on the destination IP")
            : throughVpn ? tr("Through the VPN")
            : outsideVpn ? tr("Outside the VPN") : tr("No route found"));
        probeEndpoint(endpoint);
    };
    m_hostLookups.append(QHostInfo::lookupHost(endpoint.host(), this, resolved));
}

void ConnectionCheck::lookupVpnDns(const QString& name, const QList<QHostAddress>& servers, int index)
{
    auto* lookup = new QDnsLookup(QDnsLookup::A, name + QLatin1Char('.'), servers.at(index), this);
    m_lookups.append(lookup);
    connect(lookup, &QDnsLookup::finished, this, [this, lookup, name, servers, index] {
        m_lookups.removeOne(lookup);
        lookup->deleteLater();
        QStringList addresses;
        QString status;
        switch (lookup->error()) {
        case QDnsLookup::NoError:
            for (const auto& record : lookup->hostAddressRecords()) {
                if (record.value().protocol() == QAbstractSocket::IPv4Protocol) {
                    addresses.append(record.value().toString());
                }
            }
            status = addresses.isEmpty() ? tr("No A record") : tr("A record found");
            break;
        case QDnsLookup::NotFoundError: status = tr("Name not found (NXDOMAIN)"); break;
        case QDnsLookup::ServerRefusedError: status = tr("Query refused"); break;
        case QDnsLookup::ServerFailureError: status = tr("DNS server failure"); break;
        case QDnsLookup::OperationCancelledError:
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        case QDnsLookup::TimeoutError:
#endif
            status = tr("Timed out"); break;
        default: status = tr("DNS query failed"); break;
        }
        m_details.append(tr("%1 → %2 (A) — %3").arg(servers.at(index).toString(), name,
            addresses.isEmpty() ? status : addresses.join(QStringLiteral(", "))));
        if (addresses.isEmpty() && index + 1 < servers.size()) {
            lookupVpnDns(name, servers, index + 1);
            return;
        }
        if (!addresses.isEmpty()) {
            ++m_answered;
            if (name == m_site) {
                m_siteAnswers = addresses;
            }
        }
        m_dnsResults.insert(name, status);
        if (--m_remaining == 0) {
            QString outcome = tr("A records found for %1 of %2 domains").arg(m_answered).arg(m_dnsResults.size());
            if (m_siteQueried) {
                outcome += QStringLiteral(". ") + tr("Selected site — %1").arg(m_dnsResults.value(m_site));
            } else if (m_probingSite) {
                outcome += QStringLiteral(". ") + tr("Selected site outside the VPN zones");
            }
            setResult(VpnDns, outcome);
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
    QElapsedTimer elapsed;
    elapsed.start();
    auto* reply = m_network->head(request);
    m_reply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply, elapsed] {
        m_reply = nullptr;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        m_http = status;
        const auto error = reply->error();
        reply->deleteLater();
        if (status > 0) {
            const QString transport = reply->url().scheme() == QStringLiteral("https")
                ? tr("TCP and TLS established") : tr("TCP established, no TLS");
            setResult(Web, tr("%1. HTTP %2 in %3 ms").arg(transport).arg(status).arg(elapsed.elapsed()));
        } else {
            switch (error) {
            case QNetworkReply::ConnectionRefusedError: setResult(Web, tr("TCP connection refused")); break;
            case QNetworkReply::SslHandshakeFailedError: setResult(Web, tr("TLS handshake failed")); break;
            case QNetworkReply::TimeoutError:
            case QNetworkReply::OperationCanceledError: setResult(Web, tr("Timed out")); break;
            default: setResult(Web, tr("Could not reach the server")); break;
            }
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
    for (auto* lookup : m_lookups) {
        disconnect(lookup, nullptr, this, nullptr);
        lookup->abort();
        lookup->deleteLater();
    }
    m_lookups.clear();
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

QString ConnectionCheck::details() const
{
    return m_results.isEmpty() ? QString() : m_details.join(QLatin1Char('\n'));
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
    if (!m_busy) {
        QString summary;
        if (!m_probingSite) {
            summary = m_http > 0
                ? tr("The gateway responded. Its root page may return 404. Enter a site to check access.")
                : tr("The gateway did not respond over HTTP. Check its address and connection.");
        } else if (!m_systemOk) {
            summary = !m_siteAnswers.isEmpty()
                ? tr("VPN DNS returned an IP but the system did not. Check split DNS and local resolver settings.")
                : tr("System lookup failed. Check the site name, VPN DNS and its route.");
        } else if (m_http == 0) {
            summary = tr("Name resolved but no HTTP reply. Check routing, TCP access and TLS.");
        } else if (m_siteQueried && m_siteAnswers.isEmpty()) {
            summary = tr("The site responded without a confirmed VPN DNS answer. The system may be using cache or hosts.");
        } else if (m_vpnRoute) {
            summary = tr("The site responded and its route goes through the VPN.");
        } else {
            summary = tr("The site responded. Check the route below before assuming VPN access.");
        }
        lines.append(summary);
        if (m_probingSite && m_http >= 400) {
            lines.append(tr("HTTP indicates an error at the root path. Check the actual page in a browser."));
        }
        if (!m_siteAnswers.isEmpty() && m_systemOk) {
            const bool match = std::any_of(m_systemIps.cbegin(), m_systemIps.cend(),
                [this](const QString& ip) { return m_siteAnswers.contains(ip); });
            lines.append(match ? tr("System and VPN DNS share an IPv4 address.")
                : tr("No common IPv4 address. Check local overrides and DNS rotation."));
        }
        lines.append(QString());
    }
    for (int i = 0; i < labels.size(); ++i) {
        lines.append(labels.at(i) + QStringLiteral(" — ")
            + (m_results.at(i).isEmpty() ? tr("Checking…") : m_results.at(i)));
    }
    lines.append(tr("HTTP checks only the root path (HEAD /), without signing in."));
    return lines.join(QLatin1Char('\n'));
}
