#pragma once

#include "pch.h"

namespace sbmf
{
    // Probes the active Windows audio endpoint via ISpatialAudioClient directly
    // (no competing render stream) so IMFMediaEngine owns the native spatial
    // audio pipeline — including movable Dolby Atmos dynamic objects, AC-4,
    // DTS:X, and Windows Sonic — exactly like Windows 11 Media Player.
    class SpatialAudioClientProbe final
        : public winrt::implements<
              SpatialAudioClientProbe,
              IActivateAudioInterfaceCompletionHandler>
    {
    public:
        struct Capabilities
        {
            bool active{ false };
            uint32_t max_dynamic_objects{ 0 };
            AudioObjectType static_object_mask{ AudioObjectType_None };
            uint32_t sample_rate{ 0 };
        };

        SpatialAudioClientProbe();
        ~SpatialAudioClientProbe();

        SpatialAudioClientProbe(const SpatialAudioClientProbe&) = delete;
        SpatialAudioClientProbe& operator=(const SpatialAudioClientProbe&) = delete;

        HRESULT QueryCapabilities(const wchar_t* device_id, Capabilities& out_caps);

        // IActivateAudioInterfaceCompletionHandler
        STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* operation) noexcept override;

    private:
        HANDLE m_event{};
        HRESULT m_hr{ E_FAIL };
        Capabilities m_caps{};
    };
}
