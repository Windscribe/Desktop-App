#pragma once

#include <functional>
#include <optional>
#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

// A hydra profile (kind windscribe.hydra.profile, version 2 or 3): private UDP entry points, each in front
// of one Windscribe datacenter; hydra forwards to one of the datacenter's servers. A front applies to the datacenter with its datacenter_id; its WireGuard hostname is
// what hydra resolves, and only logged here. Version 3 may also list static IPs: an entry in front of one of the user's
// static IPs, applied to the static IP whose WireGuard server address (the one the app dials for it) is the entry's
// server; hydra forwards to that address. The profile carries addresses only; keys and AmneziaWG settings come from the
// session as usual. The parse rules match the hydra CLI's, so a file it writes always imports and a
// file with any other field (a pasted PrivateKey, or a version 1 server address) never does.
class HydraProfile
{
public:
    struct Front
    {
        QString location;     // the profile's own label; free text, so never what the app names it by
        QString datacenter;   // the datacenter's WireGuard hostname (the server list's wg_endpoint); optional, never matched on
        int datacenterId = 0; // the datacenter's id (the server list's group id), which the app matches on
        uint exitPort = 0;    // optional; hydra's own, unused by the app
        QString entryIp;
        uint entryPort = 0;

        // What names the front when the server list doesn't: its label, else its datacenter's hostname, else the id.
        QString label() const
        {
            return !location.isEmpty() ? location : !datacenter.isEmpty() ? datacenter : QString::number(datacenterId);
        }
        // The datacenter for logs: its hostname, or its id when the profile leaves the hostname out.
        QString loggedDatacenter() const { return !datacenter.isEmpty() ? datacenter : "datacenter " + QString::number(datacenterId); }
        QString endpoint() const { return entryIp + ":" + QString::number(entryPort); }
        // endpoint() for logs: the entry is often also the user's own egress address.
        QString redactedEndpoint() const { return redactIp(entryIp) + ":" + QString::number(entryPort); }
    };

    // A static IP entry (version 3). Only server says which static IP; the key, address and DNS are the static IP's own.
    struct StaticIp
    {
        QString server;       // the static IP's WireGuard server address (the static IP list's wg_ip), which the app matches on
        uint exitPort = 0;
        QString entryIp;
        uint entryPort = 0;

        QString endpoint() const { return entryIp + ":" + QString::number(entryPort); }
        // endpoint() for logs: the entry is often also the user's own egress address.
        QString redactedEndpoint() const { return redactIp(entryIp) + ":" + QString::number(entryPort); }
    };

    // What Preferences shows: the locations to select (at most kShownLocations, fronts then static IPs, each as
    // the app names it, or the profile's label or the static IP's server marked as unknown) and how many more
    // there are. For a profile whose fronts cover every location, all is set and only its static IPs are listed,
    // at most kShownLocations - 1: "All locations" takes a row.
    struct Locations
    {
        bool all = false;
        QStringList shown;
        int more = 0;
    };

    static constexpr int kMaxFileSize = 64 * 1024;
    static constexpr int kShownLocations = 3;

    // On failure returns nullopt and puts a message for the user in error. Only an import validates
    // (strict); a stored profile was validated when it was imported, so reading it back only needs its
    // fields to be readable, and a later, stricter app keeps it.
    static std::optional<HydraProfile> parse(const QByteArray &json, QString &error, bool strict = true);

    // An IPv4 address with its last octet hidden, for logs.
    static QString redactIp(const QString &ip);

    // A DNS name, as hydra checks a front's datacenter: dot-separated labels of ASCII letters, digits
    // and inner hyphens, 1-63 characters each, 253 in all, and at least two labels.
    static bool isHostname(const QString &name);

    const QString &id() const { return id_; }
    // Whether the fronts cover every Windscribe location there was when hydra wrote the profile; never without fronts.
    bool all() const { return all_ && !fronts_.isEmpty(); }
    const QVector<Front> &fronts() const { return fronts_; }
    const QVector<StaticIp> &staticIps() const { return staticIps_; }
    const QByteArray &json() const { return json_; }

    // The front for the datacenter with this id (a server list group's id), or nullptr.
    const Front *frontForDatacenter(int datacenterId) const;
    // The entry for the static IP with this WireGuard server address, or nullptr.
    const StaticIp *staticIpForServer(const QString &server) const;
    // One line per front, then one per static IP, for the CLI and the preferences page. serverListName gives
    // the app's own name for a datacenter, or an empty string when it isn't in the server list; only then does
    // the line use the profile's label, marked as not in the server list. staticIpName likewise names a static
    // IP by its WireGuard server address, from the user's static IPs; one they don't have shows the address.
    QStringList summary(const std::function<QString(int datacenterId)> &serverListName,
                        const std::function<QString(const QString &server)> &staticIpName = {}) const;
    Locations locations(const std::function<QString(int datacenterId)> &serverListName,
                        const std::function<QString(const QString &server)> &staticIpName = {}) const;

    // The imported profile lives in the app's data folder, next to the advanced parameters file.
    static QString path();
    // nullopt when nothing is imported, or when the stored file can't be read (logged, and the reason put
    // in error when given). Not validated again: see parse().
    static std::optional<HydraProfile> load(QString *error = nullptr);
    // Validates json and stores it, replacing any imported profile.
    static std::optional<HydraProfile> save(const QByteArray &json, QString &error);
    static bool remove();

private:
    QString id_;
    bool all_ = false;
    QVector<Front> fronts_;
    QVector<StaticIp> staticIps_;
    QByteArray json_;
};
