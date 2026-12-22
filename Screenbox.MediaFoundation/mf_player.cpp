#include "pch.h"
#include "mf_player.h"

namespace sbmf
{
    namespace
    {
        std::atomic<int32_t> g_mf_refcount{ 0 };
        std::mutex g_mf_mutex;

        void AcquireMediaFoundation()
        {
            std::lock_guard<std::mutex> lock(g_mf_mutex);
            if (g_mf_refcount.fetch_add(1, std::memory_order_acq_rel) == 0)
            {
                MFStartup(MF_VERSION, MFSTARTUP_FULL);
            }
        }

        void ReleaseMediaFoundation()
        {
            std::lock_guard<std::mutex> lock(g_mf_mutex);
            if (g_mf_refcount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                MFShutdown();
            }
        }

        struct ScopedPropVariant
        {
            PROPVARIANT var;
            ScopedPropVariant() { PropVariantInit(&var); }
            ~ScopedPropVariant() { PropVariantClear(&var); }
        };

        std::wstring ReadPresentationString(IMFSourceReader* reader, DWORD stream_index, const GUID& key)
        {
            ScopedPropVariant pv;
            if (SUCCEEDED(reader->GetPresentationAttribute(stream_index, key, &pv.var)))
            {
                if (pv.var.vt == VT_LPWSTR && pv.var.pwszVal)
                {
                    return pv.var.pwszVal;
                }
            }
            return {};
        }

        std::wstring ReadPropertyString(IPropertyStore* store, const PROPERTYKEY& key)
        {
            ScopedPropVariant pv;
            if (SUCCEEDED(store->GetValue(key, &pv.var)))
            {
                if (pv.var.vt == VT_LPWSTR && pv.var.pwszVal)
                {
                    return pv.var.pwszVal;
                }
                if (pv.var.vt == (VT_VECTOR | VT_LPWSTR) && pv.var.calpwstr.cElems > 0)
                {
                    std::wstring combined;
                    for (ULONG i = 0; i < pv.var.calpwstr.cElems; ++i)
                    {
                        if (!pv.var.calpwstr.pElems[i]) continue;
                        if (!combined.empty()) combined += L", ";
                        combined += pv.var.calpwstr.pElems[i];
                    }
                    return combined;
                }
            }
            return {};
        }

        uint32_t ReadPropertyUInt32(IPropertyStore* store, const PROPERTYKEY& key)
        {
            ScopedPropVariant pv;
            if (SUCCEEDED(store->GetValue(key, &pv.var)))
            {
                if (pv.var.vt == VT_UI4) return pv.var.ulVal;
                if (pv.var.vt == VT_I4 && pv.var.lVal > 0) return static_cast<uint32_t>(pv.var.lVal);
                if (pv.var.vt == VT_UI2) return pv.var.uiVal;
            }
            return 0;
        }
    }

    MfPlayer::MfPlayer(const sbmf_callbacks& callbacks)
        : m_callbacks(callbacks)
    {
        AcquireMediaFoundation();
        m_audio = winrt::make_self<SpatialAudioRenderer>();
    }

    MfPlayer::~MfPlayer()
    {
        Close();
        if (m_audio)
        {
            m_audio->Shutdown();
            m_audio = nullptr;
        }

        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            if (m_dxgi_manager && m_device_handle)
            {
                m_dxgi_manager->CloseDeviceHandle(m_device_handle);
                m_device_handle = nullptr;
            }
            if (m_panel_native)
            {
                m_panel_native->SetSwapChain(nullptr);
                m_panel_native = nullptr;
            }
            m_last_frame_bgra = nullptr;
            m_sw_video_texture = nullptr;
            m_vp = nullptr;
            m_vp_enum = nullptr;
            m_swapchain = nullptr;
            m_dxgi_manager = nullptr;
            m_video_context1 = nullptr;
            m_video_context = nullptr;
            m_video_device = nullptr;
            m_context = nullptr;
            m_device = nullptr;
        }

