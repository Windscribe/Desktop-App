#include "wifidirectmanager.h"

#include <windows.h>
#include <setupapi.h>
#include <vector>

#include "utils/log/categories.h"
#include "utils/network_utils/wlan_utils_win.h"

#pragma comment(lib, "windowsapp")
#pragma comment(lib, "setupapi")

namespace {

// Network adapter device class (GUID_DEVCLASS_NET).
const GUID kNetClassGuid = { 0x4d36e972, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };
// Hardware ID of the "Microsoft Wi-Fi Direct Virtual Adapter" (netvwifimp.inf), enumerated by vwifibus. The helper binds
// ICS only to this adapter, so Secure Hotspot can't work without one.
const wchar_t *kWifiDirectAdapterHardwareId = L"{5d624f94-8850-40c3-a3fa-a4fd2080baf3}\\vwifimp_wfd";

// Returns the number of Microsoft Wi-Fi Direct Virtual Adapters, or -1 if the devices can't be listed. Includes
// adapters that aren't present right now (e.g. Wi-Fi turned off), which Windows keeps.
int countWifiDirectAdapters()
{
    HDEVINFO devInfo = SetupDiGetClassDevsW(&kNetClassGuid, nullptr, nullptr, 0);
    if (devInfo == INVALID_HANDLE_VALUE) {
        qCWarning(LOG_WIFI_SHARED) << "SetupDiGetClassDevs failed:" << ::GetLastError();
        return -1;
    }

    int count = 0;
    SP_DEVINFO_DATA devInfoData = {};
    devInfoData.cbSize = sizeof(devInfoData);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &devInfoData); ++i) {
        DWORD size = 0;
        SetupDiGetDeviceRegistryPropertyW(devInfo, &devInfoData, SPDRP_HARDWAREID, nullptr, nullptr, 0, &size);
        if (size == 0) {
            continue;
        }
        // Extra zeroed characters guarantee the multi-string is double-terminated.
        std::vector<wchar_t> ids(size / sizeof(wchar_t) + 2, L'\0');
        if (!SetupDiGetDeviceRegistryPropertyW(devInfo, &devInfoData, SPDRP_HARDWAREID, nullptr,
                                               reinterpret_cast<PBYTE>(ids.data()), size, nullptr)) {
            continue;
        }
        for (const wchar_t *id = ids.data(); *id != L'\0'; id += wcslen(id) + 1) {
            if (_wcsicmp(id, kWifiDirectAdapterHardwareId) == 0) {
                ++count;
                break;
            }
        }
    }

    SetupDiDestroyDeviceInfoList(devInfo);
    return count;
}

} // namespace

WiFiDirectManager::WiFiDirectManager(QObject *parent) :
    QObject(parent),
    publisher_(nullptr),
    advertisement_(nullptr),
    legacySettings_(nullptr),
    connectionListener_(nullptr)
{
    winrt::init_apartment();
}

WiFiDirectManager::~WiFiDirectManager()
{
}

bool WiFiDirectManager::isSupported()
{
    QMutexLocker locker(&mutex_);
    if (!isSupported_.has_value()) {
        const int count = countWifiDirectAdapters();
        if (count < 0) {
            // Can't tell; allow it, and let the ICS check when the hotspot starts report a failure.
            isSupported_ = true;
        } else {
            isSupported_ = count > 0;
            qCInfo(LOG_WIFI_SHARED) << "Microsoft Wi-Fi Direct Virtual Adapters found:" << count
                                    << (count > 0 ? "" : "(Secure Hotspot not supported by this Wi-Fi adapter)");
        }
    }
    return *isSupported_;
}

