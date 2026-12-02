#include "hydraprofile.test.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QtTest>

#include "utils/hydraprofile.h"

namespace {

// What `hydra up` writes.
const QByteArray kProfile = R"({
  "version": 2,
  "kind": "windscribe.hydra.profile",
  "hydra_id": "lab",
  "created_at": "2026-10-28T19:00:00Z",
  "fronts": [
    {"location": "Toronto, The 6", "datacenter": "yyz-12-wg.example.com", "datacenter_id": 12, "exit_port": 443,
     "entry_ip": "203.0.113.5", "entry_port": 443, "protocol": "wireguard"},
    {"datacenter": "fra-2-wg.example.com", "datacenter_id": 2, "exit_port": 443, "entry_ip": "203.0.113.5",
     "entry_port": 8443}
  ]
})";

// What `hydra up` writes once a static IP is mapped too.
const QByteArray kVersion3Profile = R"({
  "version": 3,
  "kind": "windscribe.hydra.profile",
  "hydra_id": "lab",
  "fronts": [
    {"datacenter": "yyz-12-wg.example.com", "datacenter_id": 12, "exit_port": 443, "entry_ip": "203.0.113.5", "entry_port": 443}
  ],
  "static_ips": [
    {"server": "198.51.100.7", "exit_port": 443, "entry_ip": "203.0.113.5", "entry_port": 8443},
    {"server": "198.51.100.8", "exit_port": 65142, "entry_ip": "203.0.113.6", "entry_port": 443}
  ]
})";

// What an older hydra wrote: one server per front.
const QByteArray kVersion1Profile = R"({"version":1,"kind":"windscribe.hydra.profile","fronts":[{
    "exit_hostname":"ca-114.example","exit_ip":"198.51.100.10","exit_port":443,
    "entry_ip":"203.0.113.5","entry_port":443}]})";

// kProfile's first front with one field replaced (or added).
QByteArray withFrontField(const QString &field, const QString &json)
{
    QString front = R"({"location":"Toronto","datacenter":"yyz-12-wg.example.com","datacenter_id":12,
        "exit_port":443,"entry_ip":"203.0.113.5","entry_port":443})";
    const QRegularExpression existing(QString(R"("%1":("[^"]*"|[^,}]*))").arg(field));
    if (front.contains(existing)) {
        front.replace(existing, QString(R"("%1":%2)").arg(field, json));
    } else {
        front.replace("{", QString(R"({"%1":%2,)").arg(field, json));
    }
    return QString(R"({"version":2,"kind":"windscribe.hydra.profile","fronts":[%1]})").arg(front).toUtf8();
}

// A version 3 profile with no fronts and one static IP entry, with one field replaced (or added, or with
// json empty, removed).
QByteArray withStaticIpField(const QString &field, const QString &json)
{
    QString entry = R"({"server":"198.51.100.7","exit_port":443,"entry_ip":"203.0.113.5","entry_port":8443})";
    const QRegularExpression existing(QString(R"("%1":("[^"]*"|[^,}]*),?)").arg(field));
    if (json.isEmpty()) {
        entry.replace(existing, "");
        entry.replace(",}", "}");
    } else if (entry.contains(existing)) {
        entry.replace(QRegularExpression(QString(R"("%1":("[^"]*"|[^,}]*))").arg(field)), QString(R"("%1":%2)").arg(field, json));
    } else {
        entry.replace("{", QString(R"({"%1":%2,)").arg(field, json));
    }
    return QString(R"({"version":3,"kind":"windscribe.hydra.profile","fronts":[],"static_ips":[%1]})").arg(entry).toUtf8();
}

bool parses(const QByteArray &json, QString *errorOut = nullptr)
{
    QString error;
    const bool ok = HydraProfile::parse(json, error).has_value();
    if (errorOut) {
        *errorOut = error;
    }
    return ok;
}

}  // namespace

void TestHydraProfile::initTestCase()
{
    QStandardPaths::setTestModeEnabled(true);
}

void TestHydraProfile::init()
{
    HydraProfile::remove();
}

void TestHydraProfile::testParsesTheCliProfile()
{
    QString error;
    const auto p = HydraProfile::parse(kProfile, error);
    QVERIFY2(p.has_value(), qPrintable(error));
    QCOMPARE(p->id(), QString("lab"));
    QCOMPARE(p->fronts().size(), 2);
    QCOMPARE(p->fronts()[0].location, QString("Toronto, The 6"));
    QCOMPARE(p->fronts()[0].datacenter, QString("yyz-12-wg.example.com"));
    QCOMPARE(p->fronts()[0].datacenterId, 12);
    QCOMPARE(p->fronts()[0].endpoint(), QString("203.0.113.5:443"));
    QCOMPARE(p->fronts()[1].exitPort, 443u);
    QCOMPARE(p->fronts()[1].location, QString());
}

