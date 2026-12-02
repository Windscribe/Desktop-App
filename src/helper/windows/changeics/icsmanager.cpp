#include "IcsManager.h"

#include <spdlog/spdlog.h>
#include "../utils.h"

IcsManager::IcsManager()
{
    std::wstring dllPath = Utils::getSystemDir() + L"\\netshell.dll";
    hDll_ = LoadLibrary(dllPath.c_str());
    if (!hDll_) {
        spdlog::error("Failed to load netshell.dll ({})", ::GetLastError());
        return;
    }

    ncFreeNetconProperties_ = (PFNNcFreeNetconProperties)GetProcAddress(hDll_, "NcFreeNetconProperties");

    if (!ncFreeNetconProperties_) {
        spdlog::error("Failed to load the function NcFreeNetconProperties() from netshell.dll ({})", ::GetLastError());
    }

    HRESULT hr = ::CoCreateInstance(__uuidof(NetSharingManager), NULL, CLSCTX_ALL, __uuidof(INetSharingManager), (void**)&pNSM_);
    if (hr != S_OK) {
        pNSM_ = nullptr;
        spdlog::error("Failed to create INetSharingManager instance ({:#x})", static_cast<unsigned long>(hr));
    }
}

void IcsManager::release()
{
    pNetConfigurationPrivate_.Release();
    pNetConfigurationPublic_.Release();
    pNSM_.Release();

    if (hDll_) {
        FreeLibrary(hDll_);
        hDll_ = nullptr;
    }
}

bool IcsManager::isSupported()
{
    if (!pNSM_) {
        spdlog::warn("Get INetSharingManager failed");
        return false;
    }

    VARIANT_BOOL bInstalled = VARIANT_FALSE;
    HRESULT hr = pNSM_->get_SharingInstalled(&bInstalled);
    if (hr != S_OK) {
        spdlog::warn("get_SharingInstalled failed, {:#x}", static_cast<unsigned long>(hr));
        return false;
    }

    return (bInstalled == VARIANT_TRUE);
}