bool WiFiDirectManager::start(const QString &ssid, const QString &password)
{
    QMutexLocker locker(&mutex_);

    WlanUtils_win wlanUtils;
    if (!wlanUtils.isWifiRadioOn()) {
        emit failed(WIFI_SHARING_ERROR_RADIO_OFF);
        return false;
    }

    // if the Mobile Hotspot feature is enabled in Windows, we must turn off it because it will conflict with our method
    try {
        auto connectionProfile { winrt::Windows::Networking::Connectivity::NetworkInformation::GetInternetConnectionProfile() };
        if (connectionProfile != nullptr) {
            auto tetheringManager = winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringManager::CreateFromConnectionProfile(connectionProfile);
            if (tetheringManager != nullptr) {
                if (tetheringManager.TetheringOperationalState() != winrt::Windows::Networking::NetworkOperators::TetheringOperationalState::Off) {
                    auto ioAsync = tetheringManager.StopTetheringAsync();
                    auto fResult = ioAsync.get();
                }
            }
        }
    } catch (winrt::hresult_error const& ex) {
        winrt::hstring message = ex.message();
        qCWarning(LOG_WIFI_SHARED) << QString::fromStdWString(message.c_str());
    }

    reset();

    publisher_ = winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisher();

    auto handler = [this](winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisher const& sender,
                          winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisherStatusChangedEventArgs const& args)
    {
        onStatusChanged(sender, args);
    };

    try {
        statusChangedToken_ = publisher_.StatusChanged(handler);

        // Set Advertisement required settings
        advertisement_ = publisher_.Advertisement();

        // Must set the autonomous group owner (GO) enabled flag
        // Legacy Wi-Fi Direct advertisement uses a Wi-Fi Direct GO to act as an access point to legacy settings
        advertisement_.IsAutonomousGroupOwnerEnabled(true);

        auto legacySettings = advertisement_.LegacySettings();

        // Must enable legacy settings so that non-Wi-Fi Direct peers can connect in legacy mode
        legacySettings.IsEnabled(true);
        // Set ssid and password
        std::wstring wsSsid = ssid.toStdWString();
        std::wstring wsPassword = password.toStdWString();
        auto credential = winrt::Windows::Security::Credentials::PasswordCredential();
        credential.Password(wsPassword);

        legacySettings.Ssid(wsSsid);
        legacySettings.Passphrase(credential);

        // Start the advertisement, which will create an access point that other peers can connect to
        publisher_.Start();
    } catch (winrt::hresult_error const& ex) {
        winrt::hstring message = ex.message();
        qCWarning(LOG_WIFI_SHARED) << QString::fromStdWString(message.c_str());
    }

    return true;
}

void WiFiDirectManager::stop()
{
    if (publisher_ == nullptr) {
        return;
    }
    // Call stop on the publisher and expect the status changed callback
    try {
        publisher_.Stop();
    }
    catch (winrt::hresult_error const& ex) {
        winrt::hstring message = ex.message();
        qCWarning(LOG_WIFI_SHARED) << QString::fromStdWString(message.c_str());
    }

    reset();
}

int WiFiDirectManager::getConnectedUsersCount()
{
    QMutexLocker locker(&mutex_);
    return connectedDevices_.size();
}

void WiFiDirectManager::reset()
{
    if (connectionListener_ != nullptr)
        connectionListener_.ConnectionRequested(connectionRequestedToken_);

    if (publisher_ != nullptr)
        publisher_.StatusChanged(statusChangedToken_);

    legacySettings_ = nullptr;
    advertisement_ = nullptr;
    publisher_ = nullptr;
    connectionListener_ = nullptr;
    connectedDevices_.clear();
}

void WiFiDirectManager::startListener()
{
    connectionListener_ = winrt::Windows::Devices::WiFiDirect::WiFiDirectConnectionListener();
    auto handler = [this](winrt::Windows::Devices::WiFiDirect::WiFiDirectConnectionListener const& sender, winrt::Windows::Devices::WiFiDirect::WiFiDirectConnectionRequestedEventArgs const& args)
    {
        onConnectionRequested(sender, args);
    };

    try {
        connectionRequestedToken_ = connectionListener_.ConnectionRequested(handler);
    } catch(winrt::hresult_error const& ex) {
        winrt::hstring message = ex.message();
        qCWarning(LOG_WIFI_SHARED) << QString::fromStdWString(message.c_str());
    }
}