void TestHydraProfile::testRejectsUnknownFields()
{
    QString error;
    QVERIFY(!parses(withFrontField("PrivateKey", R"("aGVsbG8=")"), &error));
    QVERIFY2(error.contains("PrivateKey"), qPrintable(error));

    QByteArray topLevel = kProfile;
    topLevel.replace(R"("hydra_id": "lab",)", R"("hydra_id": "lab", "PresharedKey": "x",)");
    QVERIFY(!parses(topLevel, &error));
    QVERIFY2(error.contains("PresharedKey"), qPrintable(error));
}

void TestHydraProfile::testRejectsBadAddressesAndPorts()
{
    QVERIFY(parses(withFrontField("entry_port", "65535")));
    QVERIFY(!parses(withFrontField("entry_ip", R"("2001:db8::1")")));
    QVERIFY(!parses(withFrontField("entry_ip", R"("hydra.example")")));
    QVERIFY(!parses(withFrontField("entry_ip", R"("")")));
    QVERIFY(!parses(withFrontField("entry_port", "0")));
    QVERIFY(!parses(withFrontField("entry_port", "65536")));
    QVERIFY(!parses(withFrontField("entry_port", "443.5")));
    QVERIFY(!parses(withFrontField("exit_port", R"("443")")));
    QVERIFY(!parses(withFrontField("exit_port", "0")));
    QVERIFY(!parses(withFrontField("protocol", R"("openvpn")")));
    QVERIFY(parses(withFrontField("protocol", R"("wireguard")")));
}

void TestHydraProfile::testRejectsWrongKindVersionAndShape()
{
    QByteArray json = kProfile;
    QVERIFY(!parses(json.replace("windscribe.hydra.profile", "windscribe.other")));
    json = kProfile;
    QString error;
    QVERIFY(!parses(json.replace(R"("version": 2)", R"("version": 4)"), &error));
    QVERIFY2(error.contains("versions 2 and 3"), qPrintable(error));
    // Version 3 is version 2 with static IPs, which it may leave out.
    json = kProfile;
    QVERIFY(parses(json.replace(R"("version": 2)", R"("version": 3)"), &error));
    json = kProfile;
    QVERIFY(!parses(json.replace(R"("version": 2,)", ""), &error));
    QVERIFY(!parses(R"({"version":2,"kind":"windscribe.hydra.profile","fronts":[]})"));
    QVERIFY(!parses(R"({"version":2,"kind":"windscribe.hydra.profile"})"));
    QVERIFY(!parses("[Interface]\nPrivateKey = x\n"));
    QVERIFY(!parses(QByteArray(HydraProfile::kMaxFileSize + 1, ' ')));
}

void TestHydraProfile::testRefusesAVersion1Profile()
{
    QString error;
    QVERIFY(!parses(kVersion1Profile, &error));
    QCOMPARE(error, QString("This hydra profile is from an older hydra and names one server; ask for a new one."));
}

void TestHydraProfile::testRejectsAServerAddress()
{
    // A version 1 field in a version 2 profile: a front never names one of the datacenter's servers.
    QString error;
    QVERIFY(!parses(withFrontField("exit_ip", R"("198.51.100.10")"), &error));
    QVERIFY2(error.contains("exit_ip"), qPrintable(error));
    QVERIFY(!parses(withFrontField("exit_hostname", R"("ca-114.example")"), &error));
    QVERIFY2(error.contains("exit_hostname"), qPrintable(error));
}

void TestHydraProfile::testDatacenterMustBeAHostname()
{
    QVERIFY(HydraProfile::isHostname("yyz-12-wg.windscribe.com"));
    QVERIFY(HydraProfile::isHostname("locl-1-wg.dev.test"));
    QVERIFY(HydraProfile::isHostname(QString(63, 'a') + ".example"));
    QVERIFY(!HydraProfile::isHostname(QString(64, 'a') + ".example"));
    const QString longest = QString(63, 'a') + "." + QString(63, 'b') + "." + QString(63, 'c') + "." + QString(61, 'd');
    QCOMPARE(longest.size(), 253);
    QVERIFY(HydraProfile::isHostname(longest));
    QVERIFY(!HydraProfile::isHostname(longest + "d"));
    const QStringList bad = {"", "localhost", "a..b", ".a.example", "a.example.", "-a.example", "a-.example", "a b.example",
                             "a_b.example", "a:443.example", "203.0.113.5:443", QString(QChar(0xe9)) + ".example"};
    for (const QString &name : bad) {
        QVERIFY2(!HydraProfile::isHostname(name), qPrintable(name));
    }

    QString error;
    QVERIFY(!parses(withFrontField("datacenter", R"("localhost")"), &error));
    QVERIFY2(error.contains("datacenter"), qPrintable(error));
    QVERIFY(!parses(withFrontField("datacenter", R"(" yyz-12-wg.example.com")")));
    QVERIFY(!parses(withFrontField("datacenter", "12")));
}

