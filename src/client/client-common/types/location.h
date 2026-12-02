#pragma once

#include "enums.h"
#include "locationid.h"
#include "pingtime.h"
#include "protocol.h"

namespace types {

struct City
{
    LocationID id;
    int idNum = -1;
    QString city;
    QString nick;
    PingTime pingTimeMs;
    bool isPremiumOnly = false;
    bool isDisabled = false;

    // specific for static IP location
    QString staticIpCountryCode;
    QString staticIpShortName;
    QString staticIpType;
    QString staticIp;
    // The WireGuard server address the app dials for this static IP (the static IP list's wg_ip).
    QString staticIpWgIp;

    // specific for custom config location
    CUSTOM_CONFIG_TYPE customConfigType = CUSTOM_CONFIG_OPENVPN;
    Protocol customConfigProtocol;
    uint customConfigPort = 0;
    bool customConfigIsCorrect = false;
    QString customConfigErrorMessage;

    bool is10Gbps = false;
    bool isNoP2P = false;
    int health = 0;     // correct values [0..100]

    // The datacenter's id (the server list's group id); API locations only, 0 otherwise.
    int datacenterId = 0;

    bool operator==(const City &other) const;
    bool operator!=(const City &other) const;
};

struct Location
{
    LocationID id;
    int idNum = -1;
    QString name;
    QString countryCode;
    QString shortName;
    bool isPremiumOnly = false;
    QVector<City> cities;

    bool operator==(const Location &other) const;
    bool operator!=(const Location &other) const;

    // utils functions
    static QVector<Location> loadLocationsFromJson(const QByteArray &arr);
    static Location loadLocationFromJson(const QByteArray &arr);

private:
    static Location locationFromJsonObject(const QJsonObject &obj);

};

} //namespace types
