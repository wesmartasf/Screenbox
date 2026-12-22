using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Screenbox.Core.Playback;

internal static unsafe partial class MediaFoundationInterop
{
    private const string DllName = "Screenbox.MediaFoundation.dll";

    internal const int StateNone = 0;
    internal const int StateOpening = 1;
    internal const int StateBuffering = 2;
    internal const int StatePlaying = 3;
    internal const int StatePaused = 4;

    internal const int TrackAudio = 0;
    internal const int TrackVideo = 1;
    internal const int TrackSubtitle = 2;

    [StructLayout(LayoutKind.Sequential)]
    internal struct SbmfTrackInfo
    {
        public int StreamIndex;
        public int Kind;
        public uint Width;
        public uint Height;
        public uint Bitrate;
        public uint Channels;
        public uint SampleRate;
        public fixed char Codec[64];
        public fixed char Language[32];
        public fixed char Name[128];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct SbmfMediaInfo
    {
        public long Duration100ns;
        public uint VideoWidth;
        public uint VideoHeight;
        public uint VideoBitrate;
        public uint AudioBitrate;
        public int HasVideo;
        public int HasAudio;
        public uint TrackCount;
        public fixed char Title[256];
        public fixed char Artist[256];
        public fixed char Album[256];
        public fixed char AlbumArtist[256];
        public fixed char Genre[128];
        public uint TrackNumber;
        public uint Year;
        public fixed char Description[512];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct SbmfCallbacks
    {
        public nint UserData;
        public delegate* unmanaged[Cdecl]<nint, int, void> OnStateChanged;
        public delegate* unmanaged[Cdecl]<nint, long, void> OnPositionChanged;
        public delegate* unmanaged[Cdecl]<nint, long, void> OnDurationChanged;
        public delegate* unmanaged[Cdecl]<nint, uint, uint, void> OnVideoSizeChanged;
        public delegate* unmanaged[Cdecl]<nint, int, void> OnCanSeekChanged;
        public delegate* unmanaged[Cdecl]<nint, void> OnMediaOpened;
        public delegate* unmanaged[Cdecl]<nint, void> OnMediaEnded;
        public delegate* unmanaged[Cdecl]<nint, int, char*, void> OnMediaFailed;
        public delegate* unmanaged[Cdecl]<nint, int, char*, void> OnLog;
    }

    internal static string ReadFixedString(char* buffer, int maxLength)
    {
        if (buffer == null || maxLength <= 0)
        {
            return string.Empty;
        }

        int len = 0;
        while (len < maxLength && buffer[len] != '\0')
        {
            len++;
        }

        return len == 0 ? string.Empty : new string(buffer, 0, len);
    }

    [LibraryImport(DllName, EntryPoint = "sbmf_player_create")]
    internal static partial int CreatePlayer(SbmfCallbacks* callbacks, nint* outPlayer);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_destroy")]
    internal static partial void DestroyPlayer(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_attach_swapchain_panel")]
    internal static partial int AttachSwapChainPanel(nint player, nint swapChainPanelPtr, uint width, uint height, float scaleX, float scaleY);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_resize_surface")]
    internal static partial void ResizeSurface(nint player, uint width, uint height, float scaleX, float scaleY);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_video_transform")]
    internal static partial void SetVideoTransform(nint player, uint transform);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_source_rect")]
    internal static partial void SetSourceRect(nint player, double x, double y, double width, double height);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_open_url", StringMarshalling = StringMarshalling.Utf16)]
    internal static partial int OpenUrl(nint player, string url);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_open_stream", StringMarshalling = StringMarshalling.Utf16)]
    internal static partial int OpenStream(nint player, nint randomAccessStreamPtr, string? urlHint, string? contentType);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_close")]
    internal static partial void Close(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_play")]
    internal static partial int Play(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_pause")]
    internal static partial int Pause(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_seek")]
    internal static partial int Seek(nint player, long position100ns);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_step_frame")]
    internal static partial int StepFrame(nint player, int forward);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_volume")]
    internal static partial void SetVolume(nint player, double volume);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_volume")]
    internal static partial double GetVolume(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_muted")]
    internal static partial void SetMuted(nint player, int muted);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_muted")]
    internal static partial int GetMuted(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_rate")]
    internal static partial void SetRate(nint player, double rate);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_rate")]
    internal static partial double GetRate(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_looping")]
    internal static partial void SetLooping(nint player, int looping);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_looping")]
    internal static partial int GetLooping(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_audio_delay_ms")]
    internal static partial void SetAudioDelayMs(nint player, double delayMs);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_audio_delay_ms")]
    internal static partial double GetAudioDelayMs(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_set_audio_device", StringMarshalling = StringMarshalling.Utf16)]
    internal static partial int SetAudioDevice(nint player, string? deviceId);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_select_stream")]
    internal static partial int SelectStream(nint player, int kind, int streamIndex);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_state")]
    internal static partial int GetState(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_position")]
    internal static partial long GetPosition(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_duration")]
    internal static partial long GetDuration(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_video_width")]
    internal static partial uint GetVideoWidth(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_video_height")]
    internal static partial uint GetVideoHeight(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_can_seek")]
    internal static partial int CanSeek(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_can_pause")]
    internal static partial int CanPause(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_is_spatial_audio_active")]
    internal static partial int IsSpatialAudioActive(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_take_snapshot", StringMarshalling = StringMarshalling.Utf16)]
    internal static partial int TakeSnapshot(nint player, string filePath, uint width, uint height);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_track_count")]
    internal static partial int GetTrackCount(nint player);

    [LibraryImport(DllName, EntryPoint = "sbmf_player_get_track_info")]
    internal static partial int GetTrackInfo(nint player, int index, SbmfTrackInfo* outInfo);

    [LibraryImport(DllName, EntryPoint = "sbmf_probe_url", StringMarshalling = StringMarshalling.Utf16)]
    internal static partial int ProbeUrl(string url, SbmfMediaInfo* outInfo);

    [LibraryImport(DllName, EntryPoint = "sbmf_probe_stream")]
    internal static partial int ProbeStream(nint randomAccessStreamPtr, SbmfMediaInfo* outInfo);
}