void TestHydraProfile::testDatacenterAndExitPortAreOptional()
{
    // A front needs only datacenter_id, entry_ip and entry_port, in version 2 and 3: the app matches on the id and
    // never uses exit_port.
    const QString minimal = R"({"datacenter_id":12,"entry_ip":"203.0.113.5","entry_port":443})";
    for (const QString &version : {QString("2"), QString("3")}) {
        QString error;
        const auto p = HydraProfile::parse(
            QString(R"({"version":%1,"kind":"windscribe.hydra.profile","fronts":[%2]})").arg(version, minimal).toUtf8(), error);
        QVERIFY2(p.has_value(), qPrintable(error));
        QCOMPARE(p->fronts()[0].datacenterId, 12);
        QVERIFY(p->fronts()[0].datacenter.isEmpty());
        QCOMPARE(p->fronts()[0].exitPort, 0u);
        QCOMPARE(p->frontForDatacenter(12)->endpoint(), QString("203.0.113.5:443"));
    }
    const auto without = [](const QString &field) {
        QString front = R"({"datacenter":"yyz-12-wg.example.com","datacenter_id":12,"exit_port":443,"entry_ip":"203.0.113.5","entry_port":443})";
        front.replace(QRegularExpression(QString(R"("%1":("[^"]*"|[^,}]*),?)").arg(field)), "");
        front.replace(",}", "}");
        return QString(R"({"version":2,"kind":"windscribe.hydra.profile","fronts":[%1]})").arg(front).toUtf8();
    };
    QString error;
    QVERIFY2(parses(without("datacenter"), &error), qPrintable(error));
    QVERIFY2(parses(without("exit_port"), &error), qPrintable(error));

    // When present they're checked as before.
    QVERIFY(!parses(withFrontField("datacenter", R"("localhost")"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: front 1: datacenter must be a hostname."));
    QVERIFY(!parses(withFrontField("datacenter", "null"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: front 1: datacenter must be a string."));
    QVERIFY(!parses(withFrontField("exit_port", "0"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: front 1: exit_port must be 1-65535."));
    QVERIFY(!parses(withFrontField("exit_port", R"("443")"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: front 1: exit_port must be 1-65535."));

    // The other three stay required.
    QVERIFY(!parses(without("datacenter_id"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: front 1: datacenter_id must be a positive whole number."));
    QVERIFY(!parses(without("entry_ip"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: front 1: entry_ip is required."));
    QVERIFY(!parses(without("entry_port"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: front 1: entry_port must be 1-65535."));
}

void TestHydraProfile::testFrontWithoutLabelOrHostnameIsNamedById()
{
    // A front the server list can't name falls back to its label, then its datacenter's hostname, then the id.
    QString error;
    const auto p = HydraProfile::parse(R"({"version":2,"kind":"windscribe.hydra.profile","fronts":[
        {"datacenter_id":12,"entry_ip":"203.0.113.5","entry_port":443},
        {"datacenter":"fra-2-wg.example.com","datacenter_id":2,"entry_ip":"203.0.113.5","entry_port":8443},
        {"location":"Lab","datacenter_id":3,"entry_ip":"203.0.113.5","entry_port":9443}]})", error);
    QVERIFY2(p.has_value(), qPrintable(error));
    const auto emptyList = [](int) { return QString(); };
    QCOMPARE(p->summary(emptyList), QStringList({"12 via 203.0.113.5:443 (not in the server list)",
                                                 "fra-2-wg.example.com via 203.0.113.5:8443 (not in the server list)",
                                                 "Lab via 203.0.113.5:9443 (not in the server list)"}));
    QCOMPARE(p->locations(emptyList).shown, QStringList({"12 (not in the server list)", "fra-2-wg.example.com (not in the server list)",
                                                        "Lab (not in the server list)"}));
    // Logs name the datacenter by id when the profile leaves its hostname out.
    QCOMPARE(p->fronts()[0].loggedDatacenter(), QString("datacenter 12"));
    QCOMPARE(p->fronts()[1].loggedDatacenter(), QString("fra-2-wg.example.com"));
}

void TestHydraProfile::testDatacenterIdIsAPositiveWholeNumber()
{
    QVERIFY(parses(withFrontField("datacenter_id", "2147483647")));
    for (const char *bad : {"0", "-1", "12.5", "2147483648", R"("12")", "null"}) {
        QString error;
        QVERIFY2(!parses(withFrontField("datacenter_id", bad), &error), bad);
        QVERIFY2(error.contains("datacenter_id"), qPrintable(error));
    }
    QString error;
    QVERIFY(!parses(R"({"version":2,"kind":"windscribe.hydra.profile","fronts":[{
        "datacenter":"yyz-12-wg.example.com","exit_port":443,"entry_ip":"203.0.113.5","entry_port":443}]})", &error));
    QVERIFY2(error.contains("datacenter_id"), qPrintable(error));
}

void TestHydraProfile::testRejectsDuplicateEntry()
{
    QByteArray json = kProfile;
    QString error;
    QVERIFY(!parses(json.replace(R"("entry_port": 8443)", R"("entry_port": 443)"), &error));
    QVERIFY2(error.contains("203.0.113.5:443"), qPrintable(error));
}

void TestHydraProfile::testMatchesTheDatacenterById()
{
    QString error;
    const auto p = HydraProfile::parse(kProfile, error);
    QVERIFY(p.has_value());
    QCOMPARE(p->frontForDatacenter(12)->endpoint(), QString("203.0.113.5:443"));
    QCOMPARE(p->frontForDatacenter(2)->endpoint(), QString("203.0.113.5:8443"));
    QVERIFY(p->frontForDatacenter(13) == nullptr);
    // A location with no datacenter (a static IP) has id 0.
    QVERIFY(p->frontForDatacenter(0) == nullptr);
}

void TestHydraProfile::testSummaryNamesFrontsByTheServerList()
{
    QString error;
    const auto p = HydraProfile::parse(kProfile, error);
    QVERIFY(p.has_value());

    // Toronto's datacenter is in the server list, under a name of its own; Frankfurt's isn't. The
    // profile's label, free text, is only shown for the one the app can't name.
    const auto serverList = [](int datacenterId) { return datacenterId == 12 ? QString("Toronto - The 6") : QString(); };
    QCOMPARE(p->summary(serverList), QStringList({"Toronto - The 6 via 203.0.113.5:443",
                                                  "fra-2-wg.example.com via 203.0.113.5:8443 (not in the server list)"}));

    const auto emptyList = [](int) { return QString(); };
    QCOMPARE(p->summary(emptyList), QStringList({"Toronto, The 6 via 203.0.113.5:443 (not in the server list)",
                                                 "fra-2-wg.example.com via 203.0.113.5:8443 (not in the server list)"}));
}

void TestHydraProfile::testSaveLoadRemove()
{
    QVERIFY(!HydraProfile::load().has_value());
    QString error;
    QVERIFY2(HydraProfile::save(kProfile, error).has_value(), qPrintable(error));
    const auto loaded = HydraProfile::load();
    QVERIFY(loaded.has_value());
    QCOMPARE(loaded->json(), kProfile);
    QVERIFY(HydraProfile::remove());
    QString loadError;
    QVERIFY(!HydraProfile::load(&loadError).has_value());
    QVERIFY(loadError.isEmpty());
    QVERIFY(HydraProfile::remove());
}

void TestHydraProfile::testSaveRefusesInvalidAndKeepsPrevious()
{
    QString error;
    QVERIFY(HydraProfile::save(kProfile, error).has_value());
    QVERIFY(!HydraProfile::save(withFrontField("PrivateKey", R"("x")"), error).has_value());
    QVERIFY(!HydraProfile::save(kVersion1Profile, error).has_value());
    QCOMPARE(HydraProfile::load()->id(), QString("lab"));

    // A file edited by hand into something invalid is ignored rather than half-applied.
    QFile file(HydraProfile::path());
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(withFrontField("entry_ip", R"("2001:db8::1")"));
    file.close();
    QVERIFY(!HydraProfile::load().has_value());
}

void TestHydraProfile::testLoadSaysWhyAStoredVersion1ProfileIsUnused()
{
    // An app updated with a version 1 profile still imported: it fronts nothing, and says why.
    QFile file(HydraProfile::path());
    QDir().mkpath(QFileInfo(file).absolutePath());
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(kVersion1Profile);
    file.close();

    QString error;
    QVERIFY(!HydraProfile::load(&error).has_value());
    QVERIFY2(error.contains("older hydra"), qPrintable(error));
}

void TestHydraProfile::testLoadDoesNotValidateAStoredProfileAgain()
{
    // Validated when it was imported: a later app with stricter rules keeps using it, and the file stays.
    const QByteArray stored = withFrontField("tag", R"("lab")");
    QString error;
    QVERIFY(!HydraProfile::parse(stored, error).has_value());
    QFile file(HydraProfile::path());
    QDir().mkpath(QFileInfo(file).absolutePath());
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(stored);
    file.close();

    const auto loaded = HydraProfile::load();
    QVERIFY(loaded.has_value());
    QVERIFY(loaded->frontForDatacenter(12) != nullptr);
    QVERIFY(QFile::exists(HydraProfile::path()));
}

void TestHydraProfile::testRedactsTheEntryForLogs()
{
    QString error;
    const auto profile = HydraProfile::parse(kProfile, error);
    QVERIFY2(profile.has_value(), qPrintable(error));
    const HydraProfile::Front &front = profile->fronts().first();
    QVERIFY(!front.redactedEndpoint().contains(front.entryIp));
    QCOMPARE(front.redactedEndpoint(), HydraProfile::redactIp(front.entryIp) + ":" + QString::number(front.entryPort));
    QCOMPARE(HydraProfile::redactIp("203.0.113.5"), QString("203.0.113.***"));
}

void TestHydraProfile::testAllIsAnOptionalBoolean()
{
    const auto withAll = [](const QString &value) {
        return QString(R"({"version":2,"kind":"windscribe.hydra.profile","all":%1,"fronts":[{"datacenter":"yyz-12-wg.example.com",
            "datacenter_id":12,"exit_port":443,"entry_ip":"203.0.113.5","entry_port":443}]})").arg(value).toUtf8();
    };
    QString error;
    QVERIFY(HydraProfile::parse(withAll("true"), error)->all());
    QVERIFY(!HydraProfile::parse(withAll("false"), error)->all());
    QVERIFY(!HydraProfile::parse(kProfile, error)->all());
    for (const QString &bad : {QString(R"("true")"), QString("1"), QString("null"), QString("[]")}) {
        QVERIFY2(!parses(withAll(bad), &error), qPrintable(bad));
        QVERIFY2(error.contains("all must be true or false"), qPrintable(error));
    }
    // Still the only new field: anything else is refused, at the top or in a front.
    QVERIFY(!parses(QByteArray(withAll("true")).replace("\"all\"", "\"All\""), &error));
    QVERIFY(!parses(withFrontField("all", "true"), &error));
}

void TestHydraProfile::testLocationsForPreferences()
{
    const auto profileOf = [](int fronts, bool all = false) {
        QStringList list;
        for (int i = 1; i <= fronts; ++i) {
            list << QString(R"({"datacenter":"dc-%1-wg.example.com","datacenter_id":%1,"exit_port":443,
                "entry_ip":"203.0.113.%1","entry_port":443})").arg(i);
        }
        QString error;
        return *HydraProfile::parse(QString(R"({"version":2,"kind":"windscribe.hydra.profile",%1"fronts":[%2]})")
                                        .arg(all ? R"("all":true,)" : "", list.join(","))
                                        .toUtf8(),
                                    error);
    };
    const auto names = [](int datacenterId) { return datacenterId == 4 ? QString() : QString("City %1").arg(datacenterId); };

    auto l = profileOf(1).locations(names);
    QCOMPARE(l.shown, QStringList({"City 1"}));
    QCOMPARE(l.more, 0);
    QVERIFY(!l.all);

    l = profileOf(3).locations(names);
    QCOMPARE(l.shown, QStringList({"City 1", "City 2", "City 3"}));
    QCOMPARE(l.more, 0);

    l = profileOf(5).locations(names);
    QCOMPARE(l.shown, QStringList({"City 1", "City 2", "City 3"}));
    QCOMPARE(l.more, 2);

    l = profileOf(5, true).locations(names);
    QVERIFY(l.all);
    QVERIFY(l.shown.isEmpty());
    QCOMPARE(l.more, 0);

    // A front the server list doesn't have keeps its slot, by the profile's label or hostname.
    QString error;
    const auto p = HydraProfile::parse(kProfile, error);
    l = p->locations([](int datacenterId) { return datacenterId == 12 ? QString("Toronto - The 6") : QString(); });
    QCOMPARE(l.shown, QStringList({"Toronto - The 6", "fra-2-wg.example.com (not in the server list)"}));
}

void TestHydraProfile::testParsesStaticIps()
{
    QString error;
    const auto p = HydraProfile::parse(kVersion3Profile, error);
    QVERIFY2(p.has_value(), qPrintable(error));
    QCOMPARE(p->fronts().size(), 1);
    QCOMPARE(p->fronts()[0].endpoint(), QString("203.0.113.5:443"));
    QCOMPARE(p->staticIps().size(), 2);
    QCOMPARE(p->staticIps()[0].server, QString("198.51.100.7"));
    QCOMPARE(p->staticIps()[0].exitPort, 443u);
    QCOMPARE(p->staticIps()[0].endpoint(), QString("203.0.113.5:8443"));
    QCOMPARE(p->staticIps()[1].server, QString("198.51.100.8"));
    QCOMPARE(p->staticIps()[1].exitPort, 65142u);
    QCOMPARE(p->staticIps()[1].endpoint(), QString("203.0.113.6:443"));

    // Static IPs alone: fronts is still there, empty.
    const auto only = HydraProfile::parse(withStaticIpField("server", R"("198.51.100.7")"), error);
    QVERIFY2(only.has_value(), qPrintable(error));
    QVERIFY(only->fronts().isEmpty());
    QCOMPARE(only->staticIps().size(), 1);
    QCOMPARE(only->staticIps()[0].endpoint(), QString("203.0.113.5:8443"));
}

void TestHydraProfile::testVersion2HasNoStaticIps()
{
    QString error;
    const auto p = HydraProfile::parse(kProfile, error);
    QVERIFY2(p.has_value(), qPrintable(error));
    QVERIFY(p->staticIps().isEmpty());

    // A version 2 profile with static IPs is refused, so an app that reads only version 2 never half-applies one.
    QByteArray json = kVersion3Profile;
    QVERIFY(!parses(json.replace(R"("version": 3)", R"("version": 2)"), &error));
    QVERIFY2(error.contains("unknown field static_ips"), qPrintable(error));
    json = kProfile;
    QVERIFY(!parses(json.replace(R"("hydra_id": "lab",)", R"("hydra_id": "lab", "static_ips": [],)"), &error));
    QVERIFY2(error.contains("static_ips"), qPrintable(error));
}

void TestHydraProfile::testVersion3NeedsAnEntry()
{
    QString error;
    QVERIFY(!parses(R"({"version":3,"kind":"windscribe.hydra.profile","fronts":[]})", &error));
    QCOMPARE(error, QString("Invalid hydra profile: it has no fronts or static IPs."));
    QVERIFY(!parses(R"({"version":3,"kind":"windscribe.hydra.profile","fronts":[],"static_ips":[]})", &error));
    QCOMPARE(error, QString("Invalid hydra profile: it has no fronts or static IPs."));
    QVERIFY(parses(R"({"version":3,"kind":"windscribe.hydra.profile","fronts":[{"datacenter":"yyz-12-wg.example.com",
        "datacenter_id":12,"exit_port":443,"entry_ip":"203.0.113.5","entry_port":443}],"static_ips":[]})", &error));

    // fronts stays required, even with static IPs.
    QVERIFY(!parses(R"({"version":3,"kind":"windscribe.hydra.profile","static_ips":[
        {"server":"198.51.100.7","exit_port":443,"entry_ip":"203.0.113.5","entry_port":8443}]})", &error));
    QVERIFY2(error.contains("fronts is required"), qPrintable(error));
    QVERIFY(!parses(R"({"version":3,"kind":"windscribe.hydra.profile","fronts":{},"static_ips":[
        {"server":"198.51.100.7","exit_port":443,"entry_ip":"203.0.113.5","entry_port":8443}]})", &error));
    QVERIFY2(error.contains("fronts must be an array"), qPrintable(error));
    QVERIFY(!parses(R"({"version":3,"kind":"windscribe.hydra.profile","fronts":[],"static_ips":
        {"server":"198.51.100.7","exit_port":443,"entry_ip":"203.0.113.5","entry_port":8443}})", &error));
    QVERIFY2(error.contains("static_ips must be an array"), qPrintable(error));
}

void TestHydraProfile::testRejectsBadStaticIps()
{
    QString error;
    QVERIFY2(parses(withStaticIpField("entry_port", "65535"), &error), qPrintable(error));
    QVERIFY2(parses(withStaticIpField("exit_port", "1"), &error), qPrintable(error));

    // The same strictness as a front: no other field, a pasted key least of all.
    QVERIFY(!parses(withStaticIpField("PrivateKey", R"("aGVsbG8=")"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 1: unknown field PrivateKey."));
    QVERIFY(!parses(withStaticIpField("datacenter_id", "12"), &error));
    QVERIFY2(error.contains("unknown field datacenter_id"), qPrintable(error));

    for (const char *field : {"server", "exit_port", "entry_ip", "entry_port"}) {
        QVERIFY2(!parses(withStaticIpField(field, QString()), &error), field);
        QVERIFY2(error.startsWith("Invalid hydra profile: static IP 1: ") && error.contains(field), qPrintable(error));
    }

    for (const char *bad : {R"("2001:db8::1")", R"("server.example.com")", R"("")", R"("198.51.100")", R"("198.51.100.7:443")",
                            "7", R"("0.0.0.0")"}) {
        QVERIFY2(!parses(withStaticIpField("server", bad), &error), bad);
        QVERIFY2(error.contains("server"), qPrintable(error));
    }
    QVERIFY(!parses(withStaticIpField("server", R"("0.0.0.0")"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 1: server must be an IPv4 address."));

    QVERIFY(!parses(withStaticIpField("entry_ip", R"("2001:db8::1")"), &error));
    QVERIFY(!parses(withStaticIpField("entry_ip", R"("hydra.example")"), &error));
    QVERIFY(!parses(withStaticIpField("entry_port", "0"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 1: entry_port must be 1-65535."));
    QVERIFY(!parses(withStaticIpField("entry_port", "65536"), &error));
    QVERIFY(!parses(withStaticIpField("exit_port", "0"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 1: exit_port must be 1-65535."));
    QVERIFY(!parses(withStaticIpField("exit_port", R"("443")"), &error));

    QVERIFY(!parses(R"({"version":3,"kind":"windscribe.hydra.profile","fronts":[],"static_ips":["198.51.100.7"]})", &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 1: must be an object."));
}

void TestHydraProfile::testRejectsDuplicateStaticIpServer()
{
    QByteArray json = kVersion3Profile;
    QString error;
    QVERIFY(!parses(json.replace(R"("server": "198.51.100.8")", R"("server": "198.51.100.7")"), &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 2: server 198.51.100.7 is listed twice."));
}

void TestHydraProfile::testRejectsEntryListedAsFrontAndStaticIp()
{
    // An entry is unique across fronts and static IPs together: hydra can only forward it to one place.
    QByteArray json = kVersion3Profile;
    QString error;
    QVERIFY(!parses(json.replace(R"("entry_ip": "203.0.113.5", "entry_port": 8443)", R"("entry_ip": "203.0.113.5", "entry_port": 443)"),
                    &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 1: entry 203.0.113.5:443 is listed twice."));

    json = kVersion3Profile;
    QVERIFY(!parses(json.replace(R"("entry_ip": "203.0.113.6", "entry_port": 443)", R"("entry_ip": "203.0.113.5", "entry_port": 8443)"),
                    &error));
    QCOMPARE(error, QString("Invalid hydra profile: static IP 2: entry 203.0.113.5:8443 is listed twice."));
}

void TestHydraProfile::testMatchesTheStaticIpByServer()
{
    QString error;
    const auto p = HydraProfile::parse(kVersion3Profile, error);
    QVERIFY2(p.has_value(), qPrintable(error));
    QCOMPARE(p->staticIpForServer("198.51.100.7")->endpoint(), QString("203.0.113.5:8443"));
    QCOMPARE(p->staticIpForServer("198.51.100.8")->endpoint(), QString("203.0.113.6:443"));
    QVERIFY(p->staticIpForServer("198.51.100.9") == nullptr);
    // A static IP's own address, or a front's entry, isn't a server.
    QVERIFY(p->staticIpForServer("203.0.113.5") == nullptr);
    QVERIFY(p->staticIpForServer(QString()) == nullptr);
    // Static IPs and fronts are matched apart: the front still answers by its datacenter's id.
    QCOMPARE(p->frontForDatacenter(12)->endpoint(), QString("203.0.113.5:443"));
    QVERIFY(HydraProfile::parse(kProfile, error)->staticIpForServer("198.51.100.7") == nullptr);
}

void TestHydraProfile::testSummaryNamesStaticIpsByTheUsersList()
{
    QString error;
    const auto p = HydraProfile::parse(kVersion3Profile, error);
    QVERIFY2(p.has_value(), qPrintable(error));

    // The first static IP is the user's, named as their static IP list names it; the second isn't.
    const auto serverList = [](int datacenterId) { return datacenterId == 12 ? QString("Toronto - The 6") : QString(); };
    const auto staticIps = [](const QString &server) { return server == "198.51.100.7" ? QString("Toronto - 192.0.2.10") : QString(); };
    QCOMPARE(p->summary(serverList, staticIps), QStringList({"Toronto - The 6 via 203.0.113.5:443",
                                                             "Toronto - 192.0.2.10 via 203.0.113.5:8443",
                                                             "198.51.100.8 (not in your static IPs) via 203.0.113.6:443"}));
    QCOMPARE(p->summary(serverList), QStringList({"Toronto - The 6 via 203.0.113.5:443",
                                                  "198.51.100.7 (not in your static IPs) via 203.0.113.5:8443",
                                                  "198.51.100.8 (not in your static IPs) via 203.0.113.6:443"}));
}

void TestHydraProfile::testLocationsListStaticIps()
{
    const auto profileOf = [](int fronts, int staticIps, bool all = false) {
        QStringList frontList, staticIpList;
        for (int i = 1; i <= fronts; ++i) {
            frontList << QString(R"({"datacenter":"dc-%1-wg.example.com","datacenter_id":%1,"exit_port":443,
                "entry_ip":"203.0.113.%1","entry_port":443})").arg(i);
        }
        for (int i = 1; i <= staticIps; ++i) {
            staticIpList << QString(R"({"server":"198.51.100.%1","exit_port":443,"entry_ip":"203.0.113.%1","entry_port":8443})").arg(i);
        }
        QString error;
        const auto p = HydraProfile::parse(QString(R"({"version":3,"kind":"windscribe.hydra.profile",%1"fronts":[%2],"static_ips":[%3]})")
                                               .arg(all ? R"("all":true,)" : "", frontList.join(","), staticIpList.join(","))
                                               .toUtf8(),
                                           error);
        if (!p) {
            qWarning() << error;
        }
        return *p;
    };
    const auto names = [](int datacenterId) { return QString("City %1").arg(datacenterId); };
    // The user has the first two static IPs.
    const auto staticIps = [](const QString &server) {
        return server.endsWith(".1") || server.endsWith(".2") ? QString("Static %1").arg(server.section('.', 3)) : QString();
    };

    auto l = profileOf(0, 1).locations(names, staticIps);
    QCOMPARE(l.shown, QStringList({"Static 1"}));
    QCOMPARE(l.more, 0);
    QVERIFY(!l.all);

    // A static IP the user doesn't have keeps its slot, by its server address.
    l = profileOf(1, 3).locations(names, staticIps);
    QCOMPARE(l.shown, QStringList({"City 1", "Static 1", "Static 2"}));
    QCOMPARE(l.more, 1);
    l = profileOf(0, 3).locations(names, staticIps);
    QCOMPARE(l.shown, QStringList({"Static 1", "Static 2", "198.51.100.3 (not in your static IPs)"}));
    QCOMPARE(l.more, 0);

    // Static IPs count toward the limit, after the fronts.
    l = profileOf(3, 2).locations(names, staticIps);
    QCOMPARE(l.shown, QStringList({"City 1", "City 2", "City 3"}));
    QCOMPARE(l.more, 2);

    // "all" covers the fronts only: the static IPs are still listed, in the rows "All locations" leaves.
    l = profileOf(2, 0, true).locations(names, staticIps);
    QVERIFY(l.all);
    QVERIFY(l.shown.isEmpty());
    QCOMPARE(l.more, 0);
    l = profileOf(2, 1, true).locations(names, staticIps);
    QVERIFY(l.all);
    QCOMPARE(l.shown, QStringList({"Static 1"}));
    QCOMPARE(l.more, 0);
    l = profileOf(2, 3, true).locations(names, staticIps);
    QCOMPARE(l.shown, QStringList({"Static 1", "Static 2"}));
    QCOMPARE(l.more, 1);
}

void TestHydraProfile::testAllNeedsFronts()
{
    // "all" stands for every front: a profile with static IPs only never says "All locations".
    QString error;
    const auto p = HydraProfile::parse(R"({"version":3,"kind":"windscribe.hydra.profile","all":true,"fronts":[],"static_ips":[
        {"server":"198.51.100.7","exit_port":443,"entry_ip":"203.0.113.5","entry_port":8443}]})", error);
    QVERIFY2(p.has_value(), qPrintable(error));
    QVERIFY(!p->all());
    const auto l = p->locations([](int) { return QString(); }, [](const QString &) { return QString("Static 1"); });
    QVERIFY(!l.all);
    QCOMPARE(l.shown, QStringList({"Static 1"}));
    QCOMPARE(l.more, 0);

    // With fronts, all still holds.
    const auto withFront = HydraProfile::parse(R"({"version":3,"kind":"windscribe.hydra.profile","all":true,"fronts":[
        {"datacenter":"yyz-12-wg.example.com","datacenter_id":12,"exit_port":443,"entry_ip":"203.0.113.5","entry_port":443}]})", error);
    QVERIFY2(withFront.has_value(), qPrintable(error));
    QVERIFY(withFront->all());
}

void TestHydraProfile::testSaveLoadKeepsStaticIps()
{
    QString error;
    QVERIFY2(HydraProfile::save(kVersion3Profile, error).has_value(), qPrintable(error));
    const auto loaded = HydraProfile::load();
    QVERIFY(loaded.has_value());
    QCOMPARE(loaded->json(), kVersion3Profile);
    QCOMPARE(loaded->staticIps().size(), 2);
    QCOMPARE(loaded->staticIpForServer("198.51.100.8")->endpoint(), QString("203.0.113.6:443"));

    // Static IPs alone survive a load too.
    QVERIFY2(HydraProfile::save(withStaticIpField("server", R"("198.51.100.7")"), error).has_value(), qPrintable(error));
    QVERIFY(HydraProfile::load()->staticIpForServer("198.51.100.7") != nullptr);
}

QTEST_MAIN(TestHydraProfile)