void WiFiDirectManager::onStatusChanged(winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisher const &sender, winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisherStatusChangedEventArgs const &args)
{
    QMutexLocker locker(&mutex_);

    try {
        auto status = args.Status();

        switch (status) {
        case winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisherStatus::Started:
        {
            startListener();
            qCInfo(LOG_WIFI_SHARED) << "Advertisement started";
            emit started();
            break;
        }
        case winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisherStatus::Aborted:
        {
            auto error = args.Error();
            WIFI_SHARING_ERROR reason = WIFI_SHARING_ERROR_OTHER;
            switch (error)
            {
                case winrt::Windows::Devices::WiFiDirect::WiFiDirectError::RadioNotAvailable:
                    reason = WIFI_SHARING_ERROR_RADIO_OFF;
                    qCInfo(LOG_WIFI_SHARED) << "Advertisement aborted, Wi-Fi radio is turned off";
                    break;

                case winrt::Windows::Devices::WiFiDirect::WiFiDirectError::ResourceInUse:
                    qCInfo(LOG_WIFI_SHARED) << "Advertisement aborted, Resource In Use";
                    break;

                default:
                    qCInfo(LOG_WIFI_SHARED) << "Advertisement aborted, unknown reason";
                    break;
            }
            emit failed(reason);
            break;
        }

        case winrt::Windows::Devices::WiFiDirect::WiFiDirectAdvertisementPublisherStatus::Stopped:
        {
            qCInfo(LOG_WIFI_SHARED) << "Advertisement stopped";
            break;
        }
        default:
            break;
        }

    } catch(winrt::hresult_error const& ex) {
        winrt::hstring message = ex.message();
        qCWarning(LOG_WIFI_SHARED) << QString::fromStdWString(message.c_str());
    }
}

void WiFiDirectManager::onConnectionRequested(const winrt::Windows::Devices::WiFiDirect::WiFiDirectConnectionListener &sender, const winrt::Windows::Devices::WiFiDirect::WiFiDirectConnectionRequestedEventArgs &args)
{
    QMutexLocker locker(&mutex_);

    try {
        auto connectionRequest = args.GetConnectionRequest();
        auto deviceInformation = connectionRequest.DeviceInformation();

        auto asyncAction = winrt::Windows::Devices::WiFiDirect::WiFiDirectDevice::FromIdAsync(deviceInformation.Id());


        auto handler = [this](winrt::Windows::Foundation::IAsyncOperation<winrt::Windows::Devices::WiFiDirect::WiFiDirectDevice> const &sender,
                              winrt::Windows::Foundation::AsyncStatus const asyncStatus)
        {
            if (asyncStatus == winrt::Windows::Foundation::AsyncStatus::Completed) {
                auto wifiDirectDevice = sender.GetResults();
                auto connectionStatus = wifiDirectDevice.ConnectionStatus();
                if (connectionStatus == winrt::Windows::Devices::WiFiDirect::WiFiDirectConnectionStatus::Connected) {
                    QMutexLocker locker(&mutex_);
                    connectedDevices_.push_back(wifiDirectDevice);
                    emit usersCountChanged();
                }

                auto connectionStatusChangedHandler = [this](winrt::Windows::Devices::WiFiDirect::WiFiDirectDevice const& sender,
                                                             winrt::Windows::Foundation::IInspectable const& object)
                {
                    if (sender.ConnectionStatus() == winrt::Windows::Devices::WiFiDirect::WiFiDirectConnectionStatus::Connected) {
                        QMutexLocker locker(&mutex_);
                        connectedDevices_.push_back(sender);
                        emit usersCountChanged();
                    } else {
                        QMutexLocker locker(&mutex_);
                        connectedDevices_.erase(std::remove(connectedDevices_.begin(), connectedDevices_.end(), sender), connectedDevices_.end());
                        emit usersCountChanged();
                    }
                };

                wifiDirectDevice.ConnectionStatusChanged(connectionStatusChangedHandler);
            }
        };

        asyncAction.Completed(handler);

    } catch(winrt::hresult_error const& ex) {
        winrt::hstring message = ex.message();
        qCWarning(LOG_WIFI_SHARED) << QString::fromStdWString(message.c_str());
    }
}
