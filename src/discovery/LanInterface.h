#pragma once
#include <QHostAddress>
#include <QList>
#include <QNetworkInterface>
#include <QString>

namespace airshow {

// The facts about one network adapter that decide whether it faces the LAN.
struct LanCandidate {
    QString name;       // what libupnp calls it (Windows: the friendly name)
    QString mac;        // "0A:00:27:00:00:04"
    QHostAddress ipv4;
    QNetworkInterface::InterfaceType type = QNetworkInterface::Unknown;
};

// The adapter LAN senders are most likely to be on: the one holding the address
// of the default route, else a physical adapter with a private address. Empty if
// neither applies.
QString chooseLanInterface(const QList<LanCandidate>& adapters,
                           const QHostAddress& defaultRouteAddress);

// chooseLanInterface() over this machine's adapters.
QString lanInterfaceName();

} // namespace airshow