bool IcsManager::change(const std::wstring &adapterName)
{
    if (!pNSM_) {
        spdlog::warn("Get INetSharingManager failed");
        return false;
    }

    std::vector< CComPtr<INetConnection> > pNetConnections = getAllConnections(pNSM_);

    HRESULT hr;
    CComPtr<INetConnection> pNetConnectionPublic;
    CComPtr<INetConnection> pNetConnectionPrivate;
    // Device descriptions, logged if the public or private connection isn't found. Some Wi-Fi drivers expose the
    // hotspot as an extra interface of the Wi-Fi adapter instead of a "Microsoft Wi-Fi Direct Virtual Adapter", and
    // ICS does not list it. Connection names are left out: users can rename them, and the log is sent with debug logs.
    std::vector<std::wstring> seenDevices;

    for (auto &it : pNetConnections) {
        NETCON_PROPERTIES *ppProps = NULL;
        hr = it->GetProperties(&ppProps);
        if (hr == S_OK) {
            seenDevices.push_back(ppProps->pszwDeviceName ? ppProps->pszwDeviceName : L"");

            if (ppProps->pszwDeviceName != nullptr && wcsstr(ppProps->pszwDeviceName, L"Microsoft Wi-Fi Direct Virtual Adapter") != nullptr) {
                pNetConnectionPrivate = it;
            } else if (ppProps->pszwDeviceName != nullptr && wcsstr(ppProps->pszwDeviceName, adapterName.c_str()) != nullptr) {
                pNetConnectionPublic = it;
            } else if (ppProps->pszwName != nullptr && wcsstr(ppProps->pszwName, adapterName.c_str()) != nullptr) {
                pNetConnectionPublic = it;
            }

            if (ncFreeNetconProperties_)
                ncFreeNetconProperties_(ppProps);
        } else {
            spdlog::debug("INetConnection::GetProperties failed, {:#x}", static_cast<unsigned long>(hr));
        }
    }

    if (pNetConnectionPublic == nullptr || pNetConnectionPrivate == nullptr) {
        if (pNetConnectionPublic == nullptr) {
            spdlog::warn(L"Not found public network connection by name '{}'", adapterName);
        }
        if (pNetConnectionPrivate == nullptr) {
            spdlog::warn("Not found private network connection by name");
        }
        spdlog::warn("ICS connections seen: {}", seenDevices.size());
        for (const auto &device : seenDevices) {
            spdlog::warn(L"  device='{}'", device);
        }
        return false;
    }

    // get configuration interfaces
    CComPtr<INetSharingConfiguration> pNetConfigurationPublic;
    CComPtr<INetSharingConfiguration> pNetConfigurationPrivate;

    hr = pNSM_->get_INetSharingConfigurationForINetConnection(pNetConnectionPublic, &pNetConfigurationPublic);
    if (hr != S_OK) {
        spdlog::warn("get_INetSharingConfigurationForINetConnection failed, {}", hr);
        return false;
    }
    hr = pNSM_->get_INetSharingConfigurationForINetConnection(pNetConnectionPrivate, &pNetConfigurationPrivate);
    if (hr != S_OK) {
        spdlog::warn("get_INetSharingConfigurationForINetConnection failed, {}", hr);
        return false;
    }

    // Check if the ICS on public/private interfaces are already enabled.
    // if so, no need to change.
    VARIANT_BOOL bPublicEnabled = VARIANT_FALSE;
    SHARINGCONNECTIONTYPE typePublic = ICSSHARINGTYPE_PUBLIC;
    hr = pNetConfigurationPublic->get_SharingEnabled(&bPublicEnabled);
    if (hr != S_OK) {
        spdlog::warn("get_SharingEnabled failed for public guid, {}", hr);
        return false;
    }
    hr = pNetConfigurationPublic->get_SharingConnectionType(&typePublic);
    if (hr != S_OK) {
        spdlog::warn("get_SharingConnectionType failed for public guid, {}", hr);
        return false;
    }

    VARIANT_BOOL bPrivateEnabled = VARIANT_FALSE;
    SHARINGCONNECTIONTYPE typePrivate = ICSSHARINGTYPE_PUBLIC;
    hr = pNetConfigurationPrivate->get_SharingEnabled(&bPrivateEnabled);
    if (hr != S_OK) {
        spdlog::warn("get_SharingEnabled failed for private guid, {}", hr);
        return false;
    }
    hr = pNetConfigurationPrivate->get_SharingConnectionType(&typePrivate);
    if (hr != S_OK) {
        spdlog::warn("get_SharingConnectionType failed for private guid, {}", hr);
        return false;
    }

    if (bPublicEnabled == VARIANT_TRUE && typePublic == ICSSHARINGTYPE_PUBLIC &&
        bPrivateEnabled == VARIANT_TRUE && typePrivate == ICSSHARINGTYPE_PRIVATE) {
        // nothing need to change;
        return true;
    }

    // Disable existing ICS first, otherwise it won't work
    if (pNetConfigurationPublic_) {
        hr = pNetConfigurationPublic_->DisableSharing();
        if (FAILED(hr)) {
            spdlog::warn("DisableSharing failed for previous public configuration, {:#x}", static_cast<unsigned long>(hr));
        }
        pNetConfigurationPublic_ = nullptr;
    }

    if (pNetConfigurationPrivate_) {
        hr = pNetConfigurationPrivate_->DisableSharing();
        if (FAILED(hr)) {
            spdlog::warn("DisableSharing failed for previous private configuration, {:#x}", static_cast<unsigned long>(hr));
        }
        pNetConfigurationPrivate_ = nullptr;
    }

    disableIcsOnAll(pNSM_, pNetConnections);

    hr = pNetConfigurationPublic->EnableSharing(ICSSHARINGTYPE_PUBLIC);
    if (hr != S_OK) {
        spdlog::warn("EnableSharing failed for public guid, {}", hr);
        return false;
    } else {
        pNetConfigurationPublic_ = pNetConfigurationPublic;
    }

    hr = pNetConfigurationPrivate->EnableSharing(ICSSHARINGTYPE_PRIVATE);
    if (hr != S_OK) {
        spdlog::warn("EnableSharing failed for private guid, {}", hr);
        HRESULT hrRollback = pNetConfigurationPublic->DisableSharing();
        if (FAILED(hrRollback)) {
            spdlog::error("DisableSharing rollback failed for public guid, {:#x}", static_cast<unsigned long>(hrRollback));
        }
        pNetConfigurationPublic_ = nullptr;
        return false;
    } else {
        pNetConfigurationPrivate_ = pNetConfigurationPrivate;
    }

    return true;
}

