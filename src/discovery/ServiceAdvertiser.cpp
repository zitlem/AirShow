#include "discovery/ServiceAdvertiser.h"
#include "discovery/MdnsResponder.h"
#ifdef __linux__
#include "discovery/AvahiAdvertiser.h"
#elif defined(_WIN32) || defined(__APPLE__)
#include "discovery/BonjourAdvertiser.h"
#endif
#include <QByteArray>
#include <glib.h>

namespace airshow {

std::unique_ptr<ServiceAdvertiser> ServiceAdvertiser::create() {
    // AIRSHOW_MDNS=builtin skips the system mDNS service (testing, or a broken daemon).
    const bool builtinOnly = qgetenv("AIRSHOW_MDNS") == "builtin";

#ifdef _WIN32
    // Built-in first, even with Bonjour installed. Bonjour registrations point at
    // the machine's own host name, for which Bonjour also publishes link-local
    // IPv6 addresses; senders that pick one (VLC on Android) cannot connect. The
    // built-in responder has its own host name with IPv4 addresses only.
    auto builtin = std::make_unique<MdnsResponder>();
    if (builtin->isAvailable()) return builtin;
    if (!builtinOnly) {
        auto bonjour = std::make_unique<BonjourAdvertiser>();
        if (bonjour->isAvailable()) {
            g_message("ServiceAdvertiser: built-in responder unavailable — using Bonjour");
            return bonjour;
        }
    }
    return nullptr;
#else
    if (!builtinOnly) {
#ifdef __linux__
        auto system = std::make_unique<AvahiAdvertiser>();
#elif defined(__APPLE__)
        auto system = std::make_unique<BonjourAdvertiser>();
#endif
#if defined(__linux__) || defined(__APPLE__)
        if (system->isAvailable()) return system;
        g_message("ServiceAdvertiser: no system mDNS service — using AirShow's built-in responder");
#endif
    }
    auto builtin = std::make_unique<MdnsResponder>();
    if (!builtin->isAvailable()) return nullptr;
    return builtin;
#endif
}

} // namespace airshow
