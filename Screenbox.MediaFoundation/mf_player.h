#pragma once

#include "pch.h"
#include "mf_api.h"
#include "spatial_audio.h"

namespace sbmf
{
    struct TrackEntry
    {
        sbmf_track_info info{};
    };

    class MfPlayer final
    {
    public:
        explicit MfPlayer(const sbmf_callbacks& callbacks);
        ~MfPlayer();

        MfPlayer(const MfPlayer&) = delete;
        MfPlayer& operator=(const MfPlayer&) = delete;

        HRESULT AttachSwapChainPanel(void* panel_ptr, uint32_t width, uint32_t height, float scale_x, float scale_y);
        void ResizeSurface(uint32_t width, uint32_t height, float scale_x, float scale_y);
        void SetVideoTransform(uint32_t transform);
        void SetSourceRect(double x, double y, double width, double height);

        HRESULT OpenUrl(const wchar_t* url);
        HRESULT OpenStream(void* random_access_stream_ptr);
        void Close();

        HRESULT Play();
        HRESULT Pause();
        HRESULT Seek(int64_t position_100ns);
        HRESULT StepFrame(bool forward);

        void SetVolume(double volume);
        double GetVolume() const noexcept { return m_volume.load(std::memory_order_acquire); }
        void SetMuted(bool muted);
        bool GetMuted() const noexcept { return m_muted.load(std::memory_order_acquire); }
        void SetRate(double rate);
        double GetRate() const noexcept { return m_rate.load(std::memory_order_acquire); }
        void SetLooping(bool looping);
        bool GetLooping() const noexcept { return m_looping.load(std::memory_order_acquire); }
        void SetAudioDelayMs(double delay_ms);
        double GetAudioDelayMs() const noexcept { return m_audio_delay_ms.load(std::memory_order_acquire); }
        HRESULT SetAudioDevice(const wchar_t* device_id);
        HRESULT SelectStream(int32_t kind, int32_t stream_index);

        int32_t GetState() const noexcept { return m_state.load(std::memory_order_acquire); }
        int64_t GetPosition() const noexcept { return m_position_100ns.load(std::memory_order_acquire); }
        int64_t GetDuration() const noexcept { return m_duration_100ns.load(std::memory_order_acquire); }
        uint32_t GetVideoWidth() const noexcept { return m_video_width.load(std::memory_order_acquire); }
        uint32_t GetVideoHeight() const noexcept { return m_video_height.load(std::memory_order_acquire); }
        bool CanSeek() const noexcept { return m_can_seek.load(std::memory_order_acquire); }
        bool CanPause() const noexcept { return m_can_pause.load(std::memory_order_acquire); }
        bool IsSpatialAudioActive() const noexcept;

        HRESULT TakeSnapshot(const wchar_t* file_path, uint32_t width, uint32_t height);

        int32_t GetTrackCount() const;
        bool GetTrackInfo(int32_t index, sbmf_track_info* out_info) const;

        static HRESULT ProbeSource(const wchar_t* url, void* stream_ptr, sbmf_media_info* out_info);

        void OnMediaEngineEvent(DWORD meEvent, DWORD_PTR param1, DWORD param2);

    private:
        class MediaEngineNotify;

        HRESULT EnsureD3DDevice();
        HRESULT EnsureMediaEngine();
        void ShutdownMediaEngine();
        HRESULT CreateOrUpdateSwapChainLocked(uint32_t width, uint32_t height, float scale_x, float scale_y);
        HRESULT EnsureFrameTextureLocked(uint32_t width, uint32_t height);
        HRESULT EnsureVideoProcessorLocked(uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h);
        HRESULT RenderFrameTextureToSwapChainLocked();
        void ComputeDestRect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, RECT* out_rect) const;
        void ApplyTransformLocked(uint32_t transform);

        void RefreshMetadataAndTracks();
        void ProbeSpatialCapabilities();
        void StartRenderThread();
        void StopRenderThread();
        void RenderLoop();

