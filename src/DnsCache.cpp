#include "DnsCache.h"

#include "OcSettings.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>

namespace {
constexpr int RefreshIntervalMs = 30 * 1000;
constexpr int LookupTimeoutMs = 75 * 1000;

QStringList helperArguments(const QString& script)
{
    return {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
        QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"), QStringLiteral("-File"), script};
}

QString powershell()
{
    return QDir(qEnvironmentVariable("SystemRoot"))
        .filePath(QStringLiteral("System32/WindowsPowerShell/v1.0/powershell.exe"));
}

void sendRequest(QProcess* process, const QJsonObject& input)
{
    process->write(QJsonDocument(input).toJson(QJsonDocument::Compact));
    process->closeWriteChannel();
}
}

DnsCache::DnsCache(QObject* parent)
    : QObject(parent)
    , m_manual(new ManualDns(this))
{
    connect(m_manual, &ManualDns::savedChanged, this, [this] {
        if (busy()) {
            m_refreshPending = true;
        } else {
            refresh();
        }
    });
#ifdef Q_OS_WIN
    m_enabled = OcSettings().value(QStringLiteral("Settings/reserveDnsCache"), false).toBool();
    m_timer.setInterval(RefreshIntervalMs);
    connect(&m_timer, &QTimer::timeout, this, [this] { update(false); });
    // Drop entries left behind by a crashed process, even if the option is off.
    const QString hosts = QDir(qEnvironmentVariable("SystemRoot"))
        .filePath(QStringLiteral("System32/drivers/etc/hosts"));
    QFile file(hosts);
    if (file.open(QIODevice::ReadOnly) && file.readAll().contains("# OcelotDnsCache ")) {
        QTimer::singleShot(0, this, [this] {
            if (!busy()) {
                m_hostsMayHaveChanged = true;
                launch(request(QStringLiteral("Cleanup")), false);
            }
        });
    }
#endif
}

DnsCache::~DnsCache()
{
    cancel();
    removeOverrides();
}

QString DnsCache::profileKey(const QString& profile, const QString& gateway)
{
    if (profile.isEmpty()) {
        return {};
    }
    const QByteArray identity = profile.toUtf8() + '\0' + gateway.toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
}

void DnsCache::setEnabled(bool enabled)
{
#ifdef Q_OS_WIN
    if (m_enabled == enabled) {
        return;
    }
    m_enabled = enabled;
    OcSettings().setValue(QStringLiteral("Settings/reserveDnsCache"), enabled);
    if (enabled && available()) {
        m_timer.start();
        update(false);
    } else {
        m_timer.stop();
        cancel();
        removeOverrides();
        m_status.clear();
    }
    emit changed();
#else
    Q_UNUSED(enabled)
#endif
}

void DnsCache::start(const QString& key, const QString& zones, const QString& servers, int tunnel)
{
#ifdef Q_OS_WIN
    stop();
    m_key = key;
    for (QString zone : zones.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        zone = zone.trimmed();
        if (zone.startsWith(QLatin1Char('.'))) {
            zone.removeFirst();
        }
        if (!zone.isEmpty()) {
            m_zones.append(QString::fromLatin1(QUrl::toAce(zone)));
        }
    }
    m_zones.removeAll(QString());
    m_servers = servers.split(QRegularExpression(QStringLiteral("[,;\\s]+")), Qt::SkipEmptyParts);
    if (!m_key.isEmpty()) {
        m_manual->open(cachePath(m_key) + QStringLiteral(".manual"), m_zones, tunnel);
    }
    if (enabled() && available()) {
        m_timer.start();
        update(false);
    }
    emit changed();
#else
    Q_UNUSED(key)
    Q_UNUSED(zones)
    Q_UNUSED(servers)
    Q_UNUSED(tunnel)
#endif
}

void DnsCache::stop()
{
    m_manual->close();
    m_refreshPending = false;
    m_timer.stop();
    cancel();
    removeOverrides();
    m_key.clear();
    m_zones.clear();
    m_servers.clear();
    m_attempts = {};
    m_status.clear();
    emit changed();
}

void DnsCache::refresh()
{
    update(true);
}

void DnsCache::recheck()
{
    update(false, true);
}

void DnsCache::clear(const QString& key)
{
#ifdef Q_OS_WIN
    const QString target = m_key.isEmpty() ? key : m_key;
    if (busy() || target.isEmpty()) {
        return;
    }
    m_attempts = {};
    launch(request(m_key.isEmpty() ? QStringLiteral("ClearInactive") : QStringLiteral("Clear"), target), true);
#else
    Q_UNUSED(key)
#endif
}

void DnsCache::update(bool manual, bool force)
{
    if (!enabled() || !available() || busy()) {
        return;
    }
    QJsonObject input = request(QStringLiteral("Refresh"), m_key);
    input.insert(QStringLiteral("Manual"), m_manual->overrides());
    input.insert(QStringLiteral("Zones"), QJsonArray::fromStringList(m_zones));
    input.insert(QStringLiteral("Servers"), QJsonArray::fromStringList(m_servers));
    input.insert(QStringLiteral("Attempts"), m_attempts);
    input.insert(QStringLiteral("Force"), manual || force || m_attempts.isEmpty());
    m_hostsMayHaveChanged = true;
    launch(input, manual);
}

bool DnsCache::prepareScript()
{
    if (!m_script.isEmpty()) {
        return true;
    }
    QFile source(QStringLiteral(":/ocelot-dns-cache.ps1"));
    QFile target(m_scriptDirectory.filePath(QStringLiteral("dns-cache.ps1")));
    if (!m_scriptDirectory.isValid() || !source.open(QIODevice::ReadOnly) || !target.open(QIODevice::WriteOnly)) {
        return false;
    }
    const auto content = source.readAll();
    if (target.write(content) != content.size() || !target.flush()) {
        return false;
    }
    target.close();
    m_script = target.fileName();
    return true;
}

QString DnsCache::cachePath(const QString& key) const
{
    const QString directory = Portable::isActive() ? Portable::dataDirectory()
        : QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    return QDir(directory).filePath(QStringLiteral("dns-cache/") + key + QStringLiteral(".json"));
}

QJsonObject DnsCache::request(const QString& action, const QString& key) const
{
    return {{QStringLiteral("Action"), action},
        {QStringLiteral("ProcessId"), QCoreApplication::applicationPid()},
        {QStringLiteral("CachePath"), key.isEmpty() ? QString() : cachePath(key)}};
}

void DnsCache::launch(const QJsonObject& input, bool manual)
{
    if (!prepareScript()) {
        emit failed(tr("Could not prepare the DNS cache helper."), manual);
        return;
    }
    const QString action = input.value(QStringLiteral("Action")).toString();
    auto* process = new QProcess(this);
    m_job = process;
    emit changed();

    connect(process, &QProcess::started, this, [input, process] { sendRequest(process, input); });
    connect(process, &QProcess::finished, this, [this, process, action, manual](int code, QProcess::ExitStatus exit) {
        finish(process, action, manual, exit == QProcess::NormalExit && code == 0);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process, action, manual](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            finish(process, action, manual, false);
        }
    });
    QTimer::singleShot(LookupTimeoutMs, process, [process] {
        if (process->state() != QProcess::NotRunning) {
            process->kill();
        }
    });
    process->start(powershell(), helperArguments(m_script));
}

