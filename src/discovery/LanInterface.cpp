#include "discovery/LanInterface.h"

#include <QUdpSocket>

namespace airshow {

namespace {

bool isPrivateLan(const QHostAddress& a) {
    return a.isInSubnet(QHostAddress(QStringLiteral("10.0.0.0")), 8) ||
           a.isInSubnet(QHostAddress(QStringLiteral("172.16.0.0")), 12) ||
           a.isInSubnet(QHostAddress(QStringLiteral("192.168.0.0")), 16);
}

bool isVpn(const LanCandidate& c) { return c.type == QNetworkInterface::Ppp; }

// Host-only and container adapters, by name or by the hypervisor's MAC prefix.
bool isVirtual(const LanCandidate& c) {
    if (c.type == QNetworkInterface::Virtual) return true;
    for (const char* mac : {"0A:00:27", "00:50:56", "00:15:5D"})
        if (c.mac.startsWith(QLatin1String(mac), Qt::CaseInsensitive)) return true;
    for (const char* word : {"virtualbox", "vmware", "vethernet", "vboxnet", "vmnet",
                             "virbr", "docker", "veth", "tailscale"})
        if (c.name.contains(QLatin1String(word), Qt::CaseInsensitive)) return true;
    return false;
}

} // namespace

QString chooseLanInterface(const QList<LanCandidate>& adapters,
                           const QHostAddress& defaultRouteAddress) {
    // The default route wins even on a virtual adapter: a Hyper-V external
    // switch, or AirShow running inside a VM, is how that machine reaches the LAN.
    for (const auto& c : adapters)
        if (c.ipv4 == defaultRouteAddress && isPrivateLan(c.ipv4) && !isVpn(c))
            return c.name;

    // No default route, or it goes through a VPN.
    QString wired;
    for (const auto& c : adapters) {
        if (!isPrivateLan(c.ipv4) || isVpn(c) || isVirtual(c)) continue;
        if (c.type == QNetworkInterface::Wifi) return c.name;
        if (wired.isEmpty()) wired = c.name;
    }
    return wired;
}

QString lanInterfaceName() {
    QList<LanCandidate> adapters;
    for (const auto& net : QNetworkInterface::allInterfaces()) {
        const auto flags = net.flags();
        if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning) ||
            !(flags & QNetworkInterface::CanMulticast) || (flags & QNetworkInterface::IsLoopBack))
            continue;
#ifdef _WIN32
        const QString name = net.humanReadableName();
#else
        const QString name = net.name();
#endif
        for (const auto& entry : net.addressEntries())
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol)
                adapters.append({name, net.hardwareAddress(), entry.ip(), net.type()});
    }

    // Connecting a UDP socket sends nothing; it only makes the OS pick the
    // source address it would route from.
    QUdpSocket probe;
    probe.connectToHost(QHostAddress(QStringLiteral("8.8.8.8")), 53);
    const QHostAddress route =
        probe.waitForConnected(500) ? probe.localAddress() : QHostAddress();

    return chooseLanInterface(adapters, route);
}

} // namespace airshow