bool IcsManager::stop()
{
    if (pNetConfigurationPublic_) {
        HRESULT hr = pNetConfigurationPublic_->DisableSharing();
        if (FAILED(hr)) {
            spdlog::warn("DisableSharing failed for public configuration, {:#x}", static_cast<unsigned long>(hr));
        }
        pNetConfigurationPublic_ = nullptr;
    }

    if (pNetConfigurationPrivate_) {
        HRESULT hr = pNetConfigurationPrivate_->DisableSharing();
        if (FAILED(hr)) {
            spdlog::warn("DisableSharing failed for private configuration, {:#x}", static_cast<unsigned long>(hr));
        }
        pNetConfigurationPrivate_ = nullptr;
    }

    if (!pNSM_) {
        spdlog::warn("Get INetSharingManager failed");
        return false;
    }

    std::vector< CComPtr<INetConnection> > pNetConnections = getAllConnections(pNSM_);
    disableIcsOnAll(pNSM_, pNetConnections);
    return true;
}

std::vector<CComPtr<INetConnection> > IcsManager::getAllConnections(CComPtr<INetSharingManager> &pNSM)
{
    std::vector<CComPtr<INetConnection> > ret;

    CComPtr<INetSharingEveryConnectionCollection> pConnectionsList;
    HRESULT hr = pNSM->get_EnumEveryConnection(&pConnectionsList);
    if (hr != S_OK) {
        spdlog::warn("get_EnumEveryConnection failed, {}", hr);
        return ret;
    }

    CComPtr<IUnknown> pUnkEnum;
    hr = pConnectionsList->get__NewEnum(&pUnkEnum);
    if (hr != S_OK) {
        spdlog::warn("get__NewEnum failed, {}", hr);
        return ret;
    }

    CComPtr<IEnumNetSharingEveryConnection> pNSEConn;
    hr = pUnkEnum->QueryInterface(__uuidof(IEnumNetSharingEveryConnection), (void**)&pNSEConn);
    if (hr != S_OK) {
        spdlog::warn("QueryInterface IEnumNetSharingEveryConnection failed, {}", hr);
        return ret;
    }

    CComPtr<INetConnection> pNetConnection;
    VARIANT varItem;
    VariantInit(&varItem);

    while (1) {
        pNetConnection = NULL;
        VariantClear(&varItem);

        hr = pNSEConn->Next(1, &varItem, NULL);
        if (hr != S_OK) {
            break;
        }

        if ((V_VT(&varItem) == VT_UNKNOWN) && V_UNKNOWN(&varItem)) {
            hr = V_UNKNOWN(&varItem)->QueryInterface(__uuidof(INetConnection), (void**)&pNetConnection);
            if (hr == S_OK) {
                ret.push_back(pNetConnection);
            }
        }
    }
    return ret;
}

void IcsManager::disableIcsOnAll(CComPtr<INetSharingManager> &pNSM, std::vector<CComPtr<INetConnection> > &pNetConnections)
{
    for (size_t i = 0; i < pNetConnections.size(); ++i) {
        CComPtr<INetSharingConfiguration> pNetConfiguration;
        HRESULT hr = pNSM->get_INetSharingConfigurationForINetConnection(pNetConnections[i], &pNetConfiguration);
        if (hr == S_OK) {
            VARIANT_BOOL bEnabled = VARIANT_FALSE;
            hr = pNetConfiguration->get_SharingEnabled(&bEnabled);
            if (hr == S_OK && bEnabled == VARIANT_TRUE) {
                hr = pNetConfiguration->DisableSharing();
                if (FAILED(hr)) {
                    spdlog::warn("disableIcsOnAll: DisableSharing failed, {:#x}", static_cast<unsigned long>(hr));
                }
            } else if (hr != S_OK) {
                spdlog::debug("disableIcsOnAll: get_SharingEnabled failed, {:#x}", static_cast<unsigned long>(hr));
            }
        } else {
            spdlog::debug("disableIcsOnAll: get_INetSharingConfigurationForINetConnection failed, {:#x}", static_cast<unsigned long>(hr));
        }
    }
}