void DnsCache::finish(QProcess* process, const QString& action, bool manual, bool success)
{
    m_job = nullptr;
    process->deleteLater();
    const auto output = QJsonDocument::fromJson(process->readAllStandardOutput()).object();
    if (!success || (action == QStringLiteral("Refresh") && !output.contains(QStringLiteral("Names")))) {
        QString detail = QString::fromUtf8(process->readAllStandardError()).trimmed().left(1500);
        if (detail.isEmpty()) {
            detail = tr("The DNS cache helper did not complete.");
        }
        if (m_status != detail || manual) {
            emit failed(detail, manual);
        }
        m_status = detail;
    } else if (action == QStringLiteral("Refresh")) {
        const auto attempts = output.value(QStringLiteral("Attempts")).toObject();
        const qint64 oldest = QDateTime::currentSecsSinceEpoch() - 86400;
        const QJsonObject previous = m_attempts;
        for (auto it = previous.begin(); it != previous.end(); ++it) {
            if (it.value().toInteger() <= oldest) {
                m_attempts.remove(it.key());
            }
        }
        for (auto it = attempts.begin(); it != attempts.end(); ++it) {
            m_attempts.insert(it.key(), it.value());
        }
        m_status = tr("Learned: %1. Manual: %2. Active in hosts: %3. DNS errors: %4.")
            .arg(output.value(QStringLiteral("Names")).toInt())
            .arg(m_manual->names().size())
            .arg(output.value(QStringLiteral("Fallback")).toInt())
            .arg(output.value(QStringLiteral("Failures")).toInt());
        m_hostsMayHaveChanged = output.value(QStringLiteral("Fallback")).toInt() > 0;
    } else if (action.startsWith(QStringLiteral("Clear"))) {
        m_hostsMayHaveChanged = false;
        m_status = tr("The DNS cache was cleared.");
        m_refreshPending = !m_manual->names().isEmpty();
    } else if (action == QStringLiteral("Cleanup")) {
        m_hostsMayHaveChanged = false;
    }
    emit changed();
    if (m_refreshPending) {
        m_refreshPending = false;
        refresh();
    }
}

void DnsCache::cancel()
{
    if (auto* process = m_job) {
        m_job = nullptr;
        disconnect(process, nullptr, this, nullptr);
        if (process->state() != QProcess::NotRunning) {
            process->kill();
            process->waitForFinished(1000);
        }
        process->deleteLater();
    }
}

void DnsCache::removeOverrides()
{
    if (!m_hostsMayHaveChanged || !prepareScript()) {
        return;
    }
    QProcess process;
    process.start(powershell(), helperArguments(m_script));
    if (process.waitForStarted(1000)) {
        sendRequest(&process, request(QStringLiteral("Cleanup")));
        if (process.waitForFinished(3500) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) {
            m_hostsMayHaveChanged = false;
            return;
        }
    }
    if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(1000);
    }
    emit failed(tr("Could not remove Ocelot's entries from the Windows hosts file."), false);
}
