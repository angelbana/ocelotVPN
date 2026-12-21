#include "ManualDns.h"

#include "ConnectionCheck.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSslSocket>
#include <QTimer>

namespace {
constexpr int MaxBytes = 8192;
constexpr int MaxNames = 16;
}

ManualDns::ManualDns(QObject* parent)
    : QObject(parent)
{
}

void ManualDns::open(const QString& path, const QStringList& zones, int tunnel)
{
    close();
    m_path = path;
    m_zones = zones;
    m_tunnel = tunnel;
    QFile file(path);
    if (file.exists()) {
        Entries entries;
        if (file.open(QIODevice::ReadOnly) && file.size() <= MaxBytes
            && parse(QString::fromUtf8(file.readAll()), entries)) {
            m_saved = entries;
        } else {
            m_message = tr("Cannot load this list. Check the VPN zones before replacing it.");
        }
    }
    emit changed();
}

void ManualDns::close()
{
    m_tunnel = 0;
    m_path.clear();
    m_zones.clear();
    m_saved.clear();
    reset();
}

void ManualDns::reset()
{
    for (auto* socket : m_pending) {
        disconnect(socket, nullptr, this, nullptr);
        socket->abort();
        socket->deleteLater();
    }
    m_pending.clear();
    m_verified.clear();
    m_message.clear();
    emit changed();
}

QString ManualDns::format(const Entries& entries)
{
    QStringList lines;
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        lines.append(it.key() + QLatin1Char(' ') + it.value());
    }
    return lines.join(QLatin1Char('\n'));
}

QString ManualDns::saved() const
{
    return format(m_saved);
}

QString ManualDns::verified() const
{
    return checking() ? QString() : format(m_verified);
}

bool ManualDns::parse(const QString& text, Entries& entries)
{
    if (text.size() > MaxBytes) {
        m_message = tr("The list is too long.");
        return false;
    }
    static const QRegularExpression host(QStringLiteral(
        "^(?:[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\\.)+[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?$"));
    static const QRegularExpression space(QStringLiteral("[ \\t]+"));
    int line = 0;
    for (const auto& raw : text.split(QLatin1Char('\n'))) {
        ++line;
        const QString value = raw.trimmed().toLower();
        if (value.isEmpty()) {
            continue;
        }
        auto parts = value.split(space);
        if (parts.size() == 2 && !QHostAddress(parts.first()).isNull()) {
            parts.swapItemsAt(0, 1);
        }
        QString name = parts.first();
        if (name.endsWith(QLatin1Char('.'))) {
            name.chop(1);
        }
        const QHostAddress ip(parts.last());
        if (parts.size() != 2 || name.size() > 253 || !host.match(name).hasMatch()
            || !QHostAddress(name).isNull() || ip.protocol() != QAbstractSocket::IPv4Protocol
            || ip.toString() != parts.last() || ip.isLoopback() || ip.isLinkLocal()
            || (ip.toIPv4Address() >> 24) == 0 || (ip.toIPv4Address() >> 24) >= 224) {
            m_message = tr("Line %1: enter a domain and a valid IPv4 address.").arg(line);
            return false;
        }
        if (!ConnectionCheck::inZone(name, m_zones)) {
            m_message = tr("Line %1: domain outside this VPN's DNS zones.").arg(line);
            return false;
        }
        if (entries.contains(name) || entries.size() >= MaxNames) {
            m_message = tr("Line %1: use up to 16 different domains, once each.").arg(line);
            return false;
        }
        entries.insert(name, parts.last());
    }
    return true;
}

QJsonArray ManualDns::overrides() const
{
    QJsonArray result;
    for (auto it = m_saved.cbegin(); it != m_saved.cend(); ++it) {
        if (ConnectionCheck::viaTunnel(QHostAddress(it.value()), m_tunnel)) {
            result.append(QJsonObject{{QStringLiteral("Name"), it.key()}, {QStringLiteral("Address"), it.value()}});
        }
    }
    return result;
}

void ManualDns::check(const QString& input)
{
    reset();
    Entries entries;
    if (!ready() || !parse(input, entries) || entries.isEmpty()) {
        if (m_message.isEmpty()) {
            m_message = tr("Connect to the VPN and enter at least one address.");
        }
        emit changed();
        return;
    }
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        const auto name = it.key();
        const auto ip = it.value();
        if (!ConnectionCheck::viaTunnel(QHostAddress(ip), m_tunnel)) {
            m_message += tr("%1 — no route through this VPN.").arg(name) + QLatin1Char('\n');
            continue;
        }
        auto* socket = new QSslSocket(this);
        m_pending.append(socket);
        socket->setProxy(QNetworkProxy::NoProxy);
        socket->setPeerVerifyMode(QSslSocket::VerifyPeer);
        connect(socket, &QSslSocket::encrypted, this, [this, socket, name, ip] {
            finish(socket, name, ip, {});
        });
        connect(socket, &QSslSocket::errorOccurred, this, [this, socket, name, ip](auto error) {
            finish(socket, name, ip, error == QAbstractSocket::SslHandshakeFailedError
                ? tr("TLS or certificate failed") : tr("TCP connection failed"));
        });
        QTimer::singleShot(8000, socket, [this, socket, name, ip] {
            finish(socket, name, ip, tr("Timed out"));
        });
        // Connect to the numeric address but verify the certificate for the DNS name.
        socket->connectToHostEncrypted(ip, 443, name);
    }
    emit changed();
}

void ManualDns::finish(QSslSocket* socket, const QString& name, const QString& ip, const QString& error)
{
    if (!m_pending.removeOne(socket)) {
        return;
    }
    disconnect(socket, nullptr, this, nullptr);
    const bool ok = error.isEmpty() && socket->peerAddress() == QHostAddress(ip)
        && ConnectionCheck::viaTunnel(socket->peerAddress(), m_tunnel);
    socket->abort();
    socket->deleteLater();
    if (ok) {
        m_verified.insert(name, ip);
    }
    m_message += name + QStringLiteral(" — ")
        + (ok ? tr("VPN route and TLS on port 443 verified")
              : error.isEmpty() ? tr("Route changed") : error) + QLatin1Char('\n');
    emit changed();
}

bool ManualDns::save(const QString& input)
{
    Entries entries;
    if (!ready() || checking() || !parse(input, entries)) {
        emit changed();
        return false;
    }
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        if (m_saved.value(it.key()) != it.value() && (m_verified.value(it.key()) != it.value()
                || !ConnectionCheck::viaTunnel(QHostAddress(it.value()), m_tunnel))) {
            m_message = tr("Verify all new or changed addresses before saving.");
            emit changed();
            return false;
        }
    }
    QSaveFile file(m_path);
    const auto bytes = format(entries).toUtf8();
    if (!QDir().mkpath(QFileInfo(m_path).absolutePath()) || !file.open(QIODevice::WriteOnly)
        || file.write(bytes) != bytes.size() || !file.commit()) {
        m_message = tr("Could not save manual addresses.");
        emit changed();
        return false;
    }
    m_saved = entries;
    m_message = tr("Saved to this profile. See the cache status for active entries.");
    emit savedChanged();
    emit changed();
    return true;
}
