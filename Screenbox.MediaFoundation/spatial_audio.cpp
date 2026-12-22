#include "pch.h"
#include "spatial_audio.h"

using namespace winrt::Windows::Media::Devices;

namespace sbmf
{
    namespace
    {
        constexpr AudioObjectType kBedMask714 =
            AudioObjectType_FrontLeft |
            AudioObjectType_FrontRight |
            AudioObjectType_FrontCenter |
            AudioObjectType_LowFrequency |
            AudioObjectType_SideLeft |
            AudioObjectType_SideRight |
            AudioObjectType_BackLeft |
            AudioObjectType_BackRight |
            AudioObjectType_TopFrontLeft |
            AudioObjectType_TopFrontRight |
            AudioObjectType_TopBackLeft |
            AudioObjectType_TopBackRight;

        constexpr AudioObjectType kBedMask71 =
            AudioObjectType_FrontLeft |
            AudioObjectType_FrontRight |
            AudioObjectType_FrontCenter |
            AudioObjectType_LowFrequency |
            AudioObjectType_SideLeft |
            AudioObjectType_SideRight |
            AudioObjectType_BackLeft |
            AudioObjectType_BackRight;

        constexpr AudioObjectType kBedMask51 =
            AudioObjectType_FrontLeft |
            AudioObjectType_FrontRight |
            AudioObjectType_FrontCenter |
            AudioObjectType_LowFrequency |
            AudioObjectType_BackLeft |
            AudioObjectType_BackRight;

        constexpr AudioObjectType kBedMaskStereo =
            AudioObjectType_FrontLeft |
            AudioObjectType_FrontRight;

        constexpr AudioObjectType kOrderedBedTypes[] = {
            AudioObjectType_FrontLeft,       // 0: FL
            AudioObjectType_FrontRight,      // 1: FR
            AudioObjectType_FrontCenter,     // 2: FC
            AudioObjectType_LowFrequency,    // 3: LFE
            AudioObjectType_BackLeft,        // 4: BL
            AudioObjectType_BackRight,       // 5: BR
            AudioObjectType_SideLeft,        // 6: SL
            AudioObjectType_SideRight,       // 7: SR
            AudioObjectType_TopFrontLeft,    // 8: TFL
            AudioObjectType_TopFrontRight,   // 9: TFR
            AudioObjectType_TopBackLeft,     // 10: TBL
            AudioObjectType_TopBackRight,    // 11: TBR
        };
    }

    SpatialAudioRenderer::SpatialAudioRenderer()
    {
        m_activation_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_buffer_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    SpatialAudioRenderer::~SpatialAudioRenderer()
    {
        Shutdown();
        if (m_activation_event) CloseHandle(m_activation_event);
        if (m_buffer_event) CloseHandle(m_buffer_event);
        if (m_stop_event) CloseHandle(m_stop_event);
    }

    HRESULT SpatialAudioRenderer::Initialize(const wchar_t* device_id)
    {
        Shutdown();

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

        ResetEvent(m_activation_event);
        ResetEvent(m_stop_event);
        m_activation_hr = E_FAIL;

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

        DWORD wait_result = WaitForSingleObject(m_activation_event, 5000);
        if (wait_result != WAIT_OBJECT_0)
        {
            return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        }

        if (FAILED(m_activation_hr))
        {
            return m_activation_hr;
        }

        m_running.store(true, std::memory_order_release);
        m_pump_thread = std::thread([this]() { PumpLoop(); });
        return S_OK;
    }

    void SpatialAudioRenderer::Shutdown()
    {
        m_streaming.store(false, std::memory_order_release);
        m_running.store(false, std::memory_order_release);
        m_active.store(false, std::memory_order_release);

        if (m_stop_event) SetEvent(m_stop_event);
        if (m_buffer_event) SetEvent(m_buffer_event);

        if (m_pump_thread.joinable())
        {
            m_pump_thread.join();
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stream)
        {
            m_stream->Stop();
        }
        m_bed_channels.clear();
        m_stream = nullptr;
        m_client = nullptr;
        if (m_object_format)
        {
            CoTaskMemFree(m_object_format);
            m_object_format = nullptr;
        }
        ClearBuffer();
    }

    HRESULT SpatialAudioRenderer::Start()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stream || !m_active.load(std::memory_order_acquire))
        {
            return SPTLAUDCLNT_E_DESTROYED;
        }

