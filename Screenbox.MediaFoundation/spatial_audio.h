#pragma once

#include "pch.h"

namespace sbmf
{
    // Pure ISpatialAudioClient audio renderer (no IAudioClient/WASAPI/XAudio2 fallback).
    // Follows Microsoft's official Xbox-ATG-Samples AdvancedSpatialSoundsUWP pattern
    // using AudioCategory_Media and static bed spatial audio objects (up to 7.1.4).
    class SpatialAudioRenderer final
        : public winrt::implements<
              SpatialAudioRenderer,
              IActivateAudioInterfaceCompletionHandler,
              ISpatialAudioObjectRenderStreamNotify>
    {
    public:
        SpatialAudioRenderer();
        ~SpatialAudioRenderer();

        SpatialAudioRenderer(const SpatialAudioRenderer&) = delete;
        SpatialAudioRenderer& operator=(const SpatialAudioRenderer&) = delete;

        HRESULT Initialize(const wchar_t* device_id);
        void Shutdown();

        HRESULT Start();
        HRESULT Stop();
        HRESULT Reset();

        void ClearBuffer();
        void PushSamples(
            const float* interleaved_pcm,
            uint32_t frame_count,
            uint32_t source_channels,
            uint32_t source_sample_rate,
            int64_t sample_pts_100ns);

        void SetVolume(float volume);
        void SetMuted(bool muted);
        void SetPlaybackRate(double rate);
        void SetAudioDelayMs(double delay_ms);

        bool IsActive() const noexcept { return m_active.load(std::memory_order_acquire); }
        uint32_t SampleRate() const noexcept { return m_render_sample_rate.load(std::memory_order_acquire); }
        size_t BufferedFrames() const noexcept;
        int64_t RenderedClock100ns() const noexcept;
        bool HasAudioClock() const noexcept { return m_has_audio_clock.load(std::memory_order_acquire); }
        void ResetClock(int64_t position_100ns);
        void SetEndOfStream(bool eos) { m_eos.store(eos, std::memory_order_release); }

        // IActivateAudioInterfaceCompletionHandler
        STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* operation) noexcept override;

        // ISpatialAudioObjectRenderStreamNotify
        STDMETHOD(OnAvailableDynamicObjectCountChange)(
            ISpatialAudioObjectRenderStreamBase* sender,
            LONGLONG hnsComplianceDeadlineTime,
            UINT32 availableDynamicObjectCountChange) noexcept override;

    private:
        struct BedChannel
        {
            AudioObjectType type{};
            winrt::com_ptr<ISpatialAudioObject> object;
        };

        void PumpLoop();
        HRESULT ActivateStreamWithBestBedMask();
        void BuildBedChannels(AudioObjectType mask);
        static uint32_t MapSourceChannelToBed(uint32_t source_channels, uint32_t channel_index);

        std::mutex m_mutex;
        winrt::com_ptr<ISpatialAudioClient> m_client;
        winrt::com_ptr<ISpatialAudioObjectRenderStream> m_stream;
        std::vector<BedChannel> m_bed_channels;
        AudioObjectType m_active_bed_mask{};
        WAVEFORMATEX* m_object_format{};
        uint32_t m_max_dynamic_objects{};

        HANDLE m_activation_event{};
        HANDLE m_buffer_event{};
        HANDLE m_stop_event{};
        HRESULT m_activation_hr{ E_FAIL };

        std::thread m_pump_thread;
        std::atomic<bool> m_running{ false };
        std::atomic<bool> m_active{ false };
        std::atomic<bool> m_streaming{ false };
        std::atomic<bool> m_reset_requested{ false };
        std::atomic<bool> m_eos{ false };
        std::atomic<bool> m_muted{ false };
        std::atomic<float> m_volume{ 1.0f };
        std::atomic<double> m_rate{ 1.0 };
        std::atomic<double> m_audio_delay_ms{ 0.0 };
        std::atomic<uint32_t> m_render_sample_rate{ 48000 };

        // Fixed 12-channel bed ring buffer (de-interleaved or interleaved 12-ch float frames)
        static constexpr uint32_t kMaxBedChannels = 12;
        static constexpr size_t kMaxRingFrames = 48000 * 2; // 2 seconds max

        mutable std::mutex m_ring_mutex;
        std::deque<float> m_ring; // kMaxBedChannels floats per frame
        double m_resample_pos{ 0.0 };
        int64_t m_clock_anchor_100ns{ 0 };
        int64_t m_frames_rendered_since_anchor{ 0 };
        std::atomic<bool> m_has_audio_clock{ false };
        std::atomic<int64_t> m_last_clock_100ns{ 0 };
    };
}