        ReleaseMediaFoundation();
    }

    void MfPlayer::CopyWide(wchar_t* dst, size_t dst_count, const wchar_t* src)
    {
        if (!dst || dst_count == 0) return;
        dst[0] = L'\0';
        if (!src) return;
        wcsncpy_s(dst, dst_count, src, _TRUNCATE);
    }

    void MfPlayer::SubtypeToName(const GUID& subtype, wchar_t* dst, size_t dst_count)
    {
        if (subtype == MFVideoFormat_H264 || subtype == MFVideoFormat_H264_ES) CopyWide(dst, dst_count, L"H.264");
        else if (subtype == MFVideoFormat_HEVC || subtype == MFVideoFormat_HEVC_ES) CopyWide(dst, dst_count, L"HEVC");
        else if (subtype == MFVideoFormat_VP90) CopyWide(dst, dst_count, L"VP9");
        else if (subtype == MFVideoFormat_VP80) CopyWide(dst, dst_count, L"VP8");
        else if (subtype == MFVideoFormat_AV1) CopyWide(dst, dst_count, L"AV1");
        else if (subtype == MFVideoFormat_WMV3) CopyWide(dst, dst_count, L"WMV3");
        else if (subtype == MFVideoFormat_WVC1) CopyWide(dst, dst_count, L"VC-1");
        else if (subtype == MFVideoFormat_MPEG2) CopyWide(dst, dst_count, L"MPEG-2");
        else if (subtype == MFVideoFormat_NV12) CopyWide(dst, dst_count, L"NV12");
        else if (subtype == MFVideoFormat_YUY2) CopyWide(dst, dst_count, L"YUY2");
        else if (subtype == MFVideoFormat_RGB32) CopyWide(dst, dst_count, L"RGB32");
        else if (subtype == MFVideoFormat_ARGB32) CopyWide(dst, dst_count, L"ARGB32");
        else if (subtype == MFAudioFormat_AAC) CopyWide(dst, dst_count, L"AAC");
        else if (subtype == MFAudioFormat_MP3) CopyWide(dst, dst_count, L"MP3");
        else if (subtype == MFAudioFormat_FLAC) CopyWide(dst, dst_count, L"FLAC");
        else if (subtype == MFAudioFormat_ALAC) CopyWide(dst, dst_count, L"ALAC");
        else if (subtype == MFAudioFormat_Opus) CopyWide(dst, dst_count, L"Opus");
        else if (subtype == MFAudioFormat_Vorbis) CopyWide(dst, dst_count, L"Vorbis");
        else if (subtype == MFAudioFormat_Dolby_AC3) CopyWide(dst, dst_count, L"AC-3");
        else if (subtype == MFAudioFormat_Dolby_DDPlus) CopyWide(dst, dst_count, L"E-AC-3");
        else if (subtype == MFAudioFormat_PCM) CopyWide(dst, dst_count, L"PCM");
        else if (subtype == MFAudioFormat_Float) CopyWide(dst, dst_count, L"PCM Float");
        else if (subtype == MFAudioFormat_WMAudioV8 || subtype == MFAudioFormat_WMAudioV9 || subtype == MFAudioFormat_WMAudio_Lossless) CopyWide(dst, dst_count, L"WMA");
        else CopyWide(dst, dst_count, L"");
    }

    void MfPlayer::EmitLog(int32_t level, const wchar_t* message)
    {
        if (m_callbacks.on_log && message)
        {
            m_callbacks.on_log(m_callbacks.user_data, level, message);
        }
    }

    void MfPlayer::EmitFailed(HRESULT hr, const wchar_t* message)
    {
        if (m_callbacks.on_media_failed)
        {
            m_callbacks.on_media_failed(m_callbacks.user_data, static_cast<int32_t>(hr), message ? message : L"Media Foundation playback error.");
        }
    }

    void MfPlayer::SetState(sbmf_playback_state state)
    {
        int32_t prev = m_state.exchange(static_cast<int32_t>(state), std::memory_order_acq_rel);
        if (prev != static_cast<int32_t>(state) && m_callbacks.on_state_changed)
        {
            m_callbacks.on_state_changed(m_callbacks.user_data, static_cast<int32_t>(state));
        }
    }

    void MfPlayer::UpdatePositionIfNeeded(int64_t pos_100ns, bool force)
    {
        if (pos_100ns < 0) pos_100ns = 0;
        int64_t dur = m_duration_100ns.load(std::memory_order_acquire);
        if (dur > 0 && pos_100ns > dur) pos_100ns = dur;

        m_position_100ns.store(pos_100ns, std::memory_order_release);
        int64_t last = m_last_reported_pos_100ns.load(std::memory_order_acquire);
        if (force || std::llabs(pos_100ns - last) >= 1000000) // 100 ms throttle
        {
            m_last_reported_pos_100ns.store(pos_100ns, std::memory_order_release);
            if (m_callbacks.on_position_changed)
            {
                m_callbacks.on_position_changed(m_callbacks.user_data, pos_100ns);
            }
        }
    }

    bool MfPlayer::IsSpatialAudioActive() const noexcept
    {
        return m_audio && m_audio->IsActive();
    }

    HRESULT MfPlayer::EnsureD3DDevice()
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        if (m_device && m_context && m_dxgi_manager)
        {
            return S_OK;
        }

        const D3D_FEATURE_LEVEL feature_levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };

        const D3D_DRIVER_TYPE drivers[] = {
            D3D_DRIVER_TYPE_HARDWARE,
            D3D_DRIVER_TYPE_WARP
        };

        HRESULT hr = E_FAIL;
        for (D3D_DRIVER_TYPE driver : drivers)
        {
            m_device = nullptr;
            m_context = nullptr;
            hr = D3D11CreateDevice(
                nullptr,
                driver,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                feature_levels,
                static_cast<UINT>(std::size(feature_levels)),
                D3D11_SDK_VERSION,
                m_device.put(),
                nullptr,
                m_context.put());
            if (SUCCEEDED(hr) && m_device && m_context)
            {
                break;
            }
        }
        if (FAILED(hr))
        {
            return hr;
        }

        winrt::com_ptr<ID3D10Multithread> multithread;
        if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(multithread.put()))) && multithread)
        {
            multithread->SetMultithreadProtected(TRUE);
        }

        hr = MFCreateDXGIDeviceManager(&m_reset_token, m_dxgi_manager.put());
        if (FAILED(hr))
        {
            return hr;
        }

        hr = m_dxgi_manager->ResetDevice(m_device.get(), m_reset_token);
        if (FAILED(hr))
        {
            return hr;
        }

        if (SUCCEEDED(m_dxgi_manager->OpenDeviceHandle(&m_device_handle)) && m_device_handle)
        {
            m_dxgi_manager->GetVideoService(
                m_device_handle,
                __uuidof(ID3D11VideoDevice),
                m_video_device.put_void());
        }
        if (!m_video_device)
        {
            m_device->QueryInterface(IID_PPV_ARGS(m_video_device.put()));
        }

        m_context->QueryInterface(IID_PPV_ARGS(m_video_context.put()));
        if (m_video_context)
        {
            m_video_context->QueryInterface(IID_PPV_ARGS(m_video_context1.put()));
        }

        return S_OK;
    }

    HRESULT MfPlayer::AttachSwapChainPanel(void* panel_ptr, uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        HRESULT hr = EnsureD3DDevice();
        if (FAILED(hr))
        {
            return hr;
        }

        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        m_panel_native = nullptr;

        if (!panel_ptr)
        {
            return E_INVALIDARG;
        }

        auto* unknown = reinterpret_cast<IUnknown*>(panel_ptr);
        hr = unknown->QueryInterface(__uuidof(ISwapChainPanelNative), m_panel_native.put_void());
        if (FAILED(hr) || !m_panel_native)
        {
            return FAILED(hr) ? hr : E_NOINTERFACE;
        }

        return CreateOrUpdateSwapChainLocked(
            std::max<uint32_t>(width, 1),
            std::max<uint32_t>(height, 1),
            scale_x > 0.0f ? scale_x : 1.0f,
            scale_y > 0.0f ? scale_y : 1.0f);
    }

    HRESULT MfPlayer::CreateOrUpdateSwapChainLocked(uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        width = std::clamp<uint32_t>(width, 1, 16384);
        height = std::clamp<uint32_t>(height, 1, 16384);
        m_surface_width = width;
        m_surface_height = height;
        m_scale_x = scale_x > 0.0f ? scale_x : 1.0f;
        m_scale_y = scale_y > 0.0f ? scale_y : 1.0f;

        if (!m_device)
        {
            return E_FAIL;
        }

        if (!m_swapchain)
        {
            winrt::com_ptr<IDXGIDevice1> dxgi_device;
            HRESULT hr = m_device->QueryInterface(IID_PPV_ARGS(dxgi_device.put()));
            if (FAILED(hr)) return hr;

            winrt::com_ptr<IDXGIAdapter> adapter;
            hr = dxgi_device->GetAdapter(adapter.put());
            if (FAILED(hr)) return hr;

            winrt::com_ptr<IDXGIFactory2> factory;
            hr = adapter->GetParent(IID_PPV_ARGS(factory.put()));
            if (FAILED(hr)) return hr;

            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = width;
            desc.Height = height;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.Stereo = FALSE;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 2;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            desc.Scaling = DXGI_SCALING_STRETCH;
            desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;

            hr = factory->CreateSwapChainForComposition(
                m_device.get(),
                &desc,
                nullptr,
                m_swapchain.put());
            if (FAILED(hr)) return hr;

            dxgi_device->SetMaximumFrameLatency(1);

            if (m_panel_native)
            {
                hr = m_panel_native->SetSwapChain(m_swapchain.get());
                if (FAILED(hr)) return hr;
            }
        }
        else
        {
            m_last_frame_bgra = nullptr;
            m_context->ClearState();
            m_swapchain->ResizeBuffers(2, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        }

        winrt::com_ptr<IDXGISwapChain2> swapchain2;
        if (SUCCEEDED(m_swapchain->QueryInterface(IID_PPV_ARGS(swapchain2.put()))) && swapchain2)
        {
            DXGI_MATRIX_3X2_F matrix{};
            matrix._11 = 1.0f / m_scale_x;
            matrix._22 = 1.0f / m_scale_y;
            swapchain2->SetMatrixTransform(&matrix);
        }

        m_surface_dirty.store(true, std::memory_order_release);
        return S_OK;
    }

    void MfPlayer::ResizeSurface(uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        if (width == 0 || height == 0 || !m_device || !m_swapchain)
        {
            return;
        }
        CreateOrUpdateSwapChainLocked(width, height, scale_x, scale_y);
    }

    void MfPlayer::SetVideoTransform(uint32_t transform)
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        m_video_transform = transform;
        ApplyTransformLocked(transform);
        m_surface_dirty.store(true, std::memory_order_release);
    }

    void MfPlayer::SetSourceRect(double x, double y, double width, double height)
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        m_crop_x = std::clamp(x, 0.0, 1.0);
        m_crop_y = std::clamp(y, 0.0, 1.0);
        m_crop_w = std::clamp(width, 0.0, 1.0 - m_crop_x);
        m_crop_h = std::clamp(height, 0.0, 1.0 - m_crop_y);
        m_surface_dirty.store(true, std::memory_order_release);
    }

    void MfPlayer::ApplyTransformLocked(uint32_t transform)
    {
        if (!m_vp || !m_video_context)
        {
            return;
        }

        // Match Screenbox.Core.Enums.VideoTransform values (0..7)
        D3D11_VIDEO_PROCESSOR_ROTATION rotation = D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
        BOOL flip_h = FALSE;
        BOOL flip_v = FALSE;

        switch (transform)
        {
        case 1: flip_h = TRUE; break;
        case 2: flip_v = TRUE; break;
        case 3: rotation = D3D11_VIDEO_PROCESSOR_ROTATION_180; break;
        case 4: rotation = D3D11_VIDEO_PROCESSOR_ROTATION_90; flip_h = TRUE; break;
        case 5: rotation = D3D11_VIDEO_PROCESSOR_ROTATION_270; break;
        case 6: rotation = D3D11_VIDEO_PROCESSOR_ROTATION_90; break;
        case 7: rotation = D3D11_VIDEO_PROCESSOR_ROTATION_270; flip_h = TRUE; break;
        default: break;
        }

        m_video_context->VideoProcessorSetStreamRotation(m_vp.get(), 0, rotation != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY, rotation);
        if (m_video_context1)
        {
            m_video_context1->VideoProcessorSetStreamMirror(m_vp.get(), 0, flip_h || flip_v, flip_h, flip_v);
        }
    }

    HRESULT MfPlayer::OpenUrl(const wchar_t* url)
    {
        if (!url || url[0] == L'\0')
        {
            return E_INVALIDARG;
        }
        return OpenInternal(url, nullptr);
    }

    HRESULT MfPlayer::OpenStream(void* random_access_stream_ptr)
    {
        if (!random_access_stream_ptr)
        {
            return E_INVALIDARG;
        }
        return OpenInternal(nullptr, random_access_stream_ptr);
    }

    HRESULT MfPlayer::OpenInternal(const wchar_t* url, void* stream_ptr)
    {
        Close();
        SetState(SBMF_STATE_OPENING);

        HRESULT hr = EnsureD3DDevice();
        if (FAILED(hr))
        {
            EmitFailed(hr, L"Failed to initialize Direct3D 11 device for Media Foundation.");
            SetState(SBMF_STATE_NONE);
            return hr;
        }

        winrt::com_ptr<IMFAttributes> attributes;
        hr = MFCreateAttributes(attributes.put(), 4);
        if (FAILED(hr))
        {
            EmitFailed(hr, L"Failed to create Media Foundation attributes.");
            SetState(SBMF_STATE_NONE);
            return hr;
        }

        {
            std::lock_guard<std::mutex> d3d_lock(m_d3d_mutex);
            if (m_dxgi_manager)
            {
                attributes->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, m_dxgi_manager.get());
            }
        }
        attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attributes->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, FALSE);

        winrt::com_ptr<IMFSourceReader> reader;
        if (stream_ptr)
        {
            winrt::com_ptr<IMFByteStream> byte_stream;
            hr = MFCreateMFByteStreamOnStreamEx(reinterpret_cast<IUnknown*>(stream_ptr), byte_stream.put());
            if (SUCCEEDED(hr) && byte_stream)
            {
                hr = MFCreateSourceReaderFromByteStream(byte_stream.get(), attributes.get(), reader.put());
            }
        }
        else
        {
            hr = MFCreateSourceReaderFromURL(url, attributes.get(), reader.put());
        }

        if (FAILED(hr) || !reader)
        {
            EmitFailed(hr, L"Windows Media Foundation could not open the media source.");
            SetState(SBMF_STATE_NONE);
            return FAILED(hr) ? hr : E_FAIL;
        }

        // Initialize ISpatialAudioClient (strictly required, no fallback audio engine)
        bool spatial_audio_ready = false;
        if (m_audio)
        {
            HRESULT audio_hr = m_audio->Initialize(m_audio_device_id.empty() ? nullptr : m_audio_device_id.c_str());
            if (SUCCEEDED(audio_hr))
            {
                spatial_audio_ready = true;
                m_audio->SetVolume(static_cast<float>(m_volume.load(std::memory_order_acquire)));
                m_audio->SetMuted(m_muted.load(std::memory_order_acquire));
                m_audio->SetPlaybackRate(m_rate.load(std::memory_order_acquire));
                m_audio->SetAudioDelayMs(m_audio_delay_ms.load(std::memory_order_acquire));
            }
            else
            {
                EmitLog(2, L"ISpatialAudioClient initialization failed; no fallback audio engine is configured.");
            }
        }

        {
            std::lock_guard<std::mutex> lock(m_reader_mutex);
            m_reader = std::move(reader);
            EnumerateTracksLocked();
            hr = ConfigureReaderLocked(spatial_audio_ready);
            if (FAILED(hr))
            {
                m_reader = nullptr;
                EmitFailed(hr, L"Media Foundation failed to configure audio/video streams.");
                SetState(SBMF_STATE_NONE);
                return hr;
            }

            ScopedPropVariant pv_dur;
            if (SUCCEEDED(m_reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv_dur.var)) &&
                pv_dur.var.vt == VT_UI8)
            {
                int64_t dur = static_cast<int64_t>(pv_dur.var.uhVal.QuadPart);
                m_duration_100ns.store(dur, std::memory_order_release);
                if (m_callbacks.on_duration_changed)
                {
                    m_callbacks.on_duration_changed(m_callbacks.user_data, dur);
                }
            }
            else
            {
                m_duration_100ns.store(0, std::memory_order_release);
            }

            ScopedPropVariant pv_chars;
            bool can_seek = false;
            bool can_pause = true;
            if (SUCCEEDED(m_reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_SOURCE_READER_MEDIASOURCE_CHARACTERISTICS, &pv_chars.var)) &&
                pv_chars.var.vt == VT_UI4)
            {
                can_seek = (pv_chars.var.ulVal & MFMEDIASOURCE_CAN_SEEK) != 0;
                can_pause = (pv_chars.var.ulVal & MFMEDIASOURCE_CAN_PAUSE) != 0;
            }
            m_can_seek.store(can_seek, std::memory_order_release);
            m_can_pause.store(can_pause, std::memory_order_release);
            if (m_callbacks.on_can_seek_changed)
            {
                m_callbacks.on_can_seek_changed(m_callbacks.user_data, can_seek ? 1 : 0);
            }
        }

        if (m_has_audio && !spatial_audio_ready)
        {
            EmitFailed(SPTLAUDCLNT_E_DESTROYED, L"Audio stream present, but ISpatialAudioClient could not be activated.");
        }

        m_position_100ns.store(0, std::memory_order_release);
        m_last_reported_pos_100ns.store(-10000000, std::memory_order_release);
        m_wall_clock_valid = false;
        m_stop_thread.store(false, std::memory_order_release);
        m_playing.store(false, std::memory_order_release);
        m_decode_thread = std::thread([this]() { DecodeLoop(); });

        SetState(SBMF_STATE_PAUSED);
        if (m_callbacks.on_media_opened)
        {
            m_callbacks.on_media_opened(m_callbacks.user_data);
        }
        return S_OK;
    }

    HRESULT MfPlayer::EnumerateTracksLocked()
    {
        std::vector<TrackEntry> tracks;
        m_selected_audio_stream = -1;
        m_selected_video_stream = -1;
        m_has_audio = false;
        m_has_video = false;

        if (!m_reader)
        {
            std::lock_guard<std::mutex> tlock(m_tracks_mutex);
            m_tracks.clear();
            return E_FAIL;
        }

        for (DWORD idx = 0; ; ++idx)
        {
            winrt::com_ptr<IMFMediaType> native_type;
            HRESULT hr = m_reader->GetNativeMediaType(idx, 0, native_type.put());
            if (hr == MF_E_INVALIDSTREAMNUMBER)
            {
                break;
            }
            if (FAILED(hr) || !native_type)
            {
                continue;
            }

            GUID major = GUID_NULL;
            if (FAILED(native_type->GetGUID(MF_MT_MAJOR_TYPE, &major)))
            {
                continue;
            }

            TrackEntry entry{};
            entry.info.stream_index = static_cast<int32_t>(idx);

            GUID subtype = GUID_NULL;
            if (SUCCEEDED(native_type->GetGUID(MF_MT_SUBTYPE, &subtype)))
            {
                SubtypeToName(subtype, entry.info.codec, std::size(entry.info.codec));
            }

            std::wstring lang = ReadPresentationString(m_reader.get(), idx, MF_SD_LANGUAGE);
            std::wstring name = ReadPresentationString(m_reader.get(), idx, MF_SD_STREAM_NAME);
            CopyWide(entry.info.language, std::size(entry.info.language), lang.c_str());
            CopyWide(entry.info.name, std::size(entry.info.name), name.c_str());

            if (major == MFMediaType_Audio)
            {
                entry.info.kind = SBMF_TRACK_AUDIO;
                UINT32 ch = 0, sr = 0, br = 0;
                native_type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
                native_type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                native_type->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &br);
                entry.info.channels = ch;
                entry.info.sample_rate = sr;
                entry.info.bitrate = br * 8;
                if (m_selected_audio_stream < 0)
                {
                    m_selected_audio_stream = static_cast<int32_t>(idx);
                    m_has_audio = true;
                }
                tracks.push_back(entry);
            }
            else if (major == MFMediaType_Video)
            {
                entry.info.kind = SBMF_TRACK_VIDEO;
                UINT32 w = 0, h = 0, br = 0;
                MFGetAttributeSize(native_type.get(), MF_MT_FRAME_SIZE, &w, &h);
                native_type->GetUINT32(MF_MT_AVG_BITRATE, &br);
                entry.info.width = w;
                entry.info.height = h;
                entry.info.bitrate = br;
                if (m_selected_video_stream < 0)
                {
                    m_selected_video_stream = static_cast<int32_t>(idx);
                    m_has_video = true;
                }
                tracks.push_back(entry);
            }
            else if (major == MFMediaType_Subtitle)
            {
                entry.info.kind = SBMF_TRACK_SUBTITLE;
                tracks.push_back(entry);
            }
        }

        std::lock_guard<std::mutex> tlock(m_tracks_mutex);
        m_tracks = std::move(tracks);
        return S_OK;
    }

    HRESULT MfPlayer::ConfigureReaderLocked(bool has_audio_out)
    {
        if (!m_reader) return E_FAIL;

        m_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);

        if (m_selected_video_stream >= 0)
        {
            HRESULT hr = m_reader->SetStreamSelection(static_cast<DWORD>(m_selected_video_stream), TRUE);
            if (SUCCEEDED(hr))
            {
                winrt::com_ptr<IMFMediaType> partial_video;
                MFCreateMediaType(partial_video.put());
                partial_video->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                partial_video->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                hr = m_reader->SetCurrentMediaType(static_cast<DWORD>(m_selected_video_stream), nullptr, partial_video.get());
                if (FAILED(hr))
                {
                    partial_video->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                    hr = m_reader->SetCurrentMediaType(static_cast<DWORD>(m_selected_video_stream), nullptr, partial_video.get());
                }

                winrt::com_ptr<IMFMediaType> current_video;
                if (SUCCEEDED(m_reader->GetCurrentMediaType(static_cast<DWORD>(m_selected_video_stream), current_video.put())) && current_video)
                {
                    UINT32 w = 0, h = 0;
                    if (SUCCEEDED(MFGetAttributeSize(current_video.get(), MF_MT_FRAME_SIZE, &w, &h)))
                    {
                        m_video_width.store(w, std::memory_order_release);
                        m_video_height.store(h, std::memory_order_release);
                        if (m_callbacks.on_video_size_changed)
                        {
                            m_callbacks.on_video_size_changed(m_callbacks.user_data, w, h);
                        }
                    }
                    current_video->GetGUID(MF_MT_SUBTYPE, &m_video_subtype);
                    UINT32 stride = 0;
                    if (SUCCEEDED(current_video->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)))
                    {
                        m_video_stride = stride;
                    }
                }
            }
        }
        else
        {
            m_video_width.store(0, std::memory_order_release);
            m_video_height.store(0, std::memory_order_release);
            if (m_callbacks.on_video_size_changed)
            {
                m_callbacks.on_video_size_changed(m_callbacks.user_data, 0, 0);
            }
        }

        if (m_selected_audio_stream >= 0 && has_audio_out)
        {
            HRESULT hr = m_reader->SetStreamSelection(static_cast<DWORD>(m_selected_audio_stream), TRUE);
            if (SUCCEEDED(hr))
            {
                winrt::com_ptr<IMFMediaType> partial_audio;
                MFCreateMediaType(partial_audio.put());
                partial_audio->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                partial_audio->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
                partial_audio->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
                hr = m_reader->SetCurrentMediaType(static_cast<DWORD>(m_selected_audio_stream), nullptr, partial_audio.get());

                winrt::com_ptr<IMFMediaType> current_audio;
                if (SUCCEEDED(m_reader->GetCurrentMediaType(static_cast<DWORD>(m_selected_audio_stream), current_audio.put())) && current_audio)
                {
                    UINT32 ch = 0, sr = 0;
                    current_audio->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
                    current_audio->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                    m_audio_channels = ch > 0 ? ch : 2;
                    m_audio_sample_rate = sr > 0 ? sr : 48000;
                }
            }
        }

        return (m_has_video || m_has_audio) ? S_OK : MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
    }

    void MfPlayer::StopDecodeThread()
    {
        m_stop_thread.store(true, std::memory_order_release);
        m_playing.store(false, std::memory_order_release);
        m_wake_cv.notify_all();
        if (m_decode_thread.joinable())
        {
            m_decode_thread.join();
        }
    }

    void MfPlayer::Close()
    {
        StopDecodeThread();
        if (m_audio)
        {
            m_audio->Stop();
            m_audio->ClearBuffer();
        }
        {
            std::lock_guard<std::mutex> lock(m_reader_mutex);
            m_reader = nullptr;
            m_selected_audio_stream = -1;
            m_selected_video_stream = -1;
            m_has_audio = false;
            m_has_video = false;
        }
        {
            std::lock_guard<std::mutex> tlock(m_tracks_mutex);
            m_tracks.clear();
        }
        m_position_100ns.store(0, std::memory_order_release);
        m_duration_100ns.store(0, std::memory_order_release);
        m_video_width.store(0, std::memory_order_release);
        m_video_height.store(0, std::memory_order_release);
        m_can_seek.store(false, std::memory_order_release);
        SetState(SBMF_STATE_NONE);
    }

    HRESULT MfPlayer::Play()
    {
        {
            std::lock_guard<std::mutex> lock(m_reader_mutex);
            if (!m_reader) return E_FAIL;
        }

        if (m_audio && m_audio->IsActive())
        {
            m_audio->Start();
        }

        m_wall_clock_anchor = std::chrono::steady_clock::now();
        m_media_clock_anchor_100ns = m_position_100ns.load(std::memory_order_acquire);
        m_wall_clock_valid = true;

        m_playing.store(true, std::memory_order_release);
        SetState(SBMF_STATE_PLAYING);
        m_wake_cv.notify_all();
        return S_OK;
    }

    HRESULT MfPlayer::Pause()
    {
        m_playing.store(false, std::memory_order_release);
        if (m_audio && m_audio->IsActive())
        {
            m_audio->Stop();
        }
        m_wall_clock_valid = false;
        SetState(SBMF_STATE_PAUSED);
        m_wake_cv.notify_all();
        return S_OK;
    }

    HRESULT MfPlayer::Seek(int64_t position_100ns)
    {
        if (position_100ns < 0) position_100ns = 0;
        int64_t dur = m_duration_100ns.load(std::memory_order_acquire);
        if (dur > 0 && position_100ns > dur) position_100ns = dur;

        m_pending_seek_100ns.store(position_100ns, std::memory_order_release);
        m_seek_pending.store(true, std::memory_order_release);
        UpdatePositionIfNeeded(position_100ns, true);
        m_wake_cv.notify_all();
        return S_OK;
    }

    HRESULT MfPlayer::StepFrame(bool forward)
    {
        m_playing.store(false, std::memory_order_release);
        if (m_audio && m_audio->IsActive())
        {
            m_audio->Stop();
        }
        m_step_forward.store(forward, std::memory_order_release);
        m_step_pending.store(true, std::memory_order_release);
        SetState(SBMF_STATE_PAUSED);
        m_wake_cv.notify_all();
        return S_OK;
    }

    void MfPlayer::SetVolume(double volume)
    {
        double clamped = std::clamp(volume, 0.0, 1.5);
        m_volume.store(clamped, std::memory_order_release);
        if (m_audio) m_audio->SetVolume(static_cast<float>(clamped));
    }

    void MfPlayer::SetMuted(bool muted)
    {
        m_muted.store(muted, std::memory_order_release);
        if (m_audio) m_audio->SetMuted(muted);
    }

    void MfPlayer::SetRate(double rate)
    {
        double clamped = std::clamp(rate, 0.25, 4.0);
        m_rate.store(clamped, std::memory_order_release);
        m_wall_clock_anchor = std::chrono::steady_clock::now();
        m_media_clock_anchor_100ns = m_position_100ns.load(std::memory_order_acquire);
        if (m_audio) m_audio->SetPlaybackRate(clamped);
    }

    void MfPlayer::SetLooping(bool looping)
    {
        m_looping.store(looping, std::memory_order_release);
    }

    void MfPlayer::SetAudioDelayMs(double delay_ms)
    {
        m_audio_delay_ms.store(delay_ms, std::memory_order_release);
        if (m_audio) m_audio->SetAudioDelayMs(delay_ms);
    }

    HRESULT MfPlayer::SetAudioDevice(const wchar_t* device_id)
    {
        m_audio_device_id = device_id ? device_id : L"";
        if (!m_audio) return E_FAIL;

        bool was_playing = m_playing.load(std::memory_order_acquire);
        HRESULT hr = m_audio->Initialize(m_audio_device_id.empty() ? nullptr : m_audio_device_id.c_str());
        if (SUCCEEDED(hr))
        {
            m_audio->SetVolume(static_cast<float>(m_volume.load(std::memory_order_acquire)));
            m_audio->SetMuted(m_muted.load(std::memory_order_acquire));
            m_audio->SetPlaybackRate(m_rate.load(std::memory_order_acquire));
            m_audio->SetAudioDelayMs(m_audio_delay_ms.load(std::memory_order_acquire));
            if (was_playing)
            {
                m_audio->Start();
            }
        }
        return hr;
    }

    HRESULT MfPlayer::SelectStream(int32_t kind, int32_t stream_index)
    {
        std::lock_guard<std::mutex> lock(m_reader_mutex);
        if (!m_reader) return E_FAIL;

        if (kind == SBMF_TRACK_AUDIO)
        {
            if (m_selected_audio_stream >= 0)
            {
                m_reader->SetStreamSelection(static_cast<DWORD>(m_selected_audio_stream), FALSE);
            }
            m_selected_audio_stream = stream_index;
            if (stream_index >= 0)
            {
                m_reader->SetStreamSelection(static_cast<DWORD>(stream_index), TRUE);
                winrt::com_ptr<IMFMediaType> partial_audio;
                MFCreateMediaType(partial_audio.put());
                partial_audio->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                partial_audio->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
                partial_audio->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
                m_reader->SetCurrentMediaType(static_cast<DWORD>(stream_index), nullptr, partial_audio.get());

                winrt::com_ptr<IMFMediaType> current_audio;
                if (SUCCEEDED(m_reader->GetCurrentMediaType(static_cast<DWORD>(stream_index), current_audio.put())) && current_audio)
                {
                    UINT32 ch = 0, sr = 0;
                    current_audio->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
                    current_audio->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                    m_audio_channels = ch > 0 ? ch : 2;
                    m_audio_sample_rate = sr > 0 ? sr : 48000;
                }
            }
            if (m_audio) m_audio->ClearBuffer();
            return S_OK;
        }
        else if (kind == SBMF_TRACK_VIDEO)
        {
            if (m_selected_video_stream >= 0)
            {
                m_reader->SetStreamSelection(static_cast<DWORD>(m_selected_video_stream), FALSE);
            }
            m_selected_video_stream = stream_index;
            if (stream_index >= 0)
            {
                m_reader->SetStreamSelection(static_cast<DWORD>(stream_index), TRUE);
                winrt::com_ptr<IMFMediaType> partial_video;
                MFCreateMediaType(partial_video.put());
                partial_video->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                partial_video->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                m_reader->SetCurrentMediaType(static_cast<DWORD>(stream_index), nullptr, partial_video.get());
            }
            return S_OK;
        }

        return S_OK;
    }

    int32_t MfPlayer::GetTrackCount() const
    {
        std::lock_guard<std::mutex> tlock(m_tracks_mutex);
        return static_cast<int32_t>(m_tracks.size());
    }

    bool MfPlayer::GetTrackInfo(int32_t index, sbmf_track_info* out_info) const
    {
        if (!out_info) return false;
        std::lock_guard<std::mutex> tlock(m_tracks_mutex);
        if (index < 0 || static_cast<size_t>(index) >= m_tracks.size())
        {
            return false;
        }
        *out_info = m_tracks[static_cast<size_t>(index)].info;
        return true;
    }

    void MfPlayer::DecodeLoop()
    {
        bool audio_eos = !m_has_audio;
        bool video_eos = !m_has_video;

        while (!m_stop_thread.load(std::memory_order_acquire))
        {
            if (m_seek_pending.exchange(false, std::memory_order_acq_rel))
            {
                int64_t target = m_pending_seek_100ns.load(std::memory_order_acquire);
                std::lock_guard<std::mutex> lock(m_reader_mutex);
                if (m_reader)
                {
                    m_reader->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS));
                    ScopedPropVariant pv;
                    pv.var.vt = VT_I8;
                    pv.var.hVal.QuadPart = target;
                    m_reader->SetCurrentPosition(GUID_NULL, pv.var);
                    audio_eos = !m_has_audio || (m_selected_audio_stream < 0);
                    video_eos = !m_has_video || (m_selected_video_stream < 0);
                    if (m_audio)
                    {
                        m_audio->ClearBuffer();
                        m_audio->ResetClock(target);
                    }
                    m_wall_clock_anchor = std::chrono::steady_clock::now();
                    m_media_clock_anchor_100ns = target;
                    m_wall_clock_valid = m_playing.load(std::memory_order_acquire);
                }
                continue;
            }

            bool stepping = m_step_pending.exchange(false, std::memory_order_acq_rel);
            if (!m_playing.load(std::memory_order_acquire) && !stepping)
            {
                if (m_surface_dirty.exchange(false, std::memory_order_acq_rel))
                {
                    std::lock_guard<std::mutex> d3d_lock(m_d3d_mutex);
                    if (m_last_frame_bgra && m_swapchain)
                    {
                        RenderTextureToSwapChainLocked(m_last_frame_bgra.get(), 0);
                    }
                }

                std::unique_lock<std::mutex> wake_lock(m_wake_mutex);
                m_wake_cv.wait_for(wake_lock, std::chrono::milliseconds(25));
                continue;
            }

            if (stepping && !m_step_forward.load(std::memory_order_acquire))
            {
                int64_t back_pos = std::max<int64_t>(0, m_position_100ns.load(std::memory_order_acquire) - 400000);
                m_pending_seek_100ns.store(back_pos, std::memory_order_release);
                m_seek_pending.store(true, std::memory_order_release);
            }

            // Throttle reading if spatial audio ring buffer already has >350ms buffered
            if (!stepping && m_audio && m_audio->IsActive() && m_audio->BufferedFrames() > (m_audio->SampleRate() * 35 / 100))
            {
                Sleep(8);
                continue;
            }

            winrt::com_ptr<IMFSample> sample;
            DWORD stream_index = 0;
            DWORD flags = 0;
            LONGLONG timestamp = 0;
            HRESULT hr = S_OK;

            {
                std::lock_guard<std::mutex> lock(m_reader_mutex);
                if (!m_reader) break;
                DWORD target_stream = stepping && m_selected_video_stream >= 0
                    ? static_cast<DWORD>(m_selected_video_stream)
                    : static_cast<DWORD>(MF_SOURCE_READER_ANY_STREAM);
                hr = m_reader->ReadSample(target_stream, 0, &stream_index, &flags, &timestamp, sample.put());
            }

            if (FAILED(hr))
            {
                EmitFailed(hr, L"Media Foundation ReadSample failed.");
                m_playing.store(false, std::memory_order_release);
                SetState(SBMF_STATE_PAUSED);
                continue;
            }

            if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
            {
                if (static_cast<int32_t>(stream_index) == m_selected_audio_stream) audio_eos = true;
                if (static_cast<int32_t>(stream_index) == m_selected_video_stream) video_eos = true;

                if (audio_eos && video_eos)
                {
                    if (m_looping.load(std::memory_order_acquire))
                    {
                        Seek(0);
                        continue;
                    }

                    m_playing.store(false, std::memory_order_release);
                    if (m_audio) m_audio->Stop();
                    SetState(SBMF_STATE_PAUSED);
                    if (m_callbacks.on_media_ended)
                    {
                        m_callbacks.on_media_ended(m_callbacks.user_data);
                    }
                    continue;
                }
            }

            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)
            {
                std::lock_guard<std::mutex> lock(m_reader_mutex);
                if (m_reader && static_cast<int32_t>(stream_index) == m_selected_video_stream)
                {
                    winrt::com_ptr<IMFMediaType> current_video;
                    if (SUCCEEDED(m_reader->GetCurrentMediaType(stream_index, current_video.put())) && current_video)
                    {
                        UINT32 w = 0, h = 0;
                        if (SUCCEEDED(MFGetAttributeSize(current_video.get(), MF_MT_FRAME_SIZE, &w, &h)))
                        {
                            m_video_width.store(w, std::memory_order_release);
                            m_video_height.store(h, std::memory_order_release);
                            if (m_callbacks.on_video_size_changed)
                            {
                                m_callbacks.on_video_size_changed(m_callbacks.user_data, w, h);
                            }
                        }
                    }
                }
            }

            if (!sample)
            {
                continue;
            }

            if (static_cast<int32_t>(stream_index) == m_selected_audio_stream && m_audio && m_audio->IsActive())
            {
                winrt::com_ptr<IMFMediaBuffer> buf;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(buf.put())) && buf)
                {
                    BYTE* data = nullptr;
                    DWORD current_len = 0;
                    if (SUCCEEDED(buf->Lock(&data, nullptr, &current_len)) && data && current_len >= sizeof(float))
                    {
                        uint32_t ch = m_audio_channels > 0 ? m_audio_channels : 2;
                        uint32_t frames = current_len / (ch * sizeof(float));
                        m_audio->PushSamples(
                            reinterpret_cast<const float*>(data),
                            frames,
                            ch,
                            m_audio_sample_rate,
                            timestamp);
                        buf->Unlock();
                    }
                }

                if (!m_has_video)
                {
                    UpdatePositionIfNeeded(m_audio->HasAudioClock() ? m_audio->RenderedClock100ns() : timestamp);
                }
            }
            else if (static_cast<int32_t>(stream_index) == m_selected_video_stream)
            {
                if (!stepping)
                {
                    // Pace video presentation against ISpatialAudioClient clock (or QPC clock if no audio)
                    while (!m_stop_thread.load(std::memory_order_acquire) &&
                           m_playing.load(std::memory_order_acquire) &&
                           !m_seek_pending.load(std::memory_order_acquire))
                    {
                        int64_t ref_clock = 0;
                        if (m_has_audio && m_audio && m_audio->IsActive() && m_audio->HasAudioClock())
                        {
                            ref_clock = m_audio->RenderedClock100ns();
                        }
                        else
                        {
                            if (!m_wall_clock_valid)
                            {
                                m_wall_clock_anchor = std::chrono::steady_clock::now();
                                m_media_clock_anchor_100ns = timestamp;
                                m_wall_clock_valid = true;
                            }
                            auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - m_wall_clock_anchor).count();
                            ref_clock = m_media_clock_anchor_100ns + static_cast<int64_t>(elapsed_ns / 100.0 * m_rate.load(std::memory_order_acquire));
                        }

                        int64_t ahead_100ns = timestamp - ref_clock;
                        if (ahead_100ns <= 100000) // <= 10 ms ahead
                        {
                            break;
                        }
                        if (ahead_100ns > 5000000) // > 500 ms ahead (discontinuity/seek)
                        {
                            Sleep(10);
                        }
                        else
                        {
                            DWORD wait_ms = static_cast<DWORD>(std::min<int64_t>(ahead_100ns / 10000, 30));
                            Sleep(std::max<DWORD>(wait_ms, 1));
                        }
                    }
                }

                PresentVideoSample(sample.get(), timestamp);
                UpdatePositionIfNeeded(timestamp, stepping);
            }
        }
    }

    HRESULT MfPlayer::EnsureVideoProcessorLocked(uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h)
    {
        if (!m_video_device || !m_video_context)
        {
            return E_NOINTERFACE;
        }

        if (m_vp && m_vp_enum &&
            m_vp_in_w == in_w && m_vp_in_h == in_h &&
            m_vp_out_w == out_w && m_vp_out_h == out_h)
        {
            return S_OK;
        }

        m_vp = nullptr;
        m_vp_enum = nullptr;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate.Numerator = 60;
        desc.InputFrameRate.Denominator = 1;
        desc.InputWidth = in_w;
        desc.InputHeight = in_h;
        desc.OutputFrameRate.Numerator = 60;
        desc.OutputFrameRate.Denominator = 1;
        desc.OutputWidth = out_w;
        desc.OutputHeight = out_h;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = m_video_device->CreateVideoProcessorEnumerator(&desc, m_vp_enum.put());
        if (FAILED(hr)) return hr;

        hr = m_video_device->CreateVideoProcessor(m_vp_enum.get(), 0, m_vp.put());
        if (FAILED(hr)) return hr;

        m_vp_in_w = in_w;
        m_vp_in_h = in_h;
        m_vp_out_w = out_w;
        m_vp_out_h = out_h;

        m_video_context->VideoProcessorSetStreamFrameFormat(m_vp.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        m_video_context->VideoProcessorSetStreamAutoProcessingMode(m_vp.get(), 0, FALSE);
        ApplyTransformLocked(m_video_transform);
        return S_OK;
    }

    void MfPlayer::ComputeDestRect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, RECT* out_rect) const
    {
        if (!out_rect) return;
        if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0)
        {
            *out_rect = { 0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h) };
            return;
        }

        double eff_w = static_cast<double>(src_w) * m_crop_w;
        double eff_h = static_cast<double>(src_h) * m_crop_h;
        if (m_video_transform >= 4 && m_video_transform <= 7)
        {
            std::swap(eff_w, eff_h);
        }

        double scale = std::min(static_cast<double>(dst_w) / eff_w, static_cast<double>(dst_h) / eff_h);
        LONG fit_w = static_cast<LONG>(std::round(eff_w * scale));
        LONG fit_h = static_cast<LONG>(std::round(eff_h * scale));
        LONG left = (static_cast<LONG>(dst_w) - fit_w) / 2;
        LONG top = (static_cast<LONG>(dst_h) - fit_h) / 2;
        *out_rect = { left, top, left + fit_w, top + fit_h };
    }

    HRESULT MfPlayer::UploadSoftwareFrameLocked(IMFMediaBuffer* buffer, ID3D11Texture2D** out_texture, UINT* out_index)
    {
        uint32_t w = m_video_width.load(std::memory_order_acquire);
        uint32_t h = m_video_height.load(std::memory_order_acquire);
        if (w == 0 || h == 0 || !m_device || !m_context)
        {
            return E_FAIL;
        }

        DXGI_FORMAT tex_fmt = (m_video_subtype == MFVideoFormat_NV12) ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
        D3D11_TEXTURE2D_DESC desc{};
        if (m_sw_video_texture)
        {
            m_sw_video_texture->GetDesc(&desc);
        }
        if (!m_sw_video_texture || desc.Width != w || desc.Height != h || desc.Format != tex_fmt)
        {
            desc = {};
            desc.Width = w;
            desc.Height = h;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = tex_fmt;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, m_sw_video_texture.put());
            if (FAILED(hr)) return hr;
        }

        BYTE* data = nullptr;
        DWORD len = 0;
        HRESULT hr = buffer->Lock(&data, nullptr, &len);
        if (FAILED(hr)) return hr;

        UINT pitch = m_video_stride > 0 ? m_video_stride : (tex_fmt == DXGI_FORMAT_NV12 ? w : w * 4);
        m_context->UpdateSubresource(m_sw_video_texture.get(), 0, nullptr, data, pitch, 0);
        buffer->Unlock();

        m_sw_video_texture.copy_to(out_texture);
        *out_index = 0;
        return S_OK;
    }

    HRESULT MfPlayer::PresentVideoSample(IMFSample* sample, int64_t)
    {
        std::lock_guard<std::mutex> d3d_lock(m_d3d_mutex);
        if (!sample || !m_swapchain || !m_device)
        {
            return S_FALSE;
        }

        winrt::com_ptr<IMFMediaBuffer> buffer;
        HRESULT hr = sample->GetBufferByIndex(0, buffer.put());
        if (FAILED(hr) || !buffer)
        {
            return hr;
        }

        winrt::com_ptr<ID3D11Texture2D> src_texture;
        UINT src_index = 0;
        winrt::com_ptr<IMFDXGIBuffer> dxgi_buffer;
        if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(dxgi_buffer.put()))) && dxgi_buffer)
        {
            hr = dxgi_buffer->GetResource(IID_PPV_ARGS(src_texture.put()));
            if (SUCCEEDED(hr) && src_texture)
            {
                dxgi_buffer->GetSubresourceIndex(&src_index);
            }
        }

        if (!src_texture)
        {
            hr = UploadSoftwareFrameLocked(buffer.get(), src_texture.put(), &src_index);
            if (FAILED(hr) || !src_texture)
            {
                return hr;
            }
        }

        return RenderTextureToSwapChainLocked(src_texture.get(), src_index);
    }

    HRESULT MfPlayer::RenderTextureToSwapChainLocked(ID3D11Texture2D* src_texture, UINT src_index)
    {
        if (!src_texture || !m_swapchain || !m_device || !m_context)
        {
            return E_FAIL;
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        src_texture->GetDesc(&src_desc);

        winrt::com_ptr<ID3D11Texture2D> back_buffer;
        HRESULT hr = m_swapchain->GetBuffer(0, IID_PPV_ARGS(back_buffer.put()));
        if (FAILED(hr) || !back_buffer)
        {
            return hr;
        }

        D3D11_TEXTURE2D_DESC dst_desc{};
        back_buffer->GetDesc(&dst_desc);

        hr = EnsureVideoProcessorLocked(src_desc.Width, src_desc.Height, dst_desc.Width, dst_desc.Height);
        if (FAILED(hr))
        {
            return hr;
        }

        RECT src_rect{};
        src_rect.left = static_cast<LONG>(std::round(m_crop_x * src_desc.Width));
        src_rect.top = static_cast<LONG>(std::round(m_crop_y * src_desc.Height));
        src_rect.right = static_cast<LONG>(std::round((m_crop_x + m_crop_w) * src_desc.Width));
        src_rect.bottom = static_cast<LONG>(std::round((m_crop_y + m_crop_h) * src_desc.Height));
        if (src_rect.right <= src_rect.left) src_rect = { 0, 0, static_cast<LONG>(src_desc.Width), static_cast<LONG>(src_desc.Height) };

        RECT dst_rect{};
        ComputeDestRect(src_desc.Width, src_desc.Height, dst_desc.Width, dst_desc.Height, &dst_rect);

        m_video_context->VideoProcessorSetStreamSourceRect(m_vp.get(), 0, TRUE, &src_rect);
        m_video_context->VideoProcessorSetStreamDestRect(m_vp.get(), 0, TRUE, &dst_rect);

        D3D11_VIDEO_COLOR bg{};
        bg.RGBA = { 0.0f, 0.0f, 0.0f, 1.0f };
        m_video_context->VideoProcessorSetOutputBackgroundColor(m_vp.get(), FALSE, &bg);

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_desc{};
        in_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        in_desc.Texture2D.MipSlice = 0;
        in_desc.Texture2D.ArraySlice = src_index;

        winrt::com_ptr<ID3D11VideoProcessorInputView> input_view;
        hr = m_video_device->CreateVideoProcessorInputView(src_texture, m_vp_enum.get(), &in_desc, input_view.put());
        if (FAILED(hr)) return hr;

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_desc{};
        out_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        out_desc.Texture2DArray.FirstArraySlice = 0;
        out_desc.Texture2DArray.ArraySize = 1;
        out_desc.Texture2DArray.MipSlice = 0;

        winrt::com_ptr<ID3D11VideoProcessorOutputView> output_view;
        hr = m_video_device->CreateVideoProcessorOutputView(back_buffer.get(), m_vp_enum.get(), &out_desc, output_view.put());
        if (FAILED(hr)) return hr;

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input_view.get();

        hr = m_video_context->VideoProcessorBlt(m_vp.get(), output_view.get(), 0, 1, &stream);
        if (FAILED(hr)) return hr;

        // Keep last rendered BGRA frame for resize redraw and snapshots
        D3D11_TEXTURE2D_DESC snap_desc = dst_desc;
        snap_desc.Usage = D3D11_USAGE_DEFAULT;
        snap_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (!m_last_frame_bgra)
        {
            m_device->CreateTexture2D(&snap_desc, nullptr, m_last_frame_bgra.put());
        }
        else
        {
            D3D11_TEXTURE2D_DESC cur_desc{};
            m_last_frame_bgra->GetDesc(&cur_desc);
            if (cur_desc.Width != snap_desc.Width || cur_desc.Height != snap_desc.Height)
            {
                m_last_frame_bgra = nullptr;
                m_device->CreateTexture2D(&snap_desc, nullptr, m_last_frame_bgra.put());
            }
        }
        if (m_last_frame_bgra)
        {
            m_context->CopyResource(m_last_frame_bgra.get(), back_buffer.get());
        }

        return m_swapchain->Present(1, 0);
    }

    HRESULT MfPlayer::TakeSnapshot(const wchar_t* file_path, uint32_t width, uint32_t height)
    {
        if (!file_path || file_path[0] == L'\0') return E_INVALIDARG;

        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        if (!m_last_frame_bgra || !m_device || !m_context)
        {
            return E_FAIL;
        }

        D3D11_TEXTURE2D_DESC desc{};
        m_last_frame_bgra->GetDesc(&desc);
        D3D11_TEXTURE2D_DESC staging_desc = desc;
        staging_desc.Usage = D3D11_USAGE_STAGING;
        staging_desc.BindFlags = 0;
        staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging_desc.MiscFlags = 0;

        winrt::com_ptr<ID3D11Texture2D> staging;
        HRESULT hr = m_device->CreateTexture2D(&staging_desc, nullptr, staging.put());
        if (FAILED(hr)) return hr;

        m_context->CopyResource(staging.get(), m_last_frame_bgra.get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = m_context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) return hr;

        winrt::com_ptr<IWICImagingFactory> wic_factory;
        hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic_factory.put()));
        if (SUCCEEDED(hr) && wic_factory)
        {
            winrt::com_ptr<IWICStream> stream;
            hr = wic_factory->CreateStream(stream.put());
            if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(file_path, GENERIC_WRITE);

            winrt::com_ptr<IWICBitmapEncoder> encoder;
            if (SUCCEEDED(hr)) hr = wic_factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put());
            if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);

            winrt::com_ptr<IWICBitmapFrameEncode> frame;
            if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.put(), nullptr);
            if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);

            UINT target_w = width > 0 ? width : desc.Width;
            UINT target_h = height > 0 ? height : desc.Height;
            if (SUCCEEDED(hr)) hr = frame->SetSize(target_w, target_h);

            WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
            if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);

            winrt::com_ptr<IWICBitmap> bitmap;
            if (SUCCEEDED(hr))
            {
                hr = wic_factory->CreateBitmapFromMemory(
                    desc.Width,
                    desc.Height,
                    GUID_WICPixelFormat32bppBGRA,
                    mapped.RowPitch,
                    mapped.RowPitch * desc.Height,
                    static_cast<BYTE*>(mapped.pData),
                    bitmap.put());
            }

            if (SUCCEEDED(hr) && (target_w != desc.Width || target_h != desc.Height))
            {
                winrt::com_ptr<IWICBitmapScaler> scaler;
                hr = wic_factory->CreateBitmapScaler(scaler.put());
                if (SUCCEEDED(hr))
                {
                    hr = scaler->Initialize(bitmap.get(), target_w, target_h, WICBitmapInterpolationModeFant);
                    if (SUCCEEDED(hr)) hr = frame->WriteSource(scaler.get(), nullptr);
                }
            }
            else if (SUCCEEDED(hr))
            {
                hr = frame->WriteSource(bitmap.get(), nullptr);
            }

            if (SUCCEEDED(hr)) hr = frame->Commit();
            if (SUCCEEDED(hr)) hr = encoder->Commit();
        }

        m_context->Unmap(staging.get(), 0);
        return hr;
    }

    void MfPlayer::ExtractPropertyStoreMetadata(IMFSourceReader* reader, sbmf_media_info* info)
    {
        if (!reader || !info) return;

        winrt::com_ptr<IPropertyStore> store;
        if (FAILED(reader->GetServiceForStream(
                static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                MF_PROPERTY_HANDLER_SERVICE,
                IID_PPV_ARGS(store.put()))) || !store)
        {
            return;
        }

        CopyWide(info->title, std::size(info->title), ReadPropertyString(store.get(), PKEY_Title).c_str());
        CopyWide(info->artist, std::size(info->artist), ReadPropertyString(store.get(), PKEY_Music_Artist).c_str());
        CopyWide(info->album, std::size(info->album), ReadPropertyString(store.get(), PKEY_Music_AlbumTitle).c_str());
        CopyWide(info->album_artist, std::size(info->album_artist), ReadPropertyString(store.get(), PKEY_Music_AlbumArtist).c_str());
        CopyWide(info->genre, std::size(info->genre), ReadPropertyString(store.get(), PKEY_Music_Genre).c_str());
        CopyWide(info->description, std::size(info->description), ReadPropertyString(store.get(), PKEY_Comment).c_str());
        info->track_number = ReadPropertyUInt32(store.get(), PKEY_Music_TrackNumber);
        info->year = ReadPropertyUInt32(store.get(), PKEY_Media_Year);
    }

    HRESULT MfPlayer::ProbeSource(const wchar_t* url, void* stream_ptr, sbmf_media_info* out_info)
    {
        if (!out_info || (!url && !stream_ptr))
        {
            return E_INVALIDARG;
        }

        std::memset(out_info, 0, sizeof(*out_info));
        AcquireMediaFoundation();

        winrt::com_ptr<IMFSourceReader> reader;
        HRESULT hr = E_FAIL;
        if (stream_ptr)
        {
            winrt::com_ptr<IMFByteStream> byte_stream;
            hr = MFCreateMFByteStreamOnStreamEx(reinterpret_cast<IUnknown*>(stream_ptr), byte_stream.put());
            if (SUCCEEDED(hr) && byte_stream)
            {
                hr = MFCreateSourceReaderFromByteStream(byte_stream.get(), nullptr, reader.put());
            }
        }
        else
        {
            hr = MFCreateSourceReaderFromURL(url, nullptr, reader.put());
        }

        if (SUCCEEDED(hr) && reader)
        {
            ScopedPropVariant pv_dur;
            if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv_dur.var)) &&
                pv_dur.var.vt == VT_UI8)
            {
                out_info->duration_100ns = static_cast<int64_t>(pv_dur.var.uhVal.QuadPart);
            }

            uint32_t track_count = 0;
            for (DWORD idx = 0; ; ++idx)
            {
                winrt::com_ptr<IMFMediaType> mt;
                HRESULT mhr = reader->GetNativeMediaType(idx, 0, mt.put());
                if (mhr == MF_E_INVALIDSTREAMNUMBER) break;
                if (FAILED(mhr) || !mt) continue;

                GUID major = GUID_NULL;
                if (FAILED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major))) continue;

                if (major == MFMediaType_Video)
                {
                    out_info->has_video = 1;
                    track_count++;
                    if (out_info->video_width == 0)
                    {
                        UINT32 w = 0, h = 0;
                        MFGetAttributeSize(mt.get(), MF_MT_FRAME_SIZE, &w, &h);
                        out_info->video_width = w;
                        out_info->video_height = h;
                    }
                    if (out_info->video_bitrate == 0)
                    {
                        UINT32 br = 0;
                        mt->GetUINT32(MF_MT_AVG_BITRATE, &br);
                        out_info->video_bitrate = br;
                    }
                }
                else if (major == MFMediaType_Audio)
                {
                    out_info->has_audio = 1;
                    track_count++;
                    if (out_info->audio_bitrate == 0)
                    {
                        UINT32 br = 0;
                        mt->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &br);
                        out_info->audio_bitrate = br * 8;
                    }
                }
                else if (major == MFMediaType_Subtitle)
                {
                    track_count++;
                }
            }
            out_info->track_count = track_count;
            ExtractPropertyStoreMetadata(reader.get(), out_info);
        }

        ReleaseMediaFoundation();
        return hr;
    }
}