        HRESULT hr = m_stream->Start();
        if (SUCCEEDED(hr) || hr == AUDCLNT_E_NOT_STOPPED)
        {
            m_streaming.store(true, std::memory_order_release);
            return S_OK;
        }
        return hr;
    }

    HRESULT SpatialAudioRenderer::Stop()
    {
        m_streaming.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stream)
        {
            return S_OK;
        }
        HRESULT hr = m_stream->Stop();
        return (hr == AUDCLNT_E_NOT_STOPPED) ? S_OK : hr;
    }

    HRESULT SpatialAudioRenderer::Reset()
    {
        m_streaming.store(false, std::memory_order_release);
        ClearBuffer();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stream)
        {
            return S_OK;
        }
        m_bed_channels.clear();
        BuildBedChannels(m_active_bed_mask);
        return m_stream->Reset();
    }

    void SpatialAudioRenderer::ClearBuffer()
    {
        std::lock_guard<std::mutex> lock(m_ring_mutex);
        m_ring.clear();
        m_resample_pos = 0.0;
        m_eos.store(false, std::memory_order_release);
    }

    void SpatialAudioRenderer::ResetClock(int64_t position_100ns)
    {
        std::lock_guard<std::mutex> lock(m_ring_mutex);
        m_clock_anchor_100ns = position_100ns;
        m_frames_rendered_since_anchor = 0;
        m_last_clock_100ns.store(position_100ns, std::memory_order_release);
        m_has_audio_clock.store(true, std::memory_order_release);
    }

    size_t SpatialAudioRenderer::BufferedFrames() const noexcept
    {
        std::lock_guard<std::mutex> lock(m_ring_mutex);
        return m_ring.size() / kMaxBedChannels;
    }

    int64_t SpatialAudioRenderer::RenderedClock100ns() const noexcept
    {
        return m_last_clock_100ns.load(std::memory_order_acquire);
    }

    void SpatialAudioRenderer::SetVolume(float volume)
    {
        m_volume.store(std::clamp(volume, 0.0f, 1.5f), std::memory_order_release);
    }

    void SpatialAudioRenderer::SetMuted(bool muted)
    {
        m_muted.store(muted, std::memory_order_release);
    }

    void SpatialAudioRenderer::SetPlaybackRate(double rate)
    {
        m_rate.store(std::clamp(rate, 0.25, 4.0), std::memory_order_release);
    }

    void SpatialAudioRenderer::SetAudioDelayMs(double delay_ms)
    {
        m_audio_delay_ms.store(delay_ms, std::memory_order_release);
    }

    uint32_t SpatialAudioRenderer::MapSourceChannelToBed(uint32_t source_channels, uint32_t ch)
    {
        if (source_channels == 1)
        {
            return 2; // Mono -> FrontCenter
        }
        return (ch < kMaxBedChannels) ? ch : 0;
    }

    void SpatialAudioRenderer::PushSamples(
        const float* interleaved_pcm,
        uint32_t frame_count,
        uint32_t source_channels,
        uint32_t source_sample_rate,
        int64_t sample_pts_100ns)
    {
        if (!interleaved_pcm || frame_count == 0 || source_channels == 0 || source_sample_rate == 0)
        {
            return;
        }

        const uint32_t out_rate = m_render_sample_rate.load(std::memory_order_acquire);
        const double playback_rate = m_rate.load(std::memory_order_acquire);
        const double step = (static_cast<double>(source_sample_rate) / static_cast<double>(out_rate)) * playback_rate;

        std::lock_guard<std::mutex> lock(m_ring_mutex);

        if (!m_has_audio_clock.load(std::memory_order_acquire))
        {
            m_clock_anchor_100ns = sample_pts_100ns;
            m_frames_rendered_since_anchor = 0;
            m_last_clock_100ns.store(sample_pts_100ns, std::memory_order_release);
            m_has_audio_clock.store(true, std::memory_order_release);
        }

        const size_t max_floats = kMaxRingFrames * kMaxBedChannels;
        double src_idx = m_resample_pos;
        const double max_idx = static_cast<double>(frame_count);

        while (src_idx < max_idx && m_ring.size() + kMaxBedChannels <= max_floats)
        {
            uint32_t i0 = static_cast<uint32_t>(src_idx);
            uint32_t i1 = std::min(i0 + 1, frame_count - 1);
            float frac = static_cast<float>(src_idx - static_cast<double>(i0));

            float bed_frame[kMaxBedChannels]{};
            if (source_channels == 1)
            {
                float s = interleaved_pcm[i0] * (1.0f - frac) + interleaved_pcm[i1] * frac;
                // Center + subtle stereo L/R so endpoints without center speaker still sound balanced
                bed_frame[0] = s * 0.70710678f;
                bed_frame[1] = s * 0.70710678f;
                bed_frame[2] = s;
            }
            else
            {
                uint32_t limit = std::min(source_channels, kMaxBedChannels);
                for (uint32_t ch = 0; ch < limit; ++ch)
                {
                    float s0 = interleaved_pcm[i0 * source_channels + ch];
                    float s1 = interleaved_pcm[i1 * source_channels + ch];
                    uint32_t bed_idx = MapSourceChannelToBed(source_channels, ch);
                    bed_frame[bed_idx] = s0 * (1.0f - frac) + s1 * frac;
                }
            }

            for (uint32_t b = 0; b < kMaxBedChannels; ++b)
            {
                m_ring.push_back(bed_frame[b]);
            }

            src_idx += step;
        }

        m_resample_pos = (src_idx >= max_idx) ? (src_idx - max_idx) : 0.0;
    }

    STDMETHODIMP SpatialAudioRenderer::ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) noexcept
    {
        HRESULT hr = S_OK;
        HRESULT hr_activate = S_OK;
        winrt::com_ptr<IUnknown> audio_interface;

        hr = operation->GetActivateResult(&hr_activate, audio_interface.put());
        if (SUCCEEDED(hr) && SUCCEEDED(hr_activate) && audio_interface)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            hr = audio_interface->QueryInterface(IID_PPV_ARGS(m_client.put()));
            if (SUCCEEDED(hr) && m_client)
            {
                hr = ActivateStreamWithBestBedMask();
            }
        }
        else if (SUCCEEDED(hr))
        {
            hr = hr_activate;
        }

        m_activation_hr = hr;
        m_active.store(SUCCEEDED(hr), std::memory_order_release);
        if (m_activation_event)
        {
            SetEvent(m_activation_event);
        }
        return S_OK;
    }

    HRESULT SpatialAudioRenderer::ActivateStreamWithBestBedMask()
    {
        winrt::com_ptr<IAudioFormatEnumerator> enumerator;
        HRESULT hr = m_client->GetSupportedAudioObjectFormatEnumerator(enumerator.put());
        if (FAILED(hr) || !enumerator)
        {
            return FAILED(hr) ? hr : E_FAIL;
        }

        UINT32 count = 0;
        hr = enumerator->GetCount(&count);
        if (FAILED(hr) || count == 0)
        {
            return FAILED(hr) ? hr : E_FAIL;
        }

        // Select the first supported IEEE float format (most preferred by ISpatialAudioClient)
        if (m_object_format)
        {
            CoTaskMemFree(m_object_format);
            m_object_format = nullptr;
        }
        hr = enumerator->GetFormat(0, &m_object_format);
        if (FAILED(hr) || !m_object_format)
        {
            return FAILED(hr) ? hr : E_FAIL;
        }

        m_render_sample_rate.store(m_object_format->nSamplesPerSec, std::memory_order_release);

        AudioObjectType native_mask = AudioObjectType_None;
        m_client->GetNativeStaticObjectTypeMask(&native_mask);
        m_client->GetMaxDynamicObjectCount(&m_max_dynamic_objects);

        const AudioObjectType candidates[] = {
            native_mask != AudioObjectType_None ? native_mask : kBedMask714,
            kBedMask714,
            kBedMask71,
            kBedMask51,
            kBedMaskStereo
        };

        hr = E_FAIL;
        for (AudioObjectType mask : candidates)
        {
            if (mask == AudioObjectType_None) continue;

            SpatialAudioObjectRenderStreamActivationParams params{};
            params.ObjectFormat = m_object_format;
            params.StaticObjectTypeMask = mask;
            params.MinDynamicObjectCount = 0;
            params.MaxDynamicObjectCount = 0;
            params.Category = AudioCategory_Media;
            params.EventHandle = m_buffer_event;
            params.NotifyObject = this;

            PROPVARIANT activate_params;
            PropVariantInit(&activate_params);
            activate_params.vt = VT_BLOB;
            activate_params.blob.cbSize = sizeof(params);
            activate_params.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

            m_stream = nullptr;
            hr = m_client->ActivateSpatialAudioStream(
                &activate_params,
                __uuidof(ISpatialAudioObjectRenderStream),
                m_stream.put_void());
            if (SUCCEEDED(hr) && m_stream)
            {
                m_active_bed_mask = mask;
                BuildBedChannels(mask);
                return S_OK;
            }
        }

        return hr;
    }

    void SpatialAudioRenderer::BuildBedChannels(AudioObjectType mask)
    {
        m_bed_channels.clear();
        for (AudioObjectType type : kOrderedBedTypes)
        {
            if ((mask & type) == type)
            {
                BedChannel ch{};
                ch.type = type;
                m_bed_channels.push_back(std::move(ch));
            }
        }
    }

    STDMETHODIMP SpatialAudioRenderer::OnAvailableDynamicObjectCountChange(
        ISpatialAudioObjectRenderStreamBase*,
        LONGLONG,
        UINT32 availableDynamicObjectCountChange) noexcept
    {
        m_max_dynamic_objects = availableDynamicObjectCountChange;
        return S_OK;
    }

    void SpatialAudioRenderer::PumpLoop()
    {
        HANDLE wait_handles[2] = { m_stop_event, m_buffer_event };

        while (m_running.load(std::memory_order_acquire))
        {
            if (!m_streaming.load(std::memory_order_acquire) || !m_active.load(std::memory_order_acquire))
            {
                Sleep(10);
                continue;
            }

            DWORD wait_result = WaitForMultipleObjects(2, wait_handles, FALSE, 100);
            if (wait_result == WAIT_OBJECT_0)
            {
                break;
            }

            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_stream || !m_streaming.load(std::memory_order_acquire))
            {
                continue;
            }

            if (wait_result == WAIT_TIMEOUT)
            {
                m_stream->Reset();
                m_stream->Start();
                continue;
            }

            UINT32 available_dynamic = 0;
            UINT32 frame_count = 0;
            HRESULT hr = m_stream->BeginUpdatingAudioObjects(&available_dynamic, &frame_count);
            if (FAILED(hr))
            {
                if (hr == SPTLAUDCLNT_E_DESTROYED || hr == AUDCLNT_E_DEVICE_INVALIDATED)
                {
                    m_active.store(false, std::memory_order_release);
                    m_streaming.store(false, std::memory_order_release);
                }
                continue;
            }

            const float gain = m_muted.load(std::memory_order_acquire) ? 0.0f : m_volume.load(std::memory_order_acquire);
            std::vector<float> block(static_cast<size_t>(frame_count) * kMaxBedChannels, 0.0f);
            size_t frames_read = 0;

            {
                std::lock_guard<std::mutex> ring_lock(m_ring_mutex);
                size_t available_frames = m_ring.size() / kMaxBedChannels;
                frames_read = std::min(static_cast<size_t>(frame_count), available_frames);
                for (size_t f = 0; f < frames_read; ++f)
                {
                    for (uint32_t b = 0; b < kMaxBedChannels; ++b)
                    {
                        block[f * kMaxBedChannels + b] = m_ring.front();
                        m_ring.pop_front();
                    }
                }

                if (frames_read > 0)
                {
                    m_frames_rendered_since_anchor += static_cast<int64_t>(frames_read);
                    double sample_rate = static_cast<double>(m_render_sample_rate.load(std::memory_order_acquire));
                    double rate = m_rate.load(std::memory_order_acquire);
                    int64_t elapsed_100ns = static_cast<int64_t>(
                        (static_cast<double>(m_frames_rendered_since_anchor) / sample_rate) * rate * 10000000.0);
                    int64_t delay_100ns = static_cast<int64_t>(m_audio_delay_ms.load(std::memory_order_acquire) * 10000.0);
                    m_last_clock_100ns.store(m_clock_anchor_100ns + elapsed_100ns - delay_100ns, std::memory_order_release);
                }
            }

            for (size_t c = 0; c < m_bed_channels.size(); ++c)
            {
                BedChannel& ch = m_bed_channels[c];
                if (!ch.object)
                {
                    hr = m_stream->ActivateSpatialAudioObject(ch.type, ch.object.put());
                    if (FAILED(hr) || !ch.object)
                    {
                        continue;
                    }
                }

                BYTE* buffer = nullptr;
                UINT32 byte_length = 0;
                hr = ch.object->GetBuffer(&buffer, &byte_length);
                if (FAILED(hr) || !buffer || byte_length < frame_count * sizeof(float))
                {
                    ch.object = nullptr;
                    continue;
                }

                ch.object->SetVolume(gain);

                uint32_t bed_idx = 0;
                for (uint32_t i = 0; i < kMaxBedChannels; ++i)
                {
                    if (kOrderedBedTypes[i] == ch.type)
                    {
                        bed_idx = i;
                        break;
                    }
                }

                float* dst = reinterpret_cast<float*>(buffer);
                for (UINT32 f = 0; f < frame_count; ++f)
                {
                    dst[f] = block[static_cast<size_t>(f) * kMaxBedChannels + bed_idx];
                }
            }

            m_stream->EndUpdatingAudioObjects();
        }
    }
}
