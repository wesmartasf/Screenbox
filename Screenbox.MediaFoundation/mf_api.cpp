#include "pch.h"
#include "mf_api.h"
#include "mf_player.h"

using sbmf::MfPlayer;

extern "C" {

SBMF_API int32_t sbmf_player_create(const sbmf_callbacks* callbacks, sbmf_player_handle* out_player)
{
    if (!out_player) return E_POINTER;
    *out_player = nullptr;
    try
    {
        sbmf_callbacks cb = callbacks ? *callbacks : sbmf_callbacks{};
        *out_player = new MfPlayer(cb);
        return S_OK;
    }
    catch (...)
    {
        return E_FAIL;
    }
}

SBMF_API void sbmf_player_destroy(sbmf_player_handle player)
{
    delete static_cast<MfPlayer*>(player);
}

SBMF_API int32_t sbmf_player_attach_swapchain_panel(
    sbmf_player_handle player,
    void* swapchain_panel_ptr,
    uint32_t width,
    uint32_t height,
    float scale_x,
    float scale_y)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->AttachSwapChainPanel(swapchain_panel_ptr, width, height, scale_x, scale_y);
}

SBMF_API void sbmf_player_resize_surface(
    sbmf_player_handle player,
    uint32_t width,
    uint32_t height,
    float scale_x,
    float scale_y)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->ResizeSurface(width, height, scale_x, scale_y);
}

SBMF_API void sbmf_player_set_video_transform(sbmf_player_handle player, uint32_t transform)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->SetVideoTransform(transform);
}

SBMF_API void sbmf_player_set_source_rect(sbmf_player_handle player, double x, double y, double width, double height)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->SetSourceRect(x, y, width, height);
}

SBMF_API int32_t sbmf_player_open_url(sbmf_player_handle player, const wchar_t* url)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->OpenUrl(url);
}

SBMF_API int32_t sbmf_player_open_stream(
    sbmf_player_handle player,
    void* random_access_stream_ptr,
    const wchar_t* url_hint,
    const wchar_t* content_type)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->OpenStream(random_access_stream_ptr, url_hint, content_type);
}

SBMF_API void sbmf_player_close(sbmf_player_handle player)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->Close();
}

SBMF_API int32_t sbmf_player_play(sbmf_player_handle player)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->Play();
}

SBMF_API int32_t sbmf_player_pause(sbmf_player_handle player)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->Pause();
}

SBMF_API int32_t sbmf_player_seek(sbmf_player_handle player, int64_t position_100ns)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->Seek(position_100ns);
}

SBMF_API int32_t sbmf_player_step_frame(sbmf_player_handle player, int32_t forward)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->StepFrame(forward != 0);
}

SBMF_API void sbmf_player_set_volume(sbmf_player_handle player, double volume)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->SetVolume(volume);
}

SBMF_API double sbmf_player_get_volume(sbmf_player_handle player)
{
    if (!player) return 0.0;
    return static_cast<MfPlayer*>(player)->GetVolume();
}

SBMF_API void sbmf_player_set_muted(sbmf_player_handle player, int32_t muted)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->SetMuted(muted != 0);
}

SBMF_API int32_t sbmf_player_get_muted(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetMuted() ? 1 : 0;
}

SBMF_API void sbmf_player_set_rate(sbmf_player_handle player, double rate)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->SetRate(rate);
}

SBMF_API double sbmf_player_get_rate(sbmf_player_handle player)
{
    if (!player) return 1.0;
    return static_cast<MfPlayer*>(player)->GetRate();
}

SBMF_API void sbmf_player_set_looping(sbmf_player_handle player, int32_t looping)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->SetLooping(looping != 0);
}

SBMF_API int32_t sbmf_player_get_looping(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetLooping() ? 1 : 0;
}

SBMF_API void sbmf_player_set_audio_delay_ms(sbmf_player_handle player, double delay_ms)
{
    if (!player) return;
    static_cast<MfPlayer*>(player)->SetAudioDelayMs(delay_ms);
}

SBMF_API double sbmf_player_get_audio_delay_ms(sbmf_player_handle player)
{
    if (!player) return 0.0;
    return static_cast<MfPlayer*>(player)->GetAudioDelayMs();
}

SBMF_API int32_t sbmf_player_set_audio_device(sbmf_player_handle player, const wchar_t* device_id)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->SetAudioDevice(device_id);
}

SBMF_API int32_t sbmf_player_select_stream(sbmf_player_handle player, int32_t kind, int32_t stream_index)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->SelectStream(kind, stream_index);
}

SBMF_API int32_t sbmf_player_get_state(sbmf_player_handle player)
{
    if (!player) return SBMF_STATE_NONE;
    return static_cast<MfPlayer*>(player)->GetState();
}

SBMF_API int64_t sbmf_player_get_position(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetPosition();
}

SBMF_API int64_t sbmf_player_get_duration(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetDuration();
}

SBMF_API uint32_t sbmf_player_get_video_width(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetVideoWidth();
}

SBMF_API uint32_t sbmf_player_get_video_height(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetVideoHeight();
}

SBMF_API int32_t sbmf_player_can_seek(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->CanSeek() ? 1 : 0;
}

SBMF_API int32_t sbmf_player_can_pause(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->CanPause() ? 1 : 0;
}

SBMF_API int32_t sbmf_player_is_spatial_audio_active(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->IsSpatialAudioActive() ? 1 : 0;
}

SBMF_API int32_t sbmf_player_take_snapshot(sbmf_player_handle player, const wchar_t* file_path, uint32_t width, uint32_t height)
{
    if (!player) return E_INVALIDARG;
    return static_cast<MfPlayer*>(player)->TakeSnapshot(file_path, width, height);
}

SBMF_API int32_t sbmf_player_get_track_count(sbmf_player_handle player)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetTrackCount();
}

SBMF_API int32_t sbmf_player_get_track_info(sbmf_player_handle player, int32_t index, sbmf_track_info* out_info)
{
    if (!player) return 0;
    return static_cast<MfPlayer*>(player)->GetTrackInfo(index, out_info) ? 1 : 0;
}

SBMF_API int32_t sbmf_probe_url(const wchar_t* url, sbmf_media_info* out_info)
{
    return MfPlayer::ProbeSource(url, nullptr, out_info);
}

SBMF_API int32_t sbmf_probe_stream(void* random_access_stream_ptr, sbmf_media_info* out_info)
{
    return MfPlayer::ProbeSource(nullptr, random_access_stream_ptr, out_info);
}

}