        void SetState(sbmf_playback_state state);
        void UpdatePositionIfNeeded(int64_t pos_100ns, bool force = false);
        void EmitLog(int32_t level, const wchar_t* message);
        void EmitFailed(HRESULT hr, const wchar_t* message);

        static void CopyWide(wchar_t* dst, size_t dst_count, const wchar_t* src);
        static void ExtractPropertyStoreMetadata(IMFSourceReader* reader, sbmf_media_info* info);

        sbmf_callbacks m_callbacks{};

        mutable std::mutex m_d3d_mutex;
        winrt::com_ptr<ISwapChainPanelNative> m_panel_native;
        winrt::com_ptr<ID3D11Device> m_device;
        winrt::com_ptr<ID3D11DeviceContext> m_context;
        winrt::com_ptr<ID3D11VideoDevice> m_video_device;
        winrt::com_ptr<ID3D11VideoContext> m_video_context;
        winrt::com_ptr<ID3D11VideoContext1> m_video_context1;
        winrt::com_ptr<IMFDXGIDeviceManager> m_dxgi_manager;
        UINT m_reset_token{};
        HANDLE m_device_handle{};
        winrt::com_ptr<IDXGISwapChain1> m_swapchain;
        winrt::com_ptr<ID3D11VideoProcessorEnumerator> m_vp_enum;
        winrt::com_ptr<ID3D11VideoProcessor> m_vp;
        winrt::com_ptr<ID3D11Texture2D> m_frame_texture;
        winrt::com_ptr<ID3D11Texture2D> m_last_frame_bgra;
        uint32_t m_frame_w{}, m_frame_h{};
        uint32_t m_vp_in_w{}, m_vp_in_h{}, m_vp_out_w{}, m_vp_out_h{};
        uint32_t m_surface_width{ 1280 };
        uint32_t m_surface_height{ 720 };
        float m_scale_x{ 1.0f };
        float m_scale_y{ 1.0f };
        uint32_t m_video_transform{ 0 };
        double m_crop_x{ 0.0 }, m_crop_y{ 0.0 }, m_crop_w{ 1.0 }, m_crop_h{ 1.0 };

        mutable std::mutex m_engine_mutex;
        winrt::com_ptr<IMFMediaEngine> m_media_engine;
        winrt::com_ptr<IMFMediaEngineEx> m_engine_ex;
        winrt::com_ptr<MediaEngineNotify> m_notify;

        mutable std::mutex m_tracks_mutex;
        std::vector<TrackEntry> m_tracks;

        winrt::com_ptr<SpatialAudioClientProbe> m_spatial_probe;
        std::wstring m_audio_device_id;
        std::atomic<bool> m_spatial_audio_active{ false };
        std::atomic<uint32_t> m_max_dynamic_objects{ 0 };

        std::thread m_render_thread;
        std::atomic<bool> m_stop_thread{ false };
        std::atomic<bool> m_playing{ false };
        std::atomic<bool> m_auto_play{ false };
        std::atomic<bool> m_surface_dirty{ false };
        std::atomic<bool> m_has_source{ false };
        std::condition_variable m_wake_cv;
        std::mutex m_wake_mutex;

        std::atomic<int32_t> m_state{ SBMF_STATE_NONE };
        std::atomic<int64_t> m_position_100ns{ 0 };
        std::atomic<int64_t> m_last_reported_pos_100ns{ -10000000 };
        std::atomic<int64_t> m_duration_100ns{ 0 };
        std::atomic<uint32_t> m_video_width{ 0 };
        std::atomic<uint32_t> m_video_height{ 0 };
        std::atomic<bool> m_can_seek{ false };
        std::atomic<bool> m_can_pause{ true };
        std::atomic<double> m_volume{ 1.0 };
        std::atomic<bool> m_muted{ false };
        std::atomic<double> m_rate{ 1.0 };
        std::atomic<bool> m_looping{ false };
        std::atomic<double> m_audio_delay_ms{ 0.0 };
    };
}
