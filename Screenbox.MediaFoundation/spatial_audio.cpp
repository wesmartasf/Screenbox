#include "pch.h"
#include "spatial_audio.h"

using namespace winrt::Windows::Media::Devices;

namespace sbmf
{
    SpatialAudioClientProbe::SpatialAudioClientProbe()
    {
        m_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    SpatialAudioClientProbe::~SpatialAudioClientProbe()
    {
        if (m_event)
        {
            CloseHandle(m_event);
            m_event = nullptr;
        }
    }

    HRESULT SpatialAudioClientProbe::QueryCapabilities(const wchar_t* device_id, Capabilities& out_caps)
    {
        out_caps = {};
        m_caps = {};
        m_hr = E_FAIL;

        std::wstring target_device;
        if (device_id && device_id[0] != L'\0')
        {
            target_device = device_id;
        }
        else
        {
            try
            {
                auto default_id = MediaDevice::GetDefaultAudioRenderId(AudioDeviceRole::Default);
                target_device = default_id.c_str();
            }
            catch (...)
            {
                return E_FAIL;
            }
        }

        if (target_device.empty())
        {
            return AUDCLNT_E_DEVICE_INVALIDATED;
        }

        if (m_event)
        {
            ResetEvent(m_event);
        }

        winrt::com_ptr<IActivateAudioInterfaceAsyncOperation> async_op;
        HRESULT hr = ActivateAudioInterfaceAsync(
            target_device.c_str(),
            __uuidof(ISpatialAudioClient),
            nullptr,
            this,
            async_op.put());
        if (FAILED(hr))
        {
            return hr;
        }

        DWORD wait_result = WaitForSingleObject(m_event, 3000);
        if (wait_result != WAIT_OBJECT_0)
        {
            return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        }

        if (SUCCEEDED(m_hr))
        {
            out_caps = m_caps;
        }
        return m_hr;
    }

    STDMETHODIMP SpatialAudioClientProbe::ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) noexcept
    {
        HRESULT hr = S_OK;
        HRESULT hr_activate = S_OK;
        winrt::com_ptr<IUnknown> audio_interface;

        hr = operation->GetActivateResult(&hr_activate, audio_interface.put());
        if (SUCCEEDED(hr) && SUCCEEDED(hr_activate) && audio_interface)
        {
            winrt::com_ptr<ISpatialAudioClient> client;
            hr = audio_interface->QueryInterface(IID_PPV_ARGS(client.put()));
            if (SUCCEEDED(hr) && client)
            {
                m_caps.active = true;
                client->GetMaxDynamicObjectCount(&m_caps.max_dynamic_objects);
                client->GetNativeStaticObjectTypeMask(&m_caps.static_object_mask);

                winrt::com_ptr<IAudioFormatEnumerator> enumerator;
                if (SUCCEEDED(client->GetSupportedAudioObjectFormatEnumerator(enumerator.put())) && enumerator)
                {
                    UINT32 count = 0;
                    if (SUCCEEDED(enumerator->GetCount(&count)) && count > 0)
                    {
                        WAVEFORMATEX* fmt = nullptr;
                        if (SUCCEEDED(enumerator->GetFormat(0, &fmt)) && fmt)
                        {
                            m_caps.sample_rate = fmt->nSamplesPerSec;
                            CoTaskMemFree(fmt);
                        }
                    }
                }
            }
        }
        else if (SUCCEEDED(hr))
        {
            hr = hr_activate;
        }

        m_hr = hr;
        if (m_event)
        {
            SetEvent(m_event);
        }
        return S_OK;
    }
}
