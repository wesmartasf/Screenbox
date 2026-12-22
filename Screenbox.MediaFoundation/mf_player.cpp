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

    class MfPlayer::MediaEngineNotify
        : public winrt::implements<MediaEngineNotify, IMFMediaEngineNotify>
    {
    public:
        explicit MediaEngineNotify(MfPlayer* owner) noexcept : m_owner(owner) {}

        void Detach() noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_owner = nullptr;
        }

        STDMETHODIMP EventNotify(DWORD meEvent, DWORD_PTR param1, DWORD param2) noexcept override
        {
            if (meEvent == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE)
            {
                SetEvent(reinterpret_cast<HANDLE>(param1));
                return S_OK;
            }

            try
            {
                MfPlayer* owner = nullptr;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    owner = m_owner;
                }
                if (owner)
                {
                    owner->OnMediaEngineEvent(meEvent, param1, param2);
                }
            }
            catch (...)
            {
                // Never allow a C++ exception to escape a noexcept COM callback (triggers FAST_FAIL_FATAL_APP_EXIT).
            }
            return S_OK;
        }

    private:
        std::mutex m_mutex;
        MfPlayer* m_owner{};
    };

    MfPlayer::MfPlayer(const sbmf_callbacks& callbacks)
        : m_callbacks(callbacks)
    {
        AcquireMediaFoundation();
        m_spatial_probe = winrt::make_self<SpatialAudioClientProbe>();
        ProbeSpatialCapabilities();
    }

    MfPlayer::~MfPlayer()
    {
        StopRenderThread();
        ShutdownMediaEngine();
        m_spatial_probe = nullptr;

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
            m_frame_texture = nullptr;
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
        if (force || std::llabs(pos_100ns - last) >= 1000000)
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
        return m_spatial_audio_active.load(std::memory_order_acquire);
    }

    void MfPlayer::ProbeSpatialCapabilities()
    {
        if (!m_spatial_probe)
        {
            m_spatial_audio_active.store(false, std::memory_order_release);
            m_max_dynamic_objects.store(0, std::memory_order_release);
            return;
        }

        SpatialAudioClientProbe::Capabilities caps{};
        HRESULT hr = m_spatial_probe->QueryCapabilities(
            m_audio_device_id.empty() ? nullptr : m_audio_device_id.c_str(),
            caps);
        if (SUCCEEDED(hr) && caps.active)
        {
            m_spatial_audio_active.store(true, std::memory_order_release);
            m_max_dynamic_objects.store(caps.max_dynamic_objects, std::memory_order_release);
        }
        else
        {
            m_spatial_audio_active.store(false, std::memory_order_release);
            m_max_dynamic_objects.store(0, std::memory_order_release);
        }
    }

    HRESULT MfPlayer::EnsureD3DDevice()
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        if (m_device && m_context && m_dxgi_manager) return S_OK;

        const D3D_FEATURE_LEVEL feature_levels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        const D3D_DRIVER_TYPE drivers[] = { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP };

        HRESULT hr = E_FAIL;
        for (D3D_DRIVER_TYPE driver : drivers)
        {
            m_device = nullptr;
            m_context = nullptr;
            hr = D3D11CreateDevice(
                nullptr, driver, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                feature_levels, static_cast<UINT>(std::size(feature_levels)),
                D3D11_SDK_VERSION, m_device.put(), nullptr, m_context.put());
            if (SUCCEEDED(hr) && m_device && m_context) break;
        }
        if (FAILED(hr)) return hr;

        winrt::com_ptr<ID3D10Multithread> multithread;
        if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(multithread.put()))) && multithread)
        {
            multithread->SetMultithreadProtected(TRUE);
        }

        hr = MFCreateDXGIDeviceManager(&m_reset_token, m_dxgi_manager.put());
        if (FAILED(hr)) return hr;

        hr = m_dxgi_manager->ResetDevice(m_device.get(), m_reset_token);
        if (FAILED(hr)) return hr;

        if (SUCCEEDED(m_dxgi_manager->OpenDeviceHandle(&m_device_handle)) && m_device_handle)
        {
            m_dxgi_manager->GetVideoService(m_device_handle, __uuidof(ID3D11VideoDevice), m_video_device.put_void());
        }
        if (!m_video_device) m_device->QueryInterface(IID_PPV_ARGS(m_video_device.put()));

        m_context->QueryInterface(IID_PPV_ARGS(m_video_context.put()));
        if (m_video_context) m_video_context->QueryInterface(IID_PPV_ARGS(m_video_context1.put()));

        return S_OK;
    }

    HRESULT MfPlayer::EnsureMediaEngine()
    {
        HRESULT hr = EnsureD3DDevice();
        if (FAILED(hr)) return hr;

        winrt::com_ptr<IMFMediaEngine> engine;
        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        winrt::com_ptr<IMFDXGIDeviceManager> dxgi_mgr;
        winrt::com_ptr<MediaEngineNotify> notify;

        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            if (m_media_engine && m_engine_ex) return S_OK;
        }

        {
            std::lock_guard<std::mutex> d3d_lock(m_d3d_mutex);
            dxgi_mgr = m_dxgi_manager;
        }

        winrt::com_ptr<IMFAttributes> attributes;
        hr = MFCreateAttributes(attributes.put(), 5);
        if (FAILED(hr)) return hr;

        if (dxgi_mgr) attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, dxgi_mgr.get());

        notify = winrt::make_self<MediaEngineNotify>(this);
        attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.get());
        attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
        attributes->SetUINT32(MF_MEDIA_ENGINE_AUDIO_CATEGORY, static_cast<UINT32>(AudioCategory_Media));
        attributes->SetUINT32(MF_MEDIA_ENGINE_AUDIO_ENDPOINT_ROLE, static_cast<UINT32>(eMultimedia));

        winrt::com_ptr<IMFMediaEngineClassFactory> factory;
        hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_ALL, IID_PPV_ARGS(factory.put()));
        if (FAILED(hr) || !factory)
        {
            notify->Detach();
            return FAILED(hr) ? hr : E_FAIL;
        }

        hr = factory->CreateInstance(0, attributes.get(), engine.put());
        if (FAILED(hr) || !engine)
        {
            notify->Detach();
            return FAILED(hr) ? hr : E_FAIL;
        }

        hr = engine->QueryInterface(IID_PPV_ARGS(engine_ex.put()));
        if (FAILED(hr) || !engine_ex)
        {
            notify->Detach();
            engine->Shutdown();
            return FAILED(hr) ? hr : E_NOINTERFACE;
        }

        engine_ex->SetAudioStreamCategory(static_cast<UINT32>(AudioCategory_Media));
        engine_ex->SetAudioEndpointRole(static_cast<UINT32>(eMultimedia));
        engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
        engine->SetVolume(std::clamp(m_volume.load(std::memory_order_acquire), 0.0, 1.0));
        engine->SetMuted(m_muted.load(std::memory_order_acquire) ? TRUE : FALSE);
        engine->SetDefaultPlaybackRate(std::clamp(m_rate.load(std::memory_order_acquire), 0.25, 4.0));
        engine->SetPlaybackRate(std::clamp(m_rate.load(std::memory_order_acquire), 0.25, 4.0));
        engine->SetLoop(m_looping.load(std::memory_order_acquire) ? TRUE : FALSE);

        bool won_race = false;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            if (!m_media_engine)
            {
                m_media_engine = engine;
                m_engine_ex = engine_ex;
                m_notify = notify;
                won_race = true;
            }
        }
        if (!won_race)
        {
            notify->Detach();
            engine->Shutdown();
        }
        return S_OK;
    }

    void MfPlayer::ShutdownMediaEngine()
    {
        winrt::com_ptr<IMFMediaEngine> engine;
        winrt::com_ptr<MediaEngineNotify> notify;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = std::move(m_media_engine);
            m_engine_ex = nullptr;
            notify = std::move(m_notify);
        }

        if (notify) notify->Detach();
        if (engine) engine->Shutdown();
    }

    HRESULT MfPlayer::AttachSwapChainPanel(void* panel_ptr, uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        HRESULT hr = EnsureD3DDevice();
        if (FAILED(hr)) return hr;

        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        m_panel_native = nullptr;
        if (!panel_ptr) return E_INVALIDARG;

        auto* unknown = reinterpret_cast<IUnknown*>(panel_ptr);
        hr = unknown->QueryInterface(__uuidof(ISwapChainPanelNative), m_panel_native.put_void());
        if (FAILED(hr) || !m_panel_native) return FAILED(hr) ? hr : E_NOINTERFACE;

        return CreateOrUpdateSwapChainLocked(
            std::max<uint32_t>(width, 1), std::max<uint32_t>(height, 1),
            scale_x > 0.0f ? scale_x : 1.0f, scale_y > 0.0f ? scale_y : 1.0f);
    }

    HRESULT MfPlayer::CreateOrUpdateSwapChainLocked(uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        width = std::clamp<uint32_t>(width, 1, 16384);
        height = std::clamp<uint32_t>(height, 1, 16384);
        m_surface_width = width;
        m_surface_height = height;
        m_scale_x = scale_x > 0.0f ? scale_x : 1.0f;
        m_scale_y = scale_y > 0.0f ? scale_y : 1.0f;

        if (!m_device) return E_FAIL;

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

            hr = factory->CreateSwapChainForComposition(m_device.get(), &desc, nullptr, m_swapchain.put());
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
        m_wake_cv.notify_all();
        return S_OK;
    }

    void MfPlayer::ResizeSurface(uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        if (width == 0 || height == 0 || !m_device || !m_swapchain) return;
        CreateOrUpdateSwapChainLocked(width, height, scale_x, scale_y);
    }

    void MfPlayer::SetVideoTransform(uint32_t transform)
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        m_video_transform = transform;
        ApplyTransformLocked(transform);
        m_surface_dirty.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
    }

    void MfPlayer::SetSourceRect(double x, double y, double width, double height)
    {
        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        m_crop_x = std::clamp(x, 0.0, 1.0);
        m_crop_y = std::clamp(y, 0.0, 1.0);
        m_crop_w = std::clamp(width, 0.0, 1.0 - m_crop_x);
        m_crop_h = std::clamp(height, 0.0, 1.0 - m_crop_y);
        m_surface_dirty.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
    }

    void MfPlayer::ApplyTransformLocked(uint32_t transform)
    {
        if (!m_vp || !m_video_context) return;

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
        if (!url || url[0] == L'\0') return E_INVALIDARG;

        HRESULT hr = EnsureMediaEngine();
        if (FAILED(hr))
        {
            EmitFailed(hr, L"Failed to initialize Windows Media Foundation Media Engine.");
            return hr;
        }

        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (!engine) return E_FAIL;

        ProbeSpatialCapabilities();
        SetState(SBMF_STATE_OPENING);
        m_auto_play.store(true, std::memory_order_release);
        m_position_100ns.store(0, std::memory_order_release);
        m_duration_100ns.store(0, std::memory_order_release);
        m_last_reported_pos_100ns.store(-10000000, std::memory_order_release);

        BSTR bstr_url = SysAllocString(url);
        if (!bstr_url) return E_OUTOFMEMORY;

        // IMPORTANT: never hold m_engine_mutex when calling into IMFMediaEngine (synchronous EventNotify callbacks!).
        hr = engine->SetSource(bstr_url);
        SysFreeString(bstr_url);

        if (FAILED(hr))
        {
            EmitFailed(hr, L"Media Foundation Media Engine failed to open URL.");
            SetState(SBMF_STATE_NONE);
            return hr;
        }

        m_has_source.store(true, std::memory_order_release);
        StartRenderThread();
        return S_OK;
    }

    HRESULT MfPlayer::OpenStream(void* random_access_stream_ptr)
    {
        if (!random_access_stream_ptr) return E_INVALIDARG;

        HRESULT hr = EnsureMediaEngine();
        if (FAILED(hr))
        {
            EmitFailed(hr, L"Failed to initialize Windows Media Foundation Media Engine.");
            return hr;
        }

        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine_ex = m_engine_ex;
        }
        if (!engine_ex) return E_FAIL;

        winrt::com_ptr<IMFByteStream> byte_stream;
        hr = MFCreateMFByteStreamOnStreamEx(reinterpret_cast<IUnknown*>(random_access_stream_ptr), byte_stream.put());
        if (FAILED(hr) || !byte_stream)
        {
            EmitFailed(hr, L"Failed to wrap IRandomAccessStream for Media Foundation.");
            return FAILED(hr) ? hr : E_FAIL;
        }

        ProbeSpatialCapabilities();
        SetState(SBMF_STATE_OPENING);
        m_auto_play.store(true, std::memory_order_release);
        m_position_100ns.store(0, std::memory_order_release);
        m_duration_100ns.store(0, std::memory_order_release);
        m_last_reported_pos_100ns.store(-10000000, std::memory_order_release);

        BSTR bstr_name = SysAllocString(L"stream://media");
        if (!bstr_name) return E_OUTOFMEMORY;

        // IMPORTANT: never hold m_engine_mutex when calling into IMFMediaEngineEx (synchronous EventNotify callbacks!).
        hr = engine_ex->SetSourceFromByteStream(byte_stream.get(), bstr_name);
        SysFreeString(bstr_name);

        if (FAILED(hr))
        {
            EmitFailed(hr, L"Media Foundation Media Engine failed to open stream.");
            SetState(SBMF_STATE_NONE);
            return hr;
        }

        m_has_source.store(true, std::memory_order_release);
        StartRenderThread();
        return S_OK;
    }

    void MfPlayer::Close()
    {
        m_auto_play.store(false, std::memory_order_release);
        m_has_source.store(false, std::memory_order_release);
        m_playing.store(false, std::memory_order_release);
        StopRenderThread();

        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }

        // IMPORTANT: call Pause/SetSource outside m_engine_mutex to avoid recursive deadlock on synchronous EventNotify.
        if (engine)
        {
            engine->Pause();
            engine->SetSource(nullptr);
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
        m_auto_play.store(true, std::memory_order_release);
        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (!engine) return E_FAIL;

        HRESULT hr = engine->Play();
        if (SUCCEEDED(hr))
        {
            m_playing.store(true, std::memory_order_release);
            m_wake_cv.notify_all();
        }
        return hr;
    }

    HRESULT MfPlayer::Pause()
    {
        m_auto_play.store(false, std::memory_order_release);
        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (!engine) return E_FAIL;

        HRESULT hr = engine->Pause();
        m_playing.store(false, std::memory_order_release);
        m_wake_cv.notify_all();
        return hr;
    }

    HRESULT MfPlayer::Seek(int64_t position_100ns)
    {
        if (position_100ns < 0) position_100ns = 0;
        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (!engine) return E_FAIL;

        double seconds = static_cast<double>(position_100ns) / 10000000.0;
        HRESULT hr = engine->SetCurrentTime(seconds);
        if (SUCCEEDED(hr))
        {
            UpdatePositionIfNeeded(position_100ns, true);
            m_surface_dirty.store(true, std::memory_order_release);
            m_wake_cv.notify_all();
        }
        return hr;
    }

    HRESULT MfPlayer::StepFrame(bool forward)
    {
        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine_ex = m_engine_ex;
        }
        if (!engine_ex) return E_FAIL;

        m_playing.store(false, std::memory_order_release);
        HRESULT hr = engine_ex->FrameStep(forward ? TRUE : FALSE);
        m_surface_dirty.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
        return hr;
    }

    void MfPlayer::SetVolume(double volume)
    {
        double clamped = std::clamp(volume, 0.0, 1.0);
        m_volume.store(clamped, std::memory_order_release);
        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (engine) engine->SetVolume(clamped);
    }

    void MfPlayer::SetMuted(bool muted)
    {
        m_muted.store(muted, std::memory_order_release);
        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (engine) engine->SetMuted(muted ? TRUE : FALSE);
    }

    void MfPlayer::SetRate(double rate)
    {
        double clamped = std::clamp(rate, 0.25, 4.0);
        m_rate.store(clamped, std::memory_order_release);
        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (engine)
        {
            engine->SetDefaultPlaybackRate(clamped);
            engine->SetPlaybackRate(clamped);
        }
    }

    void MfPlayer::SetLooping(bool looping)
    {
        m_looping.store(looping, std::memory_order_release);
        winrt::com_ptr<IMFMediaEngine> engine;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
        }
        if (engine) engine->SetLoop(looping ? TRUE : FALSE);
    }

    void MfPlayer::SetAudioDelayMs(double delay_ms)
    {
        m_audio_delay_ms.store(delay_ms, std::memory_order_release);
    }

    HRESULT MfPlayer::SetAudioDevice(const wchar_t* device_id)
    {
        m_audio_device_id = device_id ? device_id : L"";
        ProbeSpatialCapabilities();
        return S_OK;
    }

    HRESULT MfPlayer::SelectStream(int32_t kind, int32_t stream_index)
    {
        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine_ex = m_engine_ex;
        }
        if (!engine_ex) return E_FAIL;

        std::vector<int32_t> indices;
        {
            std::lock_guard<std::mutex> tlock(m_tracks_mutex);
            for (const auto& entry : m_tracks)
            {
                if (entry.info.kind == kind)
                {
                    indices.push_back(entry.info.stream_index);
                }
            }
        }

        for (int32_t idx : indices)
        {
            BOOL selected = (idx == stream_index) ? TRUE : FALSE;
            engine_ex->SetStreamSelection(static_cast<DWORD>(idx), selected);
        }
        return engine_ex->ApplyStreamSelections();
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
        if (index < 0 || static_cast<size_t>(index) >= m_tracks.size()) return false;
        *out_info = m_tracks[static_cast<size_t>(index)].info;
        return true;
    }

    void MfPlayer::RefreshMetadataAndTracks()
    {
        winrt::com_ptr<IMFMediaEngine> engine;
        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
            engine_ex = m_engine_ex;
        }
        if (!engine || !engine_ex) return;

        double dur_sec = engine->GetDuration();
        if (std::isfinite(dur_sec) && dur_sec > 0.0)
        {
            int64_t dur_100ns = static_cast<int64_t>(dur_sec * 10000000.0);
            m_duration_100ns.store(dur_100ns, std::memory_order_release);
            if (m_callbacks.on_duration_changed)
            {
                m_callbacks.on_duration_changed(m_callbacks.user_data, dur_100ns);
            }
        }

        DWORD chars = 0;
        bool can_seek = false;
        bool can_pause = true;
        if (SUCCEEDED(engine_ex->GetResourceCharacteristics(&chars)))
        {
            can_seek = (chars & MFMEDIASOURCE_CAN_SEEK) != 0;
            can_pause = (chars & MFMEDIASOURCE_CAN_PAUSE) != 0;
        }
        m_can_seek.store(can_seek, std::memory_order_release);
        m_can_pause.store(can_pause, std::memory_order_release);
        if (m_callbacks.on_can_seek_changed)
        {
            m_callbacks.on_can_seek_changed(m_callbacks.user_data, can_seek ? 1 : 0);
        }

        DWORD vw = 0, vh = 0;
        if (SUCCEEDED(engine->GetNativeVideoSize(&vw, &vh)))
        {
            m_video_width.store(vw, std::memory_order_release);
            m_video_height.store(vh, std::memory_order_release);
            if (m_callbacks.on_video_size_changed)
            {
                m_callbacks.on_video_size_changed(m_callbacks.user_data, vw, vh);
            }
        }

        std::vector<TrackEntry> tracks;
        DWORD stream_count = 0;
        if (SUCCEEDED(engine_ex->GetNumberOfStreams(&stream_count)))
        {
            for (DWORD i = 0; i < stream_count; ++i)
            {
                TrackEntry entry{};
                entry.info.stream_index = static_cast<int32_t>(i);
                entry.info.kind = SBMF_TRACK_AUDIO;

                ScopedPropVariant pv_lang;
                if (SUCCEEDED(engine_ex->GetStreamAttribute(i, MF_SD_LANGUAGE, &pv_lang.var)) &&
                    pv_lang.var.vt == VT_LPWSTR && pv_lang.var.pwszVal)
                {
                    CopyWide(entry.info.language, std::size(entry.info.language), pv_lang.var.pwszVal);
                }

                ScopedPropVariant pv_name;
                if (SUCCEEDED(engine_ex->GetStreamAttribute(i, MF_SD_STREAM_NAME, &pv_name.var)) &&
                    pv_name.var.vt == VT_LPWSTR && pv_name.var.pwszVal)
                {
                    CopyWide(entry.info.name, std::size(entry.info.name), pv_name.var.pwszVal);
                }

                ScopedPropVariant pv_major;
                if (SUCCEEDED(engine_ex->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &pv_major.var)) &&
                    pv_major.var.vt == VT_CLSID && pv_major.var.puuid)
                {
                    const GUID& major = *pv_major.var.puuid;
                    if (major == MFMediaType_Video) entry.info.kind = SBMF_TRACK_VIDEO;
                    else if (major == MFMediaType_Subtitle) entry.info.kind = SBMF_TRACK_SUBTITLE;
                    else entry.info.kind = SBMF_TRACK_AUDIO;
                }

                tracks.push_back(entry);
            }
        }

        std::lock_guard<std::mutex> tlock(m_tracks_mutex);
        m_tracks = std::move(tracks);
    }

    void MfPlayer::OnMediaEngineEvent(DWORD meEvent, DWORD_PTR, DWORD)
    {
        switch (meEvent)
        {
        case MF_MEDIA_ENGINE_EVENT_LOADSTART:
            SetState(SBMF_STATE_OPENING);
            break;

        case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
            RefreshMetadataAndTracks();
            if (m_callbacks.on_media_opened) m_callbacks.on_media_opened(m_callbacks.user_data);
            break;

        case MF_MEDIA_ENGINE_EVENT_CANPLAY:
            if (m_auto_play.load(std::memory_order_acquire)) Play();
            else if (m_state.load(std::memory_order_acquire) == SBMF_STATE_OPENING) SetState(SBMF_STATE_PAUSED);
            break;

        case MF_MEDIA_ENGINE_EVENT_PLAY:
        case MF_MEDIA_ENGINE_EVENT_PLAYING:
            m_playing.store(true, std::memory_order_release);
            SetState(SBMF_STATE_PLAYING);
            m_wake_cv.notify_all();
            break;

        case MF_MEDIA_ENGINE_EVENT_PAUSE:
            m_playing.store(false, std::memory_order_release);
            SetState(SBMF_STATE_PAUSED);
            break;

        case MF_MEDIA_ENGINE_EVENT_WAITING:
        case MF_MEDIA_ENGINE_EVENT_STALLED:
            SetState(SBMF_STATE_BUFFERING);
            break;

        case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
        {
            winrt::com_ptr<IMFMediaEngine> engine;
            {
                std::lock_guard<std::mutex> lock(m_engine_mutex);
                engine = m_media_engine;
            }
            if (engine)
            {
                double dur_sec = engine->GetDuration();
                if (std::isfinite(dur_sec) && dur_sec > 0.0)
                {
                    int64_t dur_100ns = static_cast<int64_t>(dur_sec * 10000000.0);
                    m_duration_100ns.store(dur_100ns, std::memory_order_release);
                    if (m_callbacks.on_duration_changed)
                    {
                        m_callbacks.on_duration_changed(m_callbacks.user_data, dur_100ns);
                    }
                }
            }
            break;
        }

        case MF_MEDIA_ENGINE_EVENT_FORMATCHANGE:
        {
            winrt::com_ptr<IMFMediaEngine> engine;
            {
                std::lock_guard<std::mutex> lock(m_engine_mutex);
                engine = m_media_engine;
            }
            if (engine)
            {
                DWORD vw = 0, vh = 0;
                if (SUCCEEDED(engine->GetNativeVideoSize(&vw, &vh)))
                {
                    m_video_width.store(vw, std::memory_order_release);
                    m_video_height.store(vh, std::memory_order_release);
                    if (m_callbacks.on_video_size_changed)
                    {
                        m_callbacks.on_video_size_changed(m_callbacks.user_data, vw, vh);
                    }
                }
            }
            break;
        }

        case MF_MEDIA_ENGINE_EVENT_TIMEUPDATE:
        case MF_MEDIA_ENGINE_EVENT_SEEKED:
        {
            winrt::com_ptr<IMFMediaEngine> engine;
            {
                std::lock_guard<std::mutex> lock(m_engine_mutex);
                engine = m_media_engine;
            }
            if (engine)
            {
                double pos_sec = engine->GetCurrentTime();
                if (std::isfinite(pos_sec) && pos_sec >= 0.0)
                {
                    UpdatePositionIfNeeded(
                        static_cast<int64_t>(pos_sec * 10000000.0),
                        meEvent == MF_MEDIA_ENGINE_EVENT_SEEKED);
                }
            }
            if (meEvent == MF_MEDIA_ENGINE_EVENT_SEEKED)
            {
                m_surface_dirty.store(true, std::memory_order_release);
                m_wake_cv.notify_all();
            }
            break;
        }

        case MF_MEDIA_ENGINE_EVENT_ENDED:
            m_playing.store(false, std::memory_order_release);
            SetState(SBMF_STATE_PAUSED);
            if (m_callbacks.on_media_ended) m_callbacks.on_media_ended(m_callbacks.user_data);
            break;

        case MF_MEDIA_ENGINE_EVENT_ERROR:
        {
            HRESULT hr = E_FAIL;
            winrt::com_ptr<IMFMediaEngine> engine;
            {
                std::lock_guard<std::mutex> lock(m_engine_mutex);
                engine = m_media_engine;
            }
            if (engine)
            {
                winrt::com_ptr<IMFMediaError> error;
                if (SUCCEEDED(engine->GetError(error.put())) && error)
                {
                    hr = error->GetExtendedErrorCode();
                }
            }
            m_playing.store(false, std::memory_order_release);
            EmitFailed(hr, L"Windows Media Foundation Media Engine playback error.");
            SetState(SBMF_STATE_NONE);
            break;
        }

        default:
            break;
        }
    }

    void MfPlayer::StartRenderThread()
    {
        if (m_render_thread.joinable()) return;
        m_stop_thread.store(false, std::memory_order_release);
        m_render_thread = std::thread([this]() { RenderLoop(); });
    }

    void MfPlayer::StopRenderThread()
    {
        m_stop_thread.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
        if (m_render_thread.joinable()) m_render_thread.join();
    }

    HRESULT MfPlayer::EnsureFrameTextureLocked(uint32_t width, uint32_t height)
    {
        width = std::clamp<uint32_t>(width, 1, 16384);
        height = std::clamp<uint32_t>(height, 1, 16384);
        if (m_frame_texture && m_frame_w == width && m_frame_h == height) return S_OK;

        m_frame_texture = nullptr;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, m_frame_texture.put());
        if (SUCCEEDED(hr))
        {
            m_frame_w = width;
            m_frame_h = height;
        }
        return hr;
    }

    HRESULT MfPlayer::EnsureVideoProcessorLocked(uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h)
    {
        if (!m_video_device || !m_video_context) return E_NOINTERFACE;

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
        if (m_video_transform >= 4 && m_video_transform <= 7) std::swap(eff_w, eff_h);

        double scale = std::min(static_cast<double>(dst_w) / eff_w, static_cast<double>(dst_h) / eff_h);
        LONG fit_w = static_cast<LONG>(std::round(eff_w * scale));
        LONG fit_h = static_cast<LONG>(std::round(eff_h * scale));
        LONG left = (static_cast<LONG>(dst_w) - fit_w) / 2;
        LONG top = (static_cast<LONG>(dst_h) - fit_h) / 2;
        *out_rect = { left, top, left + fit_w, top + fit_h };
    }

    HRESULT MfPlayer::RenderFrameTextureToSwapChainLocked()
    {
        if (!m_frame_texture || !m_swapchain || !m_device || !m_context) return E_FAIL;

        winrt::com_ptr<ID3D11Texture2D> back_buffer;
        HRESULT hr = m_swapchain->GetBuffer(0, IID_PPV_ARGS(back_buffer.put()));
        if (FAILED(hr) || !back_buffer) return hr;

        D3D11_TEXTURE2D_DESC dst_desc{};
        back_buffer->GetDesc(&dst_desc);

        hr = EnsureVideoProcessorLocked(m_frame_w, m_frame_h, dst_desc.Width, dst_desc.Height);
        if (FAILED(hr))
        {
            m_context->CopyResource(back_buffer.get(), m_frame_texture.get());
            return m_swapchain->Present(1, 0);
        }

        RECT src_rect{ 0, 0, static_cast<LONG>(m_frame_w), static_cast<LONG>(m_frame_h) };
        RECT dst_rect{};
        ComputeDestRect(m_frame_w, m_frame_h, dst_desc.Width, dst_desc.Height, &dst_rect);

        m_video_context->VideoProcessorSetStreamSourceRect(m_vp.get(), 0, TRUE, &src_rect);
        m_video_context->VideoProcessorSetStreamDestRect(m_vp.get(), 0, TRUE, &dst_rect);

        D3D11_VIDEO_COLOR bg{};
        bg.RGBA = { 0.0f, 0.0f, 0.0f, 1.0f };
        m_video_context->VideoProcessorSetOutputBackgroundColor(m_vp.get(), FALSE, &bg);

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_desc{};
        in_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        in_desc.Texture2D.MipSlice = 0;
        in_desc.Texture2D.ArraySlice = 0;

        winrt::com_ptr<ID3D11VideoProcessorInputView> input_view;
        hr = m_video_device->CreateVideoProcessorInputView(m_frame_texture.get(), m_vp_enum.get(), &in_desc, input_view.put());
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
        if (m_last_frame_bgra) m_context->CopyResource(m_last_frame_bgra.get(), back_buffer.get());

        return m_swapchain->Present(1, 0);
    }

    void MfPlayer::RenderLoop()
    {
        MFARGB bg{ 0, 0, 0, 255 };

        while (!m_stop_thread.load(std::memory_order_acquire))
        {
            winrt::com_ptr<IMFMediaEngine> engine;
            {
                std::lock_guard<std::mutex> lock(m_engine_mutex);
                engine = m_media_engine;
            }

            if (!engine || !m_has_source.load(std::memory_order_acquire))
            {
                std::unique_lock<std::mutex> wake_lock(m_wake_mutex);
                m_wake_cv.wait_for(wake_lock, std::chrono::milliseconds(30));
                continue;
            }

            LONGLONG pts = 0;
            bool tick = (engine->OnVideoStreamTick(&pts) == S_OK);
            bool dirty = m_surface_dirty.exchange(false, std::memory_order_acq_rel);

            if ((tick || dirty) && engine->HasVideo())
            {
                std::lock_guard<std::mutex> d3d_lock(m_d3d_mutex);
                if (m_device && m_swapchain)
                {
                    uint32_t vw = m_video_width.load(std::memory_order_acquire);
                    uint32_t vh = m_video_height.load(std::memory_order_acquire);
                    uint32_t target_w = vw > 0 ? vw : m_surface_width;
                    uint32_t target_h = vh > 0 ? vh : m_surface_height;

                    if (SUCCEEDED(EnsureFrameTextureLocked(target_w, target_h)) && m_frame_texture)
                    {
                        MFVideoNormalizedRect src_rect{
                            static_cast<float>(m_crop_x),
                            static_cast<float>(m_crop_y),
                            static_cast<float>(m_crop_x + m_crop_w),
                            static_cast<float>(m_crop_y + m_crop_h)
                        };
                        RECT dst_rect{ 0, 0, static_cast<LONG>(m_frame_w), static_cast<LONG>(m_frame_h) };

                        HRESULT thr = tick
                            ? engine->TransferVideoFrame(m_frame_texture.get(), &src_rect, &dst_rect, &bg)
                            : S_OK;
                        if (thr == S_OK) RenderFrameTextureToSwapChainLocked();
                    }
                }
            }
            else if (dirty)
            {
                std::lock_guard<std::mutex> d3d_lock(m_d3d_mutex);
                if (m_frame_texture && m_swapchain) RenderFrameTextureToSwapChainLocked();
            }

            if (m_playing.load(std::memory_order_acquire))
            {
                double pos_sec = engine->GetCurrentTime();
                if (std::isfinite(pos_sec) && pos_sec >= 0.0)
                {
                    UpdatePositionIfNeeded(static_cast<int64_t>(pos_sec * 10000000.0));
                }
                std::unique_lock<std::mutex> wake_lock(m_wake_mutex);
                m_wake_cv.wait_for(wake_lock, std::chrono::milliseconds(8));
            }
            else
            {
                std::unique_lock<std::mutex> wake_lock(m_wake_mutex);
                m_wake_cv.wait_for(wake_lock, std::chrono::milliseconds(30));
            }
        }
    }

    HRESULT MfPlayer::TakeSnapshot(const wchar_t* file_path, uint32_t width, uint32_t height)
    {
        if (!file_path || file_path[0] == L'\0') return E_INVALIDARG;

        std::lock_guard<std::mutex> lock(m_d3d_mutex);
        if (!m_last_frame_bgra || !m_device || !m_context) return E_FAIL;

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
                    desc.Width, desc.Height, GUID_WICPixelFormat32bppBGRA,
                    mapped.RowPitch, mapped.RowPitch * desc.Height,
                    static_cast<BYTE*>(mapped.pData), bitmap.put());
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
        if (info->video_bitrate == 0 && info->has_video)
        {
            info->video_bitrate = ReadPropertyUInt32(store.get(), PKEY_Video_EncodingBitrate);
        }
    }

    HRESULT MfPlayer::ProbeSource(const wchar_t* url, void* stream_ptr, sbmf_media_info* out_info)
    {
        if (!out_info || (!url && !stream_ptr)) return E_INVALIDARG;

        std::memset(out_info, 0, sizeof(*out_info));
        AcquireMediaFoundation();

        uint64_t file_size_bytes = 0;
        winrt::com_ptr<IMFSourceReader> reader;
        HRESULT hr = E_FAIL;
        if (stream_ptr)
        {
            winrt::com_ptr<IMFByteStream> byte_stream;
            hr = MFCreateMFByteStreamOnStreamEx(reinterpret_cast<IUnknown*>(stream_ptr), byte_stream.put());
            if (SUCCEEDED(hr) && byte_stream)
            {
                QWORD stream_len = 0;
                if (SUCCEEDED(byte_stream->GetLength(&stream_len)))
                {
                    file_size_bytes = static_cast<uint64_t>(stream_len);
                }
                hr = MFCreateSourceReaderFromByteStream(byte_stream.get(), nullptr, reader.put());
            }
        }
        else
        {
            if (url && !wcsstr(url, L"://"))
            {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(url, GetFileExInfoStandard, &fad))
                {
                    ULARGE_INTEGER li{};
                    li.HighPart = fad.nFileSizeHigh;
                    li.LowPart = fad.nFileSizeLow;
                    file_size_bytes = li.QuadPart;
                }
            }
            hr = MFCreateSourceReaderFromURL(url, nullptr, reader.put());
        }

        if (SUCCEEDED(hr) && reader)
        {
            ScopedPropVariant pv_dur;
            if (SUCCEEDED(reader->GetPresentationAttribute(
                    static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                    MF_PD_DURATION,
                    &pv_dur.var)) &&
                pv_dur.var.vt == VT_UI8)
            {
                out_info->duration_100ns = static_cast<int64_t>(pv_dur.var.uhVal.QuadPart);
            }

            if (file_size_bytes == 0)
            {
                ScopedPropVariant pv_size;
                if (SUCCEEDED(reader->GetPresentationAttribute(
                        static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                        MF_PD_TOTAL_FILE_SIZE,
                        &pv_size.var)) &&
                    pv_size.var.vt == VT_UI8)
                {
                    file_size_bytes = static_cast<uint64_t>(pv_size.var.uhVal.QuadPart);
                }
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

            if (out_info->video_bitrate == 0 && out_info->has_video &&
                out_info->duration_100ns > 0 && file_size_bytes > 0)
            {
                const double duration_sec = static_cast<double>(out_info->duration_100ns) / 10000000.0;
                if (duration_sec > 0.0)
                {
                    const double overall_bps = (static_cast<double>(file_size_bytes) * 8.0) / duration_sec;
                    double est_video_bps = overall_bps - static_cast<double>(out_info->audio_bitrate);
                    if (est_video_bps <= 0.0)
                    {
                        est_video_bps = overall_bps;
                    }
                    if (est_video_bps > 0.0 && est_video_bps < static_cast<double>(UINT32_MAX))
                    {
                        out_info->video_bitrate = static_cast<uint32_t>(est_video_bps + 0.5);
                    }
                }
            }
        }

        ReleaseMediaFoundation();
        return hr;
    }
}