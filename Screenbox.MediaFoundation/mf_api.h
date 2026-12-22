#pragma once

#include <stdint.h>

#ifdef SCREENBOX_MF_EXPORTS
#define SBMF_API __declspec(dllexport)
#else
#define SBMF_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void* sbmf_player_handle;
typedef void* sbmf_item_handle;

typedef enum sbmf_playback_state
{
    SBMF_STATE_NONE = 0,
    SBMF_STATE_OPENING = 1,
    SBMF_STATE_BUFFERING = 2,
    SBMF_STATE_PLAYING = 3,
    SBMF_STATE_PAUSED = 4
} sbmf_playback_state;

typedef enum sbmf_track_kind
{
    SBMF_TRACK_AUDIO = 0,
    SBMF_TRACK_VIDEO = 1,
    SBMF_TRACK_SUBTITLE = 2
} sbmf_track_kind;

typedef struct sbmf_track_info
{
    int32_t stream_index;
    int32_t kind;
    uint32_t width;
    uint32_t height;
    uint32_t bitrate;
    uint32_t channels;
    uint32_t sample_rate;
    wchar_t codec[64];
    wchar_t language[32];
    wchar_t name[128];
} sbmf_track_info;

typedef struct sbmf_media_info
{
    int64_t duration_100ns;
    uint32_t video_width;
    uint32_t video_height;
    uint32_t video_bitrate;
    uint32_t audio_bitrate;
    int32_t has_video;
    int32_t has_audio;
    uint32_t track_count;
    wchar_t title[256];
    wchar_t artist[256];
    wchar_t album[256];
    wchar_t album_artist[256];
    wchar_t genre[128];
    uint32_t track_number;
    uint32_t year;
    wchar_t description[512];
} sbmf_media_info;

typedef void(__cdecl* sbmf_state_changed_cb)(void* user_data, int32_t state);
typedef void(__cdecl* sbmf_position_changed_cb)(void* user_data, int64_t position_100ns);
typedef void(__cdecl* sbmf_duration_changed_cb)(void* user_data, int64_t duration_100ns);
typedef void(__cdecl* sbmf_video_size_changed_cb)(void* user_data, uint32_t width, uint32_t height);
typedef void(__cdecl* sbmf_can_seek_changed_cb)(void* user_data, int32_t can_seek);
typedef void(__cdecl* sbmf_simple_cb)(void* user_data);
typedef void(__cdecl* sbmf_failed_cb)(void* user_data, int32_t hr, const wchar_t* message);
typedef void(__cdecl* sbmf_log_cb)(void* user_data, int32_t level, const wchar_t* message);

typedef struct sbmf_callbacks
{
    void* user_data;
    sbmf_state_changed_cb on_state_changed;
    sbmf_position_changed_cb on_position_changed;
    sbmf_duration_changed_cb on_duration_changed;
    sbmf_video_size_changed_cb on_video_size_changed;
    sbmf_can_seek_changed_cb on_can_seek_changed;
    sbmf_simple_cb on_media_opened;
    sbmf_simple_cb on_media_ended;
    sbmf_failed_cb on_media_failed;
    sbmf_log_cb on_log;
} sbmf_callbacks;

/* Player lifecycle */
SBMF_API int32_t sbmf_player_create(const sbmf_callbacks* callbacks, sbmf_player_handle* out_player);
SBMF_API void sbmf_player_destroy(sbmf_player_handle player);

/* SwapChainPanel / D3D11 surface binding */
SBMF_API int32_t sbmf_player_attach_swapchain_panel(
    sbmf_player_handle player,
    void* swapchain_panel_ptr,
    uint32_t width,
    uint32_t height,
    float scale_x,
    float scale_y);
SBMF_API void sbmf_player_resize_surface(
    sbmf_player_handle player,
    uint32_t width,
    uint32_t height,
    float scale_x,
    float scale_y);
SBMF_API void sbmf_player_set_video_transform(sbmf_player_handle player, uint32_t transform);
SBMF_API void sbmf_player_set_source_rect(sbmf_player_handle player, double x, double y, double width, double height);

/* Source management */
SBMF_API int32_t sbmf_player_open_url(sbmf_player_handle player, const wchar_t* url);
SBMF_API int32_t sbmf_player_open_stream(
    sbmf_player_handle player,
    void* random_access_stream_ptr,
    const wchar_t* url_hint,
    const wchar_t* content_type);
SBMF_API void sbmf_player_close(sbmf_player_handle player);

/* Transport controls */
SBMF_API int32_t sbmf_player_play(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_pause(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_seek(sbmf_player_handle player, int64_t position_100ns);
SBMF_API int32_t sbmf_player_step_frame(sbmf_player_handle player, int32_t forward);
SBMF_API void sbmf_player_set_volume(sbmf_player_handle player, double volume);
SBMF_API double sbmf_player_get_volume(sbmf_player_handle player);
SBMF_API void sbmf_player_set_muted(sbmf_player_handle player, int32_t muted);
SBMF_API int32_t sbmf_player_get_muted(sbmf_player_handle player);
SBMF_API void sbmf_player_set_rate(sbmf_player_handle player, double rate);
SBMF_API double sbmf_player_get_rate(sbmf_player_handle player);
SBMF_API void sbmf_player_set_looping(sbmf_player_handle player, int32_t looping);
SBMF_API int32_t sbmf_player_get_looping(sbmf_player_handle player);
SBMF_API void sbmf_player_set_audio_delay_ms(sbmf_player_handle player, double delay_ms);
SBMF_API double sbmf_player_get_audio_delay_ms(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_set_audio_device(sbmf_player_handle player, const wchar_t* device_id);
SBMF_API int32_t sbmf_player_select_stream(sbmf_player_handle player, int32_t kind, int32_t stream_index);

/* State queries */
SBMF_API int32_t sbmf_player_get_state(sbmf_player_handle player);
SBMF_API int64_t sbmf_player_get_position(sbmf_player_handle player);
SBMF_API int64_t sbmf_player_get_duration(sbmf_player_handle player);
SBMF_API uint32_t sbmf_player_get_video_width(sbmf_player_handle player);
SBMF_API uint32_t sbmf_player_get_video_height(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_can_seek(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_can_pause(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_is_spatial_audio_active(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_take_snapshot(sbmf_player_handle player, const wchar_t* file_path, uint32_t width, uint32_t height);

/* Track enumeration */
SBMF_API int32_t sbmf_player_get_track_count(sbmf_player_handle player);
SBMF_API int32_t sbmf_player_get_track_info(sbmf_player_handle player, int32_t index, sbmf_track_info* out_info);

/* Standalone metadata inspection (IMFSourceReader + IPropertyStore) */
SBMF_API int32_t sbmf_probe_url(const wchar_t* url, sbmf_media_info* out_info);
SBMF_API int32_t sbmf_probe_stream(void* random_access_stream_ptr, sbmf_media_info* out_info);

#ifdef __cplusplus
}
#endif
