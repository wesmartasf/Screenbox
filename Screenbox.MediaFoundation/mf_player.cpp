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
        StopEventThread();
        ClearSwapchainPanel();
        ShutdownMediaEngine();
        m_spatial_probe = nullptr;

        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            m_swapchain_handle.reset();
            m_panel_native2 = nullptr;
            m_dispatcher_queue = nullptr;
            m_dxgi_manager = nullptr;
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
        std::lock_guard<std::mutex> lock(m_spatial_mutex);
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
                D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS,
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

        // Do NOT set MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT so Media Foundation and installed
        // video extensions (HEVC, Dolby Vision, AV1, etc.) control native HDR/DV format,
        // color space, and composition automatically — just like Movies & TV / Media Player.
        winrt::com_ptr<IMFAttributes> attributes;
        hr = MFCreateAttributes(attributes.put(), 6);
        if (FAILED(hr)) return hr;

        if (dxgi_mgr) attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, dxgi_mgr.get());

        notify = winrt::make_self<MediaEngineNotify>(this);
        attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.get());
        attributes->SetGUID(MF_MEDIA_ENGINE_BROWSER_COMPATIBILITY_MODE, MF_MEDIA_ENGINE_BROWSER_COMPATIBILITY_MODE_IE_EDGE);
        attributes->SetUINT32(MF_MEDIA_ENGINE_AUDIO_CATEGORY, static_cast<UINT32>(AudioCategory_Media));
        attributes->SetUINT32(MF_MEDIA_ENGINE_AUDIO_ENDPOINT_ROLE, static_cast<UINT32>(eMultimedia));

        winrt::com_ptr<IMFMediaEngineClassFactory> factory;
        hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put()));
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

        m_windowless_enabled.store(false, std::memory_order_release);
        if (notify) notify->Detach();
        if (engine) engine->Shutdown();
    }

    void MfPlayer::BindSwapchainHandleToPanel(std::shared_ptr<ScopedHandle> handle)
    {
        winrt::com_ptr<ISwapChainPanelNative2> panel;
        winrt::Windows::System::DispatcherQueue dq{ nullptr };
        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            m_swapchain_handle = handle;
            panel = m_panel_native2;
            dq = m_dispatcher_queue;
        }

        if (!panel) return;

        auto apply = [panel, handle]()
        {
            HANDLE raw = (handle && handle->h != INVALID_HANDLE_VALUE) ? handle->h : nullptr;
            panel->SetSwapChainHandle(raw);
        };

        if (dq)
        {
            if (dq.HasThreadAccess())
            {
                apply();
            }
            else
            {
                dq.TryEnqueue(apply);
            }
        }
        else
        {
            apply();
        }
    }

    void MfPlayer::ClearSwapchainPanel()
    {
        BindSwapchainHandleToPanel(nullptr);
    }

    void MfPlayer::UpdateVideoRect()
    {
        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine_ex = m_engine_ex;
        }
        if (!engine_ex || !m_windowless_enabled.load(std::memory_order_acquire)) return;

        uint32_t w = 640;
        uint32_t h = 480;
        MFVideoNormalizedRect src_rect{ 0.0f, 0.0f, 1.0f, 1.0f };
        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            w = std::max<uint32_t>(m_surface_width, 1);
            h = std::max<uint32_t>(m_surface_height, 1);
            src_rect.left = static_cast<float>(m_crop_x);
            src_rect.top = static_cast<float>(m_crop_y);
            src_rect.right = static_cast<float>(m_crop_x + m_crop_w);
            src_rect.bottom = static_cast<float>(m_crop_y + m_crop_h);
        }

        RECT dst_rect{ 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
        MFARGB bg{ 0, 0, 0, 255 };
        engine_ex->UpdateVideoStream(&src_rect, &dst_rect, &bg);
    }

    void MfPlayer::ConfigureWindowlessSwapchain()
    {
        winrt::com_ptr<IMFMediaEngine> engine;
        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine = m_media_engine;
            engine_ex = m_engine_ex;
        }
        if (!engine || !engine_ex) return;
        if (!engine->HasVideo()) return;

        // Put Media Engine into native DComp/windowless swap-chain mode so Media Foundation
        // and installed video extensions own the swap chain, color space, and HDR/DV metadata.
        HRESULT hr = engine_ex->EnableWindowlessSwapchainMode(TRUE);
        if (FAILED(hr))
        {
            EmitLog(2, L"EnableWindowlessSwapchainMode failed.");
            return;
        }
        m_windowless_enabled.store(true, std::memory_order_release);

        bool flip_h = false;
        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            flip_h = (m_video_transform == 1 || m_video_transform == 4 || m_video_transform == 7);
        }
        engine_ex->EnableHorizontalMirrorMode(flip_h ? TRUE : FALSE);

        UpdateVideoRect();

        HANDLE raw_handle = nullptr;
        hr = engine_ex->GetVideoSwapchainHandle(&raw_handle);
        if (SUCCEEDED(hr) && raw_handle && raw_handle != INVALID_HANDLE_VALUE)
        {
            auto wrapped = std::make_shared<ScopedHandle>(raw_handle);
            BindSwapchainHandleToPanel(wrapped);
        }
    }

    HRESULT MfPlayer::AttachSwapChainPanel(void* panel_ptr, uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        HRESULT hr = EnsureD3DDevice();
        if (FAILED(hr)) return hr;

        std::shared_ptr<ScopedHandle> existing_handle;
        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            m_panel_native2 = nullptr;
            m_dispatcher_queue = nullptr;
            if (!panel_ptr) return E_INVALIDARG;

            auto* unknown = reinterpret_cast<IUnknown*>(panel_ptr);
            hr = unknown->QueryInterface(__uuidof(ISwapChainPanelNative2), m_panel_native2.put_void());
            if (FAILED(hr) || !m_panel_native2) return FAILED(hr) ? hr : E_NOINTERFACE;

            m_dispatcher_queue = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
            m_surface_width = std::clamp<uint32_t>(width, 1, 16384);
            m_surface_height = std::clamp<uint32_t>(height, 1, 16384);
            m_scale_x = scale_x > 0.0f ? scale_x : 1.0f;
            m_scale_y = scale_y > 0.0f ? scale_y : 1.0f;
            existing_handle = m_swapchain_handle;
        }

        if (existing_handle)
        {
            BindSwapchainHandleToPanel(existing_handle);
        }

        m_rect_dirty.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
        return S_OK;
    }

    void MfPlayer::ResizeSurface(uint32_t width, uint32_t height, float scale_x, float scale_y)
    {
        if (width == 0 || height == 0) return;
        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            m_surface_width = std::clamp<uint32_t>(width, 1, 16384);
            m_surface_height = std::clamp<uint32_t>(height, 1, 16384);
            m_scale_x = scale_x > 0.0f ? scale_x : 1.0f;
            m_scale_y = scale_y > 0.0f ? scale_y : 1.0f;
        }

        m_rect_dirty.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
    }

    void MfPlayer::SetVideoTransform(uint32_t transform)
    {
        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            m_video_transform = transform;
        }

        winrt::com_ptr<IMFMediaEngineEx> engine_ex;
        {
            std::lock_guard<std::mutex> lock(m_engine_mutex);
            engine_ex = m_engine_ex;
        }
        if (engine_ex)
        {
            bool flip_h = (transform == 1 || transform == 4 || transform == 7);
            engine_ex->EnableHorizontalMirrorMode(flip_h ? TRUE : FALSE);
        }

        m_rect_dirty.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
    }

    void MfPlayer::SetSourceRect(double x, double y, double width, double height)
    {
        {
            std::lock_guard<std::mutex> lock(m_d3d_mutex);
            m_crop_x = std::clamp(x, 0.0, 1.0);
            m_crop_y = std::clamp(y, 0.0, 1.0);
            m_crop_w = std::clamp(width, 0.0, 1.0 - m_crop_x);
            m_crop_h = std::clamp(height, 0.0, 1.0 - m_crop_y);
        }

        m_rect_dirty.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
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

        SetState(SBMF_STATE_OPENING);
        m_auto_play.store(true, std::memory_order_release);
        m_playing.store(false, std::memory_order_release);
        m_windowless_enabled.store(false, std::memory_order_release);
        m_swapchain_pending.store(false, std::memory_order_release);
        m_rect_dirty.store(false, std::memory_order_release);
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
        m_spatial_probe_pending.store(true, std::memory_order_release);
        StartEventThread();
        m_wake_cv.notify_all();
        return S_OK;
    }

    HRESULT MfPlayer::OpenStream(void* random_access_stream_ptr, const wchar_t* url_hint, const wchar_t* content_type)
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

        // Set MF_BYTESTREAM_CONTENT_TYPE so Media Foundation's SourceResolver selects native handlers
        // for formats like FLAC, ALAC/M4A, WAV, OGG, Opus, etc. instead of relying only on byte sniffing.
        if (content_type && *content_type)
        {
            winrt::com_ptr<IMFAttributes> bs_attrs;
            if (SUCCEEDED(byte_stream->QueryInterface(__uuidof(IMFAttributes), bs_attrs.put_void())) && bs_attrs)
            {
                bs_attrs->SetString(MF_BYTESTREAM_CONTENT_TYPE, content_type);
            }
        }

        SetState(SBMF_STATE_OPENING);
        m_auto_play.store(true, std::memory_order_release);
        m_playing.store(false, std::memory_order_release);
        m_windowless_enabled.store(false, std::memory_order_release);
        m_swapchain_pending.store(false, std::memory_order_release);
        m_rect_dirty.store(false, std::memory_order_release);
        m_position_100ns.store(0, std::memory_order_release);
        m_duration_100ns.store(0, std::memory_order_release);
        m_last_reported_pos_100ns.store(-10000000, std::memory_order_release);

        const wchar_t* source_name = (url_hint && *url_hint) ? url_hint : L"stream://media";
        BSTR bstr_name = SysAllocString(source_name);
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
        m_spatial_probe_pending.store(true, std::memory_order_release);
        StartEventThread();
        m_wake_cv.notify_all();
        return S_OK;
    }

    void MfPlayer::Close()
    {
        m_auto_play.store(false, std::memory_order_release);
        m_has_source.store(false, std::memory_order_release);
        m_playing.store(false, std::memory_order_release);
        m_windowless_enabled.store(false, std::memory_order_release);
        m_swapchain_pending.store(false, std::memory_order_release);
        m_rect_dirty.store(false, std::memory_order_release);
        m_spatial_probe_pending.store(false, std::memory_order_release);
        StopEventThread();
        ClearSwapchainPanel();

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
            m_rect_dirty.store(true, std::memory_order_release);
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
        m_rect_dirty.store(true, std::memory_order_release);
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
        {
            std::lock_guard<std::mutex> lock(m_spatial_mutex);
            m_audio_device_id = device_id ? device_id : L"";
        }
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
            // Schedule windowless swap-chain setup asynchronously on our MTA event thread
            // (never re-enter EnableWindowlessSwapchainMode / GetVideoSwapchainHandle inside EventNotify).
            m_swapchain_pending.store(true, std::memory_order_release);
            m_wake_cv.notify_all();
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
            m_swapchain_pending.store(true, std::memory_order_release);
            m_rect_dirty.store(true, std::memory_order_release);
            m_wake_cv.notify_all();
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
                m_rect_dirty.store(true, std::memory_order_release);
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

    void MfPlayer::StartEventThread()
    {
        if (m_event_thread.joinable()) return;
        m_stop_thread.store(false, std::memory_order_release);
        m_event_thread = std::thread([this]() { EventLoop(); });
    }

    void MfPlayer::StopEventThread()
    {
        m_stop_thread.store(true, std::memory_order_release);
        m_wake_cv.notify_all();
        if (m_event_thread.joinable()) m_event_thread.join();
    }

    void MfPlayer::EventLoop()
    {
        while (!m_stop_thread.load(std::memory_order_acquire))
        {
            if (m_swapchain_pending.exchange(false, std::memory_order_acq_rel))
            {
                ConfigureWindowlessSwapchain();
            }
            if (m_rect_dirty.exchange(false, std::memory_order_acq_rel))
            {
                UpdateVideoRect();
            }
            if (m_spatial_probe_pending.exchange(false, std::memory_order_acq_rel))
            {
                ProbeSpatialCapabilities();
            }

            if (m_playing.load(std::memory_order_acquire))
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
                        UpdatePositionIfNeeded(static_cast<int64_t>(pos_sec * 10000000.0));
                    }
                }
                std::unique_lock<std::mutex> wake_lock(m_wake_mutex);
                m_wake_cv.wait_for(wake_lock, std::chrono::milliseconds(50));
            }
            else
            {
                std::unique_lock<std::mutex> wake_lock(m_wake_mutex);
                m_wake_cv.wait_for(wake_lock, std::chrono::milliseconds(50));
            }
        }
    }

    HRESULT MfPlayer::TakeSnapshot(const wchar_t*, uint32_t, uint32_t)
    {
        // Windowless swap-chain mode hands frames directly to DWM/Media Engine for native HDR/DV output.
        return E_NOTIMPL;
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
